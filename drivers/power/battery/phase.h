/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef C4_CHARGER_PHASE_H
#define C4_CHARGER_PHASE_H
/* The charger joins the existing 5 s freezable sampling worker. No bus
 * traffic is issued by sysfs or power_supply property callbacks.
 */
static int c4_charge_state(bool present, bool plugged, int uv)
{
	u8 phase;
	int err;

	if (!present || !plugged || uv < 4000000) {
		c4_mt6370_get_phase(NULL);
		return present && !plugged ? POWER_SUPPLY_STATUS_DISCHARGING :
					    POWER_SUPPLY_STATUS_UNKNOWN;
	}

	err = c4_mt6370_get_phase(&phase);
	if (err)
		return POWER_SUPPLY_STATUS_UNKNOWN;

	switch (phase) {
	case 0:
	case 3:
		return POWER_SUPPLY_STATUS_NOT_CHARGING;
	case 1:
		return POWER_SUPPLY_STATUS_CHARGING;
	case 2:
		return POWER_SUPPLY_STATUS_FULL;
	default:
		return POWER_SUPPLY_STATUS_UNKNOWN;
	}
}
#endif
