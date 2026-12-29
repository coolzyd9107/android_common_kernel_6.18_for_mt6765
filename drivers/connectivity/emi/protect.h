/* SPDX-License-Identifier: GPL-2.0-only */
/* Integrate the MT6765 EMI driver for the two board-owned radio pools.
 * Driver inputs: R86 DT reservations and the two stock MT6765 access lists.
 * No caller-controlled arguments, clear operation, debug or unlock path. */
static bool c4_board_pools(const struct c4_range r[2])
{
	return c4_layout_ok(r) && r[0].base == 0xbf000000ULL &&
		r[1].base == 0xbe000000ULL;
}

static void c4_expected(const struct c4_range *r, struct c4_window_status *out)
{
	out->start = (r->base - DRAM_OFFSET) >> EMI_MPU_ALIGN_BITS;
	out->end = (r->base + r->length - 1 - DRAM_OFFSET) >> EMI_MPU_ALIGN_BITS;
	/* Same policy as the immutable C4 WMT and Gen4M objects. */
	SET_ACCESS_PERMISSION(out->apc, LOCK,
		FORBIDDEN, FORBIDDEN, FORBIDDEN, FORBIDDEN,
		FORBIDDEN, FORBIDDEN, FORBIDDEN, FORBIDDEN,
		FORBIDDEN, FORBIDDEN, FORBIDDEN, FORBIDDEN,
		FORBIDDEN, NO_PROTECTION, FORBIDDEN, NO_PROTECTION);
}

/* Some MediaTek TF-A implementations keep the lock in trusted firmware.
 * Only accept a software-latched policy on this boot after this driver
 * successfully submitted both groups with LOCK on a previously empty slot.
 * Keep the first readback immutable and reject later mode changes.
 */
static bool c4_sent[2];
static bool c4_fw_latch[2];
static bool c4_done;

static int c4_active_policy(const struct c4_range r[2])
{
	unsigned int i;
	if (!c4_done || !c4_board_pools(r))
		return -ENODEV;
	for (i = 0; i < 2; i++) {
		struct c4_window_status first, next, expected;

		c4_expected(&r[i], &expected);
		if (c4_fw_latch[i] && c4_sent[i])
			expected.apc[0] &= 0xffffffU;
		if (c4_read_status(&r[i], &first) || c4_read_status(&r[i], &next) ||
		    memcmp(&first, &expected, sizeof(expected)) ||
		    memcmp(&next, &expected, sizeof(expected)))
			return -EACCES;
	}
	if (!c4_fw_latch[0] && !c4_fw_latch[1])
		return c4_matches(r);
	return 0;
}

static int c4_stable_slot(const struct c4_range *r, bool *empty)
{
	struct c4_window_status first, second, expected, zero = {};
	int rc;

	rc = c4_read_status(r, &first);
	if (!rc)
		rc = c4_read_status(r, &second);
	if (rc)
		return rc;
	if (memcmp(&first, &second, sizeof(first)))
		return -EAGAIN;
	c4_expected(r, &expected);
	*empty = !memcmp(&first, &zero, sizeof(first));
	if (!*empty && c4_sent[C4_CONN_REGION - r->region] && !(first.apc[0] >> 31)) {
		expected.apc[0] &= 0xffffffU;
		c4_fw_latch[C4_CONN_REGION - r->region] = true;
	}
	if (!*empty && memcmp(&first, &expected, sizeof(first)))
		return -EBUSY;
	return 0;
}

/* Reserved areas are excluded from the normal allocator already. Check
 * that they do not intersect a different owner's region. No region table
 * is retained or printed. */
static int c4_check_owners(const struct c4_range r[2])
{
	u32 slot;
	bool known = false;

	for (slot = 0; slot < EMI_MPU_REGION_NUM; slot++) {
		unsigned int i;
		u32 first, last;

		if (slot == C4_CONN_REGION || slot == C4_WIFI_REGION)
			continue;
		if (c4_bounds(slot, &first, &last) || first > last)
			return -EIO;
		if (!first && !last)
			continue;
		known = true;
		for (i = 0; i < 2; i++) {
			struct c4_window_status exp;

			c4_expected(&r[i], &exp);
			if (first > exp.end || last < exp.start)
				continue;
			/* Only the documented full AP background may enclose a
			 * reservation. It must have its stock locked policy. */
			if (slot == 31 && first == 0 && last == 0xbfff &&
			    c4_stock_background())
				continue;
			return -EADDRINUSE;
		}
	}
	/* A firmware stub returning zero for every bound is not a reader. */
	return known ? 0 : -EOPNOTSUPP;
}

static int c4_install(const struct c4_range r[2])
{
	bool empty[2] = {};
	unsigned int i;
	int rc;

	if (c4_done)
		return c4_active_policy(r);
	if (!c4_board_pools(r))
		return -EINVAL;
	for (i = 0; i < 2; i++) {
		rc = c4_stable_slot(&r[i], &empty[i]);
		if (rc)
			return rc;
	}
	rc = c4_check_owners(r);
	if (rc)
		return rc;
	for (i = 0; i < 2; i++) {
		struct c4_window_status expected;
		bool blank;

		if (!empty[i])
			continue;
		rc = c4_stable_slot(&r[i], &blank);
		if (rc || !blank)
			return -EBUSY;
		c4_expected(&r[i], &expected);
		rc = c4_factory_protect(&r[i], &expected);
		if (rc)
			return rc;
		c4_sent[i] = true;
		rc = c4_stable_slot(&r[i], &blank);
		if (rc || blank)
			return -EACCES;
	}
	c4_done = true;
	return c4_active_policy(r);
}
