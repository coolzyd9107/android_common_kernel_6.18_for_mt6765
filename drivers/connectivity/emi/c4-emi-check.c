// SPDX-License-Identifier: GPL-2.0-only
/*
 * Restricted C4 counterpart of MediaTek's EMI-MPU read_protection interface.
 * No control endpoint, run-time options, writer, MMIO or init-time SiP calls.
 * The only public operation checks both reserved regions against stock.
 */
#include <linux/arm-smccc.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/of_reserved_mem.h>
#include <linux/soc/mediatek/mtk_sip_svc.h>
#include <mt_emi_api.h>
#include "vendor-read.h"
#include "c4-emi.h"

static_assert(EMI_MPU_DGROUP_NUM == 2 && EMI_MPU_ALIGN_BITS == 16);
static_assert(EMI_MPU_REGION_NUM == 32 && DRAM_OFFSET == 0x40000000);
static_assert(offsetof(struct emi_region_info_t, region) == 16);
static_assert(offsetof(struct emi_region_info_t, apc) == 20);

static int c4_check_word(u32 region, u32 selector, u32 group, u32 expected)
{
	struct arm_smccc_res result;

	arm_smccc_smc(MTK_SIP_EMIMPU_CONTROL, MTK_EMIMPU_READ,
		      selector, region, group, 0, 0, 0, &result);
	if (result.a0 == (unsigned long)SIP_SVC_E_NOT_SUPPORTED ||
	    result.a0 == (unsigned long)(u32)SIP_SVC_E_NOT_SUPPORTED)
		return -EOPNOTSUPP;
	return result.a0 == expected ? 0 : -EACCES;
}
#include "rules.h"

static DEFINE_MUTEX(c4_check_lock);

static int c4_lookup(struct c4_range *r, bool wifi)
{
	const char *path = wifi ? "/wifi@18000000" : "/consys@18002000";
	const char *compat = wifi ? "mediatek,wifi" : "mediatek,mt6765-consys";
	const char *pool = wifi ? "shared-dma-pool" : "mediatek,consys-reserve-memory";
	struct device_node *node, *mem;
	struct reserved_mem *rm;
	int rc = -ENODEV;

	node = of_find_node_by_path(path);
	if (!node || !of_device_is_compatible(node, compat))
		goto put_node;
	mem = of_parse_phandle(node, "memory-region", 0);
	if (!mem)
		goto put_node;
	if (!of_device_is_compatible(mem, pool) ||
	    !of_device_is_available(mem) || !of_property_read_bool(mem, "no-map"))
		goto put_mem;
	rm = of_reserved_mem_lookup(mem);
	if (!rm || !rm->base || rm->size != (wifi ? C4_WIFI_LENGTH : C4_CONN_LENGTH))
		goto put_mem;
	r->region = wifi ? C4_WIFI_REGION : C4_CONN_REGION;
	r->base = rm->base;
	r->length = rm->size;
	rc = 0;
put_mem:
	of_node_put(mem);
put_node:
	of_node_put(node);
	return rc;
}

static int c4_describe(struct c4_range *r)
{
	int rc;

	if (!of_machine_is_compatible("keenplus,c4") ||
	    !of_machine_is_compatible("mediatek,mt6765") ||
	    arm_smccc_1_1_get_conduit() != SMCCC_CONDUIT_SMC)
		return -EOPNOTSUPP;
	rc = c4_lookup(&r[0], false);
	if (!rc)
		rc = c4_lookup(&r[1], true);
	if (rc)
		return rc;
	return c4_layout_ok(r) ? 0 : -EINVAL;
}

/* SPDX-License-Identifier: GPL-2.0-only */
/* Based on MediaTek 4.19 EMI mpu_v1.c and mt6765/mpu_platform.c,
 * Copyright (c) 2019 MediaTek Inc.  C4 board integration. */
#include "describe.c"
#include "vendor-set.h"

static int c4_boundary(u32 slot, u32 selector, u32 *out)
{
	struct arm_smccc_res res;

	if (slot >= EMI_MPU_REGION_NUM ||
	    (selector != MTK_EMIMPU_READ_SA && selector != MTK_EMIMPU_READ_EA))
		return -EINVAL;
	arm_smccc_smc(MTK_SIP_EMIMPU_CONTROL, MTK_EMIMPU_READ, selector,
		      slot, 0, 0, 0, 0, &res);
	if (res.a0 > 0xffffffUL)
		return -EIO;
	*out = res.a0;
	return 0;
}

static int c4_bounds(u32 slot, u32 *start, u32 *end)
{
	u32 a, b;
	int rc;

	rc = c4_boundary(slot, MTK_EMIMPU_READ_SA, start);
	if (!rc)
		rc = c4_boundary(slot, MTK_EMIMPU_READ_EA, end);
	if (!rc)
		rc = c4_boundary(slot, MTK_EMIMPU_READ_SA, &a);
	if (!rc)
		rc = c4_boundary(slot, MTK_EMIMPU_READ_EA, &b);
	if (rc)
		return rc;
	return *start == a && *end == b ? 0 : -EAGAIN;
}

static bool c4_stock_background(void)
{
	u32 apc[2];

	SET_ACCESS_PERMISSION(apc, LOCK,
		FORBIDDEN, FORBIDDEN, FORBIDDEN, FORBIDDEN,
		FORBIDDEN, FORBIDDEN, NO_PROTECTION, NO_PROTECTION,
		FORBIDDEN, SEC_R_NSEC_RW, FORBIDDEN, NO_PROTECTION,
		FORBIDDEN, FORBIDDEN, FORBIDDEN, NO_PROTECTION);
	return !c4_check_word(31, MTK_EMIMPU_READ_APC, 0, apc[0]) &&
	       !c4_check_word(31, MTK_EMIMPU_READ_APC, 1, apc[1]);
}

/* As in the OEM emi_mpu_set_protection(), the setter takes physical
 * pages, unlike the DRAM-relative readback. The locking word goes last.
 * Reject any deviation from the C4 allocation and factory policy.
 */
static int __init c4_factory_protect(const struct c4_range *r,
				    const struct c4_window_status *expected)
{
	struct arm_smccc_res res;
	u32 start, end;
	int group;

	if (!((r->region == 25 && r->base == 0xbf000000ULL && r->length == 0x400000) ||
	      (r->region == 24 && r->base == 0xbe000000ULL && r->length == 0x300000)) ||
	    expected->apc[0] != 0x80b6da28 || expected->apc[1] != 0xb6db6d)
		return -EINVAL;
	start = (u32)(r->base >> EMI_MPU_ALIGN_BITS) | (r->region << 24);
	end = (u32)((r->base + r->length - 1) >> EMI_MPU_ALIGN_BITS);
	for (group = EMI_MPU_DGROUP_NUM - 1; group >= 0; group--) {
		arm_smccc_smc(MTK_SIP_EMIMPU_CONTROL, MTK_EMIMPU_SET, start,
			      end | ((u32)group << 24), expected->apc[group],
			      0, 0, 0, &res);
		if (res.a0)
			return -EACCES;
	}
	return 0;
}
#include "protect.h"
#include "consumer.c"

static int c4_status = -ENODEV;
module_param_named(probe_result, c4_status, int, 0444);

static int __init c4_protection_init(void)
{
	struct c4_range r[2];
	int rc;
	if (!of_machine_is_compatible("keenplus,c4")) {
		pr_notice("C4 radio non-C4 skipped\n");
		return 0;
	}
	rc = c4_describe(r);
	if (!rc)
		rc = c4_install(r);
	c4_status = rc;
	if (rc)
		pr_err("C4 radio protection unavailable rc=%d; radio remains off\n", rc);
	else
		pr_notice("C4 radio protection verified: policy=OEM lock_request=%d,%d firmware_latch=%d,%d\n",
			  c4_sent[0], c4_sent[1], c4_fw_latch[0], c4_fw_latch[1]);
	/* Android first stage loads the entire module list as boot critical.
	 * A failed probe leaves c4_conn_emi_attest() unavailable to consumers.
	 */
	return 0;
}

module_init(c4_protection_init);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("C4 radio reserved memory protection and verification");
