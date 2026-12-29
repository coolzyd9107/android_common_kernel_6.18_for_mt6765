/* SPDX-License-Identifier: GPL-2.0-only */
/* C4 DDK 1.13 legacy bridge. This private X bookkeeping view borrows
 * the heap, lock and range from v2. Never allocate a second MMU range.
 * The c4_mappings_lock serializes legacy full-PMR, ZS and page users.
 */
static DEFINE_MUTEX(c4_mappings_lock);

static IMG_BOOL c4_page_range(IMG_UINT64 base, IMG_UINT64 bytes,
			      IMG_UINT64 start, IMG_UINT32 count,
			      IMG_UINT32 *first)
{
	IMG_UINT64 off;

	/* The C4 heap is 4 KiB. Keep even the driver's internal 32-bit
	 * shifted offsets representable. Exclude wrapped end addresses. */
	if (!count || !bytes || bytes > 0x80000000ULL ||
	    (base | start | bytes) & 4095ULL || start < base ||
	    base > (~(IMG_UINT64)0) - (bytes - 1))
		return IMG_FALSE;
	off = start - base;
	if (off >= bytes || count > ((bytes - off) >> 12))
		return IMG_FALSE;
	*first = (IMG_UINT32)(off >> 12);
	return IMG_TRUE;
}

static IMG_BOOL c4_page_idle(DEVMEMINT_RESERVATION2 *r)
{
	IMG_BOOL ok;

	OSLockAcquire(r->hLock);
	ok = !r->psMappedPMR && r->i32RefCount == 1 &&
	     r->psDevmemHeap->uiLog2PageSize == 12;
	OSLockRelease(r->hLock);
	return ok;
}

/* The client may free a range containing unmapped padding. Walk only
 * live runs inside that validated range. Each successful run retires
 * exactly its own references, including when a later run must retry.
 * The owner holds c4_mappings_lock for the entire scan.
 */
static PVRSRV_ERROR c4_unmap_runs(DEVMEMINT_RESERVATION *v, IMG_UINT32 at,
				   IMG_UINT32 end)
{
	DEVMEMXINT_RESERVATION *x = v->pages;
	IMG_UINT32 first, before = v->page_count;
	PVRSRV_ERROR e;

	while (at < end) {
		while (at < end && !x->ppsPMR[at])
			at++;
		first = at;
		while (at < end && x->ppsPMR[at])
			at++;
		if (at > first) {
			e = DevmemXIntUnmapPages(x, first, at - first);
			if (e != PVRSRV_OK)
				return e;
			v->page_count -= at - first;
		}
	}
	if (before == v->page_count)
		return PVRSRV_ERROR_INVALID_PARAMS;
	if (!v->page_count) {
		v->pages = NULL;
		OSFreeMem(x);
	}
	return PVRSRV_OK;
}

static PVRSRV_ERROR c4_page_cleanup(DEVMEMINT_RESERVATION *v)
{
	if (!v->pages)
		return PVRSRV_OK;
	if (!c4_page_idle(v->v2) ||
	    c4_unmap_runs(v, 0, v->pages->uiLength >> 12) != PVRSRV_OK ||
	    v->pages)
		return PVRSRV_ERROR_RETRY;
	return PVRSRV_OK;
}

/* A DDK DevMemX physical allocation has no virtual GPU access bits.
 * The two masks are disjoint except for cache policy. Only the DDK
 * OS-backed allocation form may use the split representation. Keep
 * existing explicit restrictions on conventional PMRs. The DDK X
 * mapper applies DevmemValidateFlags in both cases.
 */
static IMG_BOOL c4_page_flags(PMR *pmr, PVRSRV_MEMALLOCFLAGS_T flags)
{
	PVRSRV_MEMALLOCFLAGS_T physical = PMR_Flags(pmr);

	if (flags & ~PVRSRV_MEMALLOCFLAGS_DEVMEMX_VIRTUAL_MASK ||
	    !(PVRSRV_CHECK_GPU_READABLE(flags) || PVRSRV_CHECK_GPU_WRITEABLE(flags)))
		return IMG_FALSE;
	if (PVRSRV_CHECK_GPU_READABLE(physical) || PVRSRV_CHECK_GPU_WRITEABLE(physical))
		return (!PVRSRV_CHECK_GPU_READABLE(flags) || PVRSRV_CHECK_GPU_READABLE(physical)) &&
		       (!PVRSRV_CHECK_GPU_WRITEABLE(flags) || PVRSRV_CHECK_GPU_WRITEABLE(physical));
	return PMR_GetType(pmr) == PMR_TYPE_OSMEM &&
	       !(physical & ~PVRSRV_MEMALLOCFLAGS_DEVMEMX_PHYSICAL_MASK);
}

PVRSRV_ERROR
DevmemIntMapPages(DEVMEMINT_RESERVATION *v, PMR *pmr, IMG_UINT32 count,
		  IMG_UINT32 phys, PVRSRV_MEMALLOCFLAGS_T flags,
		  IMG_DEV_VIRTADDR addr)
{
	DEVMEMINT_RESERVATION2 *r = v->v2;
	DEVMEMXINT_RESERVATION *x;
	IMG_DEVMEM_SIZE_T size;
	IMG_UINT32 first, i;
	PVRSRV_ERROR e = PVRSRV_ERROR_INVALID_PARAMS;

	mutex_lock(&c4_mappings_lock);
	if (!c4_page_idle(r) ||
	    !c4_page_range(r->sBase.uiAddr, r->uiLength, addr.uiAddr, count, &first) ||
	    PMR_DeviceNode(pmr) != r->psDevmemHeap->psDevmemCtx->psDevNode ||
	    PMR_IsSparse(pmr) || PVRSRV_CHECK_ON_DEMAND(PMR_Flags(pmr)) ||
	    PMR_GetLog2Contiguity(pmr) < 12)
		goto out;
	PMR_LogicalSize(pmr, &size);
	if (phys >= (size >> 12) || count > (size >> 12) - phys ||
	    phys > IMG_UINT32_MAX - count)
		goto out;
	/* Older clients pass a combined CPU/GPU allocation description.
	 * This operation only establishes device PTEs. CPU mode and access
	 * hints cannot request GPU access, create a CPU mapping or change
	 * PMR permissions. Do not pass these hints to the X implementation.
	 */
	flags &= ~(PVRSRV_MEMALLOCFLAGS_T)(PVRSRV_MEMALLOCFLAGS_CPU_MMUFLAGSMASK |
		 PVRSRV_MEMALLOCFLAG_CPU_READ_PERMITTED | PVRSRV_MEMALLOCFLAG_CPU_WRITE_PERMITTED);
	if (!c4_page_flags(pmr, flags)) {
		pr_info_once("C4-PVR page format rejected type=%u flags=%llx physical=%llx\n",
			     (unsigned int)PMR_GetType(pmr), (unsigned long long)flags,
			     (unsigned long long)PMR_Flags(pmr));
		e = PVRSRV_ERROR_INVALID_FLAGS;
		goto out;
	}
	x = v->pages;
	if (!x) {
		x = OSAllocZMem(sizeof(*x) + (r->uiLength >> 12) * sizeof(*x->ppsPMR));
		if (!x) {
			e = PVRSRV_ERROR_OUT_OF_MEMORY;
			goto out;
		}
		x->psDevmemHeap = r->psDevmemHeap;
		x->hLock = r->hLock;
		x->sBase = r->sBase;
		x->uiLength = r->uiLength;
		x->ppsPMR = IMG_OFFSET_ADDR(x, sizeof(*x));
		v->pages = x;
	}
	for (i = first; i < first + count; i++)
		if (x->ppsPMR[i])
			goto out;
	e = DevmemXIntMapPages(x, pmr, count, phys, flags, first);
	if (e == PVRSRV_OK) {
		v->page_count += count;
		pr_info_once("C4-PVR v1 pages map ok\n");
	} else if (!v->page_count) {
		v->pages = NULL;
		OSFreeMem(x);
	}
out:
	mutex_unlock(&c4_mappings_lock);
	return e;
}

PVRSRV_ERROR
DevmemIntUnmapPages(DEVMEMINT_RESERVATION *v, IMG_DEV_VIRTADDR addr,
		    IMG_UINT32 count)
{
	DEVMEMINT_RESERVATION2 *r = v->v2;
	PVRSRV_ERROR e = PVRSRV_ERROR_INVALID_PARAMS;
	IMG_UINT32 first, before;

	mutex_lock(&c4_mappings_lock);
	before = v->page_count;
	if (!v->pages || !c4_page_idle(r) ||
	    !c4_page_range(r->sBase.uiAddr, r->uiLength, addr.uiAddr, count, &first)) {
		pr_info_once("C4-PVR page release rejected count=%u live=%u range=%llu aligned=%u same_base=%u idle=%u\n",
			     count, before, (unsigned long long)(r->uiLength >> 12),
			     (unsigned int)!(addr.uiAddr & 4095ULL),
			     (unsigned int)(addr.uiAddr == r->sBase.uiAddr),
			     (unsigned int)c4_page_idle(r));
		goto out;
	}
	e = c4_unmap_runs(v, first, first + count);
	if (e == PVRSRV_OK) {
		pr_info_once("C4-PVR v1 pages unmap ok\n");
		if (before - v->page_count < count)
			pr_info_once("C4-PVR padded release count=%u live=%u dropped=%u\n",
				     count, before, before - v->page_count);
	} else {
		pr_info_once("C4-PVR unmap returned=%d count=%u live=%u range=%llu first=%u\n",
			     (int)e, count, before, (unsigned long long)(r->uiLength >> 12), first);
	}
out:
	mutex_unlock(&c4_mappings_lock);
	return e;
}
