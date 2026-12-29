/* SPDX-License-Identifier: GPL-2.0-only */
/* C4 I2C0: the divider is programmable, not a fixed parent divisor.
 * Captured MTK v2 fast-mode constants from the shipping DT and 4.19 driver.
 * Apply only for the exact parent, divisor, IO mode and bus frequency.
 */
static int c4_i2c_timing(struct mtk_i2c *i2c, unsigned long parent)
{
	struct mtk_i2c_ac_timing *ac = &i2c->ac_timing;

	if (parent != 124800000UL || i2c->clk_src_div != 5 ||
	    i2c->speed_hz != 400000 || i2c->have_pmic || i2c->use_push_pull)
		return -EINVAL;
	/* Two packed 5-bit fields, both expressed as divisor minus one. */
	ac->inter_clk_div = (5 - 1) * 0x101;
	ac->htiming = i2c->timing_reg = (4 << 8) | 5;
	ac->ltiming = i2c->ltiming_reg = 35;
	ac->hs = i2c->high_speed_reg = 0;
	ac->ext = 0x1801;
	return 0;
}

static int c4_i2c5_timing(struct mtk_i2c *i2c, unsigned long parent)
{
	struct mtk_i2c_ac_timing *ac = &i2c->ac_timing;

	if (parent != 124800000UL || i2c->clk_src_div != 5 ||
	    i2c->speed_hz != 3400000 || i2c->have_pmic ||
	    !i2c->use_push_pull || !i2c->hs_only)
		return -EINVAL;
	ac->inter_clk_div = (5 - 1) * 0x101;
	ac->htiming = i2c->timing_reg = 0x0003;
	ac->ltiming = i2c->ltiming_reg = 0x0003;
	ac->hs = i2c->high_speed_reg = 0;
	ac->ext = 0x1801;
	ac->sda_timing = 0;
	return 0;
}
