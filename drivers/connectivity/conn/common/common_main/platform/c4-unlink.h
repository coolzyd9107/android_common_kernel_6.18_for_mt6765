/* SPDX-License-Identifier: GPL-2.0-only */
/* The 6.18 attach-by-id object is registered with the genpd bus.
 * dev_pm_domain_detach is void, but its provider can refuse while
 * suspending. Keep a temporary reference and check both postconditions.
 */
static int c4_unlink_idle(struct device **slot)
{
	struct device *d;
	int rc;

	if (!slot || !*slot)
		return -ENODEV;
	d = *slot;
	if (!d->pm_domain || !pm_runtime_suspended(d) ||
	    atomic_read(&d->power.usage_count))
		return -EBUSY;
	get_device(d);
	dev_pm_domain_detach(d, false);
	rc = d->pm_domain || device_is_registered(d) ? -EIO : 0;
	/* The detach was attempted. Do not call it again on an uncertain
	 * object. A failure here permanently latches the caller.
	 */
	*slot = NULL;
	put_device(d);
	return rc;
}
