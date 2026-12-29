/* SPDX-License-Identifier: GPL-2.0-only */
/* Only compare the two named radio allocations, never export raw data. */
struct c4_window_status {
	u32 start, end, apc[2];
};

static int c4_read_radio(u32 region, u32 what, u32 group, u32 *out)
{
	struct arm_smccc_res res;

	if (region != C4_CONN_REGION && region != C4_WIFI_REGION)
		return -EINVAL;
	arm_smccc_smc(MTK_SIP_EMIMPU_CONTROL, MTK_EMIMPU_READ,
		what, region, group, 0, 0, 0, &res);
	if (res.a0 > (what == MTK_EMIMPU_READ_APC && !group ? 0x80ffffffUL : 0xffffffUL) ||
	    (res.a0 & 0x7f000000UL))
		return -EIO;
	*out = res.a0;
	return 0;
}

static int c4_read_status(const struct c4_range *r, struct c4_window_status *s)
{
	int rc = c4_read_radio(r->region, MTK_EMIMPU_READ_SA, 0, &s->start);

	if (!rc)
		rc = c4_read_radio(r->region, MTK_EMIMPU_READ_EA, 0, &s->end);
	if (!rc)
		rc = c4_read_radio(r->region, MTK_EMIMPU_READ_APC, 0, &s->apc[0]);
	if (!rc)
		rc = c4_read_radio(r->region, MTK_EMIMPU_READ_APC, 1, &s->apc[1]);
	return rc;
}
