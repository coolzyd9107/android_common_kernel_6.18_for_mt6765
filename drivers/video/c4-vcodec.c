// SPDX-License-Identifier: GPL-2.0-only
/*
 * KeenPlus C4 (MT6765/MT6762) Hardware Video Codec Driver (/dev/Vcodec 160,0).
 *
 * Implements the exact MT6765 vendor /dev/Vcodec character device ABI verified
 * from C4 stock 4.19.191 kernel and vendor libvcodec_utility.so / libvcodecdrv.so:
 *   - MMIO mmap allowlist for VCODECSYS/LARB1/VENC/VDEC (0x17000000..0x17050000)
 *     and TOPCKGEN (0x10000000..0x10001000)
 *   - Shared VDEC/VENC hardware lock (LOCKHW 0x0d / UNLOCKHW 0x33) coupled to
 *     c4-m4u VCODEC power domain, clocks, SMI LARB1 MMU, and IRQ gating
 *   - Hardware VDEC (0x17040000, SPI 233) & VENC (0x17020000, SPI 230) ISRs
 *     with exact stock register clear sequences and WAITISR (0x0b) wakeups
 *   - Full 32-bit compat_ioctl + 64-bit unlocked_ioctl support
 */
#include <linux/cdev.h>
#include <linux/compat.h>
#include <linux/cpumask.h>
#include <linux/device.h>
#include <linux/fs.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/of_irq.h>
#include <linux/platform_device.h>
#include <linux/sched.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/uaccess.h>
#include <linux/wait.h>

#include "c4-vcodec-m4u.h"

#define VCODEC_DEV_MAJOR		160
#define VCODEC_DEV_COUNT		2

/* Hardware IRQ & VENC_GCON mux registers verified from stock C4 4.19.191:
 * KVA_VDEC_GCON_BASE = 0x17000000 (+0x10 VDEC_EN, +0x20 MODE_MUX, +0x24 ENC_CFG)
 * KVA_VDEC_MISC_BASE = KVA_VDEC_BASE (0x17040000) + 0x5000, INT reg at +0xa4 -> 0x50a4.
 */
#define VENC_GCON_VDEC_EN_REG		0x0010
#define VENC_GCON_MODE_MUX_REG		0x0020
#define VENC_GCON_ENC_CFG_REG		0x0024
#define VDEC_MISC_INT_REG		0x50a4
#define VENC_IRQ_STATUS_REG		0x005c
#define VENC_IRQ_ACK_REG		0x0060

/* Exact ioctl numbers from stock libvcodec_utility.so (_IOW('M', nr, ...)) */
#define VCODEC_NR_WAITISR		0x0b
#define VCODEC_NR_LOCKHW		0x0d
#define VCODEC_NR_INC_PWR_USER		0x15
#define VCODEC_NR_DEC_PWR_USER		0x16
#define VCODEC_NR_INIT_LOCKHW		0x20
#define VCODEC_NR_DEINIT_LOCKHW		0x21
#define VCODEC_NR_ALLOC_NC		0x22
#define VCODEC_NR_FREE_NC		0x23
#define VCODEC_NR_SET_THREAD_ID		0x24
#define VCODEC_NR_HW_POWER_CTRL		0x27
#define VCODEC_NR_HW_POWER_CTRL2	0x28
#define VCODEC_NR_GET_CPU_LOAD		0x29
#define VCODEC_NR_GET_CORE_LOAD		0x30
#define VCODEC_NR_GET_CORE_NUM		0x31
#define VCODEC_NR_SET_CPU_OPP		0x32
#define VCODEC_NR_UNLOCKHW		0x33
#define VCODEC_NR_SET_FRAME_INFO	0x34
#define VCODEC_NR_INC_LOG_COUNT		0x35
#define VCODEC_NR_SET_PARAM		0x37

/* VAL_DRIVER_TYPE_H264_ENC == 5; VDEC types == 2, 6, 9, 25 (0x19) */
#define VAL_DRIVER_TYPE_H264_ENC	5U

#define IRQ_STATUS_MAX_NUM		16

struct c4_hw_lock64 {
	u64 pvHandle;
	u32 u4HandleSize;
	u32 pad0;
	u64 pvLock;
	u32 u4TimeoutMs;
	u32 pad1;
	u64 pvReserved;
	u32 u4ReservedSize;
	u32 eDriverType;
	u8  bSecureInst;
	u8  pad2[7];
};
static_assert(sizeof(struct c4_hw_lock64) == 0x38);

struct c4_hw_lock32 {
	u32 pvHandle;
	u32 u4HandleSize;
	u32 pvLock;
	u32 u4TimeoutMs;
	u32 pvReserved;
	u32 u4ReservedSize;
	u32 eDriverType;
	u8  bSecureInst;
	u8  pad[3];
};

struct c4_isr64 {
	u64 pvHandle;
	u32 u4HandleSize;
	u32 eDriverType;
	u64 pvIsrFunction;
	u64 pvReserved;
	u32 u4ReservedSize;
	u32 u4TimeoutMs;
	u32 u4IrqStatusNum;
	u32 u4IrqStatus[IRQ_STATUS_MAX_NUM];
	u32 pad;
};
static_assert(sizeof(struct c4_isr64) == 0x70);

struct c4_isr32 {
	u32 pvHandle;
	u32 u4HandleSize;
	u32 eDriverType;
	u32 pvIsrFunction;
	u32 pvReserved;
	u32 u4ReservedSize;
	u32 u4TimeoutMs;
	u32 u4IrqStatusNum;
	u32 u4IrqStatus[IRQ_STATUS_MAX_NUM];
};

struct c4_vcodec_ctx {
	struct c4_vcodec_dev *vdev;
};

struct c4_vcodec_dev {
	struct device *dev;
	struct cdev cdev;
	struct class *cls;
	dev_t devno;

	void __iomem *gcon_base;
	void __iomem *vdec_base;
	void __iomem *venc_base;
	int vdec_irq;
	int venc_irq;

	struct mutex hw_mutex;
	wait_queue_head_t lock_wq;
	struct file *hw_owner_file;
	u64 hw_owner_handle;
	u32 hw_driver_type;
	bool hw_locked;
	bool hw_is_enc;
	bool vdec_irq_en;
	bool venc_irq_en;

	spinlock_t isr_lock;
	wait_queue_head_t dec_isr_wq;
	wait_queue_head_t enc_isr_wq;
	bool dec_isr_done;
	bool enc_isr_done;
	u32 last_venc_irq_status;
	unsigned long dec_irq_count;
	unsigned long enc_irq_count;
};

static struct c4_vcodec_dev *g_vcodec;

static bool is_hw_vdec_type(u32 drv_type)
{
	return drv_type == 2U || drv_type == 6U || drv_type == 9U || drv_type == 25U;
}

static bool is_hw_venc_type(u32 drv_type)
{
	return drv_type == VAL_DRIVER_TYPE_H264_ENC || drv_type == 23U;
}

static irqreturn_t c4_vdec_isr(int irq, void *dev_id)
{
	struct c4_vcodec_dev *v = dev_id;
	unsigned long flags;
	u32 val;

	(void)irq;
	if (!v->vdec_base)
		return IRQ_NONE;

	val = readl(v->vdec_base + VDEC_MISC_INT_REG);
	if (!(val & BIT(16)))
		return IRQ_NONE;

	/* Exact stock C4 4.19.191 video_intr_dlr clear sequence */
	writel(val | 0x11U, v->vdec_base + VDEC_MISC_INT_REG);
	val = readl(v->vdec_base + VDEC_MISC_INT_REG);
	writel(val & ~0x10U, v->vdec_base + VDEC_MISC_INT_REG);

	spin_lock_irqsave(&v->isr_lock, flags);
	v->dec_isr_done = true;
	v->dec_irq_count++;
	spin_unlock_irqrestore(&v->isr_lock, flags);
	wake_up_all(&v->dec_isr_wq);
	return IRQ_HANDLED;
}

static irqreturn_t c4_venc_isr(int irq, void *dev_id)
{
	struct c4_vcodec_dev *v = dev_id;
	unsigned long flags;
	u32 st;

	(void)irq;
	if (!v->venc_base)
		return IRQ_NONE;

	st = readl(v->venc_base + VENC_IRQ_STATUS_REG);
	/* Exact stock C4 4.19.191 video_intr_dlr2 per-bit ACK sequence */
	if (st & 0x10U) writel(0x10U, v->venc_base + VENC_IRQ_ACK_REG);
	if (st & 0x20U) writel(0x20U, v->venc_base + VENC_IRQ_ACK_REG);
	if (st & 0x08U) writel(0x08U, v->venc_base + VENC_IRQ_ACK_REG);
	if (st & 0x01U) writel(0x01U, v->venc_base + VENC_IRQ_ACK_REG);
	if (st & 0x02U) writel(0x02U, v->venc_base + VENC_IRQ_ACK_REG);
	if (st & 0x04U) writel(0x04U, v->venc_base + VENC_IRQ_ACK_REG);

	spin_lock_irqsave(&v->isr_lock, flags);
	v->last_venc_irq_status = st;
	v->enc_isr_done = true;
	v->enc_irq_count++;
	spin_unlock_irqrestore(&v->isr_lock, flags);
	wake_up_all(&v->enc_isr_wq);
	return IRQ_HANDLED;
}

static void c4_vcodec_gcon_select(struct c4_vcodec_dev *v, u32 drv_type)
{
	u32 mode;
	int i;

	if (!v->gcon_base)
		return;

	/* Exact stock C4 4.19.191 LOCKHW VENC_GCON (0x17000000) mux sequence */
	if (drv_type == VAL_DRIVER_TYPE_H264_ENC) {
		mode = 1U;
		if (!readl(v->gcon_base + VENC_GCON_ENC_CFG_REG)) {
			for (i = 0; i < 1000; i++) {
				writel(1U, v->gcon_base + VENC_GCON_ENC_CFG_REG);
				if (readl(v->gcon_base + VENC_GCON_ENC_CFG_REG) == 1U)
					break;
			}
		}
	} else if (drv_type == 23U) {
		mode = 4U;
	} else {
		mode = 2U; /* ALL HW VDEC: MPEG4(2), H264(6), VP8/VP9(9), HEVC(25) */
	}

	if (!readl(v->gcon_base + VENC_GCON_MODE_MUX_REG)) {
		for (i = 0; i < 1000; i++) {
			writel(mode, v->gcon_base + VENC_GCON_MODE_MUX_REG);
			if (readl(v->gcon_base + VENC_GCON_MODE_MUX_REG) == mode)
				break;
		}
	}

	writel((mode == 2U) ? 1U : 0U, v->gcon_base + VENC_GCON_VDEC_EN_REG);
	mb();
}

static void c4_vcodec_gcon_release(struct c4_vcodec_dev *v)
{
	int i;

	if (!v->gcon_base)
		return;

	/* Exact stock C4 4.19.191 vdec_power_off/venc_power_off GCON clear */
	for (i = 0; i < 1000; i++) {
		writel(0U, v->gcon_base + VENC_GCON_MODE_MUX_REG);
		if (!readl(v->gcon_base + VENC_GCON_MODE_MUX_REG))
			break;
	}
	writel(0U, v->gcon_base + VENC_GCON_VDEC_EN_REG);
	mb();
}

static void c4_vcodec_unlock_locked(struct c4_vcodec_dev *v)
{
	if (!v->hw_locked)
		return;
	if (v->hw_is_enc) {
		if (v->venc_irq_en && v->venc_irq > 0) {
			disable_irq(v->venc_irq);
			v->venc_irq_en = false;
		}
	} else {
		if (v->vdec_irq_en && v->vdec_irq > 0) {
			disable_irq(v->vdec_irq);
			v->vdec_irq_en = false;
		}
	}
	c4_vcodec_gcon_release(v);
	c4_vcodec_power_put(v->hw_is_enc);
	v->hw_locked = false;
	v->hw_owner_file = NULL;
	v->hw_owner_handle = 0;
	v->hw_driver_type = 0;
	wake_up_all(&v->lock_wq);
}

static int c4_vcodec_do_lockhw(struct c4_vcodec_dev *v, struct file *file,
			       u64 handle, u32 drv_type, u32 timeout_ms)
{
	bool is_enc;
	unsigned long flags;
	unsigned long jiffies_to;
	int ret;

	if (is_hw_venc_type(drv_type))
		is_enc = true;
	else if (is_hw_vdec_type(drv_type))
		is_enc = false;
	else
		return 0; /* SW / non-HW driver type: no-op */

	if (!timeout_ms || timeout_ms > 10000U)
		timeout_ms = 2000U;
	jiffies_to = msecs_to_jiffies(timeout_ms);

	ret = wait_event_interruptible_timeout(v->lock_wq, ({
		bool ok;
		mutex_lock(&v->hw_mutex);
		ok = !v->hw_locked || (v->hw_owner_file == file && v->hw_owner_handle == handle);
		if (ok && !v->hw_locked) {
			v->hw_locked = true;
			v->hw_owner_file = file;
			v->hw_owner_handle = handle;
			v->hw_driver_type = drv_type;
			v->hw_is_enc = is_enc;
		}
		mutex_unlock(&v->hw_mutex);
		ok;
	}), jiffies_to);

	if (ret <= 0)
		return ret ? ret : -EBUSY;

	mutex_lock(&v->hw_mutex);
	if (v->hw_owner_file == file && v->hw_owner_handle == handle) {
		int pret = c4_vcodec_power_get(is_enc);
		if (pret) {
			v->hw_locked = false;
			v->hw_owner_file = NULL;
			v->hw_owner_handle = 0;
			wake_up_all(&v->lock_wq);
			mutex_unlock(&v->hw_mutex);
			return pret;
		}
		spin_lock_irqsave(&v->isr_lock, flags);
		if (is_enc) {
			v->enc_isr_done = false;
			v->last_venc_irq_status = 0;
		} else {
			v->dec_isr_done = false;
		}
		spin_unlock_irqrestore(&v->isr_lock, flags);

		if (is_enc && !v->venc_irq_en && v->venc_irq > 0) {
			enable_irq(v->venc_irq);
			v->venc_irq_en = true;
		} else if (!is_enc && !v->vdec_irq_en && v->vdec_irq > 0) {
			enable_irq(v->vdec_irq);
			v->vdec_irq_en = true;
		}
		c4_vcodec_gcon_select(v, drv_type);
	}
	mutex_unlock(&v->hw_mutex);
	return 0;
}

static int c4_vcodec_do_unlockhw(struct c4_vcodec_dev *v, struct file *file,
				 u64 handle, u32 drv_type)
{
	if (!is_hw_venc_type(drv_type) && !is_hw_vdec_type(drv_type))
		return 0;

	mutex_lock(&v->hw_mutex);
	if (v->hw_locked && v->hw_owner_file == file && v->hw_owner_handle == handle)
		c4_vcodec_unlock_locked(v);
	mutex_unlock(&v->hw_mutex);
	return 0;
}

static int c4_vcodec_do_waitisr(struct c4_vcodec_dev *v, struct file *file,
				u64 handle, u32 drv_type, u32 timeout_ms,
				u32 *irq_status_out)
{
	unsigned long flags;
	unsigned long to;
	long ret;

	(void)file;
	(void)handle;
	if (!timeout_ms || timeout_ms > 10000U)
		timeout_ms = 2000U;
	to = msecs_to_jiffies(timeout_ms);

	if (is_hw_venc_type(drv_type)) {
		ret = wait_event_interruptible_timeout(v->enc_isr_wq,
						       READ_ONCE(v->enc_isr_done), to);
		if (ret <= 0)
			return -EFAULT;
		spin_lock_irqsave(&v->isr_lock, flags);
		v->enc_isr_done = false;
		if (irq_status_out)
			*irq_status_out = v->last_venc_irq_status;
		spin_unlock_irqrestore(&v->isr_lock, flags);
		return 0;
	} else if (is_hw_vdec_type(drv_type)) {
		ret = wait_event_interruptible_timeout(v->dec_isr_wq,
						       READ_ONCE(v->dec_isr_done), to);
		if (ret <= 0)
			return -EFAULT;
		spin_lock_irqsave(&v->isr_lock, flags);
		v->dec_isr_done = false;
		spin_unlock_irqrestore(&v->isr_lock, flags);
		return 0;
	}
	return 0;
}

static long c4_vcodec_ioctl_common(struct file *file, unsigned int cmd,
				   unsigned long arg, bool is_compat)
{
	struct c4_vcodec_ctx *ctx = file->private_data;
	struct c4_vcodec_dev *v = ctx->vdev;
	void __user *p = is_compat ? compat_ptr(arg) : (void __user *)arg;
	unsigned int nr = _IOC_NR(cmd);

	if (_IOC_TYPE(cmd) != 'M')
		return -ENOTTY;

	switch (nr) {
	case VCODEC_NR_LOCKHW:
		if (is_compat) {
			struct c4_hw_lock32 l;

			if (copy_from_user(&l, p, sizeof(l)))
				return -EFAULT;
			return c4_vcodec_do_lockhw(v, file, l.pvHandle,
						   l.eDriverType, l.u4TimeoutMs);
		} else {
			struct c4_hw_lock64 l;

			if (copy_from_user(&l, p, sizeof(l)))
				return -EFAULT;
			return c4_vcodec_do_lockhw(v, file, l.pvHandle,
						   l.eDriverType, l.u4TimeoutMs);
		}

	case VCODEC_NR_UNLOCKHW:
		if (is_compat) {
			struct c4_hw_lock32 l;

			if (copy_from_user(&l, p, sizeof(l)))
				return -EFAULT;
			return c4_vcodec_do_unlockhw(v, file, l.pvHandle, l.eDriverType);
		} else {
			struct c4_hw_lock64 l;

			if (copy_from_user(&l, p, sizeof(l)))
				return -EFAULT;
			return c4_vcodec_do_unlockhw(v, file, l.pvHandle, l.eDriverType);
		}

	case VCODEC_NR_WAITISR:
		if (is_compat) {
			struct c4_isr32 isr;
			u32 st = 0;
			int ret;

			if (copy_from_user(&isr, p, sizeof(isr)))
				return -EFAULT;
			ret = c4_vcodec_do_waitisr(v, file, isr.pvHandle,
						   isr.eDriverType, isr.u4TimeoutMs, &st);
			if (!ret && is_hw_venc_type(isr.eDriverType) && isr.u4IrqStatusNum > 0) {
				isr.u4IrqStatus[0] = st;
				if (copy_to_user(p, &isr, sizeof(isr)))
					return -EFAULT;
			}
			return ret;
		} else {
			struct c4_isr64 isr;
			u32 st = 0;
			int ret;

			if (copy_from_user(&isr, p, sizeof(isr)))
				return -EFAULT;
			ret = c4_vcodec_do_waitisr(v, file, isr.pvHandle,
						   isr.eDriverType, isr.u4TimeoutMs, &st);
			if (!ret && is_hw_venc_type(isr.eDriverType) && isr.u4IrqStatusNum > 0) {
				isr.u4IrqStatus[0] = st;
				if (copy_to_user(p, &isr, sizeof(isr)))
					return -EFAULT;
			}
			return ret;
		}

	case VCODEC_NR_GET_CORE_NUM: {
		u32 cores = num_possible_cpus();

		if (copy_to_user(p, &cores, sizeof(cores)))
			return -EFAULT;
		return 0;
	}

	case VCODEC_NR_INC_PWR_USER:
	case VCODEC_NR_DEC_PWR_USER:
	case VCODEC_NR_INIT_LOCKHW:
	case VCODEC_NR_DEINIT_LOCKHW:
	case VCODEC_NR_ALLOC_NC:
	case VCODEC_NR_FREE_NC:
	case VCODEC_NR_SET_THREAD_ID:
	case VCODEC_NR_HW_POWER_CTRL:
	case VCODEC_NR_HW_POWER_CTRL2:
	case VCODEC_NR_GET_CPU_LOAD:
	case VCODEC_NR_GET_CORE_LOAD:
	case VCODEC_NR_SET_CPU_OPP:
	case VCODEC_NR_SET_FRAME_INFO:
	case VCODEC_NR_INC_LOG_COUNT:
	case VCODEC_NR_SET_PARAM:
		return 0;

	default:
		return 0;
	}
}

static long c4_vcodec_unlocked_ioctl(struct file *file, unsigned int cmd,
				     unsigned long arg)
{
	return c4_vcodec_ioctl_common(file, cmd, arg, false);
}

#ifdef CONFIG_COMPAT
static long c4_vcodec_compat_ioctl(struct file *file, unsigned int cmd,
				   unsigned long arg)
{
	return c4_vcodec_ioctl_common(file, cmd, arg, true);
}
#endif

static int c4_vcodec_mmap(struct file *file, struct vm_area_struct *vma)
{
	unsigned long pa = vma->vm_pgoff << PAGE_SHIFT;
	unsigned long len = vma->vm_end - vma->vm_start;
	bool ok = false;

	(void)file;
	if (!len)
		return -EINVAL;

	/* Exact C4 stock vcodec_mmap hardware register allowlist */
	if (pa >= 0x17000000UL && len <= 0x50000UL &&
	    pa + len <= 0x17050000UL)
		ok = true;
	else if (pa == 0x10000000UL && len <= 0x1000UL)
		ok = true;

	if (!ok) {
		pr_warn_ratelimited("c4-vcodec: mmap rejected pa=0x%lx len=0x%lx\n",
				    pa, len);
		return -EAGAIN;
	}

	vma->vm_page_prot = pgprot_noncached(vma->vm_page_prot);
	if (remap_pfn_range(vma, vma->vm_start, vma->vm_pgoff, len,
			    vma->vm_page_prot))
		return -EAGAIN;
	return 0;
}

static int c4_vcodec_open(struct inode *inode, struct file *file)
{
	struct c4_vcodec_ctx *ctx;

	(void)inode;
	if (!g_vcodec)
		return -ENODEV;
	ctx = kzalloc(sizeof(*ctx), GFP_KERNEL);
	if (!ctx)
		return -ENOMEM;
	ctx->vdev = g_vcodec;
	file->private_data = ctx;
	return 0;
}

static int c4_vcodec_release(struct inode *inode, struct file *file)
{
	struct c4_vcodec_ctx *ctx = file->private_data;
	struct c4_vcodec_dev *v;

	(void)inode;
	if (ctx) {
		v = ctx->vdev;
		mutex_lock(&v->hw_mutex);
		if (v->hw_locked && v->hw_owner_file == file) {
			dev_warn(v->dev, "releasing leaked Vcodec HW lock on fd close\n");
			c4_vcodec_unlock_locked(v);
		}
		mutex_unlock(&v->hw_mutex);
		kfree(ctx);
	}
	return 0;
}

static const struct file_operations c4_vcodec_fops = {
	.owner = THIS_MODULE,
	.open = c4_vcodec_open,
	.release = c4_vcodec_release,
	.mmap = c4_vcodec_mmap,
	.unlocked_ioctl = c4_vcodec_unlocked_ioctl,
#ifdef CONFIG_COMPAT
	.compat_ioctl = c4_vcodec_compat_ioctl,
#endif
};

static int c4_vcodec_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct device_node *vdec_np, *venc_np;
	struct c4_vcodec_dev *v;
	struct device *d0, *d1;
	int ret;

	if (!of_machine_is_compatible("keenplus,c4"))
		return -ENODEV;

	v = devm_kzalloc(dev, sizeof(*v), GFP_KERNEL);
	if (!v)
		return -ENOMEM;

	v->dev = dev;
	mutex_init(&v->hw_mutex);
	spin_lock_init(&v->isr_lock);
	init_waitqueue_head(&v->lock_wq);
	init_waitqueue_head(&v->dec_isr_wq);
	init_waitqueue_head(&v->enc_isr_wq);
	platform_set_drvdata(pdev, v);

	v->gcon_base = of_iomap(dev->of_node, 0);
	vdec_np = of_find_node_by_path("/vdec@17040000");
	if (vdec_np) {
		v->vdec_base = of_iomap(vdec_np, 0);
		v->vdec_irq = irq_of_parse_and_map(vdec_np, 0);
		of_node_put(vdec_np);
	}
	venc_np = of_find_node_by_path("/venc@17020000");
	if (venc_np) {
		v->venc_base = of_iomap(venc_np, 0);
		v->venc_irq = irq_of_parse_and_map(venc_np, 0);
		of_node_put(venc_np);
	}
	if (!v->gcon_base || !v->vdec_base || !v->venc_base) {
		dev_err(dev, "failed to map gcon/vdec/venc registers\n");
		return -ENODEV;
	}

	if (v->vdec_irq > 0) {
		ret = devm_request_irq(dev, v->vdec_irq, c4_vdec_isr,
				       IRQF_NO_AUTOEN, "c4-vdec", v);
		if (ret) {
			dev_err(dev, "request vdec irq %d failed: %d\n", v->vdec_irq, ret);
			return ret;
		}
	}
	if (v->venc_irq > 0) {
		ret = devm_request_irq(dev, v->venc_irq, c4_venc_isr,
				       IRQF_NO_AUTOEN, "c4-venc", v);
		if (ret) {
			dev_err(dev, "request venc irq %d failed: %d\n", v->venc_irq, ret);
			return ret;
		}
	}

	v->devno = MKDEV(VCODEC_DEV_MAJOR, 0);
	ret = register_chrdev_region(v->devno, VCODEC_DEV_COUNT, "Vcodec");
	if (ret) {
		dev_err(dev, "register_chrdev_region(160,0) failed: %d\n", ret);
		return ret;
	}

	cdev_init(&v->cdev, &c4_vcodec_fops);
	v->cdev.owner = THIS_MODULE;
	ret = cdev_add(&v->cdev, v->devno, VCODEC_DEV_COUNT);
	if (ret)
		goto err_unreg;

	v->cls = class_create("Vcodec");
	if (IS_ERR(v->cls)) {
		ret = PTR_ERR(v->cls);
		goto err_cdev;
	}

	d0 = device_create(v->cls, dev, MKDEV(VCODEC_DEV_MAJOR, 0), NULL, "Vcodec");
	d1 = device_create(v->cls, dev, MKDEV(VCODEC_DEV_MAJOR, 1), NULL, "Vcodec2");
	if (IS_ERR(d0) || IS_ERR(d1)) {
		ret = IS_ERR(d0) ? PTR_ERR(d0) : PTR_ERR(d1);
		goto err_cls;
	}

	g_vcodec = v;
	dev_info(dev, "C4 MT6765 /dev/Vcodec (160,0) & /dev/Vcodec2 (160,1) ready (vdec_irq=%d, venc_irq=%d)\n",
		 v->vdec_irq, v->venc_irq);
	return 0;

err_cls:
	device_destroy(v->cls, MKDEV(VCODEC_DEV_MAJOR, 1));
	device_destroy(v->cls, MKDEV(VCODEC_DEV_MAJOR, 0));
	class_destroy(v->cls);
err_cdev:
	cdev_del(&v->cdev);
err_unreg:
	unregister_chrdev_region(v->devno, VCODEC_DEV_COUNT);
	return ret;
}

static const struct of_device_id c4_vcodec_match[] = {
	{ .compatible = "mediatek,venc_gcon" },
	{}
};
MODULE_DEVICE_TABLE(of, c4_vcodec_match);

static struct platform_driver c4_vcodec_driver = {
	.probe = c4_vcodec_probe,
	.driver = {
		.name = "c4-vcodec",
		.of_match_table = c4_vcodec_match,
	},
};
module_platform_driver(c4_vcodec_driver);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("KeenPlus C4 MT6765 Hardware Video Codec (/dev/Vcodec) Driver");
