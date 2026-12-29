// SPDX-License-Identifier: GPL-2.0-only
/* MT6765 / C4 only. All runtime calls are serialized by c4_power_lock. */
static bool c4_supply_fault;
bool c4_wmt_supply_faulted(void);
bool c4_wmt_supply_faulted(void)
{
	return c4_supply_fault;
}

/* Do this before an exclusive get. The regulator core can adopt an
 * already-enabled supply when the first exclusive handle is created.
 */
static int c4_pmic_idle(void)
{
	static const unsigned int gates[] = {
		MT6357_LDO_VCN18_CON0, MT6357_LDO_VCN28_CON0,
		MT6357_LDO_VCN33_CON0_0, MT6357_LDO_VCN33_CON0_1,
	};
	unsigned int i, value;
	int rc;

	if (!g_regmap)
		return -ENODEV;
	for (i = 0; i < ARRAY_SIZE(gates); ++i) {
		rc = regmap_read(g_regmap, gates[i], &value);
		if (rc || (value & 1))
			return rc ? rc : -EBUSY;
	}
	return 0;
}

/* R64 already has the VCN28 HW0 request disabled. Do not take it
 * away from another owner or program OP_EN/OP_CFG alias registers.
 */
static int c4_sw_28(void)
{
	unsigned int en, cfg;
	int rc;

	if (!g_regmap)
		return -ENODEV;
	rc = regmap_read(g_regmap, MT6357_LDO_VCN28_OP_EN, &en);
	if (!rc)
		rc = regmap_read(g_regmap, MT6357_LDO_VCN28_OP_CFG, &cfg);
	return rc ? rc : ((en | cfg) & BIT(1) ? -EBUSY : 0);
}

static int c4_off(struct regulator *r)
{
	int rc = regulator_is_enabled(r);

	return rc > 0 ? -EBUSY : rc;
}

static int c4_voltage(struct regulator *r, int uv)
{
	int rc = regulator_get_voltage(r);

	return rc < 0 ? rc : (rc == uv ? 0 : -ERANGE);
}

static int c4_both_off(void)
{
	int rc = c4_off(reg_VCN33_BT);

	return rc ? rc : c4_off(reg_VCN33_WIFI);
}

static int c4_release_18(void)
{
	int rc = regulator_disable(reg_VCN18);

	if (!rc)
		rc = c4_off(reg_VCN18);
	if (!rc)
		rc = c4_pmic_idle();
	if (!rc)
		rc = c4_sw_28();
	if (rc)
		c4_supply_fault = true;
	return rc;
}

/* Internal VCN33 only. Separate gates, one shared selector. Both handles
 * are exclusive for the entire binding. WMT never enables VCN33_WIFI.
 */
static INT32 consys_hw_vcn18_ctrl(MTK_WCN_BOOL enable)
{
	int rc, old_uv, undo;

	if (c4_supply_fault || !reg_VCN18 || !reg_VCN28 ||
	    !reg_VCN33_BT || !reg_VCN33_WIFI)
		return -ENODEV;
	if (!enable) {
		rc = regulator_disable(reg_VCN33_BT);
		if (!rc)
			rc = c4_both_off();
		if (rc) {
			c4_supply_fault = true;
			return rc;
		}
		rc = c4_release_18();
		if (!rc)
			rc = c4_voltage(reg_VCN33_BT, 3300000);
		if (!rc)
			rc = c4_voltage(reg_VCN33_WIFI, 3300000);
		if (rc)
			c4_supply_fault = true;
		return rc;
	}
	if (wmt_lib_get_ext_ldo())
		return -EOPNOTSUPP;
	rc = c4_pmic_idle();
	if (!rc)
		rc = c4_sw_28();
	if (!rc)
		rc = c4_voltage(reg_VCN18, 1800000);
	if (!rc)
		rc = c4_voltage(reg_VCN28, 2800000);
	if (rc)
		return rc;
	old_uv = regulator_get_voltage(reg_VCN33_BT);
	if (old_uv < 0)
		return old_uv;
	if (old_uv != 3500000 && old_uv != 3300000)
		return -ERANGE;
	rc = c4_voltage(reg_VCN33_WIFI, old_uv);
	if (rc)
		return rc;
	rc = regulator_enable(reg_VCN18);
	if (rc) {
		if (c4_off(reg_VCN18))
			c4_supply_fault = true;
		return rc;
	}
	rc = c4_both_off();
	if (!rc)
		rc = regulator_set_voltage(reg_VCN33_BT, 3300000, 3300000);
	if (!rc)
		rc = c4_voltage(reg_VCN33_BT, 3300000);
	if (!rc)
		rc = c4_voltage(reg_VCN33_WIFI, 3300000);
	if (!rc)
		rc = c4_both_off();
	if (!rc)
		rc = regulator_enable(reg_VCN33_BT);
	if (!rc)
		return 0;
	if (c4_both_off()) {
		c4_supply_fault = true;
		return rc;
	}
	/* Do not restore a higher voltage. OEM leaves its selector in place. */
	undo = c4_release_18();
	return undo ? undo : rc;
}

static INT32 consys_hw_vcn28_ctrl(UINT32 enable)
{
	int rc;

	if (c4_supply_fault || !reg_VCN28)
		return -ENODEV;
	rc = c4_sw_28();
	if (rc)
		return rc;
	return enable ? regulator_enable(reg_VCN28) : regulator_disable(reg_VCN28);
}
