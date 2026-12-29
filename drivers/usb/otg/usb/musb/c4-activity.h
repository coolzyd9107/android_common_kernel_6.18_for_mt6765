/* SPDX-License-Identifier: GPL-2.0-only */
/* C4 fixed peripheral controller. Called with the controller lock held.
 * One nonzero successful bulk completion may defer suspend for 12 s.
 * No cable-presence hold, no background refresh, no power register access.
 */
#define C4_ACTIVE_MS 12000U
struct c4_activity {
	unsigned long last;
	unsigned long last_log;
	bool seen;
};

static inline bool c4_activity_update(struct c4_activity *a, unsigned long now,
		bool peripheral, bool can_wake, bool bulk, unsigned int ep,
		int status, unsigned int actual, bool *log)
{
	*log = false;
	if (!peripheral || !can_wake || !bulk || !ep || status || !actual)
		return false;
	/* Unsigned deltas remain valid across a wrap of jiffies. */
	if (a->seen && now - a->last < HZ)
		return false;
	if (!a->seen || now - a->last_log >= 30 * HZ) {
		a->last_log = now;
		*log = true;
	}
	a->last = now;
	a->seen = true;
	return true;
}
