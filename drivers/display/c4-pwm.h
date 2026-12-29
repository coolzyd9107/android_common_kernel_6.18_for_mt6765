/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef C4_LK_PWM_H
#define C4_LK_PWM_H

/* C4 LK disp_pwm_set_backlight, lk_a.img offsets 0x11c90..0x11d20.
 * This variant commits at +0x0c. Do not substitute the MT8173 layout.
 */
#define C4_PWM_EN       0x00
#define C4_PWM_COMMIT   0x0c
#define C4_PWM_CON1     0x1c
#define C4_PWM_PERIOD   0x3ffU
#define C4_LED_MAX      255U

struct c4_pwm {
	void __iomem *base;
	u32 con, target, applied;
	bool enabled, active, frozen, gone;
};

enum c4_event {
	C4_LEVEL, C4_BLANK, C4_FRAME, C4_FREEZE, C4_THAW, C4_STOP,
};

/* Stock C4 4.19.191 mt_mt65xx_led_set at 0x821370..0x82138c. */
static inline u32 c4_duty(u32 level)
{
	if (level > C4_LED_MAX)
		level = C4_LED_MAX;
	return (level * C4_PWM_PERIOD + C4_LED_MAX / 2) / C4_LED_MAX;
}

static inline u32 c4_level(u32 duty)
{
	u32 value = (duty * C4_LED_MAX + C4_PWM_PERIOD / 2) / C4_PWM_PERIOD;

	return duty && !value ? 1 : value;
}

static inline bool c4_pwm_capture(struct c4_pwm *p, void __iomem *base)
{
	u32 con = readl(base + C4_PWM_CON1);

	if (readl(base + C4_PWM_EN) != 1 || readl(base + C4_PWM_COMMIT) ||
	    (con & 0xffff) != C4_PWM_PERIOD || !(con >> 16) ||
	    (con >> 16) > C4_PWM_PERIOD)
		return false;
	p->base = base;
	p->con = con;
	p->target = con >> 16;
	p->applied = p->target;
	p->enabled = true;
	return true;
}

/* All events are serialized by the same lock. Cache observed partial writes
 * only when both registers contain a value we wrote or previously verified.
 * Never change the divider, PWM source or the external MT6370 configuration.
 */
static inline bool c4_apply(struct c4_pwm *p, u32 duty, bool frame)
{
	void __iomem *base = p->base;
	u32 next = (duty << 16) | C4_PWM_PERIOD;
	u32 en, con, commit;
	bool on = !!duty;

	if (p->con == next && p->enabled == on)
		return true;
	if (on && !frame && (!p->enabled || !(p->con >> 16)))
		return false;
	if (readl(base + C4_PWM_EN) != p->enabled ||
	    readl(base + C4_PWM_CON1) != p->con ||
	    readl(base + C4_PWM_COMMIT))
		return false;

	writel(0, base + C4_PWM_COMMIT);
	writel(next, base + C4_PWM_CON1);
	/* An ordinary slider write cannot write EN=1. */
	if (!on || frame)
		writel(on, base + C4_PWM_EN);
	writel(1, base + C4_PWM_COMMIT);
	writel(0, base + C4_PWM_COMMIT);
	en = readl(base + C4_PWM_EN);
	con = readl(base + C4_PWM_CON1);
	commit = readl(base + C4_PWM_COMMIT);
	if (commit || (en != on && en != p->enabled) ||
	    (con != next && con != p->con))
		return false;
	p->enabled = en;
	p->con = con;
	return en == on && con == next;
}

/* No path except an active post-copy frame can restore a dark output. */
static inline bool c4_event(struct c4_pwm *p, enum c4_event event, u32 level)
{
	if (!p->base || p->gone)
		return true;
	switch (event) {
	case C4_LEVEL:
		p->target = c4_duty(level);
		if (!p->active || p->frozen || !p->enabled || !(p->con >> 16))
			return true;
		if (!p->target)
			p->active = false;
		return c4_apply(p, p->target, false);
	case C4_BLANK:
		p->active = false;
		return p->frozen || c4_apply(p, 0, false);
	case C4_FRAME:
		if (p->frozen)
			return true;
		if (!p->target) {
			p->active = false;
			return c4_apply(p, 0, true);
		}
		p->active = c4_apply(p, p->target, true);
		return p->active;
	case C4_FREEZE:
		if (p->frozen)
			return true;
		p->active = false;
		p->frozen = true;
		return c4_apply(p, 0, false);
	case C4_THAW:
		p->frozen = false;
		return true;
	case C4_STOP:
		p->active = false;
		p->gone = true;
		return true;
	}
	return false;
}
#endif
