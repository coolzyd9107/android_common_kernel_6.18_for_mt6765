// SPDX-License-Identifier: GPL-2.0-only
/*
 * KeenPlus C4 (MT6765/MT6762) M4U IOMMU + SMI LARB1 + VCODEC Power Domain Driver.
 *
 * Strictly scoped to multimedia M4U (0x10205000, SPI 158) and VCODEC LARB1
 * (0x17010000) + VCODEC MTCMOS (SPM +0x300, BIT 26). Never touches DISP LARB0
 * (keeping LK physical scanout untouched), CONN PD (owned by c4-conn-pd), or
 * MFG PD/SCPSYS (owned by pvrsrvkm).
 */
#include <linux/bitfield.h>
#include <linux/clk.h>
#include <linux/delay.h>
#include <linux/dma-mapping.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/io-pgtable.h>
#include <linux/iommu.h>
#include <linux/iopoll.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/of_clk.h>
#include <linux/platform_device.h>
#include <linux/pm.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/vmalloc.h>

#include "c4-vcodec-m4u.h"

/* M4U (0x10205000) registers — verified against upstream MT6765 mtk_iommu.c */
#define REG_MMU_PT_BASE_ADDR			0x000
#define REG_MMU_INVALIDATE			0x020
#define F_ALL_INVLD				0x2U
#define F_MMU_INV_RANGE				0x1U
#define REG_MMU_INVLD_START_A			0x024
#define REG_MMU_INVLD_END_A			0x028
#define REG_MMU_INV_SEL_GEN1			0x038
#define F_INVLD_EN0				BIT(0)
#define F_INVLD_EN1				BIT(1)
#define REG_MMU_MISC_CTRL			0x048
#define REG_MMU_DCM_DIS				0x050
#define REG_MMU_WR_LEN_CTRL			0x054
#define F_MMU_WR_THROT_DIS_MASK			(BIT(5) | BIT(21))
#define REG_MMU_CTRL_REG			0x110
#define F_MMU_TF_PROT_TO_PROGRAM_ADDR		(2U << 4)
#define REG_MMU_IVRP_PADDR			0x114
#define REG_MMU_INT_CONTROL0			0x120
#define F_INT_CLR_BIT				BIT(12)
#define REG_MMU_INT_MAIN_CONTROL		0x124
#define REG_MMU_CPE_DONE			0x12c
#define REG_MMU_FAULT_ST1			0x134
#define F_REG_MMU0_FAULT_MASK			GENMASK(6, 0)
#define REG_MMU0_FAULT_VA			0x13c
#define REG_MMU0_INVLD_PA			0x140
#define REG_MMU1_FAULT_VA			0x144
#define REG_MMU1_INVLD_PA			0x148
#define REG_MMU0_INT_ID				0x150
#define REG_MMU1_INT_ID				0x154

/* MMSYS_CONFIG (0x14000000) clock gate registers (clk-mt6765-mm.c) */
#define MMSYS_CONFIG_PHYS			0x14000000UL
#define MMSYS_CG_STA				0x100
#define MMSYS_CG_SET				0x104
#define MMSYS_CG_CLR				0x108
#define MMSYS_CG_MDP_MASK			GENMASK(6, 0)
#define MMSYS_CG_SMI_COMMON			BIT(19)
#define MMSYS_CG_SMI_COMM0			BIT(21)
#define MMSYS_CG_SMI_COMM1			BIT(22)
#define MMSYS_CG_SMI_MASK			(MMSYS_CG_SMI_COMMON | \
						 MMSYS_CG_SMI_COMM0 | \
						 MMSYS_CG_SMI_COMM1)

/* SMI Common (0x14002000), SMI LARB0 (0x14003000) & SMI LARB1 (0x17010000) */
#define SMI_COMMON_PHYS				0x14002000UL
#define SMI_LARB0_PHYS				0x14003000UL
#define SMI_LARB1_PHYS				0x17010000UL
#define SMI_LARB0_MDP_PORT_FIRST		4
#define SMI_LARB0_MDP_PORT_LAST			6
#define SMI_L1ARB1				0x108
#define SMI_BUS_SEL				0x220
#define F_MMU1_LARB(larbid)			(1U << ((larbid) << 1))
#define SMI_LARB_CMD_THRT_CON			0x024
#define SMI_LARB_SW_FLAG			0x040
#define SMI_LARB_OSTDL_PORT(port)		(0x200 + ((port) * 4))
#define SMI_LARB_NONSEC_CON(port)		(0x380 + ((port) * 4))
#define SMI_LARB1_PORT_NR			16
#define F_MMU_EN				BIT(0)

/* SPM (0x10006000) VCODEC MTCMOS — verified against stock C4 spm_mtcmos_ctrl_vcodec_pwr */
#define SPM_PHYS				0x10006000UL
#define SPM_POWERON_CONFIG_EN			0x000
#define SPM_PROJECT_CODE_EN			0x0b160001U
#define SPM_PWR_STATUS				0x180
#define SPM_PWR_STATUS_2ND			0x184
#define SPM_VEN_PWR_CON				0x300
#define PWR_STA_VCODEC				BIT(26)
#define PWR_RST_B_BIT				BIT(0)
#define PWR_ISO_BIT				BIT(1)
#define PWR_ON_BIT				BIT(2)
#define PWR_ON_2ND_BIT				BIT(3)
#define PWR_CLK_DIS_BIT				BIT(4)
#define PWR_SRAM_PDN_BIT			BIT(8)
#define PWR_SRAM_PDN_ACK_BIT			BIT(12)

/* IOVA window: [0x10000000 .. 0x50000000) = 1 GiB (262,144 pages = 32 KiB bitmap) */
#define C4_IOVA_BASE				0x10000000U
#define C4_IOVA_PAGES				(256U * 1024U)
#define C4_IOVA_WORDS				(C4_IOVA_PAGES / 64U)

struct c4_m4u_dev {
	struct device *dev;
	void __iomem *m4u_base;
	void __iomem *mmsys_base;
	void __iomem *smi_comm;
	void __iomem *smi_larb0;
	void __iomem *smi_larb1;
	void __iomem *spm_base;
	int irq;
	u32 mmsys_cg_init;

	/* Clocks: topckgen mm_sel + VCODECSYS (larb1/venc/vdec) */
	struct clk *clk_mm_sel;
	struct clk *clk_vcodec_larb;
	struct clk *clk_venc;
	struct clk *clk_vdec;

	struct io_pgtable_cfg pg_cfg;
	struct io_pgtable_ops *pg_ops;
	void *protect_va;
	dma_addr_t protect_pa;

	spinlock_t tlb_lock;
	struct mutex map_lock;
	u64 *iova_bitmap;
	unsigned int next_hint;

	struct mutex pwr_lock;
	int smi_ref;
	int pwr_ref;
	int mdp_ref;
	int dec_ref;
	int enc_ref;
	bool hw_ready;
};

static struct c4_m4u_dev *g_m4u;
static DEFINE_MUTEX(g_m4u_reg_lock);

static void c4_m4u_tlb_flush_all_locked(struct c4_m4u_dev *m)
{
	writel_relaxed(F_INVLD_EN1 | F_INVLD_EN0, m->m4u_base + REG_MMU_INV_SEL_GEN1);
	writel_relaxed(F_ALL_INVLD, m->m4u_base + REG_MMU_INVALIDATE);
	wmb();
}

static void c4_m4u_tlb_flush_range(struct c4_m4u_dev *m, u32 iova, size_t size)
{
	unsigned long flags;
	u32 tmp;
	int ret;

	if (!m->hw_ready || !size)
		return;

	spin_lock_irqsave(&m->tlb_lock, flags);
	writel_relaxed(F_INVLD_EN1 | F_INVLD_EN0, m->m4u_base + REG_MMU_INV_SEL_GEN1);
	writel_relaxed(iova & GENMASK(31, 12), m->m4u_base + REG_MMU_INVLD_START_A);
	writel_relaxed((((iova + (u32)size - 1U) | 0xfffU) + 1U),
		       m->m4u_base + REG_MMU_INVLD_END_A);
	writel_relaxed(F_MMU_INV_RANGE, m->m4u_base + REG_MMU_INVALIDATE);
	ret = readl_poll_timeout_atomic(m->m4u_base + REG_MMU_CPE_DONE,
					tmp, tmp != 0, 5, 1000);
	writel_relaxed(0, m->m4u_base + REG_MMU_CPE_DONE);
	if (ret)
		c4_m4u_tlb_flush_all_locked(m);
	spin_unlock_irqrestore(&m->tlb_lock, flags);
}

static void c4_m4u_tlb_flush_all_cb(void *cookie)
{
	struct c4_m4u_dev *m = cookie;
	unsigned long flags;

	if (!m->hw_ready)
		return;
	spin_lock_irqsave(&m->tlb_lock, flags);
	c4_m4u_tlb_flush_all_locked(m);
	spin_unlock_irqrestore(&m->tlb_lock, flags);
}

static void c4_m4u_tlb_flush_walk_cb(unsigned long iova, size_t size,
				     size_t granule, void *cookie)
{
	(void)granule;
	c4_m4u_tlb_flush_range(cookie, (u32)iova, size);
}

static const struct iommu_flush_ops c4_m4u_flush_ops = {
	.tlb_flush_all = c4_m4u_tlb_flush_all_cb,
	.tlb_flush_walk = c4_m4u_tlb_flush_walk_cb,
};

static void c4_m4u_hw_program(struct c4_m4u_dev *m)
{
	unsigned long flags;
	u32 val;

	/* Match exact stock C4 m4u_reg_init register sequence */
	writel_relaxed(m->pg_cfg.arm_v7s_cfg.ttbr,
		       m->m4u_base + REG_MMU_PT_BASE_ADDR);
	writel_relaxed(m->pg_cfg.arm_v7s_cfg.ttbr,
		       m->m4u_base + REG_MMU_PT_BASE_ADDR + 0x4);

	val = readl_relaxed(m->m4u_base + REG_MMU_CTRL_REG);
	val |= F_MMU_TF_PROT_TO_PROGRAM_ADDR;
	writel_relaxed(val, m->m4u_base + REG_MMU_CTRL_REG);

	writel_relaxed(0, m->m4u_base + 0x084);
	writel_relaxed(0, m->m4u_base + REG_MMU_MISC_CTRL);
	writel_relaxed(0, m->m4u_base + REG_MMU_DCM_DIS);

	val = readl_relaxed(m->m4u_base + REG_MMU_WR_LEN_CTRL);
	val &= ~(F_MMU_WR_THROT_DIS_MASK | 0xc00U);
	writel_relaxed(val, m->m4u_base + REG_MMU_WR_LEN_CTRL);

	val = readl_relaxed(m->m4u_base + 0x044);
	val &= ~BIT(0);
	writel_relaxed(val, m->m4u_base + 0x044);

	writel_relaxed(0x6fU, m->m4u_base + REG_MMU_INT_CONTROL0);
	writel_relaxed(0x3fffU, m->m4u_base + REG_MMU_INT_MAIN_CONTROL);
	writel_relaxed(lower_32_bits(m->protect_pa) | upper_32_bits(m->protect_pa),
		       m->m4u_base + REG_MMU_IVRP_PADDR);
	wmb();

	spin_lock_irqsave(&m->tlb_lock, flags);
	c4_m4u_tlb_flush_all_locked(m);
	spin_unlock_irqrestore(&m->tlb_lock, flags);
}

static irqreturn_t c4_m4u_isr(int irq, void *dev_id)
{
	struct c4_m4u_dev *m = dev_id;
	u32 st, int_id, fva, fpa, ctrl;
	unsigned int larb, port;

	(void)irq;
	st = readl_relaxed(m->m4u_base + REG_MMU_FAULT_ST1);
	if (!st)
		return IRQ_NONE;

	if (st & F_REG_MMU0_FAULT_MASK) {
		int_id = readl_relaxed(m->m4u_base + REG_MMU0_INT_ID);
		fva = readl_relaxed(m->m4u_base + REG_MMU0_FAULT_VA);
		fpa = readl_relaxed(m->m4u_base + REG_MMU0_INVLD_PA);
	} else {
		int_id = readl_relaxed(m->m4u_base + REG_MMU1_INT_ID);
		fva = readl_relaxed(m->m4u_base + REG_MMU1_FAULT_VA);
		fpa = readl_relaxed(m->m4u_base + REG_MMU1_INVLD_PA);
	}

	larb = (int_id >> 7) & 0x7U;
	port = (int_id >> 2) & 0x1fU;
	dev_err_ratelimited(m->dev,
			    "M4U fault st=0x%x larb=%u port=%u iova=0x%08x pa=0x%08x %s\n",
			    st, larb, port, fva & 0xfffff000U, fpa,
			    (fva & BIT(1)) ? "WRITE" : "READ");

	ctrl = readl_relaxed(m->m4u_base + REG_MMU_INT_CONTROL0);
	writel_relaxed(ctrl | F_INT_CLR_BIT, m->m4u_base + REG_MMU_INT_CONTROL0);
	c4_m4u_tlb_flush_all_cb(m);
	return IRQ_HANDLED;
}

static int c4_vcodec_mtcmos_on(struct c4_m4u_dev *m)
{
	u32 v, st1, st2;
	int ret;

	if (!(readl_relaxed(m->spm_base + SPM_POWERON_CONFIG_EN) & BIT(0)))
		writel_relaxed(SPM_PROJECT_CODE_EN, m->spm_base + SPM_POWERON_CONFIG_EN);

	st1 = readl_relaxed(m->spm_base + SPM_PWR_STATUS) & PWR_STA_VCODEC;
	st2 = readl_relaxed(m->spm_base + SPM_PWR_STATUS_2ND) & PWR_STA_VCODEC;
	if (st1 && st2)
		return 0;

	v = readl_relaxed(m->spm_base + SPM_VEN_PWR_CON);
	v |= PWR_ON_BIT;
	writel_relaxed(v, m->spm_base + SPM_VEN_PWR_CON);
	v |= PWR_ON_2ND_BIT;
	writel_relaxed(v, m->spm_base + SPM_VEN_PWR_CON);

	ret = readl_poll_timeout(m->spm_base + SPM_PWR_STATUS, st1,
				 (st1 & PWR_STA_VCODEC) &&
				 (readl_relaxed(m->spm_base + SPM_PWR_STATUS_2ND) & PWR_STA_VCODEC),
				 10, 50000);
	if (ret)
		return ret;

	v = readl_relaxed(m->spm_base + SPM_VEN_PWR_CON);
	v &= ~PWR_CLK_DIS_BIT;
	writel_relaxed(v, m->spm_base + SPM_VEN_PWR_CON);
	v &= ~PWR_ISO_BIT;
	writel_relaxed(v, m->spm_base + SPM_VEN_PWR_CON);
	v |= PWR_RST_B_BIT;
	writel_relaxed(v, m->spm_base + SPM_VEN_PWR_CON);

	v &= ~PWR_SRAM_PDN_BIT;
	writel_relaxed(v, m->spm_base + SPM_VEN_PWR_CON);
	ret = readl_poll_timeout(m->spm_base + SPM_VEN_PWR_CON, v,
				 !(v & PWR_SRAM_PDN_ACK_BIT), 10, 50000);
	return ret;
}

static void c4_vcodec_mtcmos_off(struct c4_m4u_dev *m)
{
	u32 v, st1;

	v = readl_relaxed(m->spm_base + SPM_VEN_PWR_CON);
	v |= PWR_SRAM_PDN_BIT;
	writel_relaxed(v, m->spm_base + SPM_VEN_PWR_CON);
	(void)readl_poll_timeout(m->spm_base + SPM_VEN_PWR_CON, v,
				 (v & PWR_SRAM_PDN_ACK_BIT), 10, 50000);

	v = readl_relaxed(m->spm_base + SPM_VEN_PWR_CON);
	v |= PWR_ISO_BIT;
	writel_relaxed(v, m->spm_base + SPM_VEN_PWR_CON);
	v |= PWR_CLK_DIS_BIT;
	writel_relaxed(v, m->spm_base + SPM_VEN_PWR_CON);
	v &= ~PWR_RST_B_BIT;
	writel_relaxed(v, m->spm_base + SPM_VEN_PWR_CON);
	v &= ~(PWR_ON_BIT | PWR_ON_2ND_BIT);
	writel_relaxed(v, m->spm_base + SPM_VEN_PWR_CON);
	(void)readl_poll_timeout(m->spm_base + SPM_PWR_STATUS, st1,
				 !(st1 & PWR_STA_VCODEC), 10, 50000);
}

static void c4_smi_larb1_config(struct c4_m4u_dev *m)
{
	/* Exact stock C4 smi_larb1_init_pair OSTDL settings for LARB1 ports 0..10 */
	static const u32 larb1_ostdl[11] = { 3, 1, 1, 1, 1, 5, 3, 1, 1, 1, 6 };
	u32 bus_sel, reg;
	int port;

	/* Route LARB1 (VCODEC) to MMU1 and configure LARB1 arbiter without touching LARB0 (DISP) */
	writel_relaxed(0x00001000U, m->smi_comm + SMI_L1ARB1);
	bus_sel = readl_relaxed(m->smi_comm + SMI_BUS_SEL);
	bus_sel |= F_MMU1_LARB(1);
	writel_relaxed(bus_sel, m->smi_comm + SMI_BUS_SEL);

	/* Match exact stock C4 smi_larb1_conf_pair & smi_larb1_init_pair */
	writel_relaxed(0x00370223U, m->smi_larb1 + SMI_LARB_CMD_THRT_CON);
	writel_relaxed(0x00000001U, m->smi_larb1 + SMI_LARB_SW_FLAG);
	for (port = 0; port < ARRAY_SIZE(larb1_ostdl); port++)
		writel_relaxed(larb1_ostdl[port], m->smi_larb1 + SMI_LARB_OSTDL_PORT(port));

	/* Enable M4U translation on all VCODEC LARB1 master ports (read-modify-write BIT 0) */
	for (port = 0; port < SMI_LARB1_PORT_NR; port++) {
		reg = readl_relaxed(m->smi_larb1 + SMI_LARB_NONSEC_CON(port));
		reg |= F_MMU_EN;
		writel_relaxed(reg, m->smi_larb1 + SMI_LARB_NONSEC_CON(port));
	}
	wmb();
}

static void c4_smi_mm_get_locked(struct c4_m4u_dev *m)
{
	if (m->smi_ref++ == 0) {
		/* Ungate SMI_COMMON/COMM0/COMM1 without touching DISP clocks */
		writel_relaxed(MMSYS_CG_SMI_MASK, m->mmsys_base + MMSYS_CG_CLR);
		wmb();
	}
}

static void c4_smi_mm_put_locked(struct c4_m4u_dev *m)
{
	if (m->smi_ref > 0 && --m->smi_ref == 0) {
		/* Only re-gate SMI bits that were gated at probe (preserve LK DISP) */
		if (m->mmsys_cg_init & MMSYS_CG_SMI_MASK) {
			writel_relaxed(m->mmsys_cg_init & MMSYS_CG_SMI_MASK,
				       m->mmsys_base + MMSYS_CG_SET);
			wmb();
		}
	}
}

int c4_mdp_power_get(void)
{
	struct c4_m4u_dev *m = g_m4u;
	int port;

	if (!m || !m->hw_ready)
		return -ENODEV;

	mutex_lock(&m->pwr_lock);
	c4_smi_mm_get_locked(m);
	if (m->mdp_ref++ == 0) {
		/* Ungate ONLY MDP engine clocks (bits 0..6); never touch DISP bits 7..20 */
		writel_relaxed(MMSYS_CG_MDP_MASK, m->mmsys_base + MMSYS_CG_CLR);
		wmb();

		/*
		 * Enable M4U translation ONLY on LARB0 MDP ports 4..6 (MDP_RDMA0,
		 * MDP_WDMA0, MDP_WROT0). NEVER touch DISP ports 0..3 so LK physical
		 * framebuffer scanout stays untouched.
		 */
		for (port = SMI_LARB0_MDP_PORT_FIRST;
		     port <= SMI_LARB0_MDP_PORT_LAST; port++) {
			u32 ostdl = readl_relaxed(m->smi_larb0 + SMI_LARB_OSTDL_PORT(port));
			u32 reg = readl_relaxed(m->smi_larb0 + SMI_LARB_NONSEC_CON(port));

			if (ostdl == 0)
				writel_relaxed(0x10U, m->smi_larb0 + SMI_LARB_OSTDL_PORT(port));
			if (!(reg & F_MMU_EN))
				writel_relaxed(reg | F_MMU_EN,
					       m->smi_larb0 + SMI_LARB_NONSEC_CON(port));
		}
		wmb();
	}
	mutex_unlock(&m->pwr_lock);
	return 0;
}
EXPORT_SYMBOL_GPL(c4_mdp_power_get);

void c4_mdp_power_put(void)
{
	struct c4_m4u_dev *m = g_m4u;

	if (!m)
		return;

	mutex_lock(&m->pwr_lock);
	if (m->mdp_ref > 0 && --m->mdp_ref == 0) {
		if (m->mmsys_cg_init & MMSYS_CG_MDP_MASK) {
			writel_relaxed(m->mmsys_cg_init & MMSYS_CG_MDP_MASK,
				       m->mmsys_base + MMSYS_CG_SET);
			wmb();
		}
	}
	c4_smi_mm_put_locked(m);
	mutex_unlock(&m->pwr_lock);
}
EXPORT_SYMBOL_GPL(c4_mdp_power_put);

int c4_vcodec_power_get(bool is_enc)
{
	struct c4_m4u_dev *m = g_m4u;
	int ret = 0;

	if (!m || !m->hw_ready)
		return -ENODEV;

	mutex_lock(&m->pwr_lock);
	if (m->pwr_ref == 0) {
		c4_smi_mm_get_locked(m);

		ret = c4_vcodec_mtcmos_on(m);
		if (ret)
			goto err_mtcmos;
		ret = clk_prepare_enable(m->clk_vcodec_larb);
		if (ret)
			goto err_larb;
		/* DTB smi_larb1@17010000 requires venc-larb1 (0x64 0x01 = clk_venc) for BOTH VDEC & VENC */
		ret = clk_prepare_enable(m->clk_venc);
		if (ret)
			goto err_venc_larb;

		c4_m4u_hw_program(m);
		c4_smi_larb1_config(m);
	}

	if (is_enc) {
		m->enc_ref++;
	} else {
		if (m->dec_ref == 0) {
			ret = clk_prepare_enable(m->clk_vdec);
			if (ret)
				goto err_sub;
		}
		m->dec_ref++;
	}
	m->pwr_ref++;
	mutex_unlock(&m->pwr_lock);
	return 0;

err_sub:
	if (m->pwr_ref == 0) {
		clk_disable_unprepare(m->clk_venc);
err_venc_larb:
		clk_disable_unprepare(m->clk_vcodec_larb);
err_larb:
		c4_vcodec_mtcmos_off(m);
err_mtcmos:
		c4_smi_mm_put_locked(m);
	}
	mutex_unlock(&m->pwr_lock);
	return ret;
}
EXPORT_SYMBOL_GPL(c4_vcodec_power_get);

void c4_vcodec_power_put(bool is_enc)
{
	struct c4_m4u_dev *m = g_m4u;

	if (!m)
		return;

	mutex_lock(&m->pwr_lock);
	if (is_enc) {
		if (m->enc_ref > 0)
			m->enc_ref--;
	} else {
		if (m->dec_ref > 0 && --m->dec_ref == 0)
			clk_disable_unprepare(m->clk_vdec);
	}

	if (m->pwr_ref > 0 && --m->pwr_ref == 0) {
		clk_disable_unprepare(m->clk_venc);
		clk_disable_unprepare(m->clk_vcodec_larb);
		c4_vcodec_mtcmos_off(m);
		c4_smi_mm_put_locked(m);
	}
	mutex_unlock(&m->pwr_lock);
}
EXPORT_SYMBOL_GPL(c4_vcodec_power_put);

/* Simple contiguous page-range allocator over C4_IOVA_PAGES bitmap */
static bool iova_bit_test(const u64 *bm, unsigned int bit)
{
	return (bm[bit >> 6] & BIT_ULL(bit & 63U)) != 0;
}

static void iova_bit_set(u64 *bm, unsigned int bit)
{
	bm[bit >> 6] |= BIT_ULL(bit & 63U);
}

static void iova_bit_clear(u64 *bm, unsigned int bit)
{
	bm[bit >> 6] &= ~BIT_ULL(bit & 63U);
}

static int iova_alloc_range(struct c4_m4u_dev *m, unsigned int count,
			    unsigned int *start_out)
{
	unsigned int pass, idx, run;

	/* Keep 1 guard page after each buffer so HW prefetch never crosses buffers */
	unsigned int need = count + 1;

	if (!count || need >= C4_IOVA_PAGES)
		return -EINVAL;

	for (pass = 0; pass < 2; pass++) {
		unsigned int begin = (pass == 0) ? m->next_hint : 0;
		unsigned int end = (pass == 0) ? C4_IOVA_PAGES : m->next_hint;

		run = 0;
		for (idx = begin; idx < end; idx++) {
			if (!iova_bit_test(m->iova_bitmap, idx)) {
				if (++run == need) {
					unsigned int start = idx + 1 - need;
					unsigned int k;

					for (k = 0; k < need; k++)
						iova_bit_set(m->iova_bitmap, start + k);
					m->next_hint = (start + need) % C4_IOVA_PAGES;
					*start_out = start;
					return 0;
				}
			} else {
				run = 0;
			}
		}
	}
	return -ENOSPC;
}

static void iova_free_range(struct c4_m4u_dev *m, unsigned int start,
			    unsigned int count)
{
	unsigned int k, need = count + 1;

	for (k = 0; k < need && (start + k) < C4_IOVA_PAGES; k++)
		iova_bit_clear(m->iova_bitmap, start + k);
}

int c4_m4u_map_pages(struct page **pages, unsigned int count, u32 *iova_out)
{
	struct c4_m4u_dev *m = g_m4u;
	unsigned int start, i;
	u32 iova;
	int ret;

	if (!m || !m->hw_ready || !m->pg_ops)
		return -ENODEV;
	if (!pages || !count || !iova_out)
		return -EINVAL;

	mutex_lock(&m->map_lock);
	ret = iova_alloc_range(m, count, &start);
	if (ret) {
		mutex_unlock(&m->map_lock);
		return ret;
	}

	iova = C4_IOVA_BASE + (start << PAGE_SHIFT);
	for (i = 0; i < count; i++) {
		phys_addr_t pa = page_to_phys(pages[i]);
		size_t mapped = 0;

		ret = m->pg_ops->map_pages(m->pg_ops,
					   iova + ((unsigned long)i << PAGE_SHIFT),
					   pa, PAGE_SIZE, 1,
					   IOMMU_READ | IOMMU_WRITE,
					   GFP_KERNEL, &mapped);
		if (ret || mapped != PAGE_SIZE) {
			unsigned int j;

			for (j = 0; j < i; j++)
				m->pg_ops->unmap_pages(m->pg_ops,
						       iova + ((unsigned long)j << PAGE_SHIFT),
						       PAGE_SIZE, 1, NULL);
			iova_free_range(m, start, count);
			mutex_unlock(&m->map_lock);
			return ret ? ret : -EIO;
		}
	}
	c4_m4u_tlb_flush_range(m, iova, (size_t)count << PAGE_SHIFT);
	mutex_unlock(&m->map_lock);

	*iova_out = iova;
	return 0;
}
EXPORT_SYMBOL_GPL(c4_m4u_map_pages);

void c4_m4u_unmap_pages(u32 iova, unsigned int count)
{
	struct c4_m4u_dev *m = g_m4u;
	unsigned int start, i;

	if (!m || !m->pg_ops || !count || iova < C4_IOVA_BASE)
		return;

	start = (iova - C4_IOVA_BASE) >> PAGE_SHIFT;
	if (start >= C4_IOVA_PAGES)
		return;

	mutex_lock(&m->map_lock);
	for (i = 0; i < count; i++)
		m->pg_ops->unmap_pages(m->pg_ops,
				       iova + ((unsigned long)i << PAGE_SHIFT),
				       PAGE_SIZE, 1, NULL);
	c4_m4u_tlb_flush_range(m, iova, (size_t)count << PAGE_SHIFT);
	iova_free_range(m, start, count);
	mutex_unlock(&m->map_lock);
}
EXPORT_SYMBOL_GPL(c4_m4u_unmap_pages);

void c4_m4u_sync_pages(struct page **pages, unsigned int count,
		       enum dma_data_direction dir, bool for_cpu)
{
	struct c4_m4u_dev *m = g_m4u;
	unsigned int i;

	if (!m || !pages || !count || dir == DMA_NONE)
		return;

	for (i = 0; i < count; i++) {
		dma_addr_t pa = (dma_addr_t)page_to_phys(pages[i]);

		if (for_cpu)
			dma_sync_single_for_cpu(m->dev, pa, PAGE_SIZE, dir);
		else
			dma_sync_single_for_device(m->dev, pa, PAGE_SIZE, dir);
	}
}
EXPORT_SYMBOL_GPL(c4_m4u_sync_pages);

static int c4_m4u_get_clks(struct c4_m4u_dev *m)
{
	struct device_node *top_np, *vc_np;
	struct of_phandle_args clkspec;
	int ret = 0;

	top_np = of_find_node_by_path("/topckgen@10000000");
	if (!top_np)
		top_np = of_find_compatible_node(NULL, NULL, "mediatek,mt6765-topckgen");
	vc_np = of_find_node_by_path("/vcodecsys@17000000");
	if (!vc_np)
		vc_np = of_find_compatible_node(NULL, NULL, "mediatek,mt6765-vcodecsys");
	if (!top_np || !vc_np) {
		of_node_put(top_np);
		of_node_put(vc_np);
		return -ENODEV;
	}

	clkspec.np = top_np;
	clkspec.args_count = 1;
	clkspec.args[0] = 98; /* CLK_TOP_MM_SEL */
	m->clk_mm_sel = of_clk_get_from_provider(&clkspec);

	clkspec.np = vc_np;
	clkspec.args_count = 1;
	clkspec.args[0] = 0; /* CLK_VENC_SET0_LARB */
	m->clk_vcodec_larb = of_clk_get_from_provider(&clkspec);
	clkspec.args[0] = 1; /* CLK_VENC_SET1_VENC */
	m->clk_venc = of_clk_get_from_provider(&clkspec);
	clkspec.args[0] = 3; /* CLK_VENC_SET3_VDEC */
	m->clk_vdec = of_clk_get_from_provider(&clkspec);

	of_node_put(top_np);
	of_node_put(vc_np);

	if (IS_ERR(m->clk_mm_sel)) ret = PTR_ERR(m->clk_mm_sel);
	else if (IS_ERR(m->clk_vcodec_larb)) ret = PTR_ERR(m->clk_vcodec_larb);
	else if (IS_ERR(m->clk_venc)) ret = PTR_ERR(m->clk_venc);
	else if (IS_ERR(m->clk_vdec)) ret = PTR_ERR(m->clk_vdec);

	return ret;
}

static int c4_m4u_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct c4_m4u_dev *m;
	struct resource *res;
	int ret;

	if (!of_machine_is_compatible("keenplus,c4"))
		return -ENODEV;

	m = devm_kzalloc(dev, sizeof(*m), GFP_KERNEL);
	if (!m)
		return -ENOMEM;

	m->dev = dev;
	spin_lock_init(&m->tlb_lock);
	mutex_init(&m->map_lock);
	mutex_init(&m->pwr_lock);
	platform_set_drvdata(pdev, m);

	ret = c4_m4u_get_clks(m);
	if (ret)
		return dev_err_probe(dev, ret, "waiting for MM/VCODEC clocks\n");

	ret = dma_set_mask_and_coherent(dev, DMA_BIT_MASK(35));
	if (ret)
		return ret;

	res = platform_get_resource(pdev, IORESOURCE_MEM, 0);
	if (!res || res->start != 0x10205000)
		return -ENODEV;
	m->m4u_base = devm_ioremap_resource(dev, res);
	if (IS_ERR(m->m4u_base))
		return PTR_ERR(m->m4u_base);

	m->mmsys_base = devm_ioremap(dev, MMSYS_CONFIG_PHYS, 0x1000);
	m->smi_comm = devm_ioremap(dev, SMI_COMMON_PHYS, 0x1000);
	m->smi_larb0 = devm_ioremap(dev, SMI_LARB0_PHYS, 0x1000);
	m->smi_larb1 = devm_ioremap(dev, SMI_LARB1_PHYS, 0x1000);
	m->spm_base = devm_ioremap(dev, SPM_PHYS, 0x1000);
	if (!m->mmsys_base || !m->smi_comm || !m->smi_larb0 || !m->smi_larb1 || !m->spm_base)
		return -ENOMEM;
	m->mmsys_cg_init = readl_relaxed(m->mmsys_base + MMSYS_CG_STA);

	m->iova_bitmap = vzalloc(C4_IOVA_WORDS * sizeof(u64));
	if (!m->iova_bitmap)
		return -ENOMEM;

	m->protect_va = dma_alloc_coherent(dev, PAGE_SIZE, &m->protect_pa, GFP_KERNEL);
	if (!m->protect_va) {
		ret = -ENOMEM;
		goto err_bm;
	}

	m->pg_cfg = (struct io_pgtable_cfg) {
		.quirks = IO_PGTABLE_QUIRK_ARM_NS |
			  IO_PGTABLE_QUIRK_NO_PERMS |
			  IO_PGTABLE_QUIRK_ARM_MTK_EXT |
			  IO_PGTABLE_QUIRK_ARM_MTK_TTBR_EXT,
		.pgsize_bitmap = SZ_4K | SZ_64K | SZ_1M | SZ_16M,
		.ias = 32,
		.oas = 35,
		.tlb = &c4_m4u_flush_ops,
		.iommu_dev = dev,
	};
	m->pg_ops = alloc_io_pgtable_ops(ARM_V7S, &m->pg_cfg, m);
	if (!m->pg_ops) {
		dev_err(dev, "alloc_io_pgtable_ops(ARM_V7S) failed\n");
		ret = -ENOMEM;
		goto err_prot;
	}

	m->irq = platform_get_irq(pdev, 0);
	if (m->irq > 0) {
		ret = devm_request_irq(dev, m->irq, c4_m4u_isr,
				       IRQF_SHARED, "c4-m4u", m);
		if (ret)
			dev_warn(dev, "M4U IRQ %d request failed: %d\n", m->irq, ret);
	}

	/* Keep mm_sel permanently enabled so LK DISP / RDMA0 scanout never loses mm_ck */
	ret = clk_prepare_enable(m->clk_mm_sel);
	if (ret)
		goto err_prot;
	c4_m4u_hw_program(m);
	m->hw_ready = true;

	mutex_lock(&g_m4u_reg_lock);
	g_m4u = m;
	mutex_unlock(&g_m4u_reg_lock);

	dev_info(dev, "C4 MT6765 M4U + SMI LARB1 + VCODEC PD ready (ttbr=0x%08x, irq=%d, mm_cg=0x%08x)\n",
		 m->pg_cfg.arm_v7s_cfg.ttbr, m->irq, m->mmsys_cg_init);
	return 0;

err_prot:
	dma_free_coherent(dev, PAGE_SIZE, m->protect_va, m->protect_pa);
err_bm:
	vfree(m->iova_bitmap);
	return ret;
}

static int c4_m4u_resume(struct device *dev)
{
	struct c4_m4u_dev *m = dev_get_drvdata(dev);

	if (m && m->hw_ready)
		c4_m4u_hw_program(m);
	return 0;
}

static DEFINE_SIMPLE_DEV_PM_OPS(c4_m4u_pm_ops, NULL, c4_m4u_resume);

static const struct of_device_id c4_m4u_match[] = {
	{ .compatible = "mediatek,m4u" },
	{}
};
MODULE_DEVICE_TABLE(of, c4_m4u_match);

static struct platform_driver c4_m4u_driver = {
	.probe = c4_m4u_probe,
	.driver = {
		.name = "c4-m4u",
		.of_match_table = c4_m4u_match,
		.pm = pm_sleep_ptr(&c4_m4u_pm_ops),
	},
};
module_platform_driver(c4_m4u_driver);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("KeenPlus C4 MT6765 M4U IOMMU, SMI LARB1 and VCODEC power domain");
