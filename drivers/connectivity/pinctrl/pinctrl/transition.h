// SPDX-License-Identifier: GPL-2.0-only
/* R64 measured initial state and OEM masked transition. The caller must
 * hold the pin controller's lock for the entire transaction, including
 * both snapshots. Never treat a cold read as an active-cycle readback.
 */
enum c4_phase { COLD, HELD, RELEASED, UNKNOWN };
enum c4_cmd { CHECK_OFF, ACQUIRE, RELEASE, GPS_SAFE };
struct c4_fields {
	u32 m15, m14, dir, drv0, drv1, gpsmode, gpsdir, gpsout;
};

static void sample(struct mtk_pinctrl *hw, struct c4_fields *s)
{
	s->m15 = readl(hw->base[0] + 0x3f0) & 0x77;
	s->m14 = readl(hw->base[0] + 0x3e0) & 0x77777770;
	s->dir = readl(hw->base[0] + 0x030) & 0x03fe0000;
	s->drv0 = readl(hw->base[1] + 0x000) & 0x38fc0000;
	s->drv1 = readl(hw->base[1] + 0x010) & 7;
	s->gpsmode = (readl(hw->base[0] + 0x3b0) >> 12) & 15;
	s->gpsdir = (readl(hw->base[0] + 0x020) >> 27) & 1;
	s->gpsout = (readl(hw->base[0] + 0x120) >> 27) & 1;
}

static bool matches(struct mtk_pinctrl *hw, enum c4_phase phase)
{
	struct c4_fields a, b;
	bool on = phase == HELD;

	sample(hw, &a);
	sample(hw, &b);
	return !memcmp(&a, &b, sizeof(a)) &&
		!a.gpsmode && a.gpsdir && !a.gpsout && !a.dir &&
		a.m15 == (on ? 0x11 : 0) &&
		a.m14 == (on ? 0x11111110 : 0) &&
		a.drv0 == (phase == COLD ? 0 : 0x08240000) &&
		a.drv1 == (phase == COLD ? 0 : 1);
}

static void c4_merge(void __iomem *addr, u32 mask, u32 set)
{
	writel((readl(addr) & ~mask) | (set & mask), addr);
}

static int c4_locked(struct mtk_pinctrl *hw, enum c4_phase *phase,
		     unsigned int op)
{
	enum c4_phase next = op == ACQUIRE ? HELD : RELEASED;

	if (*phase == UNKNOWN)
		return -EUCLEAN;
	if (op > GPS_SAFE)
		return -EINVAL;
	if (op != GPS_SAFE && ((op == RELEASE) != (*phase == HELD)))
		return -EBUSY;
	if (!matches(hw, *phase))
		return -EBUSY;
	if (op == CHECK_OFF || op == GPS_SAFE)
		return 0;

	/* Keep the two OEM grouped writes in order. MODE15 also holds
	 * eMMC pins 122..127. Leave direction and all other pins alone.
	 */
	c4_merge(hw->base[0] + 0x3f0, 0x77, op == ACQUIRE ? 0x11 : 0);
	c4_merge(hw->base[0] + 0x3e0, 0x77777770,
		 op == ACQUIRE ? 0x11111110 : 0);
	if (op == ACQUIRE) {
		c4_merge(hw->base[1] + 0x000, 0x38fc0000, 0x08240000);
		c4_merge(hw->base[1] + 0x010, 7, 1);
	}
	/* OEM does not revert the four drive fields. A failed readback
	 * blocks all further changes and retains the WMT rail references.
	 */
	if (!matches(hw, next)) {
		*phase = UNKNOWN;
		return -EUCLEAN;
	}
	*phase = next;
	return 0;
}
