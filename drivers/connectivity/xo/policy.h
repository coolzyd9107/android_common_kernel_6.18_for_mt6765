/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef C4_XO_POLICY_H
#define C4_XO_POLICY_H
/* The 4.19 WMT callback is a software request, not a direct PMIC gate. */
#define C4_XO_WCN 1u
#define C4_CW00 0x788u
#define C4_EN_M 0x20u
#define C4_MODE(v) (((v) >> 3) & 3u)
#define C4_SRCLKEN 0x44au
#define C4_WCN_MASK 0x38u
#define C4_WRAP_CONN 0x2u
#define C4_WRAP_EN 0x188u
struct c4_snapshot {
	unsigned int en, adr0, data0, adr1, data1, cw, srclken;
};
struct c4_ticket {
	bool admitted;
	bool requested;
};

static bool c4_wrap_same(const struct c4_snapshot *a, const struct c4_snapshot *b)
{
	return !((a->en ^ b->en) & C4_WRAP_CONN) &&
		a->adr0 == b->adr0 && a->data0 == b->data0 &&
		a->adr1 == b->adr1 && a->data1 == b->data1;
}

static bool c4_r63_slots(const struct c4_snapshot *s)
{
	return (s->en & C4_WRAP_CONN) &&
		s->adr0 == C4_SRCLKEN && s->data0 == 0 &&
		s->adr1 == C4_SRCLKEN && s->data1 == 1;
}

static const char *c4_pair(const struct c4_snapshot *s)
{
	if (c4_r63_slots(s))
		return "srclken_conn";
	if (!(s->en & C4_WRAP_CONN))
		return "inactive";
	if (s->data0 == C4_EN_M && s->data1 == C4_EN_M) {
		if (s->adr0 == C4_CW00 + 4 && s->adr1 == C4_CW00 + 2)
			return "clear-set";
		if (s->adr0 == C4_CW00 + 2 && s->adr1 == C4_CW00 + 4)
			return "set-clear";
	}
	return "other";
}

#ifndef C4_WRAP_ONLY
static const char *c4_mode(unsigned int cw)
{
	static const char * const names[] = {
		"WCN_EN_M", "WCN_EN_BB_G", "WCN_SRCLKEN_CONN", "WCN_BUF24_EN"
	};
	return names[C4_MODE(cw)];
}

static int c4_admit(struct c4_ticket *t, const struct c4_snapshot *a,
		    const struct c4_snapshot *b)
{
	if (t->requested)
		return -EBUSY;
	t->admitted = false;
	if (!c4_wrap_same(a, b) || ((a->cw ^ b->cw) & C4_WCN_MASK) ||
	    ((a->srclken ^ b->srclken) & 1))
		return -EAGAIN;
	/* R63 C4: the wrapper requests SRCLKEN through TOP_SPI_CON1[0].
	 * WCN_BUF24_EN is the observed selector. EN_M is not our control.
	 * This identifies the existing route only, not actual XO output.
	 */
	if (!c4_r63_slots(a) || C4_MODE(a->cw) != 3 || (a->cw & C4_EN_M))
		return -EOPNOTSUPP;
	t->admitted = true;
	return 0;
}

static int c4_request(struct c4_ticket *t, unsigned int id, bool value)
{
	if (id != C4_XO_WCN)
		return -EINVAL;
	if (!t->admitted)
		return -EAGAIN;
	/* Stock is a single boolean shared by all radios at WMT level. */
	t->requested = value;
	return 0;
}
#endif
#endif
