/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef C4_MONITOR_USB_H
#define C4_MONITOR_USB_H
/* The freezable worker owns the snapshot. Only a successful sample
 * after resume can revalidate it. Compare monotonic boot time, which
 * includes time spent in suspend, without unsigned underflow.
 */
static inline bool c4_monitor_fresh(unsigned int errors, bool valid, u64 stamp)
{
	u64 now = ktime_get_boottime_ns();

	return !errors && valid && now >= stamp &&
	       now - stamp < 30ULL * NSEC_PER_SEC;
}

/* This function only looks up a recent AICR result. It cannot trigger
 * hardware reads and must run after the monitor mutex is released.
 */
static int c4_cached_input(const struct c4_sample *s, unsigned int errors)
{
	u32 ua;

	if (errors || !s->plugged || !s->present || s->vbus_uv < 4000000 ||
	    c4_mt6370_get_input_limit(&ua) || ua < 100000 || ua > 3250000 ||
	    (ua - 100000) % 50000)
		return -ENODATA;
	return ua;
}

/* Cross-check the last completed worker snapshot with the provider.
 * Do not require CHARGING. A valid input limit can exist at DONE.
 */
static int c4_input_read(const struct c4_sample *s, unsigned int errors,
			 bool valid, u64 stamp, u32 published_ua)
{
	int ua;

	if (!published_ua || !c4_monitor_fresh(errors, valid, stamp))
		return -ENODATA;
	ua = c4_cached_input(s, errors);
	return ua > 0 && (u32)ua == published_ua ? ua : -ENODATA;
}
#endif
