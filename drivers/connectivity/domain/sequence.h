/* SPDX-License-Identifier: GPL-2.0-only */
/* Shared implementation: Linux provides regmap operations, host test provides fake registers. */
#ifndef C4_SEQUENCE_H
#define C4_SEQUENCE_H
#define CON_CTRL 0x32c
#define CON_STA  0x180
#define CON_STA2 0x184
#define CON_ACK  0x2u
#define CON_OFF  0x112u
#define CON_ON   0x10du
#define CON_MASK 0x11fu
#define P0_EN    0x220
#define P0_ACK   0x228
#define P1_EN    0x250
#define P1_ACK   0x258
#define P0_SET   0x2a0
#define P0_CLR   0x2a4
#define P1_SET   0x2a8
#define P1_CLR   0x2ac
#define P0_A     0x02000u
#define P0_B     0x14000u
#define P0_ALL   (P0_A | P0_B)
#define P1_ALL   0x40000u
#define C4_POLLS 1000
struct c4_sequence {
	void *cookie;
	int (*read)(void *, bool, unsigned int, unsigned int *);
	int (*control)(void *, unsigned int, bool);
	int (*protect)(void *, unsigned int, unsigned int);
	void (*pause)(void *);
	bool fault;
	bool cold;
	bool attempted;
	unsigned int failed_port, failed_bits, failed_en, failed_ack, failed_poll;
	int failed_rc;
};

static int c4_read_eq(struct c4_sequence *s, bool spm, unsigned int reg,
		      unsigned int mask, unsigned int expected)
{
	unsigned int val;
	int ret = s->read(s->cookie, spm, reg, &val);

	if (ret)
		return ret;
	return (val & mask) == expected ? 0 : -EUCLEAN;
}

static int c4_power_matches(struct c4_sequence *s, bool on)
{
	int ret = c4_read_eq(s, true, CON_STA, CON_ACK, on ? CON_ACK : 0);

	return ret ? ret : c4_read_eq(s, true, CON_STA2, CON_ACK, on ? CON_ACK : 0);
}

static int c4_power_ready(struct c4_sequence *s, bool on)
{
	int ret = c4_read_eq(s, true, CON_CTRL, CON_MASK, on ? CON_ON : CON_OFF);

	return ret ? ret : c4_power_matches(s, on);
}

static int c4_protected(struct c4_sequence *s, bool want)
{
	int ret = c4_read_eq(s, false, P0_EN, P0_ALL, want ? P0_ALL : 0);

	if (!ret && want)
		ret = c4_read_eq(s, false, P0_ACK, P0_ALL, P0_ALL);
	if (!ret)
		ret = c4_read_eq(s, false, P1_EN, P1_ALL, want ? P1_ALL : 0);
	/* Stock branch at +0xfc advances on BIT(18) CLEAR. */
	if (!ret && want)
		ret = c4_read_eq(s, false, P1_ACK, P1_ALL, 0);
	return ret;
}

/* R60 boot-off sample has no requests. It is not a protected-off snapshot. */
static int c4_boot_off(struct c4_sequence *s)
{
	int ret = c4_power_ready(s, false);

	if (!ret)
		ret = c4_protected(s, false);
	if (!ret)
		ret = c4_read_eq(s, false, P0_ACK, P0_ALL, 0x10000);
	if (!ret)
		ret = c4_read_eq(s, false, P1_ACK, P1_ALL, P1_ALL);
	return ret;
}

static int c4_stable(struct c4_sequence *s, bool on)
{
	int i, ret;

	for (i = 0; i < 2; i++) {
		if (!on && s->cold)
			ret = c4_boot_off(s);
		else {
			ret = c4_power_ready(s, on);
			if (!ret)
				ret = c4_protected(s, !on);
		}
		if (ret)
			return ret;
	}
	return 0;
}

static int c4_wait_power(struct c4_sequence *s, bool on)
{
	int i, ret;

	for (i = 0; i < C4_POLLS; i++) {
		ret = c4_power_matches(s, on);
		if (ret != -EUCLEAN)
			return ret;
		s->pause(s->cookie);
	}
	return -ETIMEDOUT;
}

static int c4_signal(struct c4_sequence *s, unsigned int mask, bool assert_bit)
{
	int ret;

	s->attempted = true;
	ret = s->control(s->cookie, mask, assert_bit);

	return ret ? ret : c4_read_eq(s, true, CON_CTRL, mask, assert_bit ? mask : 0);
}

static int c4_bus_step(struct c4_sequence *s, unsigned int command, unsigned int bits)
{
	bool set = command == P0_SET || command == P1_SET;
	bool group0 = command == P0_SET || command == P0_CLR;
	unsigned int enable = group0 ? P0_EN : P1_EN;
	unsigned int status = group0 ? P0_ACK : P1_ACK;
	unsigned int en = 0, ack = 0, stable = 0, i = 0;
	int ret;

	s->attempted = true;
	ret = s->protect(s->cookie, command, bits);
	if (ret)
		goto fail;
	for (i = 0; i < C4_POLLS; i++) {
		ret = s->read(s->cookie, false, enable, &en);
		if (ret)
			goto fail;
		if (set) {
			ret = s->read(s->cookie, false, status, &ack);
			if (ret)
				goto fail;
		}
		/* C4 OEM normal path: group 0 ACK high, group 1 ACK low.
		 * Never use the OEM debug step=5 fallback to skip an ACK.
		 * Stock CLR has no ACK test. Check the request twice instead.
		 */
		if ((en & bits) == (set ? bits : 0) &&
		    (!set || (ack & bits) == (group0 ? bits : 0))) {
			if (++stable == 2)
				return 0;
		} else {
			stable = 0;
		}
		s->pause(s->cookie);
	}
	ret = -ETIMEDOUT;
fail:
	if (!s->failed_rc) {
		s->failed_rc = ret;
		s->failed_port = command;
		s->failed_bits = bits;
		s->failed_en = en & bits;
		s->failed_ack = ack & bits;
		s->failed_poll = i;
	}
	return ret;
}

/* Stock MT6765 order. Clearing protection is deliberately not the exact reverse. */
static int c4_bus(struct c4_sequence *s, bool protect)
{
	int ret;

	if (protect) {
		ret = c4_bus_step(s, P0_SET, P0_A);
		if (!ret)
			ret = c4_bus_step(s, P1_SET, P1_ALL);
		if (!ret)
			ret = c4_bus_step(s, P0_SET, P0_B);
	} else {
		ret = c4_power_ready(s, true);
		if (!ret)
			ret = c4_bus_step(s, P0_CLR, P0_B);
		if (!ret)
			ret = c4_bus_step(s, P0_CLR, P0_A);
		if (!ret)
			ret = c4_bus_step(s, P1_CLR, P1_ALL);
	}
	return ret ? ret : c4_protected(s, protect);
}

static int c4_power(struct c4_sequence *s, bool on)
{
	int ret = (on && s->cold) ? c4_boot_off(s) : c4_protected(s, true);

	if (ret)
		return ret;
	if (on) {
		s->cold = false;
		ret = c4_signal(s, 4, true);
		if (!ret)
			ret = c4_signal(s, 8, true);
		if (!ret)
			ret = c4_wait_power(s, true);
		if (!ret)
			ret = c4_signal(s, 16, false);
		if (!ret)
			ret = c4_signal(s, 2, false);
		if (!ret)
			ret = c4_signal(s, 1, true);
	} else {
		ret = c4_signal(s, 2, true);
		if (!ret)
			ret = c4_signal(s, 16, true);
		if (!ret)
			ret = c4_signal(s, 1, false);
		if (!ret)
			ret = c4_signal(s, 4, false);
		if (!ret)
			ret = c4_signal(s, 8, false);
		if (!ret)
			ret = c4_wait_power(s, false);
	}
	return ret ? ret : c4_power_ready(s, on);
}

static int c4_restore(struct c4_sequence *s, bool on)
{
	int ret = c4_power_ready(s, on);

	if (ret && ret != -EUCLEAN)
		return ret;
	if (!on && !ret && !c4_boot_off(s)) {
		s->cold = true;
		return c4_stable(s, false);
	}
	if (ret || !on) {
		ret = c4_bus(s, true);
		if (!ret)
			ret = c4_power(s, on);
	}
	if (!ret && on)
		ret = c4_bus(s, false);
	return ret ? ret : c4_stable(s, on);
}

/* Caller holds the genpd lock. A failed recovery blocks further transitions. */
static int c4_transition(struct c4_sequence *s, bool on)
{
	int ret;

	if (s->fault)
		return -EIO;
	s->attempted = false;
	s->failed_rc = 0;
	ret = c4_stable(s, !on);
	if (ret)
		return ret;
	ret = on ? c4_power(s, true) : c4_bus(s, true);
	if (!ret)
		ret = on ? c4_bus(s, false) : c4_power(s, false);
	if (!ret)
		ret = c4_stable(s, on);
	if (ret && s->attempted && c4_restore(s, !on)) {
		s->fault = true;
		return -EIO;
	}
	return ret;
}
#endif
