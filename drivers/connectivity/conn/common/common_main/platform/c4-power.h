// SPDX-License-Identifier: GPL-2.0-only
/* C4 shared-XO WMT only. A failed removal is never retried implicitly. */
static DEFINE_MUTEX(c4_power_lock);
static bool c4_pinned, c4_stopping;
static struct c4_power_state {
	bool mapped, pair, pins, xo, efuse, radio, domain, ahb, up, fault;
} c4p;

extern int c4_wmt_release_idle(void);
extern bool c4_wmt_supply_faulted(void);
extern int c4_conn_pin_stage(unsigned int op);
static int c4_stop(int cause)
{
	int rc = 0;

	if (c4p.radio)
		return -EBUSY;
	if (c4p.ahb) {
		rc = wmt_consys_ic_ops->consys_ic_ahb_clock_ctrl(DISABLE);
		if (rc)
			goto fault;
		c4p.ahb = false;
	}
	if (c4p.domain) {
		rc = wmt_consys_ic_ops->consys_ic_hw_power_ctrl(DISABLE);
		if (rc)
			goto fault;
		c4p.domain = false;
	}
	/* Includes a failed resume: no rail drops without verified OFF and
	 * no live runtime-PM reference, even if the callback returned error.
	 */
	if (c4p.pair) {
		rc = c4_wmt_domain_idle(false);
		if (rc)
			goto fault;
	}
	if (c4p.efuse) {
		rc = wmt_consys_ic_ops->consys_ic_hw_vcn28_ctrl(DISABLE);
		if (rc)
			goto fault;
		c4p.efuse = false;
	}
	if (c4p.pair) {
		rc = c4_wmt_28_off();
		if (rc)
			goto fault;
	}
	if (c4p.xo) {
		rc = wmt_consys_ic_ops->consys_ic_clock_buffer_ctrl(DISABLE);
		if (rc)
			goto fault;
		c4p.xo = false;
	}
	if (c4p.pins) {
		rc = c4_wmt_pins(DISABLE);
		if (rc)
			goto fault;
		c4p.pins = false;
	}
	if (c4p.pair) {
		rc = c4_conn_pin_stage(0);
		if (rc)
			goto fault;
		rc = wmt_consys_ic_ops->consys_ic_hw_vcn18_ctrl(DISABLE);
		if (rc)
			goto fault;
		c4p.pair = false;
	}
	if (c4p.mapped) {
		rc = wmt_consys_ic_ops->consys_ic_cr_remapping(0);
		if (rc)
			goto fault;
		c4p.mapped = false;
	}
	c4p.up = false;
	return cause;
fault:
	c4p.fault = true;
	WMT_PLAT_PR_ERR("C4 power shutdown halted (%d), initial error %d\n", rc, cause);
	return rc;
}

#define C4_STEP(name, expr) ({ \
	int _result = (expr); \
	if (_result) \
		pr_err_ratelimited("C4 WMT %s failed rc=%d\n", #name, _result); \
	_result; \
})
static int c4_start(void)
{
	int rc;

	if (c4p.up)
		return -EALREADY;
	rc = C4_STEP(c4_conn_emi_attest, c4_conn_emi_attest());
	if (rc)
		return rc;
	rc = C4_STEP(c4_wmt_domain_idle, c4_wmt_domain_idle(true));
	if (!rc)
		rc = c4_conn_pin_stage(0); /* Read-only, before rail acquisition. */
	if (!rc)
		rc = C4_STEP(c4_wmt_clock_preflight, c4_wmt_clock_preflight());
	if (rc)
		return rc;
	if (wmt_consys_ic_ops->consys_ic_cr_remapping) {
		rc = C4_STEP(consys_ic_cr_remapping, wmt_consys_ic_ops->consys_ic_cr_remapping(1));
		if (rc)
			return rc;
		c4p.mapped = true;
	}
	if (wmt_consys_ic_ops->consys_ic_reset_emi_coredump) {
		rc = C4_STEP(consys_ic_reset_emi_coredump, wmt_consys_ic_ops->consys_ic_reset_emi_coredump(pEmibaseaddr));
		if (rc)
			goto undo;
	}
	rc = C4_STEP(consys_ic_hw_vcn18_ctrl, wmt_consys_ic_ops->consys_ic_hw_vcn18_ctrl(ENABLE));
	if (rc)
		goto undo;
	c4p.pair = true;
	rc = C4_STEP(c4_wmt_pins, c4_wmt_pins(ENABLE));
	if (rc == -EUCLEAN) {
		c4p.fault = true;
		return rc; /* Mux write was not confirmed. Keep the rails. */
	}
	if (rc)
		goto undo;
	c4p.pins = true;
	udelay(150);
	rc = C4_STEP(consys_ic_clock_buffer_ctrl, wmt_consys_ic_ops->consys_ic_clock_buffer_ctrl(ENABLE));
	if (rc)
		goto undo;
	c4p.xo = true;
	rc = C4_STEP(consys_ic_hw_vcn28_ctrl, wmt_consys_ic_ops->consys_ic_hw_vcn28_ctrl(ENABLE));
	if (rc)
		goto undo;
	c4p.efuse = true;
	rc = C4_STEP(c4_wmt_reset, c4_wmt_reset(ENABLE));
	if (rc)
		goto undo;
	if (wmt_consys_ic_ops->consys_ic_hw_spm_clk_gating_enable)
		wmt_consys_ic_ops->consys_ic_hw_spm_clk_gating_enable();
	rc = C4_STEP(consys_ic_hw_power_ctrl, wmt_consys_ic_ops->consys_ic_hw_power_ctrl(ENABLE));
	if (rc)
		goto undo;
	c4p.domain = true;
	udelay(10);
	rc = C4_STEP(consys_ic_ahb_clock_ctrl, wmt_consys_ic_ops->consys_ic_ahb_clock_ctrl(ENABLE));
	if (rc)
		goto undo;
	c4p.ahb = true;
	rc = C4_STEP(c4_finish, c4_finish());
	if (rc)
		goto undo;
	c4p.up = true;
	return 0;
undo:
	return c4_stop(rc);
}

#undef C4_STEP
INT32 mtk_wcn_consys_hw_reg_ctrl(UINT32 on, UINT32 co_clock_type)
{
	int rc;

	mutex_lock(&c4_power_lock);
	if (c4p.fault)
		rc = -EIO;
	else if (!atomic_read(&g_probe_called) || !wmt_consys_ic_ops ||
		 !wmt_consys_ic_ops->consys_ic_hw_power_ctrl ||
		 !wmt_consys_ic_ops->consys_ic_clock_buffer_ctrl ||
		 !wmt_consys_ic_ops->consys_ic_hw_vcn18_ctrl ||
		 !wmt_consys_ic_ops->consys_ic_hw_vcn28_ctrl ||
		 !wmt_consys_ic_ops->consys_ic_ahb_clock_ctrl ||
		 !wmt_consys_ic_ops->polling_consys_ic_chipid)
		rc = -ENODEV;
	else if (co_clock_type != 1)
		rc = -EOPNOTSUPP;
	else if (c4_stopping)
		rc = -EBUSY;
	else if (on && !c4_pinned && !try_module_get(THIS_MODULE))
		rc = -ENODEV;
	else {
		if (on)
			c4_pinned = true;
		rc = on ? c4_start() : c4_stop(0);
		/* A failed cleanup or uncertain rail state must keep driver
		 * and supplier callbacks alive until recovery.
		 */
		if (c4_pinned && !c4p.up && !c4p.fault &&
		    !c4p.pair && !c4p.mapped && !c4p.pins && !c4p.xo &&
		    !c4p.efuse && !c4p.radio && !c4p.domain && !c4p.ahb &&
		    !c4_wmt_supply_faulted()) {
			int drop = c4_wmt_release_idle();

			if (drop) {
				c4p.fault = true;
				rc = drop;
			} else {
				c4_pinned = false;
				module_put(THIS_MODULE);
			}
		}
	}
	pr_notice_ratelimited("C4 WMT power=%u clock=%u rc=%d active=%u fault=%u\n",
			      on, co_clock_type, rc, c4p.up, c4p.fault);
	mutex_unlock(&c4_power_lock);
	return rc;
}

/* WMT tracks one shared FM/GPS vote itself. It may coexist with the
 * calibration/efuse vote, but may never release that vote.
 */
static int c4_aux_28(bool *owned, bool on)
{
	int rc;

	mutex_lock(&c4_power_lock);
	if (c4p.fault)
		rc = -EIO;
	else if (!c4p.up || !atomic_read(&g_probe_called) || !wmt_consys_ic_ops ||
		 !wmt_consys_ic_ops->consys_ic_hw_vcn28_ctrl)
		rc = -ENODEV;
	else if (*owned == on)
		rc = -EALREADY;
	else {
		rc = wmt_consys_ic_ops->consys_ic_hw_vcn28_ctrl(on);
		if (!rc)
			*owned = on;
		else if (!on)
			c4p.fault = true;
	}
	mutex_unlock(&c4_power_lock);
	return rc;
}
