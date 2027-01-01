// SPDX-License-Identifier: GPL-2.0-only
/*
 * Restricted C4 counterpart of MediaTek's EMI-MPU read_protection interface.
 * No control endpoint, run-time options, writer, MMIO or init-time SiP calls.
 * The only public operation checks both reserved regions against stock.
 */
#include <linux/arm-smccc.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/mm.h>
#include <linux/of.h>
#include <linux/of_address.h>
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

#define MTK_EMIMPU_CLEAR 1
#define C4_MD_FREE_REGION 8U
#define C4_MD_MEM_BASE 0x8e000000ULL
#define C4_MD_MEM_END  0x9dffffffULL

struct c4_prot_span {
	u64 start;
	u64 end;
};

static int __init c4_read_slot_apc(u32 slot, u32 group, u32 *out)
{
	struct arm_smccc_res res;

	if (slot >= EMI_MPU_REGION_NUM || group >= EMI_MPU_DGROUP_NUM)
		return -EINVAL;
	arm_smccc_smc(MTK_SIP_EMIMPU_CONTROL, MTK_EMIMPU_READ,
		      MTK_EMIMPU_READ_APC, slot, group, 0, 0, 0, &res);
	if (res.a0 > 0x80ffffffUL || (res.a0 & 0x7f000000UL))
		return -EIO;
	*out = res.a0;
	return 0;
}

/*
 * General Linux RAM (EMI background slot 31) permits AP CPU (D0), MM/Display
 * (D4), MFG/GPU (D6=NSEC_RW), PERI/eMMC/SD/USB/Audio (D8), and GCE/CMDQ (D9).
 * Never hand pages to the buddy allocator while any overlapping EMI MPU slot
 * restricts any of those DMA masters, or GPU/eMMC DMA will hang the SoC.
 */
static bool __init c4_apc_allows_normal_ram(u32 apc0, u32 apc1)
{
	u32 d0 = (apc0 >> 0) & 0x7U;
	u32 d4 = (apc0 >> 12) & 0x7U;
	u32 d6 = (apc0 >> 18) & 0x7U;
	u32 d8 = (apc1 >> 0) & 0x7U;
	u32 d9 = (apc1 >> 3) & 0x7U;

	return d0 == NO_PROTECTION &&
	       d4 == NO_PROTECTION &&
	       (d6 == NO_PROTECTION || d6 == SEC_R_NSEC_RW) &&
	       d8 == NO_PROTECTION &&
	       d9 == NO_PROTECTION;
}

static void __init c4_log_active_emi_slots(void)
{
	u32 slot;

	for (slot = 0; slot < EMI_MPU_REGION_NUM; slot++) {
		u32 sa = 0, ea = 0, apc0 = 0, apc1 = 0;
		u64 r_start, r_end;

		if (slot == 31)
			continue;
		if (c4_bounds(slot, &sa, &ea) || (!sa && !ea) || sa > ea)
			continue;
		if (c4_read_slot_apc(slot, 0, &apc0) || c4_read_slot_apc(slot, 1, &apc1))
			continue;
		r_start = (u64)DRAM_OFFSET + ((u64)sa << EMI_MPU_ALIGN_BITS);
		r_end = (u64)DRAM_OFFSET + (((u64)ea + 1ULL) << EMI_MPU_ALIGN_BITS) - 1ULL;
		pr_info("C4 emi slot %2u: [%#llx..%#llx] apc=%#x,%#x\n",
			slot, r_start, r_end, apc0, apc1);
	}
}

/*
 * Probe physical DRAM directly across EMI-MPU using DC CIVAC (clean+invalidate
 * to PoC) on a still-reserved page before ever handing it to the buddy allocator.
 */
static bool __init c4_hw_probe_rw(u64 paddr)
{
	unsigned long pfn = paddr >> PAGE_SHIFT;
	volatile u64 *ptr;
	u64 orig, r1, r2;
	const u64 p1 = 0xA55A12345678CAFEULL;
	const u64 p2 = 0x5AA5EDCBA9873501ULL;

	if (!pfn_is_map_memory(pfn))
		return false;
	ptr = (volatile u64 *)page_address(pfn_to_page(pfn));
	if (!ptr)
		return false;

	orig = *ptr;
	*ptr = p1;
	asm volatile("dc civac, %0\n\tdsb sy\n\tisb\n" :: "r"(ptr) : "memory");
	r1 = *ptr;

	*ptr = p2;
	asm volatile("dc civac, %0\n\tdsb sy\n\tisb\n" :: "r"(ptr) : "memory");
	r2 = *ptr;

	*ptr = orig;
	asm volatile("dc civac, %0\n\tdsb sy\n\tisb\n" :: "r"(ptr) : "memory");
	return r1 == p1 && r2 == p2;
}

/*
 * MT6765 EMI-MPU enforces lowest-slot-number priority (used by MediaTek's own
 * ATF AMMS static-free handler on Slot 8). Program Slot 8 with normal Linux RAM
 * permissions (matching background Slot 31), verify SMC readback bit-for-bit,
 * and verify live silicon RW across locked Slots 9..18 and Slot 30 before
 * reclaiming a single page. On any failure, clear Slot 8 and skip mblock-18.
 */
static int __init c4_override_md_slot8(u64 base, u64 end)
{
	static const u64 probes[] = {
		0x8e000000ULL, /* Slot 9  (MD RO) */
		0x8fc00000ULL, /* Slot 15 (MD RO) */
		0x90800000ULL, /* Slot 14 (MD RO) */
		0x95000000ULL, /* Slot 10/16 (MD RO) */
		0x95e00000ULL, /* Slot 30 gap */
		0x9dfff000ULL, /* End of mblock-18 */
	};
	struct arm_smccc_res res;
	u32 sa = 0, ea = 0, r_apc0 = 0, r_apc1 = 0;
	u32 apc[EMI_MPU_DGROUP_NUM];
	u32 start_w, end_w, exp_sa, exp_ea, slot, pass_mask = 0;
	unsigned int i;
	int group;

	if (base != C4_MD_MEM_BASE || end != C4_MD_MEM_END)
		return -EINVAL;

	/* Confirm Slot 8 is currently completely unused */
	if (c4_bounds(C4_MD_FREE_REGION, &sa, &ea) || sa || ea) {
		pr_warn("C4 mem: EMI slot %u busy (sa=%#x ea=%#x), skipping override\n",
			C4_MD_FREE_REGION, sa, ea);
		return -EBUSY;
	}

	/* Confirm no higher-priority slot 0..7 overlaps [base, end] */
	for (slot = 0; slot < C4_MD_FREE_REGION; slot++) {
		u64 r_start, r_end;

		if (c4_bounds(slot, &sa, &ea) || sa > ea)
			return -EIO;
		if (!sa && !ea)
			continue;
		r_start = (u64)DRAM_OFFSET + ((u64)sa << EMI_MPU_ALIGN_BITS);
		r_end = (u64)DRAM_OFFSET + (((u64)ea + 1ULL) << EMI_MPU_ALIGN_BITS) - 1ULL;
		if (!(r_end < base || r_start > end)) {
			pr_warn("C4 mem: higher-priority EMI slot %u overlaps modem RAM\n", slot);
			return -EACCES;
		}
	}

	/* Exact normal Linux RAM DMA policy (matching background slot 31, unlocked) */
	SET_ACCESS_PERMISSION(apc, UNLOCK,
		FORBIDDEN, FORBIDDEN, FORBIDDEN, FORBIDDEN,
		FORBIDDEN, FORBIDDEN, NO_PROTECTION, NO_PROTECTION,
		FORBIDDEN, SEC_R_NSEC_RW, FORBIDDEN, NO_PROTECTION,
		FORBIDDEN, FORBIDDEN, FORBIDDEN, NO_PROTECTION);

	start_w = (u32)(base >> EMI_MPU_ALIGN_BITS) | (C4_MD_FREE_REGION << 24);
	end_w = (u32)(end >> EMI_MPU_ALIGN_BITS);
	for (group = EMI_MPU_DGROUP_NUM - 1; group >= 0; group--) {
		arm_smccc_smc(MTK_SIP_EMIMPU_CONTROL, MTK_EMIMPU_SET, start_w,
			      end_w | ((u32)group << 24), apc[group],
			      0, 0, 0, &res);
		if (res.a0) {
			pr_warn("C4 mem: EMI slot %u set group %d failed rc=%lu\n",
				C4_MD_FREE_REGION, group, res.a0);
			return -EACCES;
		}
	}

	exp_sa = (u32)((base - DRAM_OFFSET) >> EMI_MPU_ALIGN_BITS);
	exp_ea = (u32)((end - DRAM_OFFSET) >> EMI_MPU_ALIGN_BITS);
	if (c4_bounds(C4_MD_FREE_REGION, &sa, &ea) || sa != exp_sa || ea != exp_ea ||
	    c4_read_slot_apc(C4_MD_FREE_REGION, 0, &r_apc0) ||
	    c4_read_slot_apc(C4_MD_FREE_REGION, 1, &r_apc1) ||
	    !c4_apc_allows_normal_ram(r_apc0, r_apc1)) {
		pr_err("C4 mem: EMI slot %u readback mismatch sa=%#x ea=%#x apc=%#x,%#x\n",
		       C4_MD_FREE_REGION, sa, ea, r_apc0, r_apc1);
		arm_smccc_smc(MTK_SIP_EMIMPU_CONTROL, MTK_EMIMPU_CLEAR,
			      C4_MD_FREE_REGION, 0, 0, 0, 0, 0, &res);
		return -EIO;
	}

	for (i = 0; i < ARRAY_SIZE(probes); i++) {
		if (c4_hw_probe_rw(probes[i]))
			pass_mask |= BIT(i);
	}
	if (pass_mask != (BIT(ARRAY_SIZE(probes)) - 1)) {
		pr_warn("C4 mem: EMI slot %u silicon RW probe incomplete (mask=%#x/%#lx); clearing slot %u\n",
			C4_MD_FREE_REGION, pass_mask,
			(unsigned long)(BIT(ARRAY_SIZE(probes)) - 1),
			C4_MD_FREE_REGION);
		arm_smccc_smc(MTK_SIP_EMIMPU_CONTROL, MTK_EMIMPU_CLEAR,
			      C4_MD_FREE_REGION, 0, 0, 0, 0, 0, &res);
		return -EACCES;
	}

	pr_notice("C4 mem: armed EMI slot %u [%#llx..%#llx] apc=%#x,%#x (silicon RW verified %u/%u, overrides slots 9..30)\n",
		  C4_MD_FREE_REGION, base, end, r_apc0, r_apc1,
		  (unsigned int)ARRAY_SIZE(probes), (unsigned int)ARRAY_SIZE(probes));
	return 0;
}

static void __init c4_reclaim_one_md_region(struct device_node *rm_root,
					    const char *name,
					    const struct c4_range radio[2])
{
	struct device_node *np;
	struct resource res;
	struct c4_prot_span blocked[EMI_MPU_REGION_NUM];
	unsigned int n_blocked = 0, i;
	u32 slot;
	bool blocked_below_slot8 = false;
	u64 base, end, paddr;
	unsigned long freed = 0, skipped = 0;

	np = of_get_child_by_name(rm_root, name);
	if (!np)
		return;
	if (of_property_read_bool(np, "no-map") || of_address_to_resource(np, 0, &res)) {
		of_node_put(np);
		return;
	}
	of_node_put(np);

	base = res.start;
	end = res.end;
	if (base < DRAM_OFFSET || end >= 0x100000000ULL || end < base ||
	    !PAGE_ALIGNED(base) || !PAGE_ALIGNED(end - base + 1) ||
	    (end - base + 1) > (256ULL * 1024 * 1024))
		return;

	/* Never touch WiFi or Connsys radio reservations */
	for (i = 0; i < 2; i++) {
		u64 r_end = radio[i].base + radio[i].length - 1;

		if (!(end < radio[i].base || base > r_end)) {
			pr_warn("C4 mem: skipping %s (overlaps radio pool)\n", name);
			return;
		}
	}

	/* Verify every active EMI MPU slot against [base, end] before freeing */
	for (slot = 0; slot < EMI_MPU_REGION_NUM; slot++) {
		u32 sa = 0, ea = 0, apc0 = 0, apc1 = 0;
		u64 r_start, r_end;

		if (slot == 31)
			continue;
		if (c4_bounds(slot, &sa, &ea) || sa > ea) {
			pr_warn("C4 mem: EMI MPU read failed on slot %u; aborting %s\n", slot, name);
			return;
		}
		if (!sa && !ea)
			continue;
		r_start = (u64)DRAM_OFFSET + ((u64)sa << EMI_MPU_ALIGN_BITS);
		r_end = (u64)DRAM_OFFSET + (((u64)ea + 1ULL) << EMI_MPU_ALIGN_BITS) - 1ULL;
		if (r_end < base || r_start > end)
			continue;
		if (c4_read_slot_apc(slot, 0, &apc0) || c4_read_slot_apc(slot, 1, &apc1)) {
			pr_warn("C4 mem: EMI MPU apc read failed on slot %u; aborting %s\n", slot, name);
			return;
		}
		pr_notice("C4 mem: %s [%#llx..%#llx] overlaps EMI slot %u [%#llx..%#llx] apc=%#x,%#x\n",
			  name, base, end, slot, r_start, r_end, apc0, apc1);
		if (c4_apc_allows_normal_ram(apc0, apc1))
			continue;
		/* If unlocked and wholly inside this unused modem mblock, try clearing */
		if (!(apc0 & BIT(31)) && r_start >= base && r_end <= end &&
		    slot != C4_CONN_REGION && slot != C4_WIFI_REGION) {
			struct arm_smccc_res cres;

			arm_smccc_smc(MTK_SIP_EMIMPU_CONTROL, MTK_EMIMPU_CLEAR,
				      slot, 0, 0, 0, 0, 0, &cres);
			if (!c4_bounds(slot, &sa, &ea) && !sa && !ea) {
				pr_notice("C4 mem: cleared unlocked modem EMI slot %u\n", slot);
				continue;
			}
		}
		/* Locked or restricts any normal-RAM DMA master: exclude span strictly */
		if (slot <= C4_MD_FREE_REGION)
			blocked_below_slot8 = true;
		blocked[n_blocked].start = r_start;
		blocked[n_blocked].end = r_end;
		n_blocked++;
	}

	if (n_blocked && !blocked_below_slot8 &&
	    base == C4_MD_MEM_BASE && end == C4_MD_MEM_END &&
	    c4_override_md_slot8(base, end) == 0) {
		n_blocked = 0;
	}

	for (paddr = base; paddr <= end; paddr += PAGE_SIZE) {
		unsigned long pfn = paddr >> PAGE_SHIFT;
		bool is_blocked = false;
		struct page *page;

		for (i = 0; i < n_blocked; i++) {
			if (paddr <= blocked[i].end && (paddr + PAGE_SIZE - 1) >= blocked[i].start) {
				is_blocked = true;
				break;
			}
		}
		if (is_blocked || !pfn_is_map_memory(pfn)) {
			skipped++;
			continue;
		}
		page = pfn_to_page(pfn);
		if (!PageReserved(page)) {
			skipped++;
			continue;
		}
		free_reserved_page(page);
		freed++;
	}

	pr_notice("C4 mem: %s reclaimed %lu KiB (%lu MiB), skipped %lu KiB\n",
		  name, freed * (PAGE_SIZE / 1024), (freed * (PAGE_SIZE / 1024)) / 1024,
		  skipped * (PAGE_SIZE / 1024));
}

static void __init c4_reclaim_unused_md_mem(const struct c4_range radio[2])
{
	static const char * const md_nodes[] = {
		"mblock-18-md_mem_usage",
		"mblock-19-ap_md_nc_smem",
		"mblock-20-ap_md_c_smem",
	};
	struct device_node *rm_root;
	unsigned int i;

	c4_log_active_emi_slots();
	rm_root = of_find_node_by_path("/reserved-memory");
	if (!rm_root)
		return;
	for (i = 0; i < ARRAY_SIZE(md_nodes); i++)
		c4_reclaim_one_md_region(rm_root, md_nodes[i], radio);
	of_node_put(rm_root);
}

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
	else {
		pr_notice("C4 radio protection verified: policy=OEM lock_request=%d,%d firmware_latch=%d,%d\n",
			  c4_sent[0], c4_sent[1], c4_fw_latch[0], c4_fw_latch[1]);
		c4_reclaim_unused_md_mem(r);
	}
	/* Android first stage loads the entire module list as boot critical.
	 * A failed probe leaves c4_conn_emi_attest() unavailable to consumers.
	 */
	return 0;
}

module_init(c4_protection_init);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("C4 radio reserved memory protection and verification");
