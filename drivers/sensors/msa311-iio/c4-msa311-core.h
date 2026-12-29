// SPDX-License-Identifier: GPL-2.0-only
/*
 * MSA311 definitions and conversions follow ACK drivers/iio/accel/msa311.c
 * Copyright (c) 2022, SberDevices. All Rights Reserved.
 * Original author Dmitry Rokosov <ddrokosov@sberdevices.ru>.
 *
 * C4 direct-mode subset. No reset, regulator, clock, IRQ, range, offset,
 * axis-swap, calibration, OTP or arbitrary register access.
 */
#ifndef C4_MSA311_CORE_H
#define C4_MSA311_CORE_H

#define MSA311_PARTID_REG    0x01
#define MSA311_WHO_AM_I      0x13
#define MSA311_ACC_X_REG     0x02
#define MSA311_RANGE_REG     0x0f
#define MSA311_ODR_REG       0x10
#define MSA311_PWR_MODE_REG  0x11

#define MSA311_AXES_DISABLE  GENMASK(7, 5)
#define MSA311_ODR_MASK      GENMASK(3, 0)
#define MSA311_ODR_125_HZ    7
#define MSA311_CONFIG_MASK   (MSA311_AXES_DISABLE | MSA311_ODR_MASK)
#define MSA311_MODE_MASK     GENMASK(7, 6)
#define MSA311_NORMAL        0
#define MSA311_UNKNOWN       BIT(7)
#define MSA311_SUSPEND       GENMASK(7, 6)
#define MSA311_AUTOSUSPEND_MS 2000

struct c4_accel {
	struct regmap *map;
	struct device *dev;
	unsigned int old_odr;
	unsigned int old_mode;
	bool identity_lost;
};

static int c4_part_id(struct c4_accel *a)
{
	unsigned int id;
	int err;

	if (a->identity_lost)
		return -ENODEV;
	err = regmap_read(a->map, MSA311_PARTID_REG, &id);
	if (err)
		return err;
	if (id != MSA311_WHO_AM_I) {
		a->identity_lost = true;
		return -ENODEV;
	}
	return 0;
}

static int c4_snapshot(struct c4_accel *a)
{
	int err;

	err = c4_part_id(a);
	if (err)
		return err;
	err = regmap_read(a->map, MSA311_PWR_MODE_REG, &a->old_mode);
	if (err)
		return err;
	if ((a->old_mode & MSA311_MODE_MASK) == MSA311_UNKNOWN)
		return -EINVAL;
	return regmap_read(a->map, MSA311_ODR_REG, &a->old_odr);
}

static int c4_power(struct c4_accel *a, unsigned int mode)
{
	unsigned int readback;
	int err;

	err = c4_part_id(a);
	if (err)
		return err;
	err = regmap_update_bits(a->map, MSA311_PWR_MODE_REG,
				 MSA311_MODE_MASK, mode);
	if (err)
		return err;
	err = regmap_read(a->map, MSA311_PWR_MODE_REG, &readback);
	if (err)
		return err;
	return (readback & MSA311_MODE_MASK) == mode ? 0 : -EIO;
}

static int c4_config(struct c4_accel *a, unsigned int odr)
{
	unsigned int readback;
	int err;

	err = c4_part_id(a);
	if (err)
		return err;
	err = regmap_update_bits(a->map, MSA311_ODR_REG,
				 MSA311_CONFIG_MASK, odr);
	if (err)
		return err;
	err = regmap_read(a->map, MSA311_ODR_REG, &readback);
	if (err)
		return err;
	return (readback & MSA311_CONFIG_MASK) == odr ? 0 : -EIO;
}

static int c4_start(struct c4_accel *a)
{
	int err;

	err = c4_power(a, MSA311_NORMAL);
	if (err)
		return err;
	err = c4_config(a, MSA311_ODR_125_HZ);
	if (err) {
		c4_power(a, MSA311_SUSPEND);
		return err;
	}
	/* One full sample at 125 Hz, including the first read after resume. */
	usleep_range(8000, 10000);
	return 0;
}

/* Called after IIO unregister and runtime PM disable, also on probe failure. */
static int c4_restore(struct c4_accel *a)
{
	unsigned int odr;
	int err, power;

	err = c4_part_id(a);
	if (err)
		return err;
	err = regmap_read(a->map, MSA311_ODR_REG, &odr);
	/* Like ACK, change ODR only while the chip is in normal mode. */
	if (!err && ((odr ^ a->old_odr) & MSA311_CONFIG_MASK)) {
		err = c4_power(a, MSA311_NORMAL);
		if (!err)
			err = c4_config(a, a->old_odr & MSA311_CONFIG_MASK);
	}
	power = c4_power(a, a->old_mode & MSA311_MODE_MASK);
	return err ? err : power;
}

static int c4_read_axis(struct c4_accel *a, unsigned int axis, int *val)
{
	__le16 raw;
	int err;

	if (axis > 2)
		return -EINVAL;
	err = regmap_bulk_read(a->map, MSA311_ACC_X_REG + 2 * axis, &raw,
			       sizeof(raw));
	if (err)
		return err;
	*val = sign_extend32(le16_to_cpu(raw) >> 4, 11);
	return 0;
}

static int c4_read_scale(struct c4_accel *a, int *micro)
{
	/* ACK msa311_fs_table. Keep the current range, never write it. */
	static const int scale[] = { 9580, 19160, 38320, 76641 };
	unsigned int fs;
	int err;

	err = regmap_read(a->map, MSA311_RANGE_REG, &fs);
	if (err)
		return err;
	*micro = scale[fs & GENMASK(1, 0)];
	return 0;
}
#endif
