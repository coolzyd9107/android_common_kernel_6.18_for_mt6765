// SPDX-License-Identifier: GPL-2.0-only
/* C4-only candidate compiled inside the existing pinctrl driver.
 * No automatic startup path. Current DT has neither opt-in.
 */
#include <linux/of_address.h>
#include <linux/of_platform.h>
#include "transition.h"

static bool c4_window(struct device_node *n, int index, const char *name,
		      resource_size_t start, resource_size_t size)
{
	struct resource res;

	return of_property_match_string(n, "reg-names", name) == index &&
		!of_address_to_resource(n, index, &res) &&
		res.start == start && resource_size(&res) == size;
}

int c4_conn_pin_stage(unsigned int op);
int c4_conn_pin_stage(unsigned int op)
{
	static enum c4_phase phase = COLD;
	struct device_node *n, *pd;
	struct platform_device *p;
	struct mtk_pinctrl *hw;
	unsigned long flags;
	u32 reserved[2];
	int ret = -ENODEV;

	if (!of_device_is_compatible(of_root, "keenplus,c4"))
		return ret;
	n = of_find_node_by_path("/pinctrl@1000b000");
	pd = of_find_node_by_path("/sleep@10006000/power-controller");
	if (!n || !pd || !of_device_is_available(n) || !of_device_is_available(pd) ||
	    !of_device_is_compatible(n, "mediatek,mt6765-pinctrl") ||
	    !of_device_is_compatible(pd, "keenplus,c4-conn-power") ||
	    !of_property_present(pd, "keenplus,conn-sequence-verified") ||
	    !of_property_present(n, "keenplus,c4-conn-pins-managed") ||
	    of_property_count_u32_elems(n, "gpio-reserved-ranges") != 2 ||
	    of_property_read_u32_array(n, "gpio-reserved-ranges", reserved, 2) ||
	    reserved[0] != 113 || reserved[1] != 9 ||
	    !c4_window(n, 0, "iocfg0", 0x10005000, 0x1000) ||
	    !c4_window(n, 1, "iocfg1", 0x10002c00, 0x200))
		goto nodes;
	p = of_find_device_by_node(n);
	if (!p)
		goto nodes;
	if (!device_trylock(&p->dev)) {
		ret = -EBUSY;
		goto put;
	}
	if (!device_is_bound(&p->dev) ||
	    p->dev.driver != &mt6765_pinctrl_driver.driver)
		goto unlock;
	hw = platform_get_drvdata(p);
	if (!hw || hw->soc != &mt6765_data || hw->dev != &p->dev ||
	    !hw->base || hw->nbase < 2 || !hw->base[0] || !hw->base[1])
		goto unlock;
	spin_lock_irqsave(&hw->lock, flags);
	ret = c4_locked(hw, &phase, op);
	spin_unlock_irqrestore(&hw->lock, flags);
unlock:
	device_unlock(&p->dev);
put:
	put_device(&p->dev);
nodes:
	of_node_put(pd);
	of_node_put(n);
	return ret;
}
EXPORT_SYMBOL_GPL(c4_conn_pin_stage);
