/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef C4_XO_SAMPLE_H
#define C4_XO_SAMPLE_H
#include <linux/io.h>
#include <linux/module.h>
#include <linux/platform_device.h>
#include <linux/of_address.h>
#include <linux/of_platform.h>
#include "policy.h"
#ifndef C4_WRAP_ONLY
#include <linux/mfd/mt6357/registers.h>
#include <linux/regmap.h>
static_assert(C4_SRCLKEN == MT6357_TOP_SPI_CON1);
static_assert(C4_CW00 == MT6357_DCXO_CW00);
static_assert(C4_CW00 + 2 == MT6357_DCXO_CW00_SET);
static_assert(C4_CW00 + 4 == MT6357_DCXO_CW00_CLR);
#endif

#define C4_WRAP "/pwrap@1000d000"
#define C4_PMIC C4_WRAP "/main_pmic"
static bool c4_match(struct device_node *np, const char *key, const u32 *want, int n)
{
	u32 val[14];

	return n <= 14 && of_property_count_u32_elems(np, key) == n &&
		!of_property_read_u32_array(np, key, val, n) &&
		!memcmp(val, want, n * sizeof(*want));
}
#define C4_MATCH(np, prop, ...) c4_match(np, prop, (const u32[]){__VA_ARGS__}, \
		sizeof((u32[]){__VA_ARGS__}) / sizeof(u32))

static bool c4_dt(struct device_node *wrap, struct resource *r)
{
	struct device_node *pmic = of_find_node_by_path(C4_PMIC);
	struct device_node *ctrl = of_find_node_by_path(C4_PMIC "/clock_buffer_ctrl");
	struct device_node *cfg = of_find_node_by_path("/pmic_clock_buffer_ctrl");
	bool ok;

	ok = of_machine_is_compatible("keenplus,c4") && wrap && pmic && ctrl && cfg &&
		of_device_is_available(wrap) && of_device_is_available(pmic) &&
		of_device_is_available(ctrl) && of_device_is_available(cfg) &&
		of_device_is_compatible(wrap, "mediatek,mt6765-pwrap") &&
		of_device_is_compatible(pmic, "mediatek,mt6357") &&
		of_device_is_compatible(ctrl, "mediatek,clock_buffer") &&
		of_device_is_compatible(cfg, "mediatek,pmic_clock_buffer") &&
		!of_address_to_resource(wrap, 0, r) && r->start == 0x1000d000 &&
		resource_size(r) == 0x1000 && wrap->phandle &&
		C4_MATCH(cfg, "pwrap", wrap->phandle) &&
		C4_MATCH(cfg, "mediatek,clkbuf-quantity", 7) &&
		C4_MATCH(cfg, "mediatek,clkbuf-config", 2, 1, 1, 2, 0, 0, 0) &&
		C4_MATCH(cfg, "pwrap-dcxo-en", 0x188, 0, 0x188, 1, 0x188, 0) &&
		C4_MATCH(cfg, "pwrap-dcxo-cfg", 0x18c, 0x19c) &&
		C4_MATCH(ctrl, "pmic-dcxo-cw", C4_CW00) &&
		C4_MATCH(ctrl, "pmic-srclkeni3", C4_SRCLKEN, 0) &&
		C4_MATCH(ctrl, "pmic-xo-mode", 0x788, 0, 0x788, 3, 0x788, 6,
			 0x788, 9, 0xffff, 0xffff, 0x7a2, 8, 0x7a2, 11) &&
		C4_MATCH(ctrl, "pmic-xo-en", 0x788, 2, 0x788, 5, 0x788, 8,
			 0x788, 11, 0xffff, 0xffff, 0x7a2, 10, 0x7a2, 13);
	of_node_put(cfg);
	of_node_put(ctrl);
	of_node_put(pmic);
	return ok;
}

/* Use fixed passive MMIO registers only. No syscon creation or clock lookup. */
static void c4_wrap_read(struct c4_snapshot *s, void __iomem *p)
{
	s->en = readl(p + C4_WRAP_EN);
	s->adr0 = readl(p + 0x18c);
	s->data0 = readl(p + 0x190);
	s->adr1 = readl(p + 0x194);
	s->data1 = readl(p + 0x198);
}

static int c4_read_pair(struct c4_snapshot *a, struct c4_snapshot *b)
{
	struct device_node *wrap = of_find_node_by_path(C4_WRAP);
	struct platform_device *pdev;
	struct resource r;
	void __iomem *p;
#ifndef C4_WRAP_ONLY
	struct regmap *map;
#endif
	int ret = -ENODEV;

	if (!c4_dt(wrap, &r))
		goto node;
	pdev = of_find_device_by_node(wrap);
	if (!pdev)
		goto node;
	ret = -EBUSY;
	if (!device_trylock(&pdev->dev))
		goto put;
	ret = -ENODEV;
	if (!device_is_bound(&pdev->dev) || !dev_get_drvdata(&pdev->dev))
		goto unlock;
#ifndef C4_WRAP_ONLY
	/* This driver owns the 16-bit PMIC regmap. A PMIC read uses its
	 * normal WACS command/acknowledgement transport, unlike MMIO-only.
	 */
	map = dev_get_regmap(&pdev->dev, NULL);
	if (IS_ERR_OR_NULL(map) || regmap_get_val_bytes(map) != 2 ||
	    regmap_get_reg_stride(map) != 2)
		goto unlock;
#endif
	p = ioremap(r.start, resource_size(&r));
	if (!p) {
		ret = -ENOMEM;
		goto unlock;
	}
	ret = 0;
	c4_wrap_read(a, p);
#ifndef C4_WRAP_ONLY
	ret = regmap_read(map, C4_CW00, &a->cw);
	if (!ret)
		ret = regmap_read(map, C4_SRCLKEN, &a->srclken);
	if (!ret)
		ret = regmap_read(map, C4_SRCLKEN, &b->srclken);
	if (!ret)
		ret = regmap_read(map, C4_CW00, &b->cw);
#endif
	c4_wrap_read(b, p);
	iounmap(p);
unlock:
	device_unlock(&pdev->dev);
put:
	put_device(&pdev->dev);
node:
	of_node_put(wrap);
	return ret;
}

static void c4_report(const struct c4_snapshot *a, const struct c4_snapshot *b)
{
	pr_info("C4 XO_WCN wrap=%#x conn=%u adr0=%#x data0=%#x adr1=%#x data1=%#x pair=%s stable=%u\n",
		a->en, !!(a->en & C4_WRAP_CONN), a->adr0, a->data0, a->adr1,
		a->data1, c4_pair(a), c4_wrap_same(a, b));
#ifndef C4_WRAP_ONLY
	pr_info("C4 XO_WCN srclken_conn=%u/%u (PMIC TOP_SPI_CON1[0])\n",
		a->srclken & 1, b->srclken & 1);
	pr_info("C4 XO_WCN CW00=%#x/%#x mode=%s EN_M=%u stable=%u\n", a->cw, b->cw,
		c4_mode(a->cw), !!(a->cw & C4_EN_M), !((a->cw ^ b->cw) & C4_WCN_MASK));
#endif
}
#endif
