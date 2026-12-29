/* SPDX-License-Identifier: GPL-2.0-only */
/* MT6357 retains the WMT votes across a watchdog or warm SoC reset.
 * On R88 we measured 18+28+33BT, selector 3.3 V and HW0 disabled.
 * Only normalize this exact inherited configuration (or the same tuple
 * with the temporary EFUSE vote already released), once at probe.
 */
extern int c4_conn_pin_stage(unsigned int op);
extern int c4_wmt_clock_preflight(void);

static int c4_read_votes(unsigned int *mask)
{
	static const unsigned int gates[] = {
		MT6357_LDO_VCN18_CON0, MT6357_LDO_VCN28_CON0,
		MT6357_LDO_VCN33_CON0_0, MT6357_LDO_VCN33_CON0_1,
	};
	unsigned int i, value;
	int ret;

	*mask = 0;
	if (!g_regmap)
		return -ENODEV;
	for (i = 0; i < ARRAY_SIZE(gates); ++i) {
		ret = regmap_read(g_regmap, gates[i], &value);
		if (ret)
			return ret;
		if (value & 1)
			*mask |= BIT(i);
	}
	return 0;
}

static int c4_check_inherited(unsigned int mask)
{
	unsigned int status;
	int rc;

	if (mask != 7 && mask != 5)
		return -EBUSY;
	rc = c4_conn_pin_stage(0);
	if (!rc)
		rc = c4_wmt_clock_preflight();
	if (!rc)
		rc = c4_sw_28();
	if (!rc)
		rc = c4_read_votes(&status);
	if (rc)
		return rc;
	return status == mask ? 0 : -EAGAIN;
}

/* Exclusive regulator_get adopts enabled boot rails with one vote in
 * GKI 6.18. Never use force_disable or write PMIC registers directly.
 * The CONN supplier has already verified its off state in the clock
 * probe, and is checked again before consuming inherited votes.
 */
static int c4_retire_inherited(struct regulator **rails, unsigned int mask)
{
	static const int uv[] = { 1800000, 2800000, 3300000, 3300000 };
	unsigned int i;
	int rc;

	for (i = 0; i < ARRAY_SIZE(uv); i++) {
		rc = c4_voltage(rails[i], uv[i]);
		if (rc)
			return rc;
		rc = regulator_is_enabled(rails[i]);
		if (rc < 0 || !!rc != !!(mask & BIT(i)))
			return rc < 0 ? rc : -EAGAIN;
	}
	rc = c4_wmt_domain_idle(true);
	if (rc)
		return rc;
	rc = c4_wmt_domain_idle(false);
	if (!rc)
		rc = c4_check_inherited(mask);
	if (!rc && (mask & BIT(1)))
		rc = regulator_disable(rails[1]);
	if (!rc)
		rc = c4_off(rails[1]);
	if (!rc)
		rc = regulator_disable(rails[2]);
	if (!rc)
		rc = c4_off(rails[2]);
	if (!rc)
		rc = c4_off(rails[3]);
	if (!rc)
		rc = regulator_disable(rails[0]);
	if (!rc)
		rc = c4_pmic_idle();
	if (!rc)
		rc = c4_sw_28();
	return rc;
}
