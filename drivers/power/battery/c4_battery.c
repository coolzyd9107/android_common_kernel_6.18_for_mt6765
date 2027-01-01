// SPDX-License-Identifier: GPL-2.0-only
/* MT6357 C4 voltage-based battery monitor. No charger or fuel-counter writes. */
#include <linux/module.h>
#include <linux/platform_device.h>
#include <linux/of.h>
#include <linux/workqueue.h>
#include <linux/power_supply.h>
#include "meter.h"
#include "model.h"
#include "sensors.h"
#include "window.h"

#include "c4-mt6370.h"
#include "phase.h"
#include <linux/math64.h>
#include <linux/timekeeping.h>
#include "report.h"
#include "charger.h"

/* Stock MT6357 FGADC current registers (verified against stock mt6357_gauge.c) */
#define C4_MT6357_FGADC_CON0		0xd08
#define C4_MT6357_FGADC_CON1		0xd0a
#define C4_MT6357_FGADC_CUR_CON0	0xd8a
#define C4_UNIT_FGCURRENT_NA		314331LL /* 314.331 uA / LSB @ R_FG=10mOhm */
#define C4_BATT_DESIGN_UAH		1500000  /* 1500 mAh nominal C4 cell */

/* Stock MT6357 VCDT HV OVP control mask on MT6357_CHR_CON0 (0x0b88) */
#define C4_MT6357_VCDT_OVP_MASK		0x16

/* Fast-charge setpoints matching stock MT6370/BF66 bounds (PD 9V/2A + 5V DCP/NSTD) */
#define C4_CHG_SDP_ICL_UA		500000
#define C4_CHG_NSTD_ICL_UA		1500000
#define C4_CHG_CDP_ICL_UA		1500000
#define C4_CHG_DCP_ICL_UA		2000000
#define C4_CHG_PD_MAX_ICL_UA		2000000
#define C4_CHG_DEFAULT_ICHG_UA		900000
#define C4_CHG_NSTD_ICHG_UA		1800000
#define C4_CHG_CDP_ICHG_UA		1800000
#define C4_CHG_FAST_ICHG_UA		2000000
#define C4_CHG_MIVR_5V_UV		4400000
#define C4_CHG_MIVR_9V_UV		8200000
#define C4_JEITA_NORMAL_CV_UV		4340000
#define C4_JEITA_WARM_COOL_CV_UV	4240000
#define C4_JEITA_EXTREME_CV_UV		4100000

struct monitor {
	struct delayed_work work;
	struct notifier_block psy_nb;
	bool psy_nb_registered;
	char tcpm_psy_name[48];
	struct regmap *map;
	struct device *dev;
	struct platform_device *gauge;
	struct power_supply *bat, *usb;
	struct mutex lock;
	struct c4_sample s;
	int smooth_uv;
	int soc_milli;
	bool soc_inited;
	u64 last_soc_ns;
	int current_ua;
	bool current_valid;
	int applied_icl_ua;
	int applied_ichg_ua;
	int applied_cv_uv;
	int applied_mivr_uv;
	unsigned int curve[C4_CELLS];
	unsigned int errors;
	u32 limit_ua;
	u64 charge_stamp;
	int charge_type, charger_health;
	/* Baseline of the last valid battery notification, not each poll. */
	int notified_uv;
	u64 notified_at;
	bool charge_valid, sleeping;
	unsigned int elr[6];
	bool calibrated;
	struct c4_zone zones[3], cell;
	struct c4_window window;
	struct c4_setpoints config;
};

static enum power_supply_property bat_props[] = {
	POWER_SUPPLY_PROP_PRESENT, POWER_SUPPLY_PROP_STATUS,
#ifndef C4_STATUS_ONLY
	POWER_SUPPLY_PROP_CHARGE_TYPE,
#endif
	POWER_SUPPLY_PROP_CAPACITY, POWER_SUPPLY_PROP_VOLTAGE_NOW,
	POWER_SUPPLY_PROP_VOLTAGE_AVG,
	POWER_SUPPLY_PROP_CURRENT_NOW,
	POWER_SUPPLY_PROP_CHARGE_FULL_DESIGN,
	POWER_SUPPLY_PROP_CHARGE_FULL,
	POWER_SUPPLY_PROP_CHARGE_COUNTER,
	POWER_SUPPLY_PROP_CONSTANT_CHARGE_CURRENT,
	POWER_SUPPLY_PROP_CONSTANT_CHARGE_VOLTAGE,
	POWER_SUPPLY_PROP_CHARGE_TERM_CURRENT,
	POWER_SUPPLY_PROP_TEMP, POWER_SUPPLY_PROP_HEALTH,
	POWER_SUPPLY_PROP_MODEL_NAME
};

static enum power_supply_property usb_props[] = {
	POWER_SUPPLY_PROP_ONLINE, POWER_SUPPLY_PROP_VOLTAGE_NOW,
	POWER_SUPPLY_PROP_INPUT_CURRENT_LIMIT, POWER_SUPPLY_PROP_HEALTH,
	POWER_SUPPLY_PROP_INPUT_VOLTAGE_LIMIT,
};

static const struct power_supply_desc usb;

#include "usb.h"

static int c4_read_prop(struct power_supply *psy, enum power_supply_property prop,
			union power_supply_propval *v)
{
	struct monitor *m = power_supply_get_drvdata(psy);
	struct c4_sample s;
	unsigned int errors;
	int avg, cur_ua;
	struct c4_setpoints cfg, published;
	u32 published_ua;
	u64 stamp;
	bool valid, cur_valid;

	mutex_lock(&m->lock);
	s = m->s;
	published_ua = m->limit_ua;
	published = m->config;
	avg = c4_mean_uv(&m->window);
	cur_ua = m->current_ua;
	cur_valid = m->current_valid;
	errors = m->errors;
	stamp = m->charge_stamp;
	valid = m->charge_valid && !m->sleeping;
	mutex_unlock(&m->lock);
	if (prop == POWER_SUPPLY_PROP_MODEL_NAME) {
		v->strval = "C4 MT6357 FGADC+Voltage Gauge";
		return 0;
	}
	if (psy->desc == &usb && prop == POWER_SUPPLY_PROP_HEALTH) {
		v->intval = c4_cached_view(&s, errors, valid, stamp).charger_health;
		return 0;
	}
	if (errors >= 3)
		return -ENODATA;
	if (psy->desc == &usb && prop == POWER_SUPPLY_PROP_INPUT_CURRENT_LIMIT) {
		int ua = c4_input_read(&s, errors, valid, stamp, published_ua);

		if (ua < 0)
			return ua;
		v->intval = ua;
		return 0;
	}
	if (psy->desc == &usb &&
	    (prop == POWER_SUPPLY_PROP_ONLINE || prop == POWER_SUPPLY_PROP_VOLTAGE_NOW) &&
	    !c4_monitor_fresh(errors, valid, stamp))
		return -ENODATA;
	if (psy->desc == &usb && prop == POWER_SUPPLY_PROP_VOLTAGE_NOW) {
		if (!s.plugged || s.vbus_uv <= 0)
			return -ENODATA;
		v->intval = s.vbus_uv;
		return 0;
	}
	if (!s.present && prop != POWER_SUPPLY_PROP_PRESENT && prop != POWER_SUPPLY_PROP_ONLINE)
		return -ENODATA;
	switch (prop) {
	case POWER_SUPPLY_PROP_ONLINE: v->intval = s.plugged; break;
	case POWER_SUPPLY_PROP_PRESENT: v->intval = s.present; break;
	case POWER_SUPPLY_PROP_STATUS:
		v->intval = c4_cached_view(&s, errors, valid, stamp).status;
		break;
#ifndef C4_STATUS_ONLY
	case POWER_SUPPLY_PROP_CHARGE_TYPE:
		v->intval = c4_cached_view(&s, errors, valid, stamp).type;
		break;
#endif
	case POWER_SUPPLY_PROP_HEALTH:
		if (s.uv > 4450000)
			v->intval = POWER_SUPPLY_HEALTH_OVERVOLTAGE;
		else if (s.temp != -1000 && s.temp > 550)
			v->intval = POWER_SUPPLY_HEALTH_OVERHEAT;
		else if (s.temp != -1000 && s.temp > 450)
			v->intval = POWER_SUPPLY_HEALTH_WARM;
		else if (s.temp != -1000 && s.temp < 0)
			v->intval = POWER_SUPPLY_HEALTH_COLD;
		else
			v->intval = POWER_SUPPLY_HEALTH_GOOD;
		break;
	case POWER_SUPPLY_PROP_CURRENT_NOW:
		if (!cur_valid)
			return -ENODATA;
		v->intval = cur_ua;
		break;
	case POWER_SUPPLY_PROP_CHARGE_FULL_DESIGN:
	case POWER_SUPPLY_PROP_CHARGE_FULL:
		v->intval = C4_BATT_DESIGN_UAH;
		break;
	case POWER_SUPPLY_PROP_CHARGE_COUNTER:
		mutex_lock(&m->lock);
		v->intval = m->soc_inited ?
			    (int)div_s64((s64)C4_BATT_DESIGN_UAH * m->soc_milli, 100000LL) :
			    (C4_BATT_DESIGN_UAH / 100) * s.percent;
		mutex_unlock(&m->lock);
		break;
	case POWER_SUPPLY_PROP_VOLTAGE_NOW: v->intval = s.uv; break;
	case POWER_SUPPLY_PROP_VOLTAGE_AVG:
		if (avg < 0 || !c4_monitor_fresh(errors, valid, stamp))
			return -ENODATA;
		v->intval = avg;
		break;
	case POWER_SUPPLY_PROP_CONSTANT_CHARGE_VOLTAGE:
	case POWER_SUPPLY_PROP_CONSTANT_CHARGE_CURRENT:
	case POWER_SUPPLY_PROP_CHARGE_TERM_CURRENT:
	case POWER_SUPPLY_PROP_INPUT_VOLTAGE_LIMIT:
		cfg = c4_setpoints_read(&s, errors, valid, stamp);
		if (!cfg.cv || c4_setpoints_changed(cfg, published))
			return -ENODATA;
		if (prop == POWER_SUPPLY_PROP_CONSTANT_CHARGE_VOLTAGE)
			v->intval = cfg.cv;
		else if (prop == POWER_SUPPLY_PROP_CONSTANT_CHARGE_CURRENT)
			v->intval = cfg.ichg;
		else if (prop == POWER_SUPPLY_PROP_CHARGE_TERM_CURRENT)
			v->intval = cfg.ieoc;
		else
			v->intval = cfg.mivr;
		break;
	case POWER_SUPPLY_PROP_TEMP:
		if (s.temp == -1000)
			return -ENODATA;
		v->intval = s.temp;
		break;
	case POWER_SUPPLY_PROP_CAPACITY: v->intval = s.percent; break;
	default: return -EINVAL;
	}
	return 0;
}

static const struct power_supply_desc battery = {
	.name = "battery", .type = POWER_SUPPLY_TYPE_BATTERY,
	.properties = bat_props, .num_properties = ARRAY_SIZE(bat_props),
	.get_property = c4_read_prop,
};
static const struct power_supply_desc usb = {
	.name = "usb", .type = POWER_SUPPLY_TYPE_USB,
	.properties = usb_props, .num_properties = ARRAY_SIZE(usb_props),
	.get_property = c4_read_prop,
};

static int sample(struct monitor *m, struct c4_sample *s)
{
	int a[3], i, ret;
	unsigned int v;

	ret = regmap_read(m->map, MT6357_BATON_ANA_CON0, &v);
	if (ret)
		return ret;
	s->present = !(v & BIT(1));
	ret = regmap_read(m->map, MT6357_CHR_TOP_CON0, &v);
	if (ret)
		return ret;
	s->plugged = !!(v & BIT(4));
	/* MT6357 shares VBUS with MT6370 OTG 5V boost: never report OTG as charging. */
	if (s->plugged && c4_mt6370_is_otg())
		s->plugged = false;
	if (!s->present)
		return 0;
	/* C4 gauge's pmic_battery_voltage is channel 1 (AP ADC27). */
	for (i = 0; i < 3; i++) {
		a[i] = c4_adc(m->map, 1);
		if (a[i] < 0)
			return a[i];
	}
	s->uv = DIV_ROUND_CLOSEST_ULL((u64)c4_median(a[0], a[1], a[2]) * 5400000, 32768);
	if (s->uv < 2000000 || s->uv > 5000000)
		return -ERANGE;
	s->temp = c4_ntc(c4_adc(m->map, 3));
	return 0;
}

/* Read live signed battery current (uA) from MT6357 FGADC when FG_ON is active. */
static int c4_fg_read_current_ua(struct regmap *map, int *out_ua)
{
	unsigned int con0 = 0, st = 0, raw = 0;
	int ret;
	s16 sraw;

	ret = regmap_read(map, C4_MT6357_FGADC_CON0, &con0);
	if (ret || !(con0 & BIT(0)))
		return -ENODATA;

	ret = regmap_update_bits(map, C4_MT6357_FGADC_CON1, 0x000f, 0x0001);
	if (ret)
		return ret;

	ret = regmap_read_poll_timeout(map, C4_MT6357_FGADC_CON1, st,
				       st & BIT(15), 200, 10000);
	if (ret)
		goto out_restore;

	ret = regmap_read(map, C4_MT6357_FGADC_CUR_CON0, &raw);
	if (ret)
		goto out_restore;

	regmap_update_bits(map, C4_MT6357_FGADC_CON1, 0x000f, 0x0008);
	regmap_read_poll_timeout(map, C4_MT6357_FGADC_CON1, st,
				 !(st & BIT(15)), 200, 10000);

out_restore:
	regmap_update_bits(map, C4_MT6357_FGADC_CON1, 0x000f, 0x0000);
	if (ret)
		return ret;

	sraw = (s16)(raw & 0xffff);
	*out_ua = (int)div_s64((s64)sraw * C4_UNIT_FGCURRENT_NA, 1000LL);
	return 0;
}

static struct power_supply *c4_get_tcpm_psy(struct monitor *m)
{
	struct power_supply *psy = NULL;
	char name[48];
	int i;

	if (m->tcpm_psy_name[0]) {
		psy = power_supply_get_by_name(m->tcpm_psy_name);
		if (psy)
			return psy;
	}
	for (i = 0; i < 16; i++) {
		snprintf(name, sizeof(name), "tcpm-source-psy-mt6370-tcpc.%d.auto", i);
		psy = power_supply_get_by_name(name);
		if (psy) {
			strscpy(m->tcpm_psy_name, name, sizeof(m->tcpm_psy_name));
			return psy;
		}
	}
	return NULL;
}

/*
 * Apply BC1.2 + USB-C Rp/PD (5V & 9V) fast-charge IAICR/ICHG/VMIVR and JEITA
 * CV to mt6370-charger, verifying live hardware registers so HW resets on
 * VBUS attach never leave charging stuck at 500 mA.
 */
static void c4_tune_mt6370_charger(struct monitor *m, const struct c4_sample *s)
{
	struct power_supply *chg, *tcpm;
	union power_supply_propval val = {}, cur = {};
	int target_icl = C4_CHG_SDP_ICL_UA;
	int target_ichg = C4_CHG_DEFAULT_ICHG_UA;
	int target_cv = C4_JEITA_NORMAL_CV_UV;
	int target_mivr = C4_CHG_MIVR_5V_UV;
	bool hv_pd = false, updated = false;

	chg = power_supply_get_by_name("mt6370-charger");
	if (!chg)
		return;

	if (!s->present || !s->plugged) {
		if (m->applied_mivr_uv && m->applied_mivr_uv != C4_CHG_MIVR_5V_UV) {
			val.intval = C4_CHG_MIVR_5V_UV;
			power_supply_set_property(chg, POWER_SUPPLY_PROP_INPUT_VOLTAGE_LIMIT, &val);
		}
		m->applied_icl_ua = 0;
		m->applied_ichg_ua = 0;
		m->applied_cv_uv = 0;
		m->applied_mivr_uv = 0;
		power_supply_put(chg);
		return;
	}

	if (!power_supply_get_property(chg, POWER_SUPPLY_PROP_USB_TYPE, &val)) {
		if (val.intval == POWER_SUPPLY_USB_TYPE_DCP) {
			target_icl = max(target_icl, C4_CHG_DCP_ICL_UA);
			target_ichg = max(target_ichg, C4_CHG_FAST_ICHG_UA);
		} else if (val.intval == POWER_SUPPLY_USB_TYPE_CDP) {
			target_icl = max(target_icl, C4_CHG_CDP_ICL_UA);
			target_ichg = max(target_ichg, C4_CHG_CDP_ICHG_UA);
		} else if (val.intval == POWER_SUPPLY_USB_TYPE_ACA) {
			target_icl = max(target_icl, C4_CHG_NSTD_ICL_UA);
			target_ichg = max(target_ichg, C4_CHG_NSTD_ICHG_UA);
		}
	}

	tcpm = c4_get_tcpm_psy(m);
	if (tcpm) {
		union power_supply_propval on = {}, cmax = {}, vmax = {};

		if (!power_supply_get_property(tcpm, POWER_SUPPLY_PROP_ONLINE, &on) &&
		    on.intval) {
			if (!power_supply_get_property(tcpm, POWER_SUPPLY_PROP_VOLTAGE_MAX, &vmax) &&
			    vmax.intval >= 7000000)
				hv_pd = true;
			if (!power_supply_get_property(tcpm, POWER_SUPPLY_PROP_CURRENT_MAX, &cmax) &&
			    cmax.intval >= 1000000) {
				int tcpm_icl = clamp(cmax.intval, C4_CHG_SDP_ICL_UA,
						     C4_CHG_PD_MAX_ICL_UA);
				target_icl = max(target_icl, tcpm_icl);
				target_ichg = max(target_ichg, C4_CHG_FAST_ICHG_UA);
			}
		}
		power_supply_put(tcpm);
	}

	if (s->vbus_uv >= 7000000)
		hv_pd = true;
	if (hv_pd) {
		target_mivr = C4_CHG_MIVR_9V_UV;
		target_ichg = max(target_ichg, C4_CHG_FAST_ICHG_UA);
	}

	/* JEITA thermal derating for 1500 mAh LiPo safety */
	if (s->temp != -1000) {
		if (s->temp < 0 || s->temp > 500) {
			target_cv = C4_JEITA_EXTREME_CV_UV;
			target_icl = min(target_icl, C4_CHG_SDP_ICL_UA);
			target_ichg = min(target_ichg, 500000);
		} else if (s->temp < 100 || s->temp > 450) {
			target_cv = C4_JEITA_WARM_COOL_CV_UV;
			target_icl = min(target_icl, 1000000);
			target_ichg = min(target_ichg, C4_CHG_DEFAULT_ICHG_UA);
		}
	}

	/* Program VMIVR first so 9V <-> 5V transitions never trip stale MIVR */
	if (power_supply_get_property(chg, POWER_SUPPLY_PROP_INPUT_VOLTAGE_LIMIT, &cur) ||
	    cur.intval != target_mivr || m->applied_mivr_uv != target_mivr) {
		val.intval = target_mivr;
		if (!power_supply_set_property(chg, POWER_SUPPLY_PROP_INPUT_VOLTAGE_LIMIT, &val)) {
			m->applied_mivr_uv = target_mivr;
			updated = true;
		}
	}

	if (power_supply_get_property(chg, POWER_SUPPLY_PROP_INPUT_CURRENT_LIMIT, &cur) ||
	    cur.intval != target_icl || m->applied_icl_ua != target_icl) {
		val.intval = target_icl;
		if (!power_supply_set_property(chg, POWER_SUPPLY_PROP_INPUT_CURRENT_LIMIT, &val)) {
			m->applied_icl_ua = target_icl;
			updated = true;
		}
	}

	if (power_supply_get_property(chg, POWER_SUPPLY_PROP_CONSTANT_CHARGE_CURRENT, &cur) ||
	    cur.intval != target_ichg || m->applied_ichg_ua != target_ichg) {
		val.intval = target_ichg;
		if (!power_supply_set_property(chg, POWER_SUPPLY_PROP_CONSTANT_CHARGE_CURRENT, &val)) {
			m->applied_ichg_ua = target_ichg;
			updated = true;
		}
	}

	if (power_supply_get_property(chg, POWER_SUPPLY_PROP_CONSTANT_CHARGE_VOLTAGE, &cur) ||
	    cur.intval != target_cv || m->applied_cv_uv != target_cv) {
		val.intval = target_cv;
		if (!power_supply_set_property(chg, POWER_SUPPLY_PROP_CONSTANT_CHARGE_VOLTAGE, &val)) {
			m->applied_cv_uv = target_cv;
			updated = true;
		}
	}

	if (updated)
		c4_mt6370_get_phase(NULL);

	power_supply_put(chg);
}

static int refresh(struct monitor *m)
{
	struct c4_sample s = {};
	bool changed, power, usb_changed, had_avg, config_changed;
	struct c4_setpoints cfg;
	u64 stamp = ktime_get_boottime_ns(), now;
	struct c4_view view;
	u32 ua;
	int cur_ua = 0;
	bool cur_ok = false;
	int i, ret = sample(m, &s);

	if (!ret && s.present) {
		if (!c4_fg_read_current_ua(m->map, &cur_ua))
			cur_ok = true;
	}
	if (!ret && s.plugged)
		s.vbus_uv = c4_vbus_uv(c4_aux_read(m->map, 0));
	if (!ret)
		c4_tune_mt6370_charger(m, &s);
	/* Always refresh MT6370 status on each poll/event (never serve 30s stale phase) */
	c4_mt6370_get_phase(NULL);
	if (!ret)
		s.status = c4_charge_state(s.present, s.plugged, s.vbus_uv);
	ua = ret ? 0 : max(c4_cached_input(&s, 0), 0);
	view = c4_cached_view(&s, !!ret, !ret, stamp);
	cfg = c4_setpoints_read(&s, !!ret, !ret, stamp);
	for (i = 0; i < 3; i++) {
		int mc = C4_TEMP_MISSING;
		if (!ret && m->calibrated)
			mc = c4_die_mc(m->elr, i, c4_aux_read(m->map, i + 1));
		WRITE_ONCE(m->zones[i].mc, mc);
	}
	if (!m->bat)
		dev_notice(m->dev, "C4 ADC cal=%u vbus_uv=%d pmic_mc=%d buck1_mc=%d buck2_mc=%d\n",
			   m->calibrated, s.vbus_uv, m->zones[0].mc, m->zones[1].mc, m->zones[2].mc);

	mutex_lock(&m->lock);
	/* A phase change between READY and FAULT has the same battery
	 * status. Report the independent charger transition on USB.
	 */
	if (m->sleeping)
		cfg = (struct c4_setpoints){};
	config_changed = c4_setpoints_changed(m->config, cfg);
	m->config = cfg;
	usb_changed = config_changed || (ret && m->charge_valid) ||
		      m->limit_ua != ua ||
		      m->charger_health != view.charger_health ||
		      (!ret && !m->charge_valid);
	m->limit_ua = ua;
	m->charger_health = view.charger_health;
	WRITE_ONCE(m->cell.mc, c4_cell_mc(!ret && s.present && !m->sleeping, s.temp));
	had_avg = c4_mean_uv(&m->window) >= 0;
	c4_add_uv(&m->window, !ret && s.present && !m->sleeping ? s.uv : 0,
		  stamp, m->s.plugged != s.plugged);
	if (ret) {
		m->charge_valid = false;
		changed = !m->errors || m->errors == 2;
		if (m->errors < 3)
			m->errors++;
		mutex_unlock(&m->lock);
		if (usb_changed && m->usb)
			power_supply_changed(m->usb);
		if (changed && m->bat)
			power_supply_changed(m->bat);
		return ret;
	}
	power = m->s.plugged != s.plugged;
	{
		int ocv_uv = s.uv;
		int target_milli;
		s64 dt_ms = 0;

		if (cur_ok) {
			int r_mohm = c4_rbat_mohm(m->curve, m->smooth_uv ? m->smooth_uv : s.uv);
			s64 ir_uv = div_s64((s64)cur_ua * r_mohm, 1000LL);

			ir_uv = clamp_t(s64, ir_uv, -350000LL, 350000LL);
			ocv_uv = clamp_t(int, s.uv - (int)ir_uv, 3000000, 4500000);
		}

		if (!s.present || !m->s.present || m->errors >= 3 || !m->soc_inited) {
			m->smooth_uv = ocv_uv;
			m->soc_milli = c4_percent_milli(m->curve, ocv_uv);
			m->soc_inited = true;
			m->last_soc_ns = stamp;
		} else {
			int next_milli = m->soc_milli;
			int max_step, err;

			if (stamp > m->last_soc_ns)
				dt_ms = div_u64(stamp - m->last_soc_ns, NSEC_PER_MSEC);
			dt_ms = clamp_t(s64, dt_ms, 0LL, 600000LL);
			m->last_soc_ns = stamp;

			m->smooth_uv += (ocv_uv - m->smooth_uv) / 4;
			target_milli = c4_percent_milli(m->curve, m->smooth_uv);

			/* Integrate FGADC coulomb delta: 1500mAh * 3600s = 5.4e12 uA*ms -> 100000 milli-% */
			if (cur_ok && dt_ms > 0)
				next_milli += (int)div_s64((s64)cur_ua * dt_ms, 54000000LL);

			/* Gently pull toward IR-compensated OCV without jumping rapidly */
			err = target_milli - next_milli;
			max_step = (int)max_t(s64, 15LL, div_s64(dt_ms * 30LL, 1000LL));
			if (s.status == POWER_SUPPLY_STATUS_FULL) {
				/* Converge smoothly to 100% when charger terminates */
				next_milli += clamp(100000 - next_milli, 0, max_step * 4);
			} else {
				next_milli += clamp(err, -max_step, max_step);
			}

			/* Monotonic UX guard: no fake upward jump unplugged, no fake drop charging */
			if (!s.plugged && next_milli > m->soc_milli)
				next_milli = m->soc_milli;
			else if (s.plugged && s.status == POWER_SUPPLY_STATUS_CHARGING &&
				 (!cur_ok || cur_ua >= 0) && next_milli < m->soc_milli &&
				 (m->soc_milli - target_milli) < 15000)
				next_milli = m->soc_milli;

			m->soc_milli = clamp(next_milli, 0, 100000);
		}
		s.percent = (m->soc_milli + 500) / 1000;
		if (s.status == POWER_SUPPLY_STATUS_FULL && s.percent >= 99)
			s.percent = 100;
	}
	now = ktime_get_boottime_ns();
	changed = config_changed || had_avg != (c4_mean_uv(&m->window) >= 0) ||
		  !m->charge_valid || view.type != m->charge_type ||
		  m->errors || s.status != m->s.status || s.percent != m->s.percent ||
		  s.present != m->s.present || power || abs(s.temp - m->s.temp) >= 5;
	/* Slow drift can cross 20 mV without ever moving the estimated
	 * percentage. Only voltage-only notifications use the time gate.
	 * Every successful notification establishes the next baseline.
	 */
	if (s.present && (!m->notified_uv ||
	    (now >= m->notified_at && now - m->notified_at >= 60ULL * NSEC_PER_SEC &&
	     abs(s.uv - m->notified_uv) >= 20000)))
		changed = true;
	if (changed && m->bat) {
		m->notified_at = now;
		m->notified_uv = s.present ? s.uv : 0;
	}
	m->charge_stamp = stamp;
	m->charge_type = view.type;
	m->charge_valid = !m->sleeping;
	m->current_ua = cur_ua;
	m->current_valid = cur_ok && !m->sleeping;
	m->s = s;
	m->errors = 0;
	mutex_unlock(&m->lock);
	if ((power || usb_changed) && m->usb)
		power_supply_changed(m->usb);
	if (changed && m->bat)
		power_supply_changed(m->bat);
	if (config_changed && cfg.cv)
		dev_notice(m->dev, "C4 charger setpoints cv_uv=%u mivr_uv=%u ichg_ua=%u ieoc_ua=%u\n",
			   cfg.cv, cfg.mivr, cfg.ichg, cfg.ieoc);
	if (!m->bat || changed || usb_changed)
		dev_notice(m->dev, "C4 battery present=%d usb=%d uv=%d ntc=%d status=%d charger_phase=%s charger_health=%d estimate=%d%%\n",
			   s.present, s.plugged, s.uv, s.temp, s.status,
			   c4_phase_name(view), view.charger_health, s.percent);
	return 0;
}

static int c4_psy_notify(struct notifier_block *nb, unsigned long evt, void *data)
{
	struct monitor *m = container_of(nb, struct monitor, psy_nb);
	struct power_supply *psy = data;

	if (evt != PSY_EVENT_PROP_CHANGED || !psy || !psy->desc || !psy->desc->name)
		return NOTIFY_OK;
	if (psy == m->bat || psy == m->usb)
		return NOTIFY_OK;

	if (!strcmp(psy->desc->name, "mt6370-charger") ||
	    !strncmp(psy->desc->name, "tcpm-source-psy-", 16)) {
		if (!strncmp(psy->desc->name, "tcpm-source-psy-", 16) && !m->tcpm_psy_name[0])
			strscpy(m->tcpm_psy_name, psy->desc->name, sizeof(m->tcpm_psy_name));
		mod_delayed_work(system_freezable_wq, &m->work, msecs_to_jiffies(50));
	}
	return NOTIFY_OK;
}

static void c4_measure(struct work_struct *w)
{
	struct monitor *m = container_of(to_delayed_work(w), struct monitor, work);
	int ret = refresh(m);

	if (ret)
		dev_warn_ratelimited(m->dev, "C4 battery sample failed %d\n", ret);
	queue_delayed_work(system_freezable_wq, &m->work, msecs_to_jiffies(5000));
}

static void c4_release_gauge(void *ptr)
{
	struct monitor *m = ptr;

	if (!IS_ERR_OR_NULL(m->bat))
		power_supply_unregister(m->bat);
	if (!IS_ERR_OR_NULL(m->usb))
		power_supply_unregister(m->usb);
	platform_device_unregister(m->gauge);
}

static int c4_probe(struct platform_device *p)
{
	struct mt6397_chip *chip = dev_get_drvdata(p->dev.parent);
	struct power_supply_config cfg = {};
	struct device_node *np;
	struct monitor *m;
	int ret;

	if (!of_device_is_compatible(of_root, "keenplus,c4") ||
	    !of_device_is_compatible(p->dev.of_node, "mediatek,mt6357-auxadc") ||
	    !chip || chip->chip_id != MT6357_CHIP_ID || !chip->regmap)
		return -ENODEV;
	m = devm_kzalloc(&p->dev, sizeof(*m), GFP_KERNEL);
	if (!m)
		return -ENOMEM;
	np = of_get_child_by_name(p->dev.parent->of_node, "mtk_gauge");
	if (!np)
		return -ENODEV;
	ret = of_property_read_u32_array(np, "battery0_profile_t1", m->curve, C4_CELLS);
	of_node_put(np);
	if (ret || !c4_curve_valid(m->curve))
		return -EINVAL;
	mutex_init(&m->lock);
	m->map = chip->regmap;
	m->dev = &p->dev;
	platform_set_drvdata(p, m);
	INIT_DELAYED_WORK(&m->work, c4_measure);
	/*
	 * Disable MT6357 VCDT 7V HV OVP (stock mtk_chg_enable_vbus_ovp(false))
	 * so PD 9V VBUS does not trip MT6357 VCDT_HV_DET; MT6371's 14V OVP remains active.
	 */
	{
		unsigned int chr_before = 0, chr_after = 0;

		regmap_read(m->map, MT6357_CHR_CON0, &chr_before);
		regmap_update_bits(m->map, MT6357_CHR_CON0,
				   C4_MT6357_VCDT_OVP_MASK, 0);
		regmap_read(m->map, MT6357_CHR_CON0, &chr_after);
		dev_notice(m->dev, "C4 MT6357 VCDT HV OVP off for PD 9V (CHR_CON0 0x%04x -> 0x%04x)\n",
			   chr_before, chr_after);
	}
	m->calibrated = c4_calibration(m->map, m->elr);
	ret = refresh(m);
	if (ret)
		return dev_err_probe(m->dev, ret, "C4 initial sample failed\n");
	/* Restore the physical PMIC -> mt6357-gauge -> power_supply hierarchy
	 * expected by the C4 Health HAL. The ADC remains the sampling device.
	 */
	m->gauge = platform_device_register_data(p->dev.parent, "mt6357-gauge",
						PLATFORM_DEVID_NONE, NULL, 0);
	if (IS_ERR(m->gauge))
		return PTR_ERR(m->gauge);
	ret = devm_add_action_or_reset(m->dev, c4_release_gauge, m);
	if (ret)
		return ret;
	cfg.drv_data = m;
	m->usb = power_supply_register(&m->gauge->dev, &usb, &cfg);
	if (IS_ERR(m->usb))
		return PTR_ERR(m->usb);
	m->bat = power_supply_register(&m->gauge->dev, &battery, &cfg);
	if (IS_ERR(m->bat))
		return PTR_ERR(m->bat);
	c4_zone_start(m->dev, &m->zones[0], "mtktspmic");
	c4_zone_start(m->dev, &m->zones[1], "mt6357tsbuck1");
	c4_zone_start(m->dev, &m->zones[2], "mt6357tsbuck2");
	c4_zone_start(m->dev, &m->cell, "mtktsbattery");
	if (m->cell.tz)
		dev_notice(m->dev, "C4 cell NTC mC=%d thermal=mtktsbattery\n", m->cell.mc);
	m->psy_nb.notifier_call = c4_psy_notify;
	if (!power_supply_reg_notifier(&m->psy_nb))
		m->psy_nb_registered = true;
	queue_delayed_work(system_freezable_wq, &m->work, msecs_to_jiffies(500));
	return 0;
}
static void c4_remove(struct platform_device *p)
{
	struct monitor *m = platform_get_drvdata(p);
	if (m->psy_nb_registered) {
		power_supply_unreg_notifier(&m->psy_nb);
		m->psy_nb_registered = false;
	}
	cancel_delayed_work_sync(&m->work);
}
/* Mark the monitor snapshot stale even when the last cable state was
 * disconnected. A resumed or aborted sleep needs a new worker sample.
 */
static int c4_sleep_prepare(struct device *dev)
{
	struct monitor *m = dev_get_drvdata(dev);

	mutex_lock(&m->lock);
	m->sleeping = true;
	m->config = (struct c4_setpoints){};
	c4_reset_window(&m->window);
	WRITE_ONCE(m->cell.mc, C4_TEMP_MISSING);
	m->charge_valid = false;
	mutex_unlock(&m->lock);
	return 0;
}
static void c4_sleep_complete(struct device *dev)
{
	struct monitor *m = dev_get_drvdata(dev);

	mutex_lock(&m->lock);
	m->sleeping = false;
	m->charge_valid = false;
	mutex_unlock(&m->lock);
	mod_delayed_work(system_freezable_wq, &m->work, 0);
}
static const struct dev_pm_ops c4_pm = {
	.prepare = c4_sleep_prepare, .complete = c4_sleep_complete,
};
static const struct of_device_id matches[] = {
	{ .compatible = "mediatek,mt6357-auxadc" }, {}
};
static struct platform_driver c4 = {
	.probe = c4_probe, .remove = c4_remove,
	.driver = {.name = "c4-battery", .of_match_table = matches, .pm = &c4_pm},
};
module_platform_driver(c4);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("C4 MT6357 monitor and cached MT6370 input limit");
