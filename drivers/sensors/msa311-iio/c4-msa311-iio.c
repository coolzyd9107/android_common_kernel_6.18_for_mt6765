// SPDX-License-Identifier: GPL-2.0-only
/* Keenplus C4 IIO direct reads. Register definitions are in c4-msa311-core.h. */
#include <linux/delay.h>
#include <linux/i2c.h>
#include <linux/iio/iio.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/pm_runtime.h>
#include <linux/regmap.h>

#include "c4-msa311-core.h"

#define C4_NODE "/i2c1@11008000/msa311@62"
#define C4_COMPAT "mediatek,gsensor_msa311"

static bool c4_board(struct i2c_client *cl)
{
	struct device_node *np = cl->dev.of_node, *expected;
	u32 addr, bus, direction, power_id, power_vol;
	bool ok;

	if (!of_device_is_compatible(of_root, "keenplus,c4") ||
	    !np || !cl->adapter || cl->adapter->nr != 1 ||
	    cl->addr != 0x62 || cl->flags || cl->irq)
		return false;
	expected = of_find_node_by_path(C4_NODE);
	ok = np == expected && of_device_is_available(np) &&
	     of_device_is_compatible(np, C4_COMPAT) &&
	     !of_property_read_u32(np, "reg", &addr) && addr == 0x62 &&
	     !of_property_read_u32(np, "i2c_num", &bus) && bus == 1 &&
	     !of_property_read_u32(np, "direction", &direction) && direction == 3 &&
	     !of_property_read_u32(np, "power_id", &power_id) && power_id == 0xffff &&
	     !of_property_read_u32(np, "power_vol", &power_vol) && !power_vol &&
	     !of_property_present(np, "vdd-supply") &&
	     !of_property_present(np, "interrupts") &&
	     !of_property_present(np, "interrupts-extended");
	of_node_put(expected);
	return ok;
}

static bool c4_writable(struct device *dev, unsigned int reg)
{
	return reg == MSA311_PWR_MODE_REG || reg == MSA311_ODR_REG;
}

static bool c4_readable(struct device *dev, unsigned int reg)
{
	return (reg >= MSA311_PARTID_REG && reg <= 0x07) ||
	       reg == MSA311_RANGE_REG || c4_writable(dev, reg);
}

static const struct regmap_config c4_map = {
	.reg_bits = 8,
	.val_bits = 8,
	.max_register = MSA311_PWR_MODE_REG,
	.cache_type = REGCACHE_NONE,
	.writeable_reg = c4_writable,
	.readable_reg = c4_readable,
};

#define C4_AXIS(axis, n) {						\
	.type = IIO_ACCEL, .modified = 1, .channel2 = IIO_MOD_##axis,	\
	.address = n, .scan_index = -1,					\
	.info_mask_separate = BIT(IIO_CHAN_INFO_RAW),			\
	.info_mask_shared_by_type = BIT(IIO_CHAN_INFO_SCALE) |		\
				    BIT(IIO_CHAN_INFO_SAMP_FREQ),	\
}

static const struct iio_chan_spec c4_channels[] = {
	C4_AXIS(X, 0),
	C4_AXIS(Y, 1),
	C4_AXIS(Z, 2),
};

static int c4_read_raw(struct iio_dev *indio, const struct iio_chan_spec *chan,
		       int *val, int *val2, long mask)
{
	struct c4_accel *a = iio_priv(indio);
	int err;

	if (mask == IIO_CHAN_INFO_SAMP_FREQ) {
		*val = 125;
		return IIO_VAL_INT;
	}
	if (mask != IIO_CHAN_INFO_RAW && mask != IIO_CHAN_INFO_SCALE)
		return -EINVAL;
	if (!iio_device_claim_direct(indio))
		return -EBUSY;
	err = pm_runtime_resume_and_get(a->dev);
	if (err < 0)
		goto out_release;
	if (mask == IIO_CHAN_INFO_RAW) {
		err = c4_read_axis(a, chan->address, val);
		if (!err)
			err = IIO_VAL_INT;
	} else {
		*val = 0;
		err = c4_read_scale(a, val2);
		if (!err)
			err = IIO_VAL_INT_PLUS_MICRO;
	}
	pm_runtime_put_autosuspend(a->dev);
out_release:
	iio_device_release_direct(indio);
	return err;
}

static const struct iio_info c4_info = {
	.read_raw = c4_read_raw,
};

static void c4_restore_action(void *data)
{
	struct c4_accel *a = data;
	int err = c4_restore(a);

	if (err)
		dev_warn(a->dev, "MSA311 state restore failed (%d)\n", err);
}

static int c4_probe(struct i2c_client *cl)
{
	struct device *dev = &cl->dev;
	struct iio_dev *indio;
	struct c4_accel *a;
	int err;

	if (!c4_board(cl))
		return -ENODEV;
	indio = devm_iio_device_alloc(dev, sizeof(*a));
	if (!indio)
		return -ENOMEM;
	a = iio_priv(indio);
	a->dev = dev;
	a->map = devm_regmap_init_i2c(cl, &c4_map);
	if (IS_ERR(a->map))
		return PTR_ERR(a->map);
	i2c_set_clientdata(cl, a);
	err = c4_snapshot(a);
	if (err)
		return dev_err_probe(dev, err, "MSA311 identity or state rejected\n");
	err = devm_add_action_or_reset(dev, c4_restore_action, a);
	if (err)
		return err;
	err = c4_start(a);
	if (err)
		return dev_err_probe(dev, err, "MSA311 start failed\n");
	err = pm_runtime_set_active(dev);
	if (err)
		return err;
	pm_runtime_get_noresume(dev);
	err = devm_pm_runtime_enable(dev);
	if (err) {
		pm_runtime_put_noidle(dev);
		return err;
	}
	pm_runtime_set_autosuspend_delay(dev, MSA311_AUTOSUSPEND_MS);
	pm_runtime_use_autosuspend(dev);

	indio->modes = INDIO_DIRECT_MODE;
	indio->name = "msa311-13";
	indio->channels = c4_channels;
	indio->num_channels = ARRAY_SIZE(c4_channels);
	indio->info = &c4_info;
	err = devm_iio_device_register(dev, indio);
	pm_runtime_put_autosuspend(dev);
	if (err)
		return dev_err_probe(dev, err, "MSA311 IIO registration failed\n");
	dev_info(dev, "MSA311 0x13 ready, IIO direct native axes, 125 Hz, autosuspend 2000 ms\n");
	return 0;
}

static int c4_suspend(struct device *dev)
{
	return c4_power(dev_get_drvdata(dev), MSA311_SUSPEND);
}

static int c4_resume(struct device *dev)
{
	return c4_start(dev_get_drvdata(dev));
}

static DEFINE_RUNTIME_DEV_PM_OPS(c4_pm, c4_suspend, c4_resume, NULL);

static const struct of_device_id c4_of[] = {
	{ .compatible = C4_COMPAT },
	{ }
};
MODULE_DEVICE_TABLE(of, c4_of);

static struct i2c_driver c4_driver = {
	.driver = {
		.name = "c4-msa311-iio",
		.of_match_table = c4_of,
		.pm = pm_ptr(&c4_pm),
	},
	.probe = c4_probe,
};
module_i2c_driver(c4_driver);

MODULE_DESCRIPTION("Keenplus C4 MSA311 IIO accelerometer");
MODULE_LICENSE("GPL");
