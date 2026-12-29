/* SPDX-License-Identifier: GPL-2.0-only */
/* A virtual genpd consumer is necessary only across a real WMT cycle.
 * Do not present a runtime-suspended virtual consumer to noirq resume.
 * All operations serialized by c4_vote_lock. No manual PM state change.
 */
#include "c4-unlink.h"
static struct platform_device *c4_host;

static int c4_drop_link(void)
{
	int rc;

	if (!c4_domain)
		return c4_voted ? -EBUSY : 0;
	if (c4_voted)
		return -EBUSY;
	rc = c4_conn_verify_power(c4_domain, false);
	if (!rc)
		rc = c4_unlink_idle(&c4_domain);
	if (rc)
		c4_fault = true;
	return rc;
}

static int c4_open_link(void)
{
	struct device *d;
	int rc;

	if (!c4_host || c4_domain || c4_voted || c4_fault)
		return -EBUSY;
	d = dev_pm_domain_attach_by_id(&c4_host->dev, 0);
	if (IS_ERR_OR_NULL(d))
		return d ? PTR_ERR(d) : -ENODEV;
	c4_domain = d;
	rc = c4_conn_verify_power(d, false);
	if (!rc && (!pm_runtime_suspended(d) || atomic_read(&d->power.usage_count)))
		rc = -EBUSY;
	if (rc) {
		c4_fault = true;
		/* No vote has been cast. If the virtual device itself is
		 * idle, remove it, preserving the error even on success.
		 */
		if (c4_unlink_idle(&c4_domain))
			return -EIO;
	}
	return rc;
}
