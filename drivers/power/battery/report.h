/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef C4_FRESH_CHARGING_REPORT
#define C4_FRESH_CHARGING_REPORT

/* Only in-memory lookups. Never refresh the hardware from a property read. */
struct c4_view {
	int status;
	int type;
	int charger_health;
};

static struct c4_view c4_cached_view(const struct c4_sample *s, unsigned int errors,
				      bool valid, u64 stamp)
{
	const struct c4_view unknown = {
		POWER_SUPPLY_STATUS_UNKNOWN, POWER_SUPPLY_CHARGE_TYPE_UNKNOWN,
		POWER_SUPPLY_HEALTH_UNKNOWN,
	};
	u64 now = ktime_get_boottime_ns();
	bool high;
	u8 phase;
	int status, type = POWER_SUPPLY_CHARGE_TYPE_NONE;
	int charger_health = POWER_SUPPLY_HEALTH_UNKNOWN;

	if (errors || !valid || !s->present || now < stamp ||
	    now - stamp >= 30ULL * NSEC_PER_SEC)
		return unknown;
	if (!s->plugged) {
		status = POWER_SUPPLY_STATUS_DISCHARGING;
	} else {
		if (s->vbus_uv < 4000000 || c4_mt6370_peek_phase(&phase, &high))
			return unknown;
		switch (phase) {
		case 0:
			status = POWER_SUPPLY_STATUS_NOT_CHARGING;
			break;
		case 3:
			/* CHG_STAT=FAULT provides no cause. Do not label
			 * the cell dead, overtemperature or overvoltage.
			 */
			status = POWER_SUPPLY_STATUS_NOT_CHARGING;
			charger_health = POWER_SUPPLY_HEALTH_UNSPEC_FAILURE;
			break;
		case 1:
			status = POWER_SUPPLY_STATUS_CHARGING;
			charger_health = POWER_SUPPLY_HEALTH_GOOD;
			/* ACK mt6370_chg_get_charge_type: cell charging rate.
			 * This is unrelated to USB detection or PD negotiation.
			 */
			type = high ? POWER_SUPPLY_CHARGE_TYPE_FAST :
				      POWER_SUPPLY_CHARGE_TYPE_TRICKLE;
			break;
		case 2:
			status = POWER_SUPPLY_STATUS_FULL;
			charger_health = POWER_SUPPLY_HEALTH_GOOD;
			break;
		default:
			return unknown;
		}
	}
	/* Reader may straddle the worker's refresh. Do not mix samples. */
	if (status != s->status)
		return unknown;
	return (struct c4_view){ status, type, charger_health };
}
/* The only device reporting FAULT is the charger. Its reason is unknown. */
static const char *c4_phase_name(struct c4_view view)
{
	switch (view.status) {
	case POWER_SUPPLY_STATUS_CHARGING:
		return "CHARGING";
	case POWER_SUPPLY_STATUS_FULL:
		return "DONE";
	case POWER_SUPPLY_STATUS_NOT_CHARGING:
		return view.charger_health == POWER_SUPPLY_HEALTH_UNSPEC_FAILURE ?
			"FAULT" : "READY";
	case POWER_SUPPLY_STATUS_DISCHARGING:
		return "DISCONNECTED";
	default:
		return "UNKNOWN";
	}
}
#endif
