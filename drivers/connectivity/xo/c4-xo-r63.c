// SPDX-License-Identifier: GPL-2.0-only
#include "sample.h"
static DEFINE_MUTEX(c4_ticket_lock);
static struct c4_ticket ticket;

/* Only evaluate the observed idle condition while CONN is verified off.
 * The running SRCLKEN signal may gate dynamically and is not an ON test.
 */
static int c4_idle_route(struct c4_ticket *t)
{
	struct c4_snapshot a = { }, b = { };
	int ret;

	if (t->requested)
		return -EBUSY;
	t->admitted = false;
	ret = c4_read_pair(&a, &b);
	if (!ret)
		ret = c4_admit(t, &a, &b);
	if (!ret && (a.srclken & 1)) {
		t->admitted = false;
		ret = -EBUSY;
	}
	return ret;
}
int c4_wmt_clock_preflight(void);
int c4_wmt_clock_preflight(void)
{
	int ret;

	mutex_lock(&c4_ticket_lock);
	ret = c4_idle_route(&ticket);
	mutex_unlock(&c4_ticket_lock);
	return ret;
}
EXPORT_SYMBOL_GPL(c4_wmt_clock_preflight);

int c4_wmt_xo_request(unsigned int id, bool on);
int c4_wmt_xo_request(unsigned int id, bool on)
{
	struct c4_ticket idle = {};
	int ret = 0;

	mutex_lock(&c4_ticket_lock);
	if (id != C4_XO_WCN)
		ret = -EINVAL;
	else if (!ticket.admitted || ticket.requested == on)
		ret = -EALREADY;
	else
		ret = c4_idle_route(&idle);
	if (!ret)
		ret = c4_request(&ticket, id, on);
	if (!ret && !on)
		ticket.admitted = false;
	mutex_unlock(&c4_ticket_lock);
	return ret;
}
EXPORT_SYMBOL_GPL(c4_wmt_xo_request);

static int __init c4_provider_init(void)
{
	struct c4_snapshot a = { }, b = { };
	struct c4_ticket probe = { };
	int ret = c4_read_pair(&a, &b);

	if (ret)
		return ret;
	c4_report(&a, &b);
	ret = c4_admit(&probe, &a, &b);
	pr_info("C4 XO_WCN initial route check=%d (software vote only)\n", ret);
	return ret;
}
static void __exit c4_provider_exit(void) {}

#include <linux/of.h>
static int c4_probe_result = -ENODEV;
module_param_named(probe_result, c4_probe_result, int, 0444);
bool c4_clock_available(void);
bool c4_clock_available(void)
{
	return smp_load_acquire(&c4_probe_result) == 0;
}
EXPORT_SYMBOL_GPL(c4_clock_available);
static int __init c4_radio_init(void)
{
	int rc;

	if (!of_machine_is_compatible("keenplus,c4"))
		return 0;
	rc = c4_provider_init();
	smp_store_release(&c4_probe_result, rc);
	if (rc)
		pr_err("C4 radio c4_provider_init unavailable rc=%d\n", rc);
	return 0;
}
module_init(c4_radio_init);
static void __exit c4_radio_exit(void)
{
	if (c4_probe_result == 0)
		c4_provider_exit();
}
module_exit(c4_radio_exit);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("C4 original WMT XO_WCN boolean request, no hardware gate writes");
