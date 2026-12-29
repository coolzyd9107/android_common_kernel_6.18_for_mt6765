// SPDX-License-Identifier: GPL-2.0-only
/* Read-only observations on the C4. No GPU register accesses or control. */
#define pr_fmt(fmt) "C4STAT: " fmt
#include <linux/module.h>
#include <linux/clk.h>
#include <linux/clk-provider.h>
#include <linux/of_address.h>
#include <linux/of_platform.h>
#include <linux/platform_device.h>
#include <linux/regulator/consumer.h>
#include <linux/mfd/syscon.h>
#include <linux/regmap.h>

static void c4_clk(struct device_node *np, const char *name)
{
	struct clk *clk = of_clk_get_by_name(np, name);
	struct clk *parent;

	if (IS_ERR(clk)) {
		pr_notice("%s unavailable %ld\n", name, PTR_ERR(clk));
		return;
	}
	parent = clk_get_parent(clk);
	pr_notice("%s name=%s parent=%s Hz=%lu enabled=%d\n",
		  name, __clk_get_name(clk), parent ? __clk_get_name(parent) : "none",
		  clk_get_rate(clk), __clk_is_enabled(clk));
	clk_put(clk);
}

static void c4_rails(struct device_node *np)
{
	struct platform_device *p = of_find_device_by_node(np);
	struct regulator *reg;

	if (!p) {
		pr_notice("gpufreq device unavailable\n");
		return;
	}
	reg = regulator_get_optional(&p->dev, "vcore");
	if (IS_ERR(reg))
		pr_notice("VCORE unavailable %ld\n", PTR_ERR(reg));
	else {
		pr_notice("VCORE enabled=%d uV=%d\n",
			  regulator_is_enabled(reg), regulator_get_voltage(reg));
		regulator_put(reg);
	}
	put_device(&p->dev);
}

static void c4_power(void)
{
	struct device_node *np = of_find_node_by_path("/sleep@10006000");
	struct resource r;
	struct regmap *map;
	u32 first, second, bits = BIT(4) | BIT(7) | BIT(8) | BIT(23);

	if (!np || !of_device_is_compatible(np, "mediatek,sleep") ||
	    !of_device_is_compatible(np, "syscon") ||
	    of_address_to_resource(np, 0, &r) || r.start != 0x10006000 ||
	    resource_size(&r) != SZ_4K || of_property_present(np, "clocks") ||
	    of_property_present(np, "resets")) {
		pr_notice("unexpected sleep node, skipped\n");
		goto out;
	}
	map = syscon_node_to_regmap(np);
	if (IS_ERR(map) || regmap_read(map, 0x180, &first) ||
	    regmap_read(map, 0x184, &second))
		pr_notice("SPM status unavailable\n");
	else
		pr_notice("SPM status mask=%08x samples=%08x/%08x\n",
			  bits, first & bits, second & bits);
out:
	of_node_put(np);
}

static int __init c4_status_init(void)
{
	struct device_node *np;

	if (!of_machine_is_compatible("keenplus,c4") ||
	    !of_machine_is_compatible("mediatek,mt6765")) {
		pr_notice("no C4, skipped\n");
		return 0;
	}
	np = of_find_node_by_path("/gpufreq");
	if (np && of_device_is_compatible(np, "mediatek,mt6765-gpufreq")) {
		c4_clk(np, "clk_mux");
		c4_clk(np, "clk_main_parent");
		c4_clk(np, "clk_sub_parent");
		c4_rails(np);
	} else {
		pr_notice("gpufreq unavailable\n");
	}
	of_node_put(np);
	c4_power();
	return 0;
}
static void __exit c4_status_exit(void) {}
module_init(c4_status_init);
module_exit(c4_status_exit);
MODULE_DESCRIPTION("KeenPlus C4 GPU supply, clock and SPM observations");
MODULE_LICENSE("GPL");
