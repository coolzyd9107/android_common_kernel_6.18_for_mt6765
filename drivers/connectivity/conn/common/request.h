// SPDX-License-Identifier: GPL-2.0-only
/* connadp serializes explicit WMT votes. A genpd workqueue or noirq
 * callback cannot independently collapse an active radio domain.
 */
static DEFINE_SPINLOCK(c4_request_lock);
static struct task_struct *c4_owner;
static bool c4_target, c4_taken;

bool c4_take_vote(bool on);
bool c4_take_vote(bool on)
{
	unsigned long flags;
	bool allow;

	spin_lock_irqsave(&c4_request_lock, flags);
	allow = c4_owner == current && c4_target == on && !c4_taken;
	if (allow)
		c4_taken = true;
	spin_unlock_irqrestore(&c4_request_lock, flags);
	return allow;
}
EXPORT_SYMBOL_GPL(c4_take_vote);

int c4_runtime_vote(struct device *dev, bool on, bool *held);
int c4_runtime_vote(struct device *dev, bool on, bool *held)
{
	unsigned long flags;
	int rc;
	bool taken;

	if (!dev || !held || on == *held)
		return -EINVAL;
	rc = c4_conn_verify_power(dev, !on);
	if (rc)
		return rc;
	spin_lock_irqsave(&c4_request_lock, flags);
	if (c4_owner) {
		spin_unlock_irqrestore(&c4_request_lock, flags);
		return -EBUSY;
	}
	c4_owner = current;
	c4_target = on;
	c4_taken = false;
	spin_unlock_irqrestore(&c4_request_lock, flags);

	if (on) {
		rc = pm_runtime_resume_and_get(dev);
		if (rc >= 0)
			*held = true;
	} else {
		rc = pm_runtime_put_sync_suspend(dev);
		*held = false; /* put consumes the reference even on failure */
	}
	spin_lock_irqsave(&c4_request_lock, flags);
	taken = c4_taken;
	c4_owner = NULL;
	c4_taken = false;
	spin_unlock_irqrestore(&c4_request_lock, flags);
	if (rc < 0)
		return rc;
	/* runtime_suspend can succeed even when the domain callback failed
	 * or was never invoked. Require both invocation and hardware state.
	 */
	rc = c4_conn_verify_power(dev, on);
	if (rc)
		return rc;
	return taken ? 0 : -EIO;
}
EXPORT_SYMBOL_GPL(c4_runtime_vote);
