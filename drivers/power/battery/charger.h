/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef C4_CHARGER_VALUES_H
#define C4_CHARGER_VALUES_H
/* These are programmed setpoints only. Do not use them as measurements,
 * supply capabilities, battery ratings, or proof of a charging protocol.
 */
struct c4_setpoints {
	u32 cv, mivr, ichg, ieoc;
};

static inline bool c4_setpoints_valid(const struct c4_setpoints *p)
{
	return p->cv >= 3900000 && p->cv <= 4710000 && !(p->cv % 10000) &&
		p->mivr >= 3900000 && p->mivr <= 13400000 && !(p->mivr % 100000) &&
		p->ichg >= 500000 && p->ichg <= 5000000 && !(p->ichg % 100000) &&
		p->ieoc >= 100000 && p->ieoc <= 850000 && !(p->ieoc % 50000);
}

static inline bool c4_setpoints_changed(struct c4_setpoints a, struct c4_setpoints b)
{
	return a.cv != b.cv || a.mivr != b.mivr || a.ichg != b.ichg || a.ieoc != b.ieoc;
}

static inline struct c4_setpoints c4_setpoints_read(const struct c4_sample *s,
						    unsigned int errors, bool valid, u64 stamp)
{
	struct c4_setpoints x;
	u64 now = ktime_get_boottime_ns();

	if (errors || !valid || !s->present || !s->plugged || s->vbus_uv < 4000000 ||
	    s->status != POWER_SUPPLY_STATUS_CHARGING || now < stamp ||
	    now - stamp >= 30ULL * NSEC_PER_SEC ||
	    c4_mt6370_peek_settings(&x.cv, &x.mivr, &x.ichg, &x.ieoc) ||
	    !c4_setpoints_valid(&x))
		return (struct c4_setpoints){};
	return x;
}
#endif
