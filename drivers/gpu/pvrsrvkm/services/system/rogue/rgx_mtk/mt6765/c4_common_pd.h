/* SPDX-License-Identifier: GPL-2.0-only */
/* Read-only OF validation. Both callers own all four references until put. */
#ifndef C4_COMMON_PD_H
#define C4_COMMON_PD_H
#include <linux/of_address.h>
#include "candidate.h"
#include "c4_ids.h"
static bool c4_defaults(struct device_node *np)
{
	return of_property_present(np, "assigned-clocks") ||
	       of_property_present(np, "assigned-clock-parents") ||
	       of_property_present(np, "assigned-clock-rates") ||
	       of_property_present(np, "assigned-clock-rates-u64");
}

static void c4_release_nodes(struct c4_nodes *n)
{
	of_node_put(n->top);
	of_node_put(n->infra);
	of_node_put(n->sleep);
	of_node_put(n->pd);
}

static void c4_get_nodes(struct c4_nodes *n)
{
	n->pd = of_find_node_by_path("/sleep@10006000/power-controller");
	n->sleep = of_find_node_by_path("/sleep@10006000");
	n->infra = of_find_node_by_path("/infracfg_ao@10001000");
	n->top = of_find_node_by_path("/topckgen@10000000");
}

static bool c4_one_u32(struct device_node *np, const char *key, u32 expected)
{
	u32 value;

	return of_property_count_u32_elems(np, key) == 1 &&
		!of_property_read_u32(np, key, &value) && value == expected;
}

static bool c4_syscon_window(struct device_node *np, const char *compatible, u32 base)
{
	struct resource r;
	u32 reg[4];

	return np && of_device_is_available(np) &&
		of_device_is_compatible(np, compatible) &&
		of_device_is_compatible(np, "syscon") &&
		!of_find_property(np, "clocks", NULL) &&
		!c4_defaults(np) &&
		!of_find_property(np, "power-domains", NULL) &&
		!of_find_property(np, "reg-io-width", NULL) &&
		!of_find_property(np, "big-endian", NULL) &&
		!of_find_property(np, "resets", NULL) &&
		of_property_count_u32_elems(np, "reg") == 4 &&
		!of_property_read_u32_array(np, "reg", reg, 4) &&
		!reg[0] && reg[1] == base && !reg[2] && reg[3] == 0x1000 &&
		!of_address_to_resource(np, 0, &r) &&
		r.start == base && resource_size(&r) == 0x1000;
}

static int c4_check(struct c4_nodes *n)
{
	struct device_node *np = n->pd, *ref;
	struct of_phandle_args spec;
	int len, ret;

	if (!np || !of_device_is_available(np) ||
	    !of_device_is_compatible(np, "keenplus,c4-mfg-pm"))
		return -ENODEV;
	if (!of_find_property(np, "keenplus,c4-enable-mfg-domains", &len) || len)
		return -EPERM;
	if (!c4_one_u32(np, "#power-domain-cells", 1) ||
	    of_find_property(np, "reg", NULL) ||
	    of_find_property(np, "power-domains", NULL) ||
	    c4_defaults(np) || of_property_present(np, "resets") ||
	    of_get_child_count(np) ||
	    !c4_syscon_window(n->sleep, "mediatek,sleep", 0x10006000) ||
	    !c4_syscon_window(n->infra, "mediatek,mt6765-infracfg", 0x10001000) ||
	    !c4_syscon_window(n->top, "mediatek,mt6765-topckgen", 0x10000000))
		return -EINVAL;
	/* A second enabled controller could own the same power domains. */
	for_each_compatible_node(ref, NULL, "keenplus,c4-mfg-pm") {
		if (ref != np && of_device_is_available(ref)) {
			of_node_put(ref);
			return -EINVAL;
		}
	}
	ref = of_get_parent(np);
	ret = ref == n->sleep ? 0 : -EINVAL;
	of_node_put(ref);
	if (ret || of_property_count_u32_elems(np, "mediatek,infracfg") != 1)
		return -EINVAL;
	ref = of_parse_phandle(np, "mediatek,infracfg", 0);
	ret = ref == n->infra ? 0 : -EINVAL;
	of_node_put(ref);
	if (ret || !c4_one_u32(n->top, "#clock-cells", 1) ||
	    of_property_count_u32_elems(np, "clocks") != 2 ||
	    of_property_count_strings(np, "clock-names") != 1 ||
	    of_property_match_string(np, "clock-names", "mfg_sel") ||
	    of_parse_phandle_with_args(np, "clocks", "#clock-cells", 0, &spec))
		return -EINVAL;
	ret = spec.np == n->top && spec.args_count == 1 && spec.args[0] == 100 ?
		0 : -EINVAL;
	of_node_put(spec.np);
	return ret;
}

#endif
