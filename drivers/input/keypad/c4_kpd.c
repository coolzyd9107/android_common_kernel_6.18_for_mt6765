// SPDX-License-Identifier: GPL-2.0-only
/* C4 keypad. Use only the five factory matrix keys in normal mode. */
#include <linux/clk.h>
#include <linux/input.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/pm_wakeup.h>
#include "matrix.h"

struct c4_kpd {
	void __iomem *base;
	struct input_dev *input;
	struct wakeup_source *ws;
	u16 last[C4_KP_WORDS];
};

static irqreturn_t c4_kpd_irq(int irq, void *data)
{
	struct c4_kpd *k = data;
	u16 now[C4_KP_WORDS];
	unsigned int i;

	for (i = 0; i < C4_KP_WORDS; i++)
		now[i] = readw(k->base + 4 + 4 * i);
	__pm_wakeup_event(k->ws, 500);
	c4_kpd_scan(k->input, k->last, now);
	return IRQ_HANDLED;
}

static void c4_kpd_free_ws(void *ptr)
{
	wakeup_source_unregister(ptr);
}

static int c4_kpd_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct device_node *np = dev->of_node;
	struct resource *res;
	struct c4_kpd *k;
	struct clk *clk;
	u32 count, debounce, mode, codes[C4_KP_BITS], irqspec[3];
	int irq, ret;
	unsigned int i;

	res = platform_get_resource(pdev, IORESOURCE_MEM, 0);
	if (!res || res->start != 0x10010000 || resource_size(res) != 0x1000 ||
	    of_property_read_u32(np, "mediatek,kpd-hw-map-num", &count) ||
	    count != C4_KP_BITS ||
	    of_property_read_u32(np, "mediatek,kpd-use-extend-type", &mode) || mode ||
	    of_property_read_u32(np, "mediatek,kpd-key-debounce", &debounce) ||
	    debounce != 0x400 ||
	    of_property_read_u32_array(np, "interrupts", irqspec, 3) ||
	    irqspec[0] || irqspec[1] != 180 || irqspec[2] != IRQ_TYPE_EDGE_FALLING ||
	    of_property_read_variable_u32_array(np, "mediatek,kpd-hw-init-map",
						codes, count, count) != count ||
	    memcmp(codes, stock_map, sizeof(codes)))
		return dev_err_probe(dev, -EINVAL, "C4KPD unexpected factory binding\n");

	k = devm_kzalloc(dev, sizeof(*k), GFP_KERNEL);
	if (!k)
		return -ENOMEM;
	clk = devm_clk_get_enabled(dev, "kpd");
	if (IS_ERR(clk))
		return dev_err_probe(dev, PTR_ERR(clk), "C4KPD clock\n");
	k->base = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(k->base))
		return dev_err_probe(dev, PTR_ERR(k->base), "C4KPD map\n");
	irq = platform_get_irq(pdev, 0);
	if (irq < 0)
		return irq;
	k->input = devm_input_allocate_device(dev);
	if (!k->input)
		return -ENOMEM;
	k->input->name = "mtk-kpd";
	k->input->id.bustype = BUS_HOST;
	for (i = 0; i < C4_KP_BITS; i++)
		if (android_map[i])
			input_set_capability(k->input, EV_KEY, android_map[i]);
	memset(k->last, 0xff, sizeof(k->last));
	k->ws = wakeup_source_register(dev, "c4-matrix");
	if (!k->ws)
		return -ENOMEM;
	ret = devm_add_action_or_reset(dev, c4_kpd_free_ws, k->ws);
	if (ret)
		return ret;
	ret = input_register_device(k->input);
	if (ret)
		return ret;
	/* Match the OEM debounce write. Leave the matrix selection alone. */
	writew(debounce, k->base + 0x18);
	ret = devm_request_threaded_irq(dev, irq, NULL, c4_kpd_irq,
					IRQF_ONESHOT, "mtk-kpd", k);
	if (ret)
		return dev_err_probe(dev, ret, "C4KPD irq\n");
	dev_notice(dev, "C4KPD five keys ready irq=%d\n", irq);
	return 0;
}
static const struct of_device_id c4_kpd_match[] = {
	{ .compatible = "mediatek,kp" }, {}
};
static struct platform_driver c4_kpd_driver = {
	.driver = { .name = "mtk-kpd", .of_match_table = c4_kpd_match,
		    .suppress_bind_attrs = true },
	.probe = c4_kpd_probe,
};
static int __init c4_kpd_init(void)
{
	if (!of_device_is_compatible(of_root, "keenplus,c4")) {
		pr_notice("C4KPD non-C4 skipped\n");
		return 0;
	}
	return platform_driver_register(&c4_kpd_driver);
}
static void __exit c4_kpd_exit(void)
{
	if (of_device_is_compatible(of_root, "keenplus,c4"))
		platform_driver_unregister(&c4_kpd_driver);
}
module_init(c4_kpd_init);
module_exit(c4_kpd_exit);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("KeenPlus C4 media keypad");
