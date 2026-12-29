// SPDX-License-Identifier: GPL-2.0-only
/* C4 MT6765 single-domain candidate. No released tree opts in. */
#include <linux/delay.h>
#include <linux/pm_domain.h>
#include <linux/platform_device.h>
#include <dt-bindings/power/mt6765-power.h>
#include "c4-map.h"
#include "sequence.h"

#define PD_PATH C4_SLEEP "/power-controller"
static_assert(MT6765_POWER_DOMAIN_CONN == 0);

static int c4_get(void *ctx, bool spm, unsigned int reg, unsigned int *value)
{
	struct c4_maps *m = ctx;

	return regmap_read(spm ? m->spm : m->infra, reg, value);
}

static int c4_signal_bit(void *ctx, unsigned int mask, bool en)
{
	struct c4_maps *m = ctx;
	int ret;

	if (!is_power_of_2(mask) || mask > BIT(4))
		return -EINVAL;
	ret = regmap_update_bits(m->spm, CON_CTRL, mask, en ? mask : 0);
	dsb(sy);
	return ret;
}

static int c4_command(void *ctx, unsigned int port, unsigned int bits)
{
	struct c4_maps *m = ctx;
	int ret;

	if (!(((port == P0_SET || port == P0_CLR) && (bits == P0_A || bits == P0_B)) ||
	      ((port == P1_SET || port == P1_CLR) && bits == P1_ALL)))
		return -EINVAL;
	ret = regmap_write(m->infra, port, bits);
	dsb(sy);
	return ret;
}

static void c4_delay(void *ctx)
{
	udelay(1);
}

static struct c4_maps regs;
static struct c4_sequence sequence = {
	.cookie = &regs, .read = c4_get, .control = c4_signal_bit,
	.protect = c4_command, .pause = c4_delay, .cold = true,
};

static DEFINE_MUTEX(c4_lock);

extern bool c4_take_vote(bool on);
static int c4_switch(bool on)
{
	int ret;

	/* No automatic genpd suspend, noirq, detach or worker may issue
	 * a new SPM command. Only the synchronous owning WMT thread can.
	 */
	if (!c4_take_vote(on))
		return -EBUSY;
	mutex_lock(&c4_lock);
	{
		u32 old = 0, val = 0;
		int a = c4_get(&regs, false, P1_ACK, &old);
		int b;
		ret = c4_transition(&sequence, on);
		b = c4_get(&regs, false, P1_ACK, &val);
		if (!a && !b)
			pr_notice("C4 CONN target=%d ack1=%d->%d result=%d\n",
				  on, !!(old & P1_ALL), !!(val & P1_ALL), ret);
	}
	if (sequence.failed_rc)
		pr_err("C4 CONN guard port=%#x bits=%#x en=%#x ack=%#x poll=%u rc=%d\n",
		       sequence.failed_port, sequence.failed_bits, sequence.failed_en,
		       sequence.failed_ack, sequence.failed_poll, sequence.failed_rc);
	if (!ret)
		pr_notice("C4 CONN verified state=%s cold=%d\n", on ? "on" : "off", sequence.cold);

	if (ret)
		pr_err("C4 CONN target=%d failed %d fault=%d\n", on, ret, sequence.fault);
	mutex_unlock(&c4_lock);
	return ret;
}
static int c4_on(struct generic_pm_domain *pd) { return c4_switch(true); }
static int c4_off(struct generic_pm_domain *pd) { return c4_switch(false); }

static int c4_attach(struct generic_pm_domain *pd, struct device *dev)
{
	struct device_node *con = of_find_node_by_path(C4_CONSYS "/conn-power");
	int ret = (con && con == dev->of_node && dev->bus != &platform_bus_type &&
		   !READ_ONCE(sequence.fault)) ? 0 : -ENODEV;

	of_node_put(con);
	return ret;
}
static struct generic_pm_domain conn = {
	.name = "c4-conn", .power_on = c4_on, .power_off = c4_off,
	.attach_dev = c4_attach,
};
/* genpd_runtime_suspend() ignores the result of genpd_power_off().
 * Require actual stable hardware state before WMT can lower its rails.
 */
extern void c4_wmt_publish_domain(int (*verify)(struct device *, bool));
static int c4_check_power(struct device *dev, bool on)
{
	int ret;

	if (!dev || dev->pm_domain != &conn.domain)
		return -ENODEV;
	mutex_lock(&c4_lock);
	ret = sequence.fault ? -EIO : c4_stable(&sequence, on);
	mutex_unlock(&c4_lock);
	return ret;
}

static struct generic_pm_domain *domains[] = { &conn };
static struct genpd_onecell_data data = {
	.domains = domains, .num_domains = ARRAY_SIZE(domains),
};

static bool c4_is(struct device_node *np, const char *key, u32 wanted)
{
	u32 v;

	return !of_property_read_u32(np, key, &v) && v == wanted;
}
static bool c4_supply(struct device_node *con, const char *name, const char *path)
{
	struct device_node *rail = of_find_node_by_path(path);
	bool ok = rail && rail->phandle && of_device_is_available(rail) &&
		  of_property_count_u32_elems(con, name) == 1 &&
		  c4_is(con, name, rail->phandle);

	of_node_put(rail);
	return ok;
}
#define C4_SUPPLY(con, name) c4_supply(con, name "-supply", \
		"/pwrap@1000d000/main_pmic/regulators/ldo-" name)
/* The same links are mandatory for the passive attachment test and
 * for WMT. The firmware properties selecting those paths are exclusive.
 */
static bool c4_wiring(struct device_node *pd, struct device_node *infra,
                      struct device_node *con, bool passive)
{
	struct device_node *bt = of_find_node_by_path("/btif@1100c000");
	struct device_node *pins = of_find_node_by_path("/pinctrl@1000b000");
	u32 clks[4], range[2];
	bool ok;

	ok = bt && pins && of_device_is_available(bt) && of_device_is_available(pins) &&
		of_device_is_compatible(bt, "mediatek,btif") &&
		of_device_is_compatible(pins, "mediatek,mt6765-pinctrl") &&
		of_device_is_available(infra) &&
		of_property_present(pd, "keenplus,c4-passive") == passive &&
		of_property_present(pd, "keenplus,conn-sequence-verified") != passive &&
		of_property_present(pins, "keenplus,c4-conn-pins-managed") != passive &&
		of_property_count_u32_elems(pins, "gpio-reserved-ranges") == 2 &&
		!of_property_read_u32_array(pins, "gpio-reserved-ranges", range, 2) &&
		range[0] == 113 && range[1] == 9 &&
		c4_supply(con, "pmic", "/pwrap@1000d000/main_pmic") &&
		c4_window(bt, 0, 0x1100c000) &&
		of_property_count_strings(bt, "clock-names") == 2 &&
		of_property_match_string(bt, "clock-names", "btifc") == 0 &&
		of_property_match_string(bt, "clock-names", "apdmac") == 1 &&
		of_property_count_u32_elems(bt, "clocks") == 4 &&
		!of_property_read_u32_array(bt, "clocks", clks, 4) &&
		clks[0] == infra->phandle && clks[2] == clks[0] &&
		clks[1] == 18 && clks[3] == 27;
	of_node_put(pins);
	of_node_put(bt);
	return ok;
}
static bool c4_plan(struct device_node *pd, bool passive)
{
	struct device_node *child = of_find_node_by_path(PD_PATH "/power-domain@0");
	struct device_node *infra = of_find_node_by_path(C4_IFR);
	struct device_node *con = of_find_node_by_path(C4_CONSYS);
	struct device_node *anchor = of_find_node_by_path(C4_CONSYS "/conn-power");
	u32 cells[2];
	bool ok;

	ok = pd && child && infra && con && of_device_is_available(pd) &&
		of_device_is_available(child) && of_device_is_available(con) &&
		of_device_is_compatible(pd, "keenplus,c4-conn-power") &&
		c4_wiring(pd, infra, con, passive) &&
		c4_is(pd, "#power-domain-cells", 1) &&
		c4_is(child, "reg", MT6765_POWER_DOMAIN_CONN) && infra->phandle &&
		c4_is(child, "mediatek,infracfg", infra->phandle) &&
		!of_property_present(con, "clocks") && !of_property_present(con, "clock-names") &&
		C4_SUPPLY(con, "vcn18") && C4_SUPPLY(con, "vcn28") &&
		C4_SUPPLY(con, "vcn33-bt") && C4_SUPPLY(con, "vcn33-wifi") &&
		!of_property_present(con, "power-domains") &&
		anchor && of_device_is_available(anchor) &&
		!of_property_present(anchor, "compatible") &&
		!of_property_present(anchor, "required-opps") &&
		!of_property_present(anchor, "operating-points-v2") &&
		of_property_count_u32_elems(anchor, "power-domains") == 2 &&
		!of_property_read_u32_array(anchor, "power-domains", cells, 2) &&
		pd->phandle && cells[0] == pd->phandle && cells[1] == MT6765_POWER_DOMAIN_CONN;
	of_node_put(anchor);
	of_node_put(con);
	of_node_put(infra);
	of_node_put(child);
	return ok;
}

static int __init c4_probe(struct platform_device *pdev)
{
	struct device_node *pd = of_find_node_by_path(PD_PATH);
	int ret = -ENODEV;

	if (!pd || pd != pdev->dev.of_node || !c4_plan(pd, false))
		goto done;
	ret = c4_maps_get(&regs);
	if (!ret) {
		ret = c4_stable(&sequence, false);
		if (ret == -EUCLEAN) {
			sequence.cold = false;
			ret = c4_stable(&sequence, false);
		}
	}
	if (ret)
		goto done;
	ret = pm_genpd_init(&conn, NULL, true);
	if (ret)
		goto done;
	ret = of_genpd_add_provider_onecell(pd, &data);
	if (ret)
		pm_genpd_remove(&conn);
	else
		c4_wmt_publish_domain(c4_check_power);
done:
	of_node_put(pd);
	return ret;
}
/* The real overlay parent is simple-mfd. Bind the actual supplier
 * before publishing it so firmware device links have a bound provider.
 */
static const struct of_device_id c4_match[] = {
	{ .compatible = "keenplus,c4-conn-power" },
	{}
};
static struct platform_driver c4_driver = {
	.driver = { .name = "c4-conn-pd", .of_match_table = c4_match },
};
static int __init c4_register(void)
{
	int rc = platform_driver_probe(&c4_driver, c4_probe);
	pr_notice("C4 conn supplier: rc=%d cold=%d\n", rc, sequence.cold);
	return rc;
}
/* Permanent single provider. No unload while genpd callbacks may be referenced. */

#include <linux/of.h>
static int c4_probe_result = -ENODEV;
module_param_named(probe_result, c4_probe_result, int, 0444);
static int __init c4_radio_init(void)
{
	int rc;

	if (!of_machine_is_compatible("keenplus,c4"))
		return 0;
	rc = c4_register();
	smp_store_release(&c4_probe_result, rc);
	if (rc)
		pr_err("C4 radio c4_register unavailable rc=%d\n", rc);
	return 0;
}
module_init(c4_radio_init);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("C4 MT6765 CONN genpd offline integration candidate");
