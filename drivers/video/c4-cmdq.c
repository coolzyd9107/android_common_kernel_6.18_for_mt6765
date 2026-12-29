// SPDX-License-Identifier: GPL-2.0-only
/*
 * KeenPlus C4 (MT6765/MT6762) GCE Command Queue + MDP Async Blit & Sync Driver.
 *
 * Binds /gce_mbox@10238000 (mediatek,mt6761-gce / mediatek,mt6765-gce) and
 * exposes the exact stock userspace interfaces required by libdpframework.so
 * and C2MtkConvert (hardware NV12_BLK -> YV12/RGB detiling and scaling):
 *   - /dev/mtk_cmdq : MTK CMDQ v3 ioctl ABI (QUERY_DTS, ASYNC_JOB_EXEC,
 *                     ASYNC_JOB_WAIT_AND_CLOSE, ALLOC/FREE/READ_WRITE_ADDRESS,
 *                     QUERY_USAGE, QUERY_CAP_BITS, NOTIFY_ENGINE)
 *   - /dev/mdp_sync : Android sw_sync timeline + dma_fence sync_file
 *
 * Strictly uses GCE threads 2..6 and delegates MDP clock/LARB0 port 4..6 power
 * management to c4-m4u so LK DISP scanout (LARB0 ports 0..3) is never touched.
 */
#include <linux/bitops.h>
#include <linux/build_bug.h>
#include <linux/clk.h>
#include <linux/compat.h>
#include <linux/completion.h>
#include <linux/dma-buf.h>
#include <linux/dma-fence.h>
#include <linux/dma-mapping.h>
#include <linux/file.h>
#include <linux/fs.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/iopoll.h>
#include <linux/kref.h>
#include <linux/list.h>
#include <linux/miscdevice.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/pm.h>
#include <linux/scatterlist.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/sync_file.h>
#include <linux/uaccess.h>
#include <linux/vmalloc.h>
#include <linux/wait.h>

#include "c4-vcodec-m4u.h"

MODULE_IMPORT_NS("DMA_BUF");

/* GCE hardware registers (0x10238000, verified against 6.18 mtk-cmdq-mailbox.c) */
#define GCE_CURR_IRQ_STATUS		0x010
#define GCE_THR_SLOT_CYCLES		0x030
#define GCE_SYNC_TOKEN_UPDATE		0x068
#define GCE_THR_BASE			0x100
#define GCE_THR_SIZE			0x080
#define GCE_THR_WARM_RESET		0x00
#define GCE_THR_ENABLE_TASK		0x04
#define GCE_THR_SUSPEND_TASK		0x08
#define GCE_THR_CURR_STATUS		0x0c
#define GCE_THR_IRQ_STATUS		0x10
#define GCE_THR_IRQ_ENABLE		0x14
#define GCE_THR_CURR_ADDR		0x20
#define GCE_THR_END_ADDR		0x24
#define GCE_THR_WAIT_TOKEN		0x30
#define GCE_THR_PRIORITY		0x40

#define GCE_THR_ACTIVE_SLOT_CYCLES	0x3200U
#define GCE_THR_IRQ_DONE		BIT(0)
#define GCE_THR_IRQ_ERROR		0x12U
#define GCE_THR_IRQ_EN			(GCE_THR_IRQ_DONE | GCE_THR_IRQ_ERROR)

#define GCE_THREAD_NR			16
#define GCE_MDP_THR_FIRST		2
#define GCE_MDP_THR_COUNT		5 /* threads 2..6 */
#define GCE_MAX_EVENT			1023

/* MT6765 GCE 64-bit instruction opcodes (verified verbatim against stock.elf) */
#define GCE_INST_MASK(m) \
	((0x02ULL << 56) | (u32)(~(u32)(m)))
#define GCE_INST_ASSIGN_SPR(spr, val32) \
	((0xa080ULL << 48) | ((u64)((spr) & 0xffffU) << 32) | (u32)(val32))
#define GCE_INST_WRITE_S(off16, val32, masked) \
	(((u64)((masked) ? 0x91U : 0x90U) << 56) | \
	 ((u64)(((off16) & 0xffffU) | 2U) << 32) | (u32)(val32))
#define GCE_INST_READ_S_TO_SPR1(off16) \
	(0x8080000100020000ULL | ((u64)((off16) & 0xffffU) << 16))
#define GCE_INST_WRITE_S_FROM_SPR1(off16) \
	(0x9040000200010000ULL | ((u64)((off16) & 0xffffU) << 32))
#define GCE_INST_MOVE_GPR(gpr, val32) \
	((0x02ULL << 56) | ((u64)(0x80U | ((gpr) & 0x1fU)) << 48) | (u32)(val32))
#define GCE_INST_POLL_GPR(gpr, mask_en, val32) \
	((0x08ULL << 56) | ((u64)(0x80U | ((gpr) & 0x1fU)) << 48) | \
	 ((u64)((mask_en) ? 1U : 0U) << 32) | (u32)(val32))
#define GCE_INST_WFE(ev, opt) \
	((0x20ULL << 56) | ((u64)((ev) & 0x3ffU) << 32) | (u32)(opt))
#define GCE_INST_EOC_IRQ		((0x40ULL << 56) | 1ULL)
#define GCE_INST_JUMP_PASS		((0x10ULL << 56) | 8ULL)

#define GCE_WFE_WAIT_CLEAR		0x80008001U
#define GCE_WFE_WAIT_NO_CLEAR		0x00008001U
#define GCE_WFE_CLEAR			0x80000000U
#define GCE_WFE_SET			0x80010000U
#define GCE_WFE_ACQUIRE			0x80018000U
#define GCE_POLL_MUTEX_TOKEN		0x2c0U
#define GCE_POLL_GPR			11U

/* /dev/mtk_cmdq ioctl numbers (magic 'x' = 0x78, verified in stock.elf 0x6b4b80) */
#define CMDQ_IOCTL_QUERY_USAGE			0x40f07804U
#define CMDQ_IOCTL_QUERY_CAP_BITS		0x4004780aU
#define CMDQ_IOCTL_QUERY_DTS			0x5790780bU
#define CMDQ_IOCTL_NOTIFY_ENGINE		0x4008780cU
#define CMDQ_IOCTL_ASYNC_JOB_EXEC		0x41587814U
#define CMDQ_IOCTL_ASYNC_JOB_WAIT_AND_CLOSE	0x80307815U
#define CMDQ_IOCTL_ALLOC_WRITE_ADDRESS		0x40087816U
#define CMDQ_IOCTL_FREE_WRITE_ADDRESS		0x40087817U
#define CMDQ_IOCTL_READ_ADDRESS_VALUE		0x40187818U

/* /dev/mdp_sync ioctl numbers (standard Android sw_sync) */
struct c4_sw_sync_create {
	u32 value;
	char name[32];
	s32 fence;
};

#define SW_SYNC_IOC_CREATE_FENCE	_IOWR('W', 0, struct c4_sw_sync_create)
#define SW_SYNC_IOC_INC			_IOW('W', 1, u32)

/* Exact userspace ABI structs (verified against stock.elf & libdpframework.so) */
struct c4_subsys_dts {
	u32 msb;
	s32 id;
	u32 mask;
	char grp_name[32];
};

struct c4_cmdq_dts_data {
	s32 event_table[1023];
	struct c4_subsys_dts subsys[44];
	u32 pad;
};

struct c4_op_meta {
	u8 op;
	u8 pad0;
	u16 engine;
	u16 offset;
	u16 pad1;
	u32 value;
	u32 mask;
};

struct c4_read_addr {
	u32 count;
	u32 pad;
	u64 dma_addresses;
	u64 values;
};

struct c4_write_addr {
	u32 count;
	u32 start_pa;
};

struct c4_mdp_submit {
	u64 metas;
	u32 meta_count;
	u32 priority;
	u64 engine_flag;
	u32 prop_size;
	u32 pad1;
	u64 prop_addr;
	u64 reserved2;
	u32 read_count;
	u32 pad2;
	u64 read_v1_regs;
	u64 job_id;
	u8 tail[0x110];
};

struct c4_mdp_wait {
	u64 job_id;
	u32 read_count;
	u32 pad;
	u64 read_values;
	struct c4_read_addr readback_slots;
};

/* Exact stock MT6765 mdp_hw_base[15] table from stock.elf 0x1038998 */
static const u32 c4_mdp_hw_base[15] = {
	0x14000000U, /* 0: MMSYS_CONFIG */
	0x14004000U, /* 1: MDP_RDMA0 */
	0x14005000U, /* 2: MDP_CCORR0 */
	0x14006000U, /* 3: MDP_RSZ0 */
	0x14007000U, /* 4: MDP_RSZ1 */
	0x14008000U, /* 5: MDP_WDMA0 */
	0x14009000U, /* 6: MDP_WROT0 */
	0x1400a000U, /* 7: MDP_TDSHP0 */
	0x1400f000U, /* 8: MDP_COLOR0 */
	0x14001000U, /* 9: MM_MUTEX */
	0x15000000U, /* 10: IMGSYS */
	0x15004000U, /* 11: ISP */
	0x15007000U, /* 12: ISP2 */
	0x15020000U, /* 13: DIP */
	0x15022000U, /* 14: DIP2 */
};

/* Exact stock MT6765 default_tokens from stock.dts gce_mbox@10238000 */
static const u16 c4_gce_default_tokens[] = {
	0x2bc, 0x2bd, 0x2be, 0x2bf, 0x2c0, 0x2c6, 0x2c7,
};

/* Exact stock MT6765 HW event mapping (enum_id -> GCE HW event ID) */
static const struct {
	u16 enum_id;
	u16 hw_id;
} c4_gce_hw_events[] = {
	{   0,   0 }, /* mdp_rdma0_sof */
	{   2,   2 }, /* mdp_rsz0_sof */
	{   3,   3 }, /* mdp_rsz1_sof */
	{   6,   6 }, /* mdp_tdshp0_sof */
	{   8,   4 }, /* mdp_wdma_sof */
	{  10,   5 }, /* mdp_wrot0_sof */
	{  16,   7 }, /* disp_ovl0_sof */
	{  18,   8 }, /* disp_2l_ovl0_sof */
	{  20,   9 }, /* disp_rdma0_sof */
	{  23,  10 }, /* disp_wdma0_sof */
	{  26,  11 }, /* disp_color0_sof */
	{  29,  12 }, /* disp_ccorr0_sof */
	{  32,  13 }, /* disp_aal0_sof */
	{  35,  14 }, /* disp_gamma0_sof */
	{  38,  15 }, /* disp_dither0_sof */
	{  41,  19 }, /* disp_pwm0_sof */
	{  53,  20 }, /* mdp_rdma0_frame_done */
	{  55,  22 }, /* mdp_rsz0_frame_done */
	{  56,  23 }, /* mdp_rsz1_frame_done */
	{  59,  26 }, /* mdp_tdshp0_frame_done */
	{  61,  25 }, /* mdp_wdma_frame_done */
	{  64,  24 }, /* mdp_wrot0_write_frame_done */
	{  68,  24 }, /* mdp_wrot0_write_frame_done */
	{  74,  27 }, /* disp_ovl0_frame_done */
	{  76,  28 }, /* disp_2l_ovl0_frame_done */
	{  78,  30 }, /* disp_rdma0_frame_done */
	{  81,  31 }, /* disp_wdma0_frame_done */
	{  84,  32 }, /* disp_color0_frame_done */
	{  87,  33 }, /* disp_ccorr0_frame_done */
	{  90,  34 }, /* disp_aal0_frame_done */
	{  93,  35 }, /* disp_gamma0_frame_done */
	{  96,  36 }, /* disp_dither0_frame_done */
	{ 103,  37 }, /* disp_dsi0_frame_done */
	{ 117, 130 }, /* stream_done_0 */
	{ 118, 131 }, /* stream_done_1 */
	{ 119, 132 }, /* stream_done_2 */
	{ 120, 133 }, /* stream_done_3 */
	{ 121, 134 }, /* stream_done_4 */
	{ 122, 135 }, /* stream_done_5 */
	{ 123, 136 }, /* stream_done_6 */
	{ 124, 137 }, /* stream_done_7 */
	{ 125, 138 }, /* stream_done_8 */
	{ 126, 139 }, /* stream_done_9 */
	{ 133, 140 }, /* buf_underrun_event_0 */
	{ 137, 141 }, /* dsi0_te_event */
	{ 138, 141 }, /* dsi0_te_event */
	{ 142,  16 }, /* disp_dsi0_sof */
	{ 154, 142 }, /* dsi0_irq_event */
	{ 155, 143 }, /* dsi0_done_event */
	{ 158, 147 }, /* disp_wdma0_rst_done */
	{ 160, 149 }, /* mdp_wrot0_rst_done */
	{ 162, 148 }, /* mdp_wdma_rst_done */
	{ 163, 151 }, /* mdp_rdma0_rst_done */
	{ 221, 257 }, { 222, 258 }, { 223, 259 }, { 224, 260 },
	{ 225, 261 }, { 226, 262 }, { 227, 263 }, { 228, 264 },
	{ 229, 265 }, { 230, 266 }, { 231, 267 }, { 232, 268 },
	{ 233, 269 }, { 234, 270 }, { 235, 271 }, { 236, 272 },
	{ 237, 273 }, { 238, 274 }, { 239, 275 },
	{ 241, 276 }, { 242, 277 }, { 246, 278 },
	{ 250, 289 }, { 252, 290 }, { 255, 291 }, { 256, 292 }, { 257, 293 },
	{ 288,  17 }, /* disp_rsz0_sof */
	{ 292,  29 }, /* disp_rsz0_frame_done */
	{ 294, 152 }, /* disp_ovl0_frame_rst_done_pusle */
	{ 330,   1 }, /* mdp_ccorr0_sof */
	{ 331,  21 }, /* mdp_ccorr0_frame_done */
	{ 332,  18 }, /* img_dl_relay_sof */
	{ 366, 257 }, { 367, 258 }, { 368, 259 }, { 369, 260 },
	{ 370, 261 }, { 371, 262 }, { 372, 263 }, { 373, 264 },
	{ 374, 265 }, { 375, 266 }, { 376, 267 }, { 377, 268 },
	{ 378, 269 }, { 379, 270 }, { 380, 271 }, { 381, 272 },
	{ 382, 273 }, { 383, 274 }, { 384, 275 },
};

/* Exact stock MT6765 subsys[0..43] for CMDQ_IOCTL_QUERY_DTS */
static const struct {
	u8 idx;
	u32 msb;
	s32 id;
	u32 mask;
	const char *grp;
} c4_gce_subsys_init[] = {
	{  0, 0x13000000U,  0, 0xffff0000U, "MFG" },
	{  1, 0x14000000U,  1, 0xffff0000U, "MMSYS" },
	{  2, 0x14010000U,  2, 0xffff0000U, "MMSYS" },
	{  3, 0x14020000U,  3, 0xffff0000U, "MMSYS" },
	{  4, 0x15020000U,  4, 0xffff0000U, "CAM" },
	{  5, 0x18800000U,  5, 0xffff0000U, "VDEC" },
	{  6, 0x18810000U,  6, 0xffff0000U, "VENC" },
	{  7, 0x18820000U,  7, 0xffff0000U, "PERISYS" },
	{  8, 0x18830000U,  8, 0xffff0000U, "TOP_AO_3" },
	{  9, 0x18840000U,  9, 0xffff0000U, "INFRA_AO" },
	{ 10, 0x10000000U, 10, 0xffff0000U, "INFRA_AO" },
	{ 11, 0x10010000U, 11, 0xffff0000U, "NA" },
	{ 12, 0x10020000U, 12, 0xffff0000U, "NA" },
	{ 13, 0x10030000U, 13, 0xffff0000U, "SCP" },
	{ 14, 0x10040000U, 14, 0xffff0000U, "INFRASYS" },
	{ 15, 0x10050000U, 15, 0xffff0000U, "INFRASYS" },
	{ 16, 0x10200000U, 16, 0xffff0000U, "PERISYS" },
	{ 17, 0x10280000U, 17, 0xffff0000U, "PERISYS" },
	{ 18, 0x17000000U, 18, 0xffff0000U, "PERISYS" },
	{ 21, 0x17020000U, 20, 0xffff0000U, "PERISYS" },
	{ 22, 0x18000000U, 22, 0xffff0000U, "PERISYS" },
	{ 23, 0x18010000U, 23, 0xffff0000U, "INFRASYS" },
	{ 24, 0x18020000U, 24, 0xffff0000U, "GCE" },
	{ 25, 0x17010000U, 19, 0xffff0000U, "VDEC" },
	{ 26, 0x17030000U, 21, 0xffff0000U, "VDEC" },
	{ 27, 0x18040000U, 25, 0xffff0000U, "VDEC" },
	{ 28, 0x18050000U, 26, 0xffff0000U, "VDEC" },
	{ 29, 0x18080000U, 27, 0xffff0000U, "CAMSYS" },
	{ 30, 0x180a0000U, 28, 0xffff0000U, "CAMSYS" },
	{ 31, 0x180b0000U, 29, 0xffff0000U, "CAMSYS" },
	{ 35, 0x11000000U, 99, 0xffff0000U, "SPECIAL" },
	{ 38, 0x11c80000U, 99, 0xffff0000U, "SPECIAL" },
};

#define C4_CMDQ_MAX_SLOTS	256
#define C4_CMDQ_MAX_FDS		16

struct c4_cmdq_slot {
	bool in_use;
	u32 count;
	u32 *va;
	dma_addr_t pa;
	struct file *owner;
};

struct c4_cmdq_fd_pin {
	int fd;
	struct dma_buf *db;
	u32 iova;
	/* Foreign (non-c4_ion) dma_buf fallback M4U mapping */
	bool foreign;
	struct dma_buf_attachment *att;
	struct sg_table *sgt;
	unsigned int page_count;
};

struct c4_cmdq_job {
	struct list_head list;
	struct file *owner;
	u64 id;
	int thr_idx;
	struct completion done;
	int status;

	u64 *cmd_va;
	dma_addr_t cmd_pa;
	size_t cmd_alloc;
	size_t cmd_bytes;

	u32 *read_va;
	dma_addr_t read_pa;
	u32 read_count;

	struct c4_cmdq_fd_pin pins[C4_CMDQ_MAX_FDS];
	unsigned int nr_pins;
};

struct c4_cmdq_thread {
	int hw_id;
	void __iomem *base;
	bool busy;
	struct c4_cmdq_job *cur_job;
};

struct c4_cmdq_dev {
	struct device *dev;
	void __iomem *base;
	int irq;
	struct clk *clk_gce;
	struct clk *clk_timer;

	struct c4_cmdq_dts_data dts_data;

	spinlock_t irq_lock;
	struct c4_cmdq_thread threads[GCE_MDP_THR_COUNT];
	wait_queue_head_t thr_wq;

	struct mutex job_lock;
	struct list_head jobs;
	u64 next_job_id;

	struct mutex slot_lock;
	struct c4_cmdq_slot slots[C4_CMDQ_MAX_SLOTS];

	struct mutex clk_lock;
	int clk_ref;

	struct miscdevice cmdq_misc;
	struct miscdevice sync_misc;
};

static struct c4_cmdq_dev *g_cmdq;

/* ===================== GCE Low-Level Helpers ===================== */

static int c4_gce_clk_get(struct c4_cmdq_dev *c)
{
	int ret = 0;

	mutex_lock(&c->clk_lock);
	if (c->clk_ref == 0) {
		ret = clk_prepare_enable(c->clk_gce);
		if (ret)
			goto out;
		if (c->clk_timer) {
			ret = clk_prepare_enable(c->clk_timer);
			if (ret) {
				clk_disable_unprepare(c->clk_gce);
				goto out;
			}
		}
	}
	c->clk_ref++;
out:
	mutex_unlock(&c->clk_lock);
	return ret;
}

static void c4_gce_clk_put(struct c4_cmdq_dev *c)
{
	mutex_lock(&c->clk_lock);
	if (c->clk_ref > 0 && --c->clk_ref == 0) {
		if (c->clk_timer)
			clk_disable_unprepare(c->clk_timer);
		clk_disable_unprepare(c->clk_gce);
	}
	mutex_unlock(&c->clk_lock);
}

static void c4_gce_hw_init(struct c4_cmdq_dev *c)
{
	int i;

	if (c4_gce_clk_get(c))
		return;

	writel_relaxed(GCE_THR_ACTIVE_SLOT_CYCLES, c->base + GCE_THR_SLOT_CYCLES);
	for (i = 0; i <= GCE_MAX_EVENT; i++)
		writel_relaxed(i, c->base + GCE_SYNC_TOKEN_UPDATE);
	for (i = 0; i < ARRAY_SIZE(c4_gce_default_tokens); i++)
		writel_relaxed(BIT(16) | c4_gce_default_tokens[i],
			       c->base + GCE_SYNC_TOKEN_UPDATE);
	wmb();

	c4_gce_clk_put(c);
}

static void c4_gce_thr_reset_disable(struct c4_cmdq_thread *t)
{
	u32 val;

	writel_relaxed(BIT(0), t->base + GCE_THR_WARM_RESET);
	(void)readl_poll_timeout_atomic(t->base + GCE_THR_WARM_RESET, val,
					!(val & BIT(0)), 1, 50);
	writel_relaxed(0, t->base + GCE_THR_ENABLE_TASK);
	wmb();
}

static irqreturn_t c4_gce_isr(int irq, void *dev_id)
{
	struct c4_cmdq_dev *c = dev_id;
	unsigned long flags;
	u32 mask = GENMASK(GCE_MDP_THR_FIRST + GCE_MDP_THR_COUNT - 1,
			   GCE_MDP_THR_FIRST);
	u32 irq_sta;
	bool handled = false;
	int i;

	(void)irq;
	spin_lock_irqsave(&c->irq_lock, flags);
	irq_sta = readl_relaxed(c->base + GCE_CURR_IRQ_STATUS) & mask;
	if (irq_sta == mask) {
		spin_unlock_irqrestore(&c->irq_lock, flags);
		return IRQ_NONE;
	}

	for (i = 0; i < GCE_MDP_THR_COUNT; i++) {
		struct c4_cmdq_thread *t = &c->threads[i];
		u32 thr_irq;

		if (irq_sta & BIT(t->hw_id))
			continue;

		handled = true;
		thr_irq = readl_relaxed(t->base + GCE_THR_IRQ_STATUS);
		writel_relaxed(~thr_irq, t->base + GCE_THR_IRQ_STATUS);
		c4_gce_thr_reset_disable(t);

		if (t->cur_job) {
			struct c4_cmdq_job *job = t->cur_job;

			job->status = (thr_irq & GCE_THR_IRQ_ERROR) ? -EIO : 0;
			t->cur_job = NULL;
			complete(&job->done);
		}
	}
	spin_unlock_irqrestore(&c->irq_lock, flags);

	return handled ? IRQ_HANDLED : IRQ_NONE;
}

/* ===================== Instruction Compiler ===================== */

struct c4_cmd_buf {
	u64 *va;
	size_t cap;
	size_t cnt;
};

static int emit64(struct c4_cmd_buf *b, u64 inst)
{
	if (b->cnt >= b->cap)
		return -ENOSPC;
	b->va[b->cnt++] = inst;
	return 0;
}

static int emit_write_reg(struct c4_cmd_buf *b, u32 hw_reg, u32 val, u32 mask)
{
	int ret;

	ret = emit64(b, GCE_INST_ASSIGN_SPR(0, hw_reg >> 16));
	if (ret)
		return ret;
	if (mask != 0xffffffffU) {
		ret = emit64(b, GCE_INST_MASK(mask));
		if (ret)
			return ret;
		return emit64(b, GCE_INST_WRITE_S(hw_reg, val, true));
	}
	return emit64(b, GCE_INST_WRITE_S(hw_reg, val, false));
}

static int emit_read_reg_to_mem(struct c4_cmd_buf *b, dma_addr_t dst_pa, u32 hw_reg)
{
	int ret;

	ret = emit64(b, GCE_INST_ASSIGN_SPR(0, hw_reg >> 16));
	if (ret)
		return ret;
	ret = emit64(b, GCE_INST_READ_S_TO_SPR1(hw_reg));
	if (ret)
		return ret;
	ret = emit64(b, GCE_INST_ASSIGN_SPR(0, (u32)(dst_pa >> 16)));
	if (ret)
		return ret;
	return emit64(b, GCE_INST_WRITE_S_FROM_SPR1((u32)dst_pa));
}

static int emit_write_from_reg(struct c4_cmd_buf *b, u32 dst_reg, u32 src_reg)
{
	int ret;

	ret = emit64(b, GCE_INST_ASSIGN_SPR(0, src_reg >> 16));
	if (ret)
		return ret;
	ret = emit64(b, GCE_INST_READ_S_TO_SPR1(src_reg));
	if (ret)
		return ret;
	ret = emit64(b, GCE_INST_ASSIGN_SPR(0, dst_reg >> 16));
	if (ret)
		return ret;
	return emit64(b, GCE_INST_WRITE_S_FROM_SPR1(dst_reg));
}

static int emit_poll_reg(struct c4_cmd_buf *b, u32 hw_reg, u32 val, u32 mask)
{
	bool masked = (mask != 0xffffffffU);
	int ret;

	if (masked) {
		ret = emit64(b, GCE_INST_MASK(mask));
		if (ret)
			return ret;
		hw_reg |= 1U;
	}
	ret = emit64(b, GCE_INST_WFE(GCE_POLL_MUTEX_TOKEN, GCE_WFE_WAIT_CLEAR));
	if (ret)
		return ret;
	ret = emit64(b, GCE_INST_MOVE_GPR(GCE_POLL_GPR, hw_reg));
	if (ret)
		return ret;
	ret = emit64(b, GCE_INST_POLL_GPR(GCE_POLL_GPR, masked, val));
	if (ret)
		return ret;
	return emit64(b, GCE_INST_WFE(GCE_POLL_MUTEX_TOKEN, GCE_WFE_SET));
}

static int c4_resolve_hw_addr(u16 engine, u16 offset, u32 *addr_out)
{
	if (engine >= ARRAY_SIZE(c4_mdp_hw_base) || offset > 0x1000U)
		return -EINVAL;
	*addr_out = c4_mdp_hw_base[engine] + (offset & 0xfffcU);
	return 0;
}

static int c4_resolve_event(struct c4_cmdq_dev *c, u16 enum_id, u16 *hw_out)
{
	s32 ev;

	if (enum_id >= ARRAY_SIZE(c->dts_data.event_table))
		return -EINVAL;
	ev = c->dts_data.event_table[enum_id];
	if (ev < 0 || ev >= GCE_MAX_EVENT)
		return -EINVAL;
	*hw_out = (u16)ev;
	return 0;
}

static int c4_resolve_slot_pa(struct c4_cmdq_dev *c, u32 handle, dma_addr_t *pa_out)
{
	u32 slot_idx = (handle >> 16) & 0xfffU;
	u32 elem_idx = handle & 0xffffU;
	int ret = 0;

	if ((handle >> 28) != 0 || slot_idx >= C4_CMDQ_MAX_SLOTS)
		return -EINVAL;

	mutex_lock(&c->slot_lock);
	if (!c->slots[slot_idx].in_use || elem_idx >= c->slots[slot_idx].count)
		ret = -EINVAL;
	else
		*pa_out = c->slots[slot_idx].pa + ((dma_addr_t)elem_idx * 4U);
	mutex_unlock(&c->slot_lock);
	return ret;
}

/* ===================== DMA-BUF FD Pinning for WRITE_FD ===================== */

static int c4_job_pin_fd(struct c4_cmdq_dev *c, struct c4_cmdq_job *job,
			 int fd, u32 *iova_out)
{
	struct c4_cmdq_fd_pin *pin;
	struct dma_buf *db;
	u32 iova = 0;
	unsigned int i;
	int ret;

	for (i = 0; i < job->nr_pins; i++) {
		if (job->pins[i].fd == fd) {
			*iova_out = job->pins[i].iova;
			return 0;
		}
	}

	if (job->nr_pins >= C4_CMDQ_MAX_FDS)
		return -ENOSPC;

	db = dma_buf_get(fd);
	if (IS_ERR(db))
		return PTR_ERR(db);

	pin = &job->pins[job->nr_pins];
	memset(pin, 0, sizeof(*pin));
	pin->fd = fd;
	pin->db = db;

	ret = c4_ion_dmabuf_to_iova(db, &iova);
	if (ret == -ENODEV) {
		/* Foreign dma_buf (e.g. dma_heap system_heap): map sg pages into M4U */
		struct dma_buf_attachment *att;
		struct sg_table *sgt;
		struct scatterlist *sg;
		struct page **pages;
		unsigned int nr_pages, idx = 0, s;

		nr_pages = PAGE_ALIGN(db->size) >> PAGE_SHIFT;
		if (!nr_pages || nr_pages > 16384U) {
			dma_buf_put(db);
			return -EINVAL;
		}
		att = dma_buf_attach(db, c->dev);
		if (IS_ERR(att)) {
			dma_buf_put(db);
			return PTR_ERR(att);
		}
		sgt = dma_buf_map_attachment(att, DMA_BIDIRECTIONAL);
		if (IS_ERR(sgt)) {
			dma_buf_detach(db, att);
			dma_buf_put(db);
			return PTR_ERR(sgt);
		}
		pages = kvcalloc(nr_pages, sizeof(*pages), GFP_KERNEL);
		if (!pages) {
			dma_buf_unmap_attachment(att, sgt, DMA_BIDIRECTIONAL);
			dma_buf_detach(db, att);
			dma_buf_put(db);
			return -ENOMEM;
		}
		for_each_sgtable_sg(sgt, sg, s) {
			unsigned int n = PAGE_ALIGN(sg->offset + sg->length) >> PAGE_SHIFT;
			struct page *pg = sg_page(sg);
			unsigned int p;

			for (p = 0; p < n && idx < nr_pages; p++)
				pages[idx++] = pfn_to_page(page_to_pfn(pg) + p);
		}
		ret = (idx == nr_pages) ? c4_m4u_map_pages(pages, nr_pages, &iova) : -EINVAL;
		kvfree(pages);
		if (ret) {
			dma_buf_unmap_attachment(att, sgt, DMA_BIDIRECTIONAL);
			dma_buf_detach(db, att);
			dma_buf_put(db);
			return ret;
		}
		pin->foreign = true;
		pin->att = att;
		pin->sgt = sgt;
		pin->page_count = nr_pages;
	} else if (ret) {
		dma_buf_put(db);
		return ret;
	}

	pin->iova = iova;
	job->nr_pins++;
	*iova_out = iova;
	return 0;
}

static void c4_job_free(struct c4_cmdq_dev *c, struct c4_cmdq_job *job)
{
	unsigned int i;

	for (i = 0; i < job->nr_pins; i++) {
		struct c4_cmdq_fd_pin *pin = &job->pins[i];

		if (pin->foreign) {
			c4_m4u_unmap_pages(pin->iova, pin->page_count);
			dma_buf_unmap_attachment(pin->att, pin->sgt, DMA_BIDIRECTIONAL);
			dma_buf_detach(pin->db, pin->att);
		}
		if (pin->db)
			dma_buf_put(pin->db);
	}
	if (job->read_va)
		dma_free_coherent(c->dev, job->read_count * sizeof(u32),
				  job->read_va, job->read_pa);
	if (job->cmd_va)
		dma_free_coherent(c->dev, job->cmd_alloc, job->cmd_va, job->cmd_pa);
	kfree(job);
}

/* ===================== Thread Alloc & Execution ===================== */

static int c4_gce_acquire_thread(struct c4_cmdq_dev *c)
{
	int idx = -1;

	wait_event(c->thr_wq, ({
		unsigned long flags;
		int i;

		spin_lock_irqsave(&c->irq_lock, flags);
		for (i = 0; i < GCE_MDP_THR_COUNT; i++) {
			if (!c->threads[i].busy) {
				c->threads[i].busy = true;
				idx = i;
				break;
			}
		}
		spin_unlock_irqrestore(&c->irq_lock, flags);
		idx >= 0;
	}));
	return idx;
}

static void c4_gce_release_thread(struct c4_cmdq_dev *c, int idx)
{
	unsigned long flags;

	if (idx < 0 || idx >= GCE_MDP_THR_COUNT)
		return;
	spin_lock_irqsave(&c->irq_lock, flags);
	c->threads[idx].cur_job = NULL;
	c->threads[idx].busy = false;
	spin_unlock_irqrestore(&c->irq_lock, flags);
	wake_up(&c->thr_wq);
}

static int c4_cmdq_read_slots(struct c4_cmdq_dev *c, const struct c4_read_addr *ra)
{
	u32 *addrs, *vals;
	u32 i;
	int ret = 0;

	if (!ra->count)
		return 0;
	if (ra->count > 2048U || !ra->dma_addresses || !ra->values)
		return -EINVAL;

	addrs = kmalloc_array(ra->count, sizeof(u32), GFP_KERNEL);
	vals = kcalloc(ra->count, sizeof(u32), GFP_KERNEL);
	if (!addrs || !vals) {
		kfree(addrs);
		kfree(vals);
		return -ENOMEM;
	}

	if (copy_from_user(addrs, u64_to_user_ptr(ra->dma_addresses),
			   ra->count * sizeof(u32))) {
		ret = -EFAULT;
		goto out;
	}

	mutex_lock(&c->slot_lock);
	for (i = 0; i < ra->count; i++) {
		u32 h = addrs[i];
		u32 slot_idx = (h >> 16) & 0xfffU;
		u32 elem_idx = h & 0xffffU;

		if ((h >> 28) == 0 && slot_idx < C4_CMDQ_MAX_SLOTS &&
		    c->slots[slot_idx].in_use && elem_idx < c->slots[slot_idx].count)
			vals[i] = c->slots[slot_idx].va[elem_idx];
	}
	mutex_unlock(&c->slot_lock);

	if (copy_to_user(u64_to_user_ptr(ra->values), vals,
			 ra->count * sizeof(u32)))
		ret = -EFAULT;

out:
	kfree(addrs);
	kfree(vals);
	return ret;
}

static int c4_cmdq_async_exec(struct c4_cmdq_dev *c, struct file *file,
			      void __user *arg)
{
	struct c4_mdp_submit sub;
	struct c4_op_meta *metas = NULL;
	struct c4_cmdq_job *job = NULL;
	struct c4_cmd_buf cb;
	struct c4_cmdq_thread *t;
	unsigned long flags;
	size_t max_insts;
	u32 i, prio;
	int ret;

	if (copy_from_user(&sub, arg, sizeof(sub)))
		return -EFAULT;

	if (!sub.metas || !sub.meta_count || sub.meta_count > 65536U ||
	    sub.read_count > 2048U)
		return -EINVAL;

	metas = kvmalloc_array(sub.meta_count, sizeof(*metas), GFP_KERNEL);
	if (!metas)
		return -ENOMEM;
	if (copy_from_user(metas, u64_to_user_ptr(sub.metas),
			   (size_t)sub.meta_count * sizeof(*metas))) {
		ret = -EFAULT;
		goto err_metas;
	}

	job = kzalloc(sizeof(*job), GFP_KERNEL);
	if (!job) {
		ret = -ENOMEM;
		goto err_metas;
	}
	init_completion(&job->done);
	job->owner = file;
	job->thr_idx = -1;

	/* Worst case: 6 insts/meta (POLL) + 4 insts/read_reg + 2 tail (EOC+JUMP) */
	max_insts = (size_t)sub.meta_count * 6U + (size_t)sub.read_count * 4U + 8U;
	job->cmd_alloc = PAGE_ALIGN(max_insts * sizeof(u64));
	job->cmd_va = dma_alloc_coherent(c->dev, job->cmd_alloc, &job->cmd_pa, GFP_KERNEL);
	if (!job->cmd_va) {
		ret = -ENOMEM;
		goto err_job;
	}

	cb.va = job->cmd_va;
	cb.cap = job->cmd_alloc / sizeof(u64);
	cb.cnt = 0;

	for (i = 0; i < sub.meta_count; i++) {
		const struct c4_op_meta *m = &metas[i];
		u32 hw_reg, src_reg, iova;
		u16 hw_ev;
		dma_addr_t slot_pa;

		switch (m->op) {
		case 0: /* WRITE_REG */
			ret = c4_resolve_hw_addr(m->engine, m->offset, &hw_reg);
			if (!ret)
				ret = emit_write_reg(&cb, hw_reg, m->value, m->mask);
			break;
		case 1: /* READ_REG_TO_MEM */
			ret = c4_resolve_hw_addr(m->engine, m->offset, &hw_reg);
			if (!ret)
				ret = c4_resolve_slot_pa(c, m->value, &slot_pa);
			if (!ret)
				ret = emit_read_reg_to_mem(&cb, slot_pa, hw_reg);
			break;
		case 2: /* POLL */
			ret = c4_resolve_hw_addr(m->engine, m->offset, &hw_reg);
			if (!ret)
				ret = emit_poll_reg(&cb, hw_reg, m->value, m->mask);
			break;
		case 3: /* WAIT (clear on match) */
			ret = c4_resolve_event(c, m->offset, &hw_ev);
			if (!ret)
				ret = emit64(&cb, GCE_INST_WFE(hw_ev, GCE_WFE_WAIT_CLEAR));
			break;
		case 4: /* WAIT_NO_CLEAR */
			ret = c4_resolve_event(c, m->offset, &hw_ev);
			if (!ret)
				ret = emit64(&cb, GCE_INST_WFE(hw_ev, GCE_WFE_WAIT_NO_CLEAR));
			break;
		case 5: /* CLEAR_EVENT */
			ret = c4_resolve_event(c, m->offset, &hw_ev);
			if (!ret)
				ret = emit64(&cb, GCE_INST_WFE(hw_ev, GCE_WFE_CLEAR));
			break;
		case 6: /* SET_EVENT */
			ret = c4_resolve_event(c, m->offset, &hw_ev);
			if (!ret)
				ret = emit64(&cb, GCE_INST_WFE(hw_ev, GCE_WFE_SET));
			break;
		case 7: /* ACQUIRE_EVENT */
			ret = c4_resolve_event(c, m->offset, &hw_ev);
			if (!ret)
				ret = emit64(&cb, GCE_INST_WFE(hw_ev, GCE_WFE_ACQUIRE));
			break;
		case 8: /* WRITE_FD */
			ret = c4_resolve_hw_addr(m->engine, m->offset, &hw_reg);
			if (!ret)
				ret = c4_job_pin_fd(c, job, (int)m->value, &iova);
			if (!ret) {
				u32 ofs = (m->mask == 0xffffffffU) ? 0U : m->mask;

				ret = emit_write_reg(&cb, hw_reg, iova + ofs, 0xffffffffU);
			}
			break;
		case 9: /* WRITE_FROM_REG */
			ret = c4_resolve_hw_addr(m->engine, m->offset, &hw_reg);
			if (!ret)
				ret = c4_resolve_hw_addr((u16)(m->value >> 16),
							 (u16)(m->value & 0xffffU),
							 &src_reg);
			if (!ret)
				ret = emit_write_from_reg(&cb, hw_reg, src_reg);
			break;
		case 10: /* WRITE_SEC (ordinary non-secure fallback) */
			ret = c4_resolve_hw_addr(m->engine, m->offset, &hw_reg);
			if (!ret)
				ret = emit_write_reg(&cb, hw_reg, m->value, 0xffffffffU);
			break;
		case 11: /* READBACK (PQ/DRE slot metadata) */
		case 14: /* NOP */
			ret = 0;
			break;
		default:
			dev_warn_ratelimited(c->dev, "unsupported op_meta op=%u\n", m->op);
			ret = -EINVAL;
			break;
		}
		if (ret) {
			dev_err_ratelimited(c->dev,
					    "op_meta[%u] failed ret=%d op=%u eng=%u off=0x%x val=0x%x mask=0x%x\n",
					    i, ret, m->op, m->engine, m->offset, m->value, m->mask);
			goto err_job;
		}
	}

	if (sub.read_count > 0 && sub.read_v1_regs) {
		u32 *regs = kmalloc_array(sub.read_count, sizeof(u32), GFP_KERNEL);

		if (!regs) {
			ret = -ENOMEM;
			goto err_job;
		}
		if (copy_from_user(regs, u64_to_user_ptr(sub.read_v1_regs),
				   sub.read_count * sizeof(u32))) {
			kfree(regs);
			ret = -EFAULT;
			goto err_job;
		}
		job->read_va = dma_alloc_coherent(c->dev, sub.read_count * sizeof(u32),
						  &job->read_pa, GFP_KERNEL);
		if (!job->read_va) {
			kfree(regs);
			ret = -ENOMEM;
			goto err_job;
		}
		job->read_count = sub.read_count;
		for (i = 0; i < sub.read_count; i++) {
			u32 hw_reg;

			ret = c4_resolve_hw_addr((u16)(regs[i] >> 16),
						 (u16)(regs[i] & 0xffffU), &hw_reg);
			if (!ret)
				ret = emit_read_reg_to_mem(&cb,
							   job->read_pa + (dma_addr_t)i * 4U,
							   hw_reg);
			if (ret) {
				kfree(regs);
				goto err_job;
			}
		}
		kfree(regs);
	}

	ret = emit64(&cb, GCE_INST_EOC_IRQ);
	if (!ret)
		ret = emit64(&cb, GCE_INST_JUMP_PASS);
	if (ret)
		goto err_job;
	job->cmd_bytes = cb.cnt * sizeof(u64);
	wmb();

	kvfree(metas);
	metas = NULL;

	ret = c4_mdp_power_get();
	if (ret)
		goto err_job;
	ret = c4_gce_clk_get(c);
	if (ret) {
		c4_mdp_power_put();
		goto err_job;
	}

	job->thr_idx = c4_gce_acquire_thread(c);
	t = &c->threads[job->thr_idx];

	mutex_lock(&c->job_lock);
	if (++c->next_job_id == 0)
		c->next_job_id = 1;
	job->id = c->next_job_id;
	list_add_tail(&job->list, &c->jobs);
	mutex_unlock(&c->job_lock);

	prio = clamp_t(u32, sub.priority, 1U, 7U);

	spin_lock_irqsave(&c->irq_lock, flags);
	t->cur_job = job;
	c4_gce_thr_reset_disable(t);
	writel_relaxed((u32)job->cmd_pa, t->base + GCE_THR_CURR_ADDR);
	writel_relaxed((u32)(job->cmd_pa + job->cmd_bytes), t->base + GCE_THR_END_ADDR);
	writel_relaxed(prio, t->base + GCE_THR_PRIORITY);
	writel_relaxed(GCE_THR_IRQ_EN, t->base + GCE_THR_IRQ_ENABLE);
	wmb();
	writel_relaxed(1U, t->base + GCE_THR_ENABLE_TASK);
	spin_unlock_irqrestore(&c->irq_lock, flags);

	sub.job_id = job->id;
	if (copy_to_user(arg, &sub, sizeof(sub))) {
		/* Leave job tracked so close() or wait() cleans it safely */
		return -EFAULT;
	}
	return 0;

err_job:
	c4_job_free(c, job);
err_metas:
	kvfree(metas);
	return ret;
}

static int c4_cmdq_wait_finish_job(struct c4_cmdq_dev *c, struct c4_cmdq_job *job)
{
	struct c4_cmdq_thread *t = &c->threads[job->thr_idx];
	unsigned long rem, flags;
	int ret;

	rem = wait_for_completion_timeout(&job->done, msecs_to_jiffies(2000));
	if (rem == 0) {
		u32 cur, end, wt, sta, irqs;

		spin_lock_irqsave(&c->irq_lock, flags);
		cur = readl_relaxed(t->base + GCE_THR_CURR_ADDR);
		end = readl_relaxed(t->base + GCE_THR_END_ADDR);
		wt = readl_relaxed(t->base + GCE_THR_WAIT_TOKEN);
		sta = readl_relaxed(t->base + GCE_THR_CURR_STATUS);
		irqs = readl_relaxed(t->base + GCE_THR_IRQ_STATUS);
		t->cur_job = NULL;
		c4_gce_thr_reset_disable(t);
		spin_unlock_irqrestore(&c->irq_lock, flags);

		dev_err(c->dev,
			"job %llu timeout on thr%d (pa=0x%08x cur=0x%08x end=0x%08x wait=0x%08x sta=0x%08x irq=0x%08x)\n",
			job->id, t->hw_id, (u32)job->cmd_pa, cur, end, wt, sta, irqs);
		ret = -ETIMEDOUT;
	} else {
		ret = job->status;
	}

	c4_gce_release_thread(c, job->thr_idx);
	c4_gce_clk_put(c);
	c4_mdp_power_put();
	return ret;
}

static int c4_cmdq_async_wait(struct c4_cmdq_dev *c, void __user *arg)
{
	struct c4_mdp_wait w;
	struct c4_cmdq_job *job = NULL, *it;
	int ret;

	if (copy_from_user(&w, arg, sizeof(w)))
		return -EFAULT;

	mutex_lock(&c->job_lock);
	list_for_each_entry(it, &c->jobs, list) {
		if (it->id == w.job_id) {
			list_del(&it->list);
			job = it;
			break;
		}
	}
	mutex_unlock(&c->job_lock);

	if (!job)
		return -ENOENT;

	ret = c4_cmdq_wait_finish_job(c, job);
	if (!ret && w.read_count > 0 && w.read_values && job->read_va) {
		u32 cnt = min(w.read_count, job->read_count);

		if (copy_to_user(u64_to_user_ptr(w.read_values), job->read_va,
				 cnt * sizeof(u32)))
			ret = -EFAULT;
	}
	if (!ret && w.readback_slots.count > 0)
		ret = c4_cmdq_read_slots(c, &w.readback_slots);

	c4_job_free(c, job);
	return ret;
}

static int c4_cmdq_alloc_slot(struct c4_cmdq_dev *c, struct file *file,
			      void __user *arg)
{
	struct c4_write_addr wa;
	u32 *va;
	dma_addr_t pa;
	int idx = -1, i;

	if (copy_from_user(&wa, arg, sizeof(wa)))
		return -EFAULT;
	if (!wa.count || wa.count > 4096U)
		return -EINVAL;

	va = dma_alloc_coherent(c->dev, wa.count * sizeof(u32), &pa, GFP_KERNEL);
	if (!va)
		return -ENOMEM;

	mutex_lock(&c->slot_lock);
	for (i = 0; i < C4_CMDQ_MAX_SLOTS; i++) {
		if (!c->slots[i].in_use) {
			c->slots[i].in_use = true;
			c->slots[i].count = wa.count;
			c->slots[i].va = va;
			c->slots[i].pa = pa;
			c->slots[i].owner = file;
			idx = i;
			break;
		}
	}
	mutex_unlock(&c->slot_lock);

	if (idx < 0) {
		dma_free_coherent(c->dev, wa.count * sizeof(u32), va, pa);
		return -ENOSPC;
	}

	wa.start_pa = (u32)idx << 16;
	if (copy_to_user(arg, &wa, sizeof(wa))) {
		mutex_lock(&c->slot_lock);
		c->slots[idx].in_use = false;
		c->slots[idx].va = NULL;
		mutex_unlock(&c->slot_lock);
		dma_free_coherent(c->dev, wa.count * sizeof(u32), va, pa);
		return -EFAULT;
	}
	return 0;
}

static int c4_cmdq_free_slot(struct c4_cmdq_dev *c, void __user *arg)
{
	struct c4_write_addr wa;
	u32 idx, count = 0;
	u32 *va = NULL;
	dma_addr_t pa = 0;

	if (copy_from_user(&wa, arg, sizeof(wa)))
		return -EFAULT;
	if ((wa.start_pa >> 28) != 0)
		return -EINVAL;
	idx = (wa.start_pa >> 16) & 0xfffU;
	if (idx >= C4_CMDQ_MAX_SLOTS)
		return -EINVAL;

	mutex_lock(&c->slot_lock);
	if (c->slots[idx].in_use) {
		va = c->slots[idx].va;
		pa = c->slots[idx].pa;
		count = c->slots[idx].count;
		c->slots[idx].in_use = false;
		c->slots[idx].va = NULL;
		c->slots[idx].owner = NULL;
	}
	mutex_unlock(&c->slot_lock);

	if (va)
		dma_free_coherent(c->dev, count * sizeof(u32), va, pa);
	return 0;
}

static long c4_cmdq_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	struct c4_cmdq_dev *c = g_cmdq;
	void __user *p = (void __user *)arg;

	if (!c)
		return -ENODEV;

	switch (cmd) {
	case CMDQ_IOCTL_QUERY_USAGE: {
		u32 usage[60] = {};

		if (copy_to_user(p, usage, sizeof(usage)))
			return -EFAULT;
		return 0;
	}
	case CMDQ_IOCTL_QUERY_CAP_BITS: {
		u32 cap = BIT(0); /* CMDQ_CAP_WFE */

		if (put_user(cap, (u32 __user *)p))
			return -EFAULT;
		return 0;
	}
	case CMDQ_IOCTL_QUERY_DTS:
		if (copy_to_user(p, &c->dts_data, sizeof(c->dts_data)))
			return -EFAULT;
		return 0;
	case CMDQ_IOCTL_NOTIFY_ENGINE: {
		u64 eng;

		if (copy_from_user(&eng, p, sizeof(eng)))
			return -EFAULT;
		return 0;
	}
	case CMDQ_IOCTL_ASYNC_JOB_EXEC:
		return c4_cmdq_async_exec(c, file, p);
	case CMDQ_IOCTL_ASYNC_JOB_WAIT_AND_CLOSE:
		return c4_cmdq_async_wait(c, p);
	case CMDQ_IOCTL_ALLOC_WRITE_ADDRESS:
		return c4_cmdq_alloc_slot(c, file, p);
	case CMDQ_IOCTL_FREE_WRITE_ADDRESS:
		return c4_cmdq_free_slot(c, p);
	case CMDQ_IOCTL_READ_ADDRESS_VALUE: {
		struct c4_read_addr ra;

		if (copy_from_user(&ra, p, sizeof(ra)))
			return -EFAULT;
		return c4_cmdq_read_slots(c, &ra);
	}
	default:
		dev_warn_ratelimited(c->dev, "unknown ioctl 0x%08x\n", cmd);
		return -ENOTTY;
	}
}

static int c4_cmdq_release(struct inode *inode, struct file *file)
{
	struct c4_cmdq_dev *c = g_cmdq;
	LIST_HEAD(orphan);
	struct c4_cmdq_job *job, *tmp;
	int i;

	(void)inode;
	if (!c)
		return 0;

	/* Reap any jobs not waited on before fd close */
	mutex_lock(&c->job_lock);
	list_for_each_entry_safe(job, tmp, &c->jobs, list) {
		if (job->owner == file)
			list_move_tail(&job->list, &orphan);
	}
	mutex_unlock(&c->job_lock);

	list_for_each_entry_safe(job, tmp, &orphan, list) {
		list_del(&job->list);
		(void)c4_cmdq_wait_finish_job(c, job);
		c4_job_free(c, job);
	}

	/* Free any readback slots leaked by this fd */
	for (i = 0; i < C4_CMDQ_MAX_SLOTS; i++) {
		u32 *va = NULL;
		dma_addr_t pa = 0;
		u32 count = 0;

		mutex_lock(&c->slot_lock);
		if (c->slots[i].in_use && c->slots[i].owner == file) {
			va = c->slots[i].va;
			pa = c->slots[i].pa;
			count = c->slots[i].count;
			c->slots[i].in_use = false;
			c->slots[i].va = NULL;
			c->slots[i].owner = NULL;
		}
		mutex_unlock(&c->slot_lock);
		if (va)
			dma_free_coherent(c->dev, count * sizeof(u32), va, pa);
	}
	return 0;
}

static const struct file_operations c4_cmdq_fops = {
	.owner = THIS_MODULE,
	.release = c4_cmdq_release,
	.unlocked_ioctl = c4_cmdq_ioctl,
	.compat_ioctl = compat_ptr_ioctl,
};

/* ===================== /dev/mdp_sync (sw_sync) ===================== */

struct c4_sync_tl {
	struct kref kref;
	spinlock_t lock;
	u64 context;
	u32 value;
	struct list_head pt_list;
};

struct c4_sync_pt {
	struct dma_fence base;
	struct c4_sync_tl *tl;
	struct list_head link;
};

static void c4_sync_tl_free(struct kref *kref)
{
	struct c4_sync_tl *tl = container_of(kref, struct c4_sync_tl, kref);

	kfree(tl);
}

static const char *c4_sync_pt_driver_name(struct dma_fence *f)
{
	(void)f;
	return "mdp_sync";
}

static const char *c4_sync_pt_timeline_name(struct dma_fence *f)
{
	(void)f;
	return "mdp_sync";
}

static void c4_sync_pt_release(struct dma_fence *f)
{
	struct c4_sync_pt *pt = container_of(f, struct c4_sync_pt, base);

	kref_put(&pt->tl->kref, c4_sync_tl_free);
	dma_fence_free(f);
}

static const struct dma_fence_ops c4_sync_pt_ops = {
	.get_driver_name = c4_sync_pt_driver_name,
	.get_timeline_name = c4_sync_pt_timeline_name,
	.wait = dma_fence_default_wait,
	.release = c4_sync_pt_release,
};

static int c4_sync_open(struct inode *inode, struct file *file)
{
	struct c4_sync_tl *tl;

	(void)inode;
	tl = kzalloc(sizeof(*tl), GFP_KERNEL);
	if (!tl)
		return -ENOMEM;

	kref_init(&tl->kref);
	spin_lock_init(&tl->lock);
	tl->context = dma_fence_context_alloc(1);
	INIT_LIST_HEAD(&tl->pt_list);
	file->private_data = tl;
	return 0;
}

static int c4_sync_release(struct inode *inode, struct file *file)
{
	struct c4_sync_tl *tl = file->private_data;
	struct c4_sync_pt *pt, *tmp;
	LIST_HEAD(put_list);
	unsigned long flags;

	(void)inode;
	if (!tl)
		return 0;

	spin_lock_irqsave(&tl->lock, flags);
	list_for_each_entry_safe(pt, tmp, &tl->pt_list, link) {
		list_move_tail(&pt->link, &put_list);
		dma_fence_set_error(&pt->base, -ENOENT);
		dma_fence_signal_locked(&pt->base);
	}
	spin_unlock_irqrestore(&tl->lock, flags);

	list_for_each_entry_safe(pt, tmp, &put_list, link) {
		list_del_init(&pt->link);
		dma_fence_put(&pt->base);
	}

	kref_put(&tl->kref, c4_sync_tl_free);
	return 0;
}

static long c4_sync_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	struct c4_sync_tl *tl = file->private_data;
	void __user *p = (void __user *)arg;

	switch (cmd) {
	case SW_SYNC_IOC_CREATE_FENCE: {
		struct c4_sw_sync_create data;
		struct c4_sync_pt *pt;
		struct sync_file *sf;
		unsigned long flags;
		int fd;

		if (copy_from_user(&data, p, sizeof(data)))
			return -EFAULT;

		pt = kzalloc(sizeof(*pt), GFP_KERNEL);
		if (!pt)
			return -ENOMEM;

		kref_get(&tl->kref);
		pt->tl = tl;
		INIT_LIST_HEAD(&pt->link);
		dma_fence_init(&pt->base, &c4_sync_pt_ops, &tl->lock,
			       tl->context, data.value);

		spin_lock_irqsave(&tl->lock, flags);
		if ((s32)(tl->value - data.value) >= 0) {
			dma_fence_signal_locked(&pt->base);
		} else {
			dma_fence_get(&pt->base);
			list_add_tail(&pt->link, &tl->pt_list);
		}
		spin_unlock_irqrestore(&tl->lock, flags);

		sf = sync_file_create(&pt->base);
		dma_fence_put(&pt->base);
		if (!sf)
			return -ENOMEM;

		fd = get_unused_fd_flags(O_CLOEXEC);
		if (fd < 0) {
			fput(sf->file);
			return fd;
		}
		data.fence = fd;
		if (copy_to_user(p, &data, sizeof(data))) {
			put_unused_fd(fd);
			fput(sf->file);
			return -EFAULT;
		}
		fd_install(fd, sf->file);
		return 0;
	}
	case SW_SYNC_IOC_INC: {
		u32 inc;
		struct c4_sync_pt *pt, *tmp;
		LIST_HEAD(put_list);
		unsigned long flags;

		if (get_user(inc, (u32 __user *)p))
			return -EFAULT;

		spin_lock_irqsave(&tl->lock, flags);
		tl->value += inc;
		list_for_each_entry_safe(pt, tmp, &tl->pt_list, link) {
			if ((s32)(tl->value - (u32)pt->base.seqno) >= 0) {
				list_move_tail(&pt->link, &put_list);
				dma_fence_signal_locked(&pt->base);
			}
		}
		spin_unlock_irqrestore(&tl->lock, flags);

		list_for_each_entry_safe(pt, tmp, &put_list, link) {
			list_del_init(&pt->link);
			dma_fence_put(&pt->base);
		}
		return 0;
	}
	default:
		return -ENOTTY;
	}
}

static const struct file_operations c4_sync_fops = {
	.owner = THIS_MODULE,
	.open = c4_sync_open,
	.release = c4_sync_release,
	.unlocked_ioctl = c4_sync_ioctl,
	.compat_ioctl = compat_ptr_ioctl,
};

/* ===================== Platform Probe & PM ===================== */

static void c4_cmdq_init_dts_data(struct c4_cmdq_dts_data *d)
{
	int i;

	for (i = 0; i < (int)ARRAY_SIZE(d->event_table); i++)
		d->event_table[i] = (i >= 512) ? i : -1;
	for (i = 0; i < (int)ARRAY_SIZE(c4_gce_hw_events); i++)
		d->event_table[c4_gce_hw_events[i].enum_id] = c4_gce_hw_events[i].hw_id;

	for (i = 0; i < (int)ARRAY_SIZE(d->subsys); i++)
		d->subsys[i].id = -1;
	for (i = 0; i < (int)ARRAY_SIZE(c4_gce_subsys_init); i++) {
		u8 idx = c4_gce_subsys_init[i].idx;

		d->subsys[idx].msb = c4_gce_subsys_init[i].msb;
		d->subsys[idx].id = c4_gce_subsys_init[i].id;
		d->subsys[idx].mask = c4_gce_subsys_init[i].mask;
		strscpy(d->subsys[idx].grp_name, c4_gce_subsys_init[i].grp,
			sizeof(d->subsys[idx].grp_name));
	}
}

static int c4_cmdq_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct c4_cmdq_dev *c;
	int i, ret;

	BUILD_BUG_ON(sizeof(struct c4_cmdq_dts_data) != 0x1790);
	BUILD_BUG_ON(sizeof(struct c4_mdp_submit) != 0x158);
	BUILD_BUG_ON(sizeof(struct c4_mdp_wait) != 0x30);
	BUILD_BUG_ON(sizeof(struct c4_op_meta) != 16);
	BUILD_BUG_ON(sizeof(struct c4_read_addr) != 0x18);
	BUILD_BUG_ON(sizeof(struct c4_sw_sync_create) != 0x28);

	if (!of_machine_is_compatible("keenplus,c4"))
		return -ENODEV;

	c = devm_kzalloc(dev, sizeof(*c), GFP_KERNEL);
	if (!c)
		return -ENOMEM;

	c->dev = dev;
	spin_lock_init(&c->irq_lock);
	init_waitqueue_head(&c->thr_wq);
	mutex_init(&c->job_lock);
	INIT_LIST_HEAD(&c->jobs);
	mutex_init(&c->slot_lock);
	mutex_init(&c->clk_lock);
	c4_cmdq_init_dts_data(&c->dts_data);
	platform_set_drvdata(pdev, c);

	ret = dma_set_mask_and_coherent(dev, DMA_BIT_MASK(32));
	if (ret)
		return ret;

	c->base = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(c->base))
		return PTR_ERR(c->base);

	c->irq = platform_get_irq(pdev, 0);
	if (c->irq < 0)
		return c->irq;

	c->clk_gce = devm_clk_get(dev, "gce");
	if (IS_ERR(c->clk_gce))
		return dev_err_probe(dev, PTR_ERR(c->clk_gce), "waiting for gce clk\n");

	c->clk_timer = devm_clk_get_optional(dev, "gce-timer");
	if (IS_ERR(c->clk_timer))
		return dev_err_probe(dev, PTR_ERR(c->clk_timer), "waiting for gce-timer clk\n");

	for (i = 0; i < GCE_MDP_THR_COUNT; i++) {
		c->threads[i].hw_id = GCE_MDP_THR_FIRST + i;
		c->threads[i].base = c->base + GCE_THR_BASE +
				     c->threads[i].hw_id * GCE_THR_SIZE;
	}

	c4_gce_hw_init(c);

	ret = devm_request_irq(dev, c->irq, c4_gce_isr, 0, "c4-cmdq", c);
	if (ret)
		return dev_err_probe(dev, ret, "GCE IRQ %d failed\n", c->irq);

	g_cmdq = c;

	c->cmdq_misc.minor = MISC_DYNAMIC_MINOR;
	c->cmdq_misc.name = "mtk_cmdq";
	c->cmdq_misc.fops = &c4_cmdq_fops;
	ret = misc_register(&c->cmdq_misc);
	if (ret) {
		g_cmdq = NULL;
		return ret;
	}

	c->sync_misc.minor = MISC_DYNAMIC_MINOR;
	c->sync_misc.name = "mdp_sync";
	c->sync_misc.fops = &c4_sync_fops;
	ret = misc_register(&c->sync_misc);
	if (ret) {
		misc_deregister(&c->cmdq_misc);
		g_cmdq = NULL;
		return ret;
	}

	dev_info(dev, "C4 MT6765 GCE CMDQ + MDP sync ready (/dev/mtk_cmdq, /dev/mdp_sync, irq=%d, thrs=%d..%d)\n",
		 c->irq, GCE_MDP_THR_FIRST, GCE_MDP_THR_FIRST + GCE_MDP_THR_COUNT - 1);
	return 0;
}

static int c4_cmdq_resume(struct device *dev)
{
	struct c4_cmdq_dev *c = dev_get_drvdata(dev);

	if (c)
		c4_gce_hw_init(c);
	return 0;
}

static DEFINE_SIMPLE_DEV_PM_OPS(c4_cmdq_pm_ops, NULL, c4_cmdq_resume);

static const struct of_device_id c4_cmdq_match[] = {
	{ .compatible = "mediatek,mt6761-gce" },
	{ .compatible = "mediatek,mt6765-gce" },
	{}
};
MODULE_DEVICE_TABLE(of, c4_cmdq_match);

static struct platform_driver c4_cmdq_driver = {
	.probe = c4_cmdq_probe,
	.driver = {
		.name = "c4-cmdq",
		.of_match_table = c4_cmdq_match,
		.pm = pm_sleep_ptr(&c4_cmdq_pm_ops),
	},
};
module_platform_driver(c4_cmdq_driver);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("KeenPlus C4 MT6765 GCE CMDQ (/dev/mtk_cmdq) and MDP sync (/dev/mdp_sync)");
