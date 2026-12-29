/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef C4_CONN_MAP_H
#define C4_CONN_MAP_H
#include <linux/module.h>
#include <linux/mfd/syscon.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/regmap.h>
#define C4_SLEEP "/sleep@10006000"
#define C4_IFR "/infracfg_ao@10001000"
#define C4_CONSYS "/consys@18002000"
struct c4_maps {
	struct regmap *spm, *infra;
};
static bool c4_window(struct device_node *n, unsigned int index, resource_size_t address)
{
	struct resource res;

	return n && !of_address_to_resource(n, index, &res) &&
		res.start == address && resource_size(&res) == 0x1000;
}
static int c4_maps_get(struct c4_maps *map)
{
	struct device_node *spm, *infra, *con;
	int rc = -ENODEV;

	if (!of_device_is_compatible(of_root, "keenplus,c4"))
		return rc;
	spm = of_find_node_by_path(C4_SLEEP);
	infra = of_find_node_by_path(C4_IFR);
	con = of_find_node_by_path(C4_CONSYS);
	if (!c4_window(spm, 0, 0x10006000) || !c4_window(con, 3, 0x10006000) ||
	    !c4_window(infra, 0, 0x10001000) || !c4_window(con, 2, 0x10001000) ||
	    !of_device_is_compatible(con, "mediatek,mt6765-consys") ||
	    !of_device_is_compatible(spm, "mediatek,sleep") ||
	    !of_device_is_compatible(spm, "syscon") ||
	    !of_device_is_compatible(infra, "mediatek,mt6765-infracfg") ||
	    !of_device_is_compatible(infra, "syscon"))
		goto done;
	map->spm = syscon_node_to_regmap(spm);
	rc = PTR_ERR_OR_ZERO(map->spm);
	if (!rc) {
		map->infra = syscon_node_to_regmap(infra);
		rc = PTR_ERR_OR_ZERO(map->infra);
	}
done:
	of_node_put(spm);
	of_node_put(infra);
	of_node_put(con);
	return rc;
}
#endif
