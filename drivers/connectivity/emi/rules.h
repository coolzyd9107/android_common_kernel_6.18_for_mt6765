/* SPDX-License-Identifier: GPL-2.0-only */
/* The limited eligibility test is shared verbatim with host-side fault tests. */
#define C4_CONN_REGION 25U
#define C4_WIFI_REGION 24U
#define C4_CONN_LENGTH (4U * 1024 * 1024)
#define C4_WIFI_LENGTH (3U * 1024 * 1024)
struct c4_range {
	u64 base;
	u32 length;
	u32 region;
};

static bool c4_layout_ok(const struct c4_range *r)
{
	unsigned int i;

	for (i = 0; i < 2; ++i) {
		const u32 size = i ? C4_WIFI_LENGTH : C4_CONN_LENGTH;

		if (r[i].length != size ||
		    r[i].region != (i ? C4_WIFI_REGION : C4_CONN_REGION) ||
		    r[i].base < DRAM_OFFSET ||
		    r[i].base > (u64)DRAM_OFFSET + 0x80000000ULL - size ||
		    (r[i].base & ((1U << 24) - 1)))
			return false;
	}
	return r[0].base != r[1].base;
}

static int c4_matches(const struct c4_range *r)
{
	unsigned int i, pass;
	u32 apc[EMI_MPU_DGROUP_NUM];

	if (!c4_layout_ok(r))
		return -EINVAL;
	/* Match both immutable factory objects exactly, including the lock. */
	SET_ACCESS_PERMISSION(apc, LOCK,
			      FORBIDDEN, FORBIDDEN, FORBIDDEN, FORBIDDEN,
			      FORBIDDEN, FORBIDDEN, FORBIDDEN, FORBIDDEN,
			      FORBIDDEN, FORBIDDEN, FORBIDDEN, FORBIDDEN,
			      FORBIDDEN, NO_PROTECTION, FORBIDDEN, NO_PROTECTION);
	for (pass = 0; pass < 2; ++pass) {
		for (i = 0; i < 2; ++i) {
			const u32 region = r[i].region;
			const u32 start = (r[i].base - DRAM_OFFSET) >> EMI_MPU_ALIGN_BITS;
			const u32 end = (r[i].base + r[i].length - 1 -
					 DRAM_OFFSET) >> EMI_MPU_ALIGN_BITS;
			int rc;

			rc = c4_check_word(region, MTK_EMIMPU_READ_SA, 0, start);
			if (!rc)
				rc = c4_check_word(region, MTK_EMIMPU_READ_EA, 0, end);
			if (!rc)
				rc = c4_check_word(region, MTK_EMIMPU_READ_APC, 0, apc[0]);
			if (!rc)
				rc = c4_check_word(region, MTK_EMIMPU_READ_APC, 1, apc[1]);
			if (rc)
				return rc;
		}
	}
	return 0;
}
