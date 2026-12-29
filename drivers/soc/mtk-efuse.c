// SPDX-License-Identifier: GPL-2.0-only
/*
 * KeenPlus C4 (MT6762 / MT6765) DevInfo / EFUSE NVMEM provider.
 *
 * On MT6765, raw EFUSE MMIO at 0x11c50000 is TrustZone/DevAPC-protected and
 * reads all zeros from Normal World. Preloader/LK exports the authenticated
 * 200-word EFUSE table via /chosen/atag,devinfo ([u32 count][u32 data[count]]).
 *
 * This driver binds "mediatek,devinfo" (/efuse@11c50000), reads the table from
 * /chosen/atag,devinfo (skipping the 4-byte count header so DT cell offsets
 * 0x1c, 0x78, 0x190, 0x1ac, 0x210 match stock word indices directly), and
 * registers a standard Linux NVMEM provider for thermal, gpufreq, and USB PHY.
 */
#include <linux/device.h>
#include <linux/io.h>
#include <linux/module.h>
#include <linux/nvmem-provider.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/slab.h>

struct c4_devinfo {
	void __iomem *base;
	resource_size_t mmio_size;
	const u8 *atag_data;
	size_t atag_size;
};

static int c4_devinfo_read(void *context, unsigned int offset,
			   void *val, size_t bytes)
{
	struct c4_devinfo *priv = context;

	if (priv->atag_data) {
		if (offset + bytes > priv->atag_size)
			return -EINVAL;
		memcpy(val, priv->atag_data + offset, bytes);
		return 0;
	}

	if (!priv->base || offset + bytes > priv->mmio_size)
		return -EINVAL;

	memcpy_fromio(val, priv->base + offset, bytes);
	return 0;
}

static int c4_devinfo_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct device_node *chosen;
	struct resource *res;
	struct c4_devinfo *priv;
	struct nvmem_config econfig = {};
	struct nvmem_device *nvmem;
	const void *prop;
	int prop_len = 0;

	priv = devm_kzalloc(dev, sizeof(*priv), GFP_KERNEL);
	if (!priv)
		return -ENOMEM;

	chosen = of_find_node_by_path("/chosen");
	if (chosen) {
		prop = of_get_property(chosen, "atag,devinfo", &prop_len);
		if (prop && prop_len > 4) {
			u32 count;

			memcpy(&count, prop, sizeof(count));
			if (count > 0 && (size_t)count * 4 <= (size_t)(prop_len - 4)) {
				u8 *copy = devm_kmemdup(dev, (const u8 *)prop + 4,
							(size_t)count * 4, GFP_KERNEL);
				if (!copy) {
					of_node_put(chosen);
					return -ENOMEM;
				}
				priv->atag_data = copy;
				priv->atag_size = (size_t)count * 4;
			}
		}
		of_node_put(chosen);
	}

	res = platform_get_resource(pdev, IORESOURCE_MEM, 0);
	if (!priv->atag_data) {
		priv->base = devm_ioremap_resource(dev, res);
		if (IS_ERR(priv->base))
			return PTR_ERR(priv->base);
		priv->mmio_size = resource_size(res);
	}

	econfig.stride = 1;
	econfig.word_size = 1;
	econfig.reg_read = c4_devinfo_read;
	econfig.size = priv->atag_data ? priv->atag_size : priv->mmio_size;
	econfig.priv = priv;
	econfig.dev = dev;
	econfig.add_legacy_fixed_of_cells = true;
	econfig.read_only = true;

	nvmem = devm_nvmem_register(dev, &econfig);
	if (IS_ERR(nvmem))
		return PTR_ERR(nvmem);

	dev_info(dev, "C4 devinfo NVMEM registered (%s, %zu bytes)\n",
		 priv->atag_data ? "atag,devinfo" : "mmio",
		 (size_t)econfig.size);
	return 0;
}

static const struct of_device_id c4_devinfo_of_match[] = {
	{ .compatible = "mediatek,devinfo" },
	{ .compatible = "mediatek,mt6765-efuse" },
	{ .compatible = "mediatek,efuse" },
	{ }
};
MODULE_DEVICE_TABLE(of, c4_devinfo_of_match);

static struct platform_driver c4_devinfo_driver = {
	.probe = c4_devinfo_probe,
	.driver = {
		.name = "mediatek,efuse",
		.of_match_table = c4_devinfo_of_match,
	},
};
module_platform_driver(c4_devinfo_driver);

MODULE_DESCRIPTION("KeenPlus C4 MT6762/MT6765 DevInfo/EFUSE NVMEM driver");
MODULE_LICENSE("GPL");
