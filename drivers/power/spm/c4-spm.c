// SPDX-License-Identifier: GPL-2.0-only
/*
 * KeenPlus C4 (MT6762/MT6765) Safe Suspend Policy & BL31 Deep-State Guard.
 *
 * Replaces GKI's built-in psci_suspend_ops (which invokes PSCI SYSTEM_SUSPEND
 * into BL31 ATF where uninitialized SPM/PCM deadlocks permanently on
 * C4 -> Sleep of Death) and rejects PM_SUSPEND_MEM ("deep") because C4 BL31
 * cannot hotplug CPU1..7 back online after PSCI CPU_OFF (Error -5).
 * Forces all system suspends through s2idle (ALL 8 CPUs remain online in WFI,
 * waking in <100ms on armed GIC/PMIC/EINT wake IRQs) while blocking any deep
 * PSCI CPU_SUSPEND SMCs (0x03000000) via android_rvh_psci_cpu_suspend.
 */
#include <linux/init.h>
#include <linux/io.h>
#include <linux/kobject.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/pm.h>
#include <linux/suspend.h>
#include <linux/sysfs.h>
#include <asm/barrier.h>
#include <trace/hooks/psci.h>

#define C4_SPM_PHYS_BASE	0x10006000UL
#define C4_SPM_REG_SIZE		0x1000UL
#define SPM_PWR_STATUS		0x180

#define C4_MCUCFG_PHYS_BASE	0x10200000UL
#define C4_MCUCFG_REG_SIZE	0x1000UL
#define MCUCFG_CKDIV_L		0x7a0
#define MCUCFG_CKDIV_LL		0x7a4
#define MCUCFG_CKDIV_CCI	0x7c0
#define MCUCFG_MUX_SHIFT	9
#define MCUCFG_MUX_MASK		(3U << MCUCFG_MUX_SHIFT)
#define MCUCFG_MUX_CLKSQ	0U
#define MCUCFG_MUX_ARMPLL	1U

static void __iomem *spm_base;
static void __iomem *mcucfg_base;
static struct kobject *c4_spm_kobj;
static struct platform_device *c4_spm_pdev;
static unsigned long c4_sleep_count;
static unsigned long c4_park_count;
static u32 c4_last_pwr_sta;
static u32 c4_saved_l, c4_saved_ll, c4_saved_cci;
static bool c4_parked;

static int c4_spm_valid(suspend_state_t state)
{
	/* Keep /sys/power/mem_sleep on [s2idle] only; avoid PSCI CPU_OFF. */
	(void)state;
	return 0;
}

static int c4_spm_enter(suspend_state_t state)
{
	(void)state;
	return -EINVAL;
}

static const struct platform_suspend_ops c4_spm_suspend_ops = {
	.valid = c4_spm_valid,
	.enter = c4_spm_enter,
};

static int c4_spm_suspend_noirq(struct device *dev)
{
	u32 l, ll, cci;

	(void)dev;
	c4_parked = false;
	if (!mcucfg_base)
		return 0;

	l = readl_relaxed(mcucfg_base + MCUCFG_CKDIV_L);
	ll = readl_relaxed(mcucfg_base + MCUCFG_CKDIV_LL);
	cci = readl_relaxed(mcucfg_base + MCUCFG_CKDIV_CCI);

	/*
	 * Only park when clusters are running on their ARMPLLs (guards QEMU /
	 * non-PLL states). Park L & LL before CCI so the bus stays >= CPUs.
	 */
	if ((l & MCUCFG_MUX_MASK) != (MCUCFG_MUX_ARMPLL << MCUCFG_MUX_SHIFT) &&
	    (ll & MCUCFG_MUX_MASK) != (MCUCFG_MUX_ARMPLL << MCUCFG_MUX_SHIFT))
		return 0;

	c4_saved_l = l;
	c4_saved_ll = ll;
	c4_saved_cci = cci;

	if ((l & MCUCFG_MUX_MASK) == (MCUCFG_MUX_ARMPLL << MCUCFG_MUX_SHIFT))
		writel_relaxed((l & ~MCUCFG_MUX_MASK) |
			       (MCUCFG_MUX_CLKSQ << MCUCFG_MUX_SHIFT),
			       mcucfg_base + MCUCFG_CKDIV_L);
	if ((ll & MCUCFG_MUX_MASK) == (MCUCFG_MUX_ARMPLL << MCUCFG_MUX_SHIFT))
		writel_relaxed((ll & ~MCUCFG_MUX_MASK) |
			       (MCUCFG_MUX_CLKSQ << MCUCFG_MUX_SHIFT),
			       mcucfg_base + MCUCFG_CKDIV_LL);
	if ((cci & MCUCFG_MUX_MASK) == (MCUCFG_MUX_ARMPLL << MCUCFG_MUX_SHIFT))
		writel_relaxed((cci & ~MCUCFG_MUX_MASK) |
			       (MCUCFG_MUX_CLKSQ << MCUCFG_MUX_SHIFT),
			       mcucfg_base + MCUCFG_CKDIV_CCI);
	dsb(sy);
	c4_parked = true;
	c4_park_count++;
	return 0;
}

static int c4_spm_resume_noirq(struct device *dev)
{
	(void)dev;
	if (!c4_parked || !mcucfg_base)
		return 0;

	/* Restore CCI first, then CPU clusters (<5 us, PLLs remained locked). */
	writel_relaxed(c4_saved_cci, mcucfg_base + MCUCFG_CKDIV_CCI);
	writel_relaxed(c4_saved_ll, mcucfg_base + MCUCFG_CKDIV_LL);
	writel_relaxed(c4_saved_l, mcucfg_base + MCUCFG_CKDIV_L);
	dsb(sy);
	c4_parked = false;
	return 0;
}

static const struct dev_pm_ops c4_spm_pm_ops = {
	.suspend_noirq = c4_spm_suspend_noirq,
	.resume_noirq = c4_spm_resume_noirq,
};

static int c4_spm_drv_probe(struct platform_device *pdev)
{
	(void)pdev;
	return 0;
}

static struct platform_driver c4_spm_driver = {
	.probe = c4_spm_drv_probe,
	.driver = {
		.name = "c4-spm-pm",
		.pm = &c4_spm_pm_ops,
	},
};

static int c4_spm_pm_notify(struct notifier_block *nb, unsigned long action,
			    void *data)
{
	(void)nb;
	(void)data;
	if (action == PM_POST_SUSPEND) {
		c4_last_pwr_sta = spm_base ? readl_relaxed(spm_base + SPM_PWR_STATUS) : 0;
		c4_sleep_count++;
	}
	return NOTIFY_DONE;
}

static struct notifier_block c4_spm_pm_nb = {
	.notifier_call = c4_spm_pm_notify,
};

static void c4_rvh_psci_cpu_suspend(void *data, u32 state, bool *deny)
{
	(void)data;
	if (state & 0x03000000U)
		*deny = true;
}

static ssize_t mode_show(struct kobject *kobj, struct kobj_attribute *attr,
			 char *buf)
{
	return sysfs_emit(buf, "s2idle_clksq_park\n");
}
static struct kobj_attribute mode_attr = __ATTR_RO(mode);

static ssize_t sleep_count_show(struct kobject *kobj,
				struct kobj_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "%lu\n", c4_sleep_count);
}
static struct kobj_attribute sleep_count_attr = __ATTR_RO(sleep_count);

static ssize_t park_count_show(struct kobject *kobj,
			       struct kobj_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "%lu\n", c4_park_count);
}
static struct kobj_attribute park_count_attr = __ATTR_RO(park_count);

static ssize_t last_ckdiv_show(struct kobject *kobj,
			       struct kobj_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "l=0x%08x ll=0x%08x cci=0x%08x\n",
			  c4_saved_l, c4_saved_ll, c4_saved_cci);
}
static struct kobj_attribute last_ckdiv_attr = __ATTR_RO(last_ckdiv);

static ssize_t pwr_status_show(struct kobject *kobj,
			       struct kobj_attribute *attr, char *buf)
{
	u32 pwr = spm_base ? readl_relaxed(spm_base + SPM_PWR_STATUS) : c4_last_pwr_sta;

	return sysfs_emit(buf, "0x%08x\n", pwr);
}
static struct kobj_attribute pwr_status_attr = __ATTR_RO(pwr_status);

static struct attribute *c4_spm_attrs[] = {
	&mode_attr.attr,
	&sleep_count_attr.attr,
	&park_count_attr.attr,
	&last_ckdiv_attr.attr,
	&pwr_status_attr.attr,
	NULL,
};

static const struct attribute_group c4_spm_attr_group = {
	.attrs = c4_spm_attrs,
};

static int __init c4_spm_init(void)
{
	int ret;

	if (!of_machine_is_compatible("keenplus,c4")) {
		pr_info("c4-spm: non-C4 machine, keeping default suspend ops\n");
		return 0;
	}

	spm_base = ioremap(C4_SPM_PHYS_BASE, C4_SPM_REG_SIZE);
	mcucfg_base = ioremap(C4_MCUCFG_PHYS_BASE, C4_MCUCFG_REG_SIZE);

	register_trace_android_rvh_psci_cpu_suspend(c4_rvh_psci_cpu_suspend, NULL);
	register_pm_notifier(&c4_spm_pm_nb);
	suspend_set_ops(&c4_spm_suspend_ops);

	ret = platform_driver_register(&c4_spm_driver);
	if (!ret) {
		c4_spm_pdev = platform_device_register_simple("c4-spm-pm",
							      PLATFORM_DEVID_NONE,
							      NULL, 0);
		if (IS_ERR(c4_spm_pdev)) {
			pr_warn("c4-spm: pm pdev failed: %ld\n", PTR_ERR(c4_spm_pdev));
			c4_spm_pdev = NULL;
		}
	} else {
		pr_warn("c4-spm: pm driver register failed: %d\n", ret);
	}

	c4_spm_kobj = kobject_create_and_add("c4_spm", kernel_kobj);
	if (c4_spm_kobj) {
		ret = sysfs_create_group(c4_spm_kobj, &c4_spm_attr_group);
		if (ret)
			pr_warn("c4-spm: sysfs create failed: %d\n", ret);
	}

	pr_info("c4-spm: s2idle suspend + 26MHz CLKSQ park active + BL31 deep guard\n");
	return 0;
}

module_init(c4_spm_init);

MODULE_DESCRIPTION("KeenPlus C4 safe s2idle suspend policy & ATF deep-state guard");
MODULE_LICENSE("GPL");
