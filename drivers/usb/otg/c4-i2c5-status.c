// SPDX-License-Identifier: GPL-2.0-only
/*
 * C4 MT6370 telemetry bridge backed by standard MT6370 MFD regmap on I2C5.
 * Preserves the exact c4_mt6370_* ABI expected by c4_battery.ko without
 * claiming I2C5 exclusively, allowing tcpci_mt6370, mt6370-charger, and
 * leds-mt6370-flash to coexist on the standard i2c-mt65xx bus.
 */
#include <linux/device.h>
#include <linux/i2c.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/regmap.h>
#include <linux/timekeeping.h>

#include "c4-mt6370.h"

#define C4_CACHE_NS		(30ULL * NSEC_PER_SEC)
#define MT6370_PMU_DEV_INFO	0x100
#define MT6370_PMU_CHG_CTRL1	0x111
#define MT6370_PMU_CHG_CTRL2	0x112
#define MT6370_PMU_CHG_CTRL3	0x113
#define MT6370_PMU_CHG_CTRL4	0x114
#define MT6370_PMU_CHG_CTRL6	0x116
#define MT6370_PMU_CHG_CTRL7	0x117
#define MT6370_PMU_CHG_CTRL9	0x119
#define MT6370_PMU_CHG_STAT	0x14A

struct c4_settings {
	u32 cv_uv, mivr_uv, ichg_ua, ieoc_ua;
};

static DEFINE_MUTEX(c4_lock);
static bool c4_cached;
static u64 c4_stamp;
static u8 c4_phase;
static bool c4_vbat_high;
static u32 c4_input_ua;
static struct c4_settings c4_cfg;

static void c4_invalidate_locked(void)
{
	c4_cached = false;
	c4_phase = 0;
	c4_vbat_high = false;
	c4_input_ua = 0;
	c4_cfg = (struct c4_settings){};
}

static bool c4_cache_fresh_locked(void)
{
	u64 now;

	if (!c4_cached)
		return false;
	now = ktime_get_boottime_ns();
	if (now < c4_stamp || now - c4_stamp >= C4_CACHE_NS)
		return false;
	return true;
}

static struct i2c_client *c4_find_pmu_client(void)
{
	struct device_node *np;
	struct i2c_client *cl;

	np = of_find_node_by_path("/i2c5@11016000/subpmic_pmu@34");
	if (!np)
		return NULL;
	cl = i2c_find_device_by_fwnode(of_fwnode_handle(np));
	of_node_put(np);
	return cl;
}

static bool c4_decode_settings(const u8 *r, struct c4_settings *out)
{
	u8 cv = (r[0] >> 1) & 0x7f;
	u8 mivr = (r[1] >> 1) & 0x7f;
	u8 ichg = (r[2] >> 2) & 0x3f;
	u8 ieoc = (r[3] >> 4) & 0x0f;
	u32 ichg_ua;

	if (cv > 0x51 || mivr > 0x5f || ichg > 0x31)
		return false;
	ichg_ua = ichg < 8 ? 500000U + (ichg > 4 ? (ichg - 4) * 100000U : 0U)
			   : 900000U + (ichg - 8) * 100000U;
	if (ichg_ua < 500000U || ichg_ua > 5000000U)
		return false;
	out->cv_uv = 3900000U + cv * 10000U;
	out->mivr_uv = 3900000U + mivr * 100000U;
	out->ichg_ua = ichg_ua;
	out->ieoc_ua = 100000U + ieoc * 50000U;
	return true;
}

static int c4_refresh_locked(void)
{
	struct i2c_client *cl;
	struct regmap *rmap;
	unsigned int info = 0, ctrl1 = 0, stat = 0, ctrl2 = 0, ctrl3 = 0;
	unsigned int v4 = 0, v6 = 0, v7 = 0, v9 = 0;
	u8 venid;
	int rc;

	cl = c4_find_pmu_client();
	if (!cl)
		return -ENODEV;

	rmap = dev_get_regmap(&cl->dev, NULL);
	if (!rmap) {
		put_device(&cl->dev);
		return -EPROBE_DEFER;
	}

	rc = regmap_read(rmap, MT6370_PMU_DEV_INFO, &info);
	if (rc)
		goto out_put;
	venid = (info >> 4) & 0xf;
	if (venid != 0x8 && venid != 0xa && venid != 0xe &&
	    venid != 0xf && venid != 0x9 && venid != 0xb) {
		rc = -ENODEV;
		goto out_put;
	}

	rc = regmap_read(rmap, MT6370_PMU_CHG_CTRL1, &ctrl1);
	if (rc)
		goto out_put;
	rc = regmap_read(rmap, MT6370_PMU_CHG_STAT, &stat);
	if (rc)
		goto out_put;
	if ((ctrl1 & BIT(0)) || (stat & BIT(3))) {
		/* OTG boost active: do not report as battery charging phase. */
		rc = -ENODATA;
		goto out_put;
	}

	c4_phase = (stat >> 6) & 3;
	c4_vbat_high = !!(stat & BIT(5));
	c4_input_ua = 0;
	c4_cfg = (struct c4_settings){};

	if (regmap_read(rmap, MT6370_PMU_CHG_CTRL2, &ctrl2) == 0 &&
	    regmap_read(rmap, MT6370_PMU_CHG_CTRL3, &ctrl3) == 0 &&
	    ((ctrl2 >> 2) & 3) == 2 && (ctrl3 & 3) == 2) {
		c4_input_ua = 100000U + 50000U * ((ctrl3 >> 2) & 0x3f);
	}

	if (regmap_read(rmap, MT6370_PMU_CHG_CTRL4, &v4) == 0 &&
	    regmap_read(rmap, MT6370_PMU_CHG_CTRL6, &v6) == 0 &&
	    regmap_read(rmap, MT6370_PMU_CHG_CTRL7, &v7) == 0 &&
	    regmap_read(rmap, MT6370_PMU_CHG_CTRL9, &v9) == 0) {
		u8 raw[4] = { (u8)v4, (u8)v6, (u8)v7, (u8)v9 };
		struct c4_settings cfg;

		if (c4_decode_settings(raw, &cfg))
			c4_cfg = cfg;
	}

	c4_stamp = ktime_get_boottime_ns();
	c4_cached = true;
	rc = 0;

out_put:
	if (rc)
		c4_invalidate_locked();
	put_device(&cl->dev);
	return rc;
}

int c4_mt6370_get_phase(u8 *phase)
{
	int rc = 0;

	mutex_lock(&c4_lock);
	if (!phase) {
		c4_invalidate_locked();
		mutex_unlock(&c4_lock);
		return 0;
	}
	if (!c4_cache_fresh_locked())
		rc = c4_refresh_locked();
	if (!rc)
		*phase = c4_phase;
	mutex_unlock(&c4_lock);
	return rc;
}
EXPORT_SYMBOL_GPL(c4_mt6370_get_phase);

int c4_mt6370_get_input_limit(u32 *ua)
{
	int rc;

	if (!ua)
		return -EINVAL;
	mutex_lock(&c4_lock);
	if (!c4_cache_fresh_locked() || !c4_input_ua)
		rc = -ENODATA;
	else {
		*ua = c4_input_ua;
		rc = 0;
	}
	mutex_unlock(&c4_lock);
	return rc;
}
EXPORT_SYMBOL_GPL(c4_mt6370_get_input_limit);

int c4_mt6370_peek_phase(u8 *phase, bool *vbat_high)
{
	int rc;

	if (!phase || !vbat_high)
		return -EINVAL;
	mutex_lock(&c4_lock);
	if (!c4_cache_fresh_locked())
		rc = -ENODATA;
	else {
		*phase = c4_phase;
		*vbat_high = c4_vbat_high;
		rc = 0;
	}
	mutex_unlock(&c4_lock);
	return rc;
}
EXPORT_SYMBOL_GPL(c4_mt6370_peek_phase);

int c4_mt6370_peek_settings(u32 *cv_uv, u32 *mivr_uv, u32 *ichg_ua, u32 *ieoc_ua)
{
	int rc;

	if (!cv_uv || !mivr_uv || !ichg_ua || !ieoc_ua)
		return -EINVAL;
	mutex_lock(&c4_lock);
	if (!c4_cache_fresh_locked() || !c4_cfg.cv_uv)
		rc = -ENODATA;
	else {
		*cv_uv = c4_cfg.cv_uv;
		*mivr_uv = c4_cfg.mivr_uv;
		*ichg_ua = c4_cfg.ichg_ua;
		*ieoc_ua = c4_cfg.ieoc_ua;
		rc = 0;
	}
	mutex_unlock(&c4_lock);
	return rc;
}
EXPORT_SYMBOL_GPL(c4_mt6370_peek_settings);

bool c4_mt6370_is_otg(void)
{
	struct i2c_client *cl;
	struct regmap *rmap;
	unsigned int ctrl1 = 0, stat = 0;
	bool otg = false;

	cl = c4_find_pmu_client();
	if (!cl)
		return false;

	rmap = dev_get_regmap(&cl->dev, NULL);
	if (rmap) {
		if (regmap_read(rmap, MT6370_PMU_CHG_CTRL1, &ctrl1) == 0 &&
		    (ctrl1 & BIT(0)))
			otg = true;
		else if (regmap_read(rmap, MT6370_PMU_CHG_STAT, &stat) == 0 &&
			 (stat & BIT(3)))
			otg = true;
	}
	put_device(&cl->dev);
	return otg;
}
EXPORT_SYMBOL_GPL(c4_mt6370_is_otg);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("C4 MT6370 regmap-backed charger telemetry bridge");
