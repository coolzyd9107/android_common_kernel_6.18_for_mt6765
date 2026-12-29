/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef C4_SENSORS_H
#define C4_SENSORS_H
#include <linux/thermal.h>
#include "telemetry.h"

struct c4_zone {
	struct thermal_zone_device *tz;
	int mc;
};

/* This is only called from the one conversion worker or before it starts.
 * RQST0 and RQST2 SET aliases independently trigger the known ADC inputs.
 */
static int c4_aux_read(struct regmap *map, int id)
{
	static const struct {
		unsigned int request, bit, result;
	} channels[] = {
		{ MT6357_AUXADC_RQST0_SET, 2, MT6357_AUXADC_ADC2 },
		{ MT6357_AUXADC_RQST0_SET, 4, MT6357_AUXADC_ADC4 },
		{ MT6357_AUXADC_RQST2_SET, 5, MT6357_AUXADC_ADC46 },
		{ MT6357_AUXADC_RQST2_SET, 6, MT6357_AUXADC_ADC47 },
	};
	unsigned int value;
	int ret;

	if (id < 0 || id >= ARRAY_SIZE(channels))
		return -EINVAL;
	ret = regmap_write(map, channels[id].request, BIT(channels[id].bit));
	if (ret)
		return ret;
	usleep_range(100, 300);
	ret = regmap_read_poll_timeout(map, channels[id].result,
					value, value & BIT(15), 100, 32000);
	return ret ? ret : (int)(value & 4095);
}

static bool c4_calibration(struct regmap *map, unsigned int *elr)
{
	unsigned int i, check;
	for (i = 0; i < 6; i++) {
		unsigned int reg = MT6357_AUXADC_DIG_3_ELR6 + 2 * i;
		if (regmap_read(map, reg, &elr[i]) ||
		    regmap_read(map, reg, &check) || check != elr[i])
			return false;
	}
	return !!(elr[0] & 0x100);
}

static int c4_zone_get(struct thermal_zone_device *tz, int *temp)
{
	struct c4_zone *z = thermal_zone_device_priv(tz);
	int mc = READ_ONCE(z->mc);
	if (mc == C4_TEMP_MISSING)
		return -EAGAIN;
	*temp = mc;
	return 0;
}

static const struct thermal_zone_device_ops c4_ops = {
	.get_temp = c4_zone_get,
};

static void c4_zone_stop(void *zone)
{
	thermal_zone_device_unregister(zone);
}

static void c4_zone_start(struct device *dev, struct c4_zone *z, const char *type)
{
	struct thermal_zone_device *tz;
	int ret;

	if (z->mc == C4_TEMP_MISSING)
		return;
	tz = thermal_zone_device_register_with_trips(type, NULL, 0,
						    z, &c4_ops, NULL, 0, 0);
	if (IS_ERR(tz)) {
		dev_warn(dev, "C4 %s register: %ld\n", type, PTR_ERR(tz));
		return;
	}
	ret = thermal_zone_device_enable(tz);
	if (ret)
		thermal_zone_device_unregister(tz);
	else
		ret = devm_add_action_or_reset(dev, c4_zone_stop, tz);
	if (ret)
		dev_warn(dev, "C4 %s startup: %d\n", type, ret);
	else
		z->tz = tz;
}
#endif
