// SPDX-License-Identifier: GPL-2.0-only
/*
 * KeenPlus C4 (MT6762 / MT6765) 2-cluster CPUFreq + CCI Overclock Driver.
 *
 * Drives cluster 0 (cpu0-3) via APMIXED ARMPLL_L [900..2205 MHz],
 * cluster 1 (cpu4-7) via APMIXED ARMPLL [400..1700 MHz], and the shared
 * CCI coherency bus via APMIXED CCIPLL [658..1200 MHz], parking each clock
 * mux on 26 MHz CLKSQ in MCUCFG (0x10200000 + 0x7a0/0x7a4/0x7c0) during PLL
 * retune, while strictly enforcing vsram_proc >= vproc + 100 mV and keeping
 * vproc >= 800 mV (bootloader baseline).
 *
 * Official MediaTek MT6765 DTB OPP12-15 operating points (bounded to C4 HW ceilings):
 *   - ARMPLL_L: up to 2201 MHz (OPP12=2074, OPP13=2139, top=2201; HW fuse=2205)
 *   - ARMPLL:   up to 1700 MHz (OPP13=1579, OPP14=1682, top=1700; HW fuse=1700)
 *   - CCIPLL:   up to 1051 MHz (exact factory OPP12=917, OPP13=955, OPP14=1000, OPP15=1051)
 *   - Top rail: vproc = 1118.75 mV, vsram_proc = 1218.75 mV (exact factory MT6765 OPP15)
 */
#include <linux/clk.h>
#include <linux/cpu.h>
#include <linux/cpufreq.h>
#include <linux/delay.h>
#include <linux/energy_model.h>
#include <linux/io.h>
#include <linux/math64.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/platform_device.h>
#include <linux/pm_opp.h>
#include <linux/regulator/consumer.h>
#include <linux/slab.h>

#define CKDIV_L			0x7a0
#define CKDIV_LL		0x7a4
#define CKDIV_CCI		0x7c0
#define MUX_SHIFT		9
#define MUX_MASK		(3u << MUX_SHIFT)
#define MUX_CLKSQ		0
#define MUX_ARMPLL		1

#define MIN_VPROC_UV		800000
#define MAX_VPROC_UV		1175000
#define MIN_VSRAM_UV		900000
#define MAX_VSRAM_UV		1275000
#define VSRAM_VPROC_DIFF_UV	100000

struct c4_cpu_opp {
	unsigned int khz;
	unsigned int uv;
};

/* Cluster 0 (cpu0-3, ARMPLL_L): stock C4 OPPs + MT6765 OPP12/13 + 2201 MHz top */
static const struct c4_cpu_opp l_opps[] = {
	{  900000,  600000 },
	{  979000,  618750 },
	{ 1085000,  643750 },
	{ 1218000,  675000 },
	{ 1351000,  706250 },
	{ 1484000,  737500 },
	{ 1617000,  768750 },
	{ 1814000,  837500 },
	{ 1879000,  875000 },
	{ 1944000,  912500 },
	{ 2009000,  950000 },
	{ 2074000,  987500 },
	{ 2139000, 1025000 },
	{ 2201000, 1118750 },
};

/* Cluster 1 (cpu4-7, ARMPLL): stock C4 OPPs + MT6765 OPP13/14 + 1700 MHz top */
static const struct c4_cpu_opp ll_opps[] = {
	{  400000,  600000 },
	{  501000,  631250 },
	{  542000,  643750 },
	{  643000,  675000 },
	{  745000,  706250 },
	{  846000,  737500 },
	{  948000,  768750 },
	{ 1138000,  837500 },
	{ 1226000,  875000 },
	{ 1314000,  912500 },
	{ 1402000,  950000 },
	{ 1491000,  987500 },
	{ 1579000, 1025000 },
	{ 1682000, 1068750 },
	{ 1700000, 1118750 },
};

/* CCI coherency bus OPPs (exact official MT6765 DTB opp_table2 up to OPP15 = 1051 MHz) */
static const struct c4_cpu_opp cci_opps[] = {
	{  658000,  768750 },
	{  724000,  800000 },
	{  801000,  875000 },
	{  878000,  950000 },
	{  917000,  987500 },
	{  955000, 1025000 },
	{ 1000000, 1068750 },
	{ 1051000, 1118750 },
};

static struct cpufreq_frequency_table l_freq_table[ARRAY_SIZE(l_opps) + 1];
static struct cpufreq_frequency_table ll_freq_table[ARRAY_SIZE(ll_opps) + 1];

struct c4_cpufreq_ctx {
	struct device *dev;
	void __iomem *mcucfg;
	struct clk *pll[2];		/* 0 = L (cpu0-3), 1 = LL (cpu4-7) */
	struct clk *pll_cci;		/* optional APMIXED CCIPLL */
	bool cci_enabled;
	unsigned int cur_cci_khz;
	unsigned int cur_khz[2];
	struct regulator *vproc;
	struct regulator *vsram;
	int cur_uv;
	int cur_sram_uv;
	bool opp_added[2];
	struct mutex lock;
};

static struct c4_cpufreq_ctx *g_ctx;

static unsigned int opp_need_uv(const struct c4_cpu_opp *t, size_t n,
				unsigned int khz)
{
	size_t i;

	for (i = 0; i < n; i++) {
		if (khz <= t[i].khz)
			return max_t(unsigned int, t[i].uv, MIN_VPROC_UV);
	}
	return max_t(unsigned int, t[n - 1].uv, MIN_VPROC_UV);
}

static unsigned int calc_shared_rail_uv(struct c4_cpufreq_ctx *ctx)
{
	unsigned int uv_l  = opp_need_uv(l_opps, ARRAY_SIZE(l_opps), ctx->cur_khz[0]);
	unsigned int uv_ll = opp_need_uv(ll_opps, ARRAY_SIZE(ll_opps), ctx->cur_khz[1]);

	return max(uv_l, uv_ll);
}

static int set_voltage_rails(struct c4_cpufreq_ctx *ctx, unsigned int uv)
{
	unsigned int sram_uv = max_t(unsigned int, MIN_VSRAM_UV,
				     uv + VSRAM_VPROC_DIFF_UV);
	int cur_uv = ctx->cur_uv;
	int cur_sram_uv = ctx->cur_sram_uv;
	bool raising;
	int ret;

	if (cur_uv < 0) {
		cur_uv = regulator_get_voltage(ctx->vproc);
		if (cur_uv < 0)
			cur_uv = MIN_VPROC_UV;
		ctx->cur_uv = cur_uv;
	}
	if (cur_sram_uv < 0) {
		cur_sram_uv = regulator_get_voltage(ctx->vsram);
		if (cur_sram_uv < 0)
			cur_sram_uv = MIN_VSRAM_UV;
		ctx->cur_sram_uv = cur_sram_uv;
	}

	if (cur_uv == (int)uv && cur_sram_uv == (int)sram_uv)
		return 0;

	raising = ((int)uv > cur_uv) || ((int)sram_uv > cur_sram_uv);

	if ((int)uv >= cur_uv || cur_sram_uv < (int)sram_uv) {
		if (cur_sram_uv != (int)sram_uv) {
			ret = regulator_set_voltage(ctx->vsram, sram_uv, MAX_VSRAM_UV);
			if (ret)
				return ret;
			ctx->cur_sram_uv = sram_uv;
		}
		ret = regulator_set_voltage(ctx->vproc, uv, MAX_VPROC_UV);
		if (ret)
			return ret;
		ctx->cur_uv = uv;
	} else {
		ret = regulator_set_voltage(ctx->vproc, uv, MAX_VPROC_UV);
		if (ret)
			return ret;
		ctx->cur_uv = uv;
		if (cur_sram_uv != (int)sram_uv) {
			ret = regulator_set_voltage(ctx->vsram, sram_uv, MAX_VSRAM_UV);
			if (ret)
				return ret;
			ctx->cur_sram_uv = sram_uv;
		}
	}

	/* Only settle-wait on voltage UP transitions; lowering after PLL slow-down needs no delay */
	if (raising)
		usleep_range(30, 55);
	return 0;
}

static unsigned int calc_target_cci_khz(const struct c4_cpufreq_ctx *ctx,
					unsigned int rail_uv)
{
	/* Scale CCI coherency bus aggressively with active cluster frequency,
	 * strictly capped by the active shared vproc voltage rail.
	 */
	unsigned int want;
	size_t i;

	if (ctx->cur_khz[0] >= 2201000 || ctx->cur_khz[1] >= 1700000)
		want = 1051000;
	else if (ctx->cur_khz[0] >= 2139000 || ctx->cur_khz[1] >= 1682000)
		want = 1000000;
	else if (ctx->cur_khz[0] >= 2074000 || ctx->cur_khz[1] >= 1579000)
		want = 955000;
	else if (ctx->cur_khz[0] >= 2009000 || ctx->cur_khz[1] >= 1491000)
		want = 917000;
	else if (ctx->cur_khz[0] >= 1879000 || ctx->cur_khz[1] >= 1314000)
		want = 878000;
	else if (ctx->cur_khz[0] >= 1617000 || ctx->cur_khz[1] >= 1138000)
		want = 801000;
	else
		want = 724000;

	for (i = ARRAY_SIZE(cci_opps); i > 0; i--) {
		if (cci_opps[i - 1].khz <= want && cci_opps[i - 1].uv <= rail_uv)
			return cci_opps[i - 1].khz;
	}
	return cci_opps[0].khz;
}

static void c4_cpufreq_update_cci_locked(struct c4_cpufreq_ctx *ctx,
					 unsigned int rail_uv)
{
	unsigned int target_khz;
	void __iomem *div_reg;
	u32 v;

	if (!ctx->cci_enabled || !ctx->pll_cci)
		return;

	target_khz = calc_target_cci_khz(ctx, rail_uv);
	if (target_khz == ctx->cur_cci_khz)
		return;

	div_reg = ctx->mcucfg + CKDIV_CCI;
	v = readl(div_reg);
	writel((v & ~MUX_MASK) | (MUX_CLKSQ << MUX_SHIFT), div_reg);
	if (!clk_set_rate(ctx->pll_cci, (unsigned long)target_khz * 1000UL))
		ctx->cur_cci_khz = clk_get_rate(ctx->pll_cci) / 1000;
	v = readl(div_reg);
	writel((v & ~MUX_MASK) | (MUX_ARMPLL << MUX_SHIFT), div_reg);
}

static int c4_cpufreq_target_index(struct cpufreq_policy *policy,
				   unsigned int index)
{
	struct c4_cpufreq_ctx *ctx = g_ctx;
	int cl = (policy->cpu >= 4) ? 1 : 0;
	const struct c4_cpu_opp *t = cl ? ll_opps : l_opps;
	size_t n = cl ? ARRAY_SIZE(ll_opps) : ARRAY_SIZE(l_opps);
	void __iomem *div_reg;
	unsigned int old_khz, target_khz, uv_before, uv_after;
	u32 v;
	int ret = 0;

	if (!ctx || index >= n)
		return -EINVAL;

	target_khz = t[index].khz;
	div_reg = ctx->mcucfg + (cl ? CKDIV_LL : CKDIV_L);

	mutex_lock(&ctx->lock);
	old_khz = ctx->cur_khz[cl];
	if (old_khz == target_khz) {
		mutex_unlock(&ctx->lock);
		return 0;
	}

	uv_before = calc_shared_rail_uv(ctx);
	ctx->cur_khz[cl] = target_khz;
	uv_after = calc_shared_rail_uv(ctx);
	ctx->cur_khz[cl] = old_khz;

	if (uv_after > uv_before) {
		ret = set_voltage_rails(ctx, uv_after);
		if (ret) {
			dev_err(ctx->dev, "voltage raise to %u uV failed: %d\n",
				uv_after, ret);
			goto out_unlock;
		}
	}

	/* Park cluster clock mux on 26 MHz CLKSQ while ARMPLL retunes. */
	v = readl(div_reg);
	writel((v & ~MUX_MASK) | (MUX_CLKSQ << MUX_SHIFT), div_reg);
	ret = clk_set_rate(ctx->pll[cl], (unsigned long)target_khz * 1000UL);
	v = readl(div_reg);
	writel((v & ~MUX_MASK) | (MUX_ARMPLL << MUX_SHIFT), div_reg);

	if (ret) {
		dev_err(ctx->dev, "cl%d clk_set_rate(%u kHz) failed: %d\n",
			cl, target_khz, ret);
		goto out_unlock;
	}

	ctx->cur_khz[cl] = target_khz;

	/* Scale CCI before lowering voltage rail so CCI never outruns vproc */
	c4_cpufreq_update_cci_locked(ctx, max(uv_before, uv_after));
	if (uv_after < uv_before) {
		c4_cpufreq_update_cci_locked(ctx, uv_after);
		set_voltage_rails(ctx, uv_after);
	}

out_unlock:
	mutex_unlock(&ctx->lock);
	return ret;
}

static unsigned int c4_cpufreq_get(unsigned int cpu)
{
	struct c4_cpufreq_ctx *ctx = g_ctx;
	int cl = (cpu >= 4) ? 1 : 0;

	if (!ctx)
		return 0;
	return clk_get_rate(ctx->pll[cl]) / 1000;
}

static int c4_em_active_power(struct device *dev, unsigned long *power,
			      unsigned long *freq)
{
	int cl = (dev->id >= 4) ? 1 : 0;
	const struct c4_cpu_opp *t = cl ? ll_opps : l_opps;
	size_t n = cl ? ARRAY_SIZE(ll_opps) : ARRAY_SIZE(l_opps);
	u32 dpc = cl ? 85 : 275;
	size_t i;
	u64 pwr;

	of_property_read_u32(dev->of_node, "dynamic-power-coefficient", &dpc);

	for (i = 0; i < n; i++) {
		if (t[i].khz >= *freq)
			break;
	}
	if (i >= n)
		return -EINVAL;

	*freq = t[i].khz;
	/* DT dynamic-power-coefficient is in uW / (MHz * V^2). Convert mV^2 -> V^2. */
	pwr = (u64)dpc * (t[i].uv / 1000) * (t[i].uv / 1000);
	pwr = div_u64(pwr * (t[i].khz / 1000), 1000000ULL);
	*power = (unsigned long)pwr;
	return 0;
}

static void c4_cpufreq_register_em(struct cpufreq_policy *policy, int cl)
{
	struct c4_cpufreq_ctx *ctx = g_ctx;
	const struct c4_cpu_opp *t = cl ? ll_opps : l_opps;
	size_t n = cl ? ARRAY_SIZE(ll_opps) : ARRAY_SIZE(l_opps);
	struct device *cpu_dev = get_cpu_device(policy->cpu);
	struct em_data_callback em_cb = EM_DATA_CB(c4_em_active_power);
	size_t i;
	int ret;

	if (!cpu_dev)
		return;

	for (i = 0; i < n; i++) {
		ret = dev_pm_opp_add(cpu_dev, (unsigned long)t[i].khz * 1000UL,
				     t[i].uv);
		if (ret && ret != -EEXIST)
			dev_warn(ctx->dev, "cl%d opp add %u kHz failed: %d\n",
				 cl, t[i].khz, ret);
	}
	ctx->opp_added[cl] = true;

	if (!em_dev_register_perf_domain(cpu_dev, n, &em_cb, policy->cpus, true))
		dev_info(ctx->dev, "cl%d Energy Model registered (%zu states)\n", cl, n);
	else
		dev_warn(ctx->dev, "cl%d EM register skipped\n", cl);
}

static int c4_cpufreq_init(struct cpufreq_policy *policy)
{
	struct c4_cpufreq_ctx *ctx = g_ctx;
	int cl = (policy->cpu >= 4) ? 1 : 0;
	int c;

	if (cl == 0) {
		for (c = 0; c < 4; c++)
			if (cpu_possible(c))
				cpumask_set_cpu(c, policy->cpus);
		policy->freq_table = l_freq_table;
	} else {
		for (c = 4; c < 8; c++)
			if (cpu_possible(c))
				cpumask_set_cpu(c, policy->cpus);
		policy->freq_table = ll_freq_table;
	}

	policy->clk = ctx->pll[cl];
	policy->cpuinfo.transition_latency = 500 * NSEC_PER_USEC;
	policy->transition_delay_us = 4000;
	policy->cur = c4_cpufreq_get(policy->cpu);
	c4_cpufreq_register_em(policy, cl);
	return 0;
}

static struct cpufreq_driver c4_cpufreq_driver = {
	.name		= "c4-cpufreq",
	.flags		= CPUFREQ_NEED_INITIAL_FREQ_CHECK |
			  CPUFREQ_HAVE_GOVERNOR_PER_POLICY |
			  CPUFREQ_IS_COOLING_DEV,
	.verify		= cpufreq_generic_frequency_table_verify,
	.target_index	= c4_cpufreq_target_index,
	.get		= c4_cpufreq_get,
	.init		= c4_cpufreq_init,
	.suspend	= cpufreq_generic_suspend,
};

static int c4_cpufreq_probe(struct platform_device *pdev)
{
	struct c4_cpufreq_ctx *ctx;
	size_t i;
	int ret;

	ctx = devm_kzalloc(&pdev->dev, sizeof(*ctx), GFP_KERNEL);
	if (!ctx)
		return -ENOMEM;

	ctx->dev = &pdev->dev;
	ctx->cur_uv = -1;
	ctx->cur_sram_uv = -1;
	mutex_init(&ctx->lock);

	ctx->mcucfg = of_iomap(pdev->dev.of_node, 0);
	if (!ctx->mcucfg)
		return -ENOMEM;

	ctx->pll[0] = devm_clk_get(&pdev->dev, "pll_l");
	ctx->pll[1] = devm_clk_get(&pdev->dev, "pll_ll");
	if (IS_ERR(ctx->pll[0])) {
		ret = dev_err_probe(&pdev->dev, PTR_ERR(ctx->pll[0]), "get pll_l\n");
		goto err_unmap;
	}
	if (IS_ERR(ctx->pll[1])) {
		ret = dev_err_probe(&pdev->dev, PTR_ERR(ctx->pll[1]), "get pll_ll\n");
		goto err_unmap;
	}
	ctx->pll_cci = devm_clk_get_optional(&pdev->dev, "pll_cci");
	if (IS_ERR(ctx->pll_cci))
		ctx->pll_cci = NULL;
	if (ctx->pll_cci) {
		u32 cci_mux = readl(ctx->mcucfg + CKDIV_CCI);

		if ((cci_mux & MUX_MASK) == (MUX_ARMPLL << MUX_SHIFT)) {
			ctx->cci_enabled = true;
			ctx->cur_cci_khz = clk_get_rate(ctx->pll_cci) / 1000;
		} else {
			dev_info(&pdev->dev,
				 "CCI mux 0x7c0=0x%08x (not PLL), keeping static CCI\n",
				 cci_mux);
		}
	}

	ctx->vproc = devm_regulator_get(&pdev->dev, "vproc");
	if (IS_ERR(ctx->vproc)) {
		ret = dev_err_probe(&pdev->dev, PTR_ERR(ctx->vproc), "get vproc\n");
		goto err_unmap;
	}
	ctx->vsram = devm_regulator_get(&pdev->dev, "vsram");
	if (IS_ERR(ctx->vsram)) {
		ret = dev_err_probe(&pdev->dev, PTR_ERR(ctx->vsram), "get vsram\n");
		goto err_unmap;
	}

	for (i = 0; i < ARRAY_SIZE(l_opps); i++) {
		l_freq_table[i].driver_data = i;
		l_freq_table[i].frequency = l_opps[i].khz;
	}
	l_freq_table[ARRAY_SIZE(l_opps)].frequency = CPUFREQ_TABLE_END;

	for (i = 0; i < ARRAY_SIZE(ll_opps); i++) {
		ll_freq_table[i].driver_data = i;
		ll_freq_table[i].frequency = ll_opps[i].khz;
	}
	ll_freq_table[ARRAY_SIZE(ll_opps)].frequency = CPUFREQ_TABLE_END;

	ctx->cur_khz[0] = clk_get_rate(ctx->pll[0]) / 1000;
	ctx->cur_khz[1] = clk_get_rate(ctx->pll[1]) / 1000;
	set_voltage_rails(ctx, calc_shared_rail_uv(ctx));
	g_ctx = ctx;

	ret = cpufreq_register_driver(&c4_cpufreq_driver);
	if (ret) {
		g_ctx = NULL;
		dev_err(&pdev->dev, "cpufreq_register_driver failed: %d\n", ret);
		goto err_unmap;
	}

	dev_info(&pdev->dev,
		 "C4 CPUFreq OC ready: L(cpu0-3)=%u kHz [900..2201 MHz], LL(cpu4-7)=%u kHz [400..1700 MHz], CCI=%u kHz [658..1051 MHz, dyn=%d], vproc=%d uV, vsram=%d uV\n",
		 ctx->cur_khz[0], ctx->cur_khz[1],
		 ctx->cur_cci_khz, ctx->cci_enabled ? 1 : 0,
		 ctx->cur_uv, ctx->cur_sram_uv);
	return 0;

err_unmap:
	iounmap(ctx->mcucfg);
	return ret;
}

static void c4_cpufreq_remove(struct platform_device *pdev)
{
	struct c4_cpufreq_ctx *ctx = g_ctx;
	int cl;

	cpufreq_unregister_driver(&c4_cpufreq_driver);
	if (ctx) {
		for (cl = 0; cl < 2; cl++) {
			struct device *cpu_dev = get_cpu_device(cl ? 4 : 0);

			if (cpu_dev && ctx->opp_added[cl])
				dev_pm_opp_remove_all_dynamic(cpu_dev);
		}
		if (ctx->mcucfg)
			iounmap(ctx->mcucfg);
		g_ctx = NULL;
	}
}

static const struct of_device_id c4_cpufreq_of_match[] = {
	{ .compatible = "mediatek,mt6765-cpufreq" },
	{ }
};
MODULE_DEVICE_TABLE(of, c4_cpufreq_of_match);

static struct platform_driver c4_cpufreq_platdrv = {
	.probe = c4_cpufreq_probe,
	.remove = c4_cpufreq_remove,
	.driver = {
		.name = "c4-cpufreq",
		.of_match_table = c4_cpufreq_of_match,
	},
};
module_platform_driver(c4_cpufreq_platdrv);

MODULE_DESCRIPTION("KeenPlus C4 MT6762/MT6765 2-cluster CPUFreq + CCI OC driver");
MODULE_LICENSE("GPL");
