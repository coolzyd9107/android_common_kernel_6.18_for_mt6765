// SPDX-License-Identifier: GPL-2.0-only
/*
 * KeenPlus C4 MT6357 LDO-VIBR platform LED/transient vibrator driver.
 *
 * Binds to /regulator_vibrator ("regulator-vibrator") and registers
 * /sys/devices/platform/regulator_vibrator/leds/vibrator with default
 * trigger "transient", matching Android vibrator HAL + init.rc + SELinux.
 */
#include <linux/leds.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/regulator/consumer.h>

#define C4_VIB_DEFAULT_UV	2800000U

struct c4_vibrator {
	struct led_classdev cdev;
	struct regulator *vib;
	struct mutex lock;
	bool enabled;
	enum led_brightness level;
};

static int c4_vibrator_apply(struct c4_vibrator *ctx, bool on)
{
	int ret = 0;

	mutex_lock(&ctx->lock);
	if (on && !ctx->enabled) {
		ret = regulator_enable(ctx->vib);
		if (!ret)
			ctx->enabled = true;
	} else if (!on && ctx->enabled) {
		ret = regulator_disable(ctx->vib);
		if (!ret)
			ctx->enabled = false;
	}
	mutex_unlock(&ctx->lock);
	return ret;
}

static int c4_vibrator_set_blocking(struct led_classdev *cdev,
				    enum led_brightness value)
{
	struct c4_vibrator *ctx = container_of(cdev, struct c4_vibrator, cdev);
	int ret;

	ret = c4_vibrator_apply(ctx, value != LED_OFF);
	if (!ret)
		ctx->level = value;
	return ret;
}

static enum led_brightness c4_vibrator_get(struct led_classdev *cdev)
{
	struct c4_vibrator *ctx = container_of(cdev, struct c4_vibrator, cdev);

	return ctx->enabled ? ctx->level : LED_OFF;
}

static int c4_vibrator_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct c4_vibrator *ctx;
	u32 min_uv = C4_VIB_DEFAULT_UV;
	u32 max_uv = C4_VIB_DEFAULT_UV;
	u32 target_uv;
	int ret;

	ctx = devm_kzalloc(dev, sizeof(*ctx), GFP_KERNEL);
	if (!ctx)
		return -ENOMEM;

	mutex_init(&ctx->lock);
	ctx->vib = devm_regulator_get(dev, "vib");
	if (IS_ERR(ctx->vib))
		return dev_err_probe(dev, PTR_ERR(ctx->vib), "get vib regulator\n");

	of_property_read_u32(dev->of_node, "min-volt", &min_uv);
	of_property_read_u32(dev->of_node, "max-volt", &max_uv);
	if (max_uv < min_uv)
		max_uv = min_uv;
	target_uv = clamp_t(u32, C4_VIB_DEFAULT_UV, min_uv, max_uv);

	ret = regulator_set_voltage(ctx->vib, target_uv, max_uv);
	if (ret && ret != -ENOTSUPP)
		dev_warn(dev, "set vib voltage (%u..%u uV) returned %d\n",
			 target_uv, max_uv, ret);

	ctx->cdev.name = "vibrator";
	ctx->cdev.max_brightness = LED_FULL;
	ctx->cdev.default_trigger = "transient";
	ctx->cdev.brightness_set_blocking = c4_vibrator_set_blocking;
	ctx->cdev.brightness_get = c4_vibrator_get;

	platform_set_drvdata(pdev, ctx);

	ret = devm_led_classdev_register(dev, &ctx->cdev);
	if (ret)
		return dev_err_probe(dev, ret, "register vibrator led\n");

	dev_info(dev, "C4 regulator-vibrator registered (%u uV)\n", target_uv);
	return 0;
}

static void c4_vibrator_remove(struct platform_device *pdev)
{
	struct c4_vibrator *ctx = platform_get_drvdata(pdev);

	if (ctx)
		c4_vibrator_apply(ctx, false);
}

static void c4_vibrator_shutdown(struct platform_device *pdev)
{
	struct c4_vibrator *ctx = platform_get_drvdata(pdev);

	if (ctx)
		c4_vibrator_apply(ctx, false);
}

static const struct of_device_id c4_vibrator_of_match[] = {
	{ .compatible = "regulator-vibrator" },
	{ }
};
MODULE_DEVICE_TABLE(of, c4_vibrator_of_match);

static struct platform_driver c4_vibrator_driver = {
	.probe = c4_vibrator_probe,
	.remove = c4_vibrator_remove,
	.shutdown = c4_vibrator_shutdown,
	.driver = {
		.name = "c4-vibrator",
		.of_match_table = c4_vibrator_of_match,
	},
};
module_platform_driver(c4_vibrator_driver);

MODULE_DESCRIPTION("KeenPlus C4 MT6357 regulator-vibrator LED driver");
MODULE_LICENSE("GPL");
