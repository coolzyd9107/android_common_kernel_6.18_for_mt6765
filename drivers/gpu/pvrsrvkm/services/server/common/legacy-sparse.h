/* SPDX-License-Identifier: GPL-2.0-only */
/* C4 DDK 1.13 legacy sparse bridge. Looks up the V1 reservation from
 * c4_mappings under c4_mappings_lock, retains a reservation reference,
 * and forwards to DevmemIntChangeSparse2 outside c4_mappings_lock.
 */
static DEVMEMINT_RESERVATION2 *C4LookupSparse(DEVMEMINT_HEAP *heap, PMR *pmr,
					      IMG_DEV_VIRTADDR addr)
{
	DEVMEMINT_MAPPING *m;
	DEVMEMINT_RESERVATION2 *found = NULL;

	mutex_lock(&c4_mappings_lock);
	list_for_each_entry(m, &c4_mappings, node) {
		DEVMEMINT_RESERVATION2 *r = m->psReservation->v2;

		if (m->psReservation->pages ||
		    r->psDevmemHeap != heap ||
		    m->psPMR != pmr || r->psMappedPMR != pmr ||
		    r->sBase.uiAddr != addr.uiAddr)
			continue;
		if (DevmemIntReservationAcquire(r))
			found = r;
		break;
	}
	mutex_unlock(&c4_mappings_lock);
	return found;
}

PVRSRV_ERROR
DevmemIntChangeSparse(DEVMEMINT_HEAP *psDevmemHeap,
                      PMR *psPMR,
                      IMG_UINT32 ui32AllocPageCount,
                      IMG_UINT32 *pai32AllocIndices,
                      IMG_UINT32 ui32FreePageCount,
                      IMG_UINT32 *pai32FreeIndices,
                      SPARSE_MEM_RESIZE_FLAGS uiSparseFlags,
                      PVRSRV_MEMALLOCFLAGS_T uiFlags,
                      IMG_DEV_VIRTADDR sDevVAddrBase,
                      IMG_UINT64 sCpuVAddrBase)
{
	DEVMEMINT_RESERVATION2 *r;
	PVRSRV_MEMALLOCFLAGS_T permapping =
		uiFlags & PVRSRV_MEMALLOCFLAGS_PERMAPPINGFLAGSMASK;
	PVRSRV_ERROR e;

	if (!psDevmemHeap || !psPMR)
		return PVRSRV_ERROR_INVALID_PARAMS;
	r = C4LookupSparse(psDevmemHeap, psPMR, sDevVAddrBase);
	if (!r) {
		pr_info_once("C4-PVR sparse lookup missed devv=%llx flags=%llx\n",
			     (unsigned long long)sDevVAddrBase.uiAddr,
			     (unsigned long long)uiFlags);
		return PVRSRV_ERROR_INVALID_PARAMS;
	}
	if (permapping && permapping != r->uiFlags) {
		pr_info_once("C4-PVR sparse flags mismatch in=%llx mapped=%llx\n",
			     (unsigned long long)permapping,
			     (unsigned long long)r->uiFlags);
		DevmemIntReservationRelease(r);
		return PVRSRV_ERROR_INVALID_FLAGS;
	}
	e = DevmemIntChangeSparse2(psDevmemHeap, psPMR,
				   ui32AllocPageCount, pai32AllocIndices,
				   ui32FreePageCount, pai32FreeIndices,
				   uiSparseFlags, r, sCpuVAddrBase);
	DevmemIntReservationRelease(r);
	if (e == PVRSRV_OK)
		pr_info_once("C4-PVR v1 sparse ok\n");
	else
		pr_info_once("C4-PVR v1 sparse err=%d flags=%x\n",
			     (int)e, (unsigned int)uiSparseFlags);
	return e;
}
