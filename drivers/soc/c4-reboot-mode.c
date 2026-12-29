// SPDX-License-Identifier: GPL-2.0-only
/* C4 reboot-mode bridge for GKI kernels without CONFIG_REBOOT_MODE. */
#include <linux/device.h>
#include <linux/init.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_device.h>
#include <linux/platform_device.h>
#include <linux/reboot.h>
#include <linux/regmap.h>
#include <linux/mfd/syscon.h>

struct c4_reboot_mode {
	struct notifier_block notifier;
	struct regmap *map;
	u32 offset;
	u32 mask;
};

static int c4_reboot_notify(struct notifier_block *nb, unsigned long action,
				void *data)
{
	struct c4_reboot_mode *mode = container_of(nb, struct c4_reboot_mode,
				notifier);
	const char *cmd = data;
	u32 magic;
	int ret;

	if (action != SYS_RESTART || !cmd)
		return NOTIFY_DONE;
	if (!strcmp(cmd, "recovery"))
		magic = 0x02;
	else if (!strcmp(cmd, "bootloader") || !strcmp(cmd, "fastboot"))
		magic = 0x03;
	else
		return NOTIFY_DONE;

	ret = regmap_update_bits(mode->map, mode->offset, mode->mask, magic);
	if (ret)
		pr_err("c4-reboot-mode: write %s failed: %d\n", cmd, ret);
	else
		pr_info("c4-reboot-mode: selected %s mode %#x\n", cmd, magic);
	return NOTIFY_DONE;
}

static int c4_reboot_probe(struct platform_device *pdev)
{
	struct c4_reboot_mode *mode;
	struct device_node *parent = pdev->dev.parent ? pdev->dev.parent->of_node : NULL;
	int ret;

	if (!parent || !of_device_is_compatible(parent, "mediatek,mt6765-wdt"))
		return -ENODEV;
	mode = devm_kzalloc(&pdev->dev, sizeof(*mode), GFP_KERNEL);
	if (!mode)
		return -ENOMEM;
	mode->map = syscon_node_to_regmap(parent);
	if (IS_ERR(mode->map))
		return PTR_ERR(mode->map);
	if (of_property_read_u32(pdev->dev.of_node, "offset", &mode->offset))
		return -EINVAL;
	if (of_property_read_u32(pdev->dev.of_node, "mask", &mode->mask))
		mode->mask = 0xffffffff;
	mode->notifier.notifier_call = c4_reboot_notify;
	mode->notifier.priority = 200;
	ret = register_reboot_notifier(&mode->notifier);
	if (ret)
		return ret;
	platform_set_drvdata(pdev, mode);
	dev_info(&pdev->dev, "registered offset %#x mask %#x\n", mode->offset,
		 mode->mask);
	return 0;
}

static void c4_reboot_remove(struct platform_device *pdev)
{
	struct c4_reboot_mode *mode = platform_get_drvdata(pdev);

	unregister_reboot_notifier(&mode->notifier);
}

static const struct of_device_id c4_reboot_of_match[] = {
	{ .compatible = "syscon-reboot-mode" },
	{}
};
MODULE_DEVICE_TABLE(of, c4_reboot_of_match);

static struct platform_driver c4_reboot_driver = {
	.probe = c4_reboot_probe,
	.remove = c4_reboot_remove,
	.driver = {
		.name = "c4-reboot-mode",
		.of_match_table = c4_reboot_of_match,
	},
};
module_platform_driver(c4_reboot_driver);

MODULE_DESCRIPTION("KeenPlus C4 reboot mode bridge");
MODULE_LICENSE("GPL");
