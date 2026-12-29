// SPDX-License-Identifier: GPL-2.0-only
/* C4 board NTC. One processed IIO voltage channel, no register or trip writes. */
#include <linux/module.h>
#include <linux/platform_device.h>
#include <linux/iio/consumer.h>
#include <linux/of.h>
#include <linux/thermal.h>
#include "ntc.h"

static int c4_ntc_get(struct thermal_zone_device *tz, int *mc)
{
	struct iio_channel *sensor = thermal_zone_device_priv(tz);
	int mv, ret = iio_read_channel_processed(sensor, &mv);

	return ret < 0 ? ret : c4_convert_mv(mv, mc);
}

static const struct thermal_zone_device_ops ntc_ops = {
	.get_temp = c4_ntc_get,
};

static void c4_drop_ntc(void *data)
{
	thermal_zone_device_unregister(data);
}

static int c4_ntc_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct device_node *np = dev->of_node;
	struct of_phandle_args a;
	struct thermal_zone_device *tz;
	struct iio_channel *sensor;
	int ret, mv, mc;
	bool valid;

	if (!of_machine_is_compatible("keenplus,c4") || !np ||
	    !of_node_name_eq(np, "thermal-sensor1") ||
	    of_property_match_string(np, "io-channel-names", "thermistor-ch0") != 0)
		return -ENODEV;
	ret = of_parse_phandle_with_args(np, "io-channels", "#io-channel-cells", 0, &a);
	if (ret)
		return ret;
	valid = a.args_count == 1 && !a.args[0] &&
		of_device_is_compatible(a.np, "mediatek,mt6765-auxadc");
	of_node_put(a.np);
	if (!valid)
		return -EINVAL;
	sensor = devm_iio_channel_get(dev, "thermistor-ch0");
	if (IS_ERR(sensor))
		return dev_err_probe(dev, PTR_ERR(sensor), "C4 NTC IIO unavailable\n");
	ret = iio_read_channel_processed(sensor, &mv);
	if (ret < 0)
		return ret;
	ret = c4_convert_mv(mv, &mc);
	if (ret)
		return ret;
	tz = thermal_zone_device_register_with_trips("mtktsAP", NULL, 0, sensor,
						    &ntc_ops, NULL, 0, 0);
	if (IS_ERR(tz))
		return PTR_ERR(tz);
	ret = devm_add_action_or_reset(dev, c4_drop_ntc, tz);
	if (ret)
		return ret;
	ret = thermal_zone_device_enable(tz);
	if (!ret)
		dev_notice(dev, "C4 board NTC mV=%d mC=%d\n", mv, mc);
	return ret;
}

static const struct of_device_id board_match[] = {
	{ .compatible = "mediatek,mtboard-thermistor1" }, {}
};

static struct platform_driver c4_board_ntc = {
	.probe = c4_ntc_probe,
	.driver = { .name = "c4-board-ntc", .of_match_table = board_match },
};
module_platform_driver(c4_board_ntc);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("C4 mtktsAP board thermistor via AUXADC0");
