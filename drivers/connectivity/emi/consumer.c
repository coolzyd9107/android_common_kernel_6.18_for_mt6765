int c4_conn_emi_attest(void)
{
	struct c4_range ranges[2];
	int rc;

	mutex_lock(&c4_check_lock);
	rc = c4_describe(ranges);
	if (!rc)
		rc = c4_active_policy(ranges);
	mutex_unlock(&c4_check_lock);
	return rc;
}
EXPORT_SYMBOL_GPL(c4_conn_emi_attest);
