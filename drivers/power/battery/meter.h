/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef C4_METER_H
#define C4_METER_H
#include <linux/mfd/mt6357/registers.h>
#include <linux/mfd/mt6397/core.h>
#include <linux/regmap.h>
#include <linux/delay.h>

struct c4_sample {
	int uv, temp, percent, vbus_uv, status;
	bool present, plugged;
};

/* C4 MT6357 AP results are 15-bit on channels 1 and 12-bit on 3.
 * Request only the selected conversion. Never reset the ADC or the PMIC.
 */
static int c4_adc(struct regmap *map, unsigned int ch)
{
	unsigned int reg, v, avg, mask;
	int ret;

	switch (ch) {
	case 1: reg = MT6357_AUXADC_ADC27; break;
	case 3: reg = MT6357_AUXADC_ADC3; break;
	default: return -EINVAL;
	}
	avg = ch == 3 ? 80 : 1280;
	mask = ch == 3 ? 4095 : 32767;
	ret = regmap_write(map, MT6357_AUXADC_RQST0, BIT(ch));
	if (ret)
		return ret;
	usleep_range(avg, avg + 200);
	ret = regmap_read_poll_timeout(map, reg, v, v & BIT(15), 100, 32000);
	if (ret)
		return ret;
	return v & mask;
}

#endif
