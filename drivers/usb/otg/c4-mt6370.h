/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef C4_MT6370_PHASE_H
#define C4_MT6370_PHASE_H
#include <linux/types.h>

/* Process context only. On success, return zero and set phase to 0 (ready),
 * 1 (charging), 2 (done) or 3 (fault). Never change output on an error.
 * NULL invalidates the cache without issuing a transaction or clearing a fault.
 */
int c4_mt6370_get_phase(u8 *phase);
/* Cached IAICR setting in microamps. Never triggers a transfer.
 * Nonzero return means unavailable. Leaves *ua unchanged on error. */
int c4_mt6370_get_input_limit(u32 *ua);
/* Snapshot only. Both outputs are required and unchanged on failure.
 * vbat_high is MT6370 0x4a bit 5, independent of the USB protocol.
 */
int c4_mt6370_peek_phase(u8 *phase, bool *vbat_high);
/* Cache only. Four distinct outputs are required. On error, none are
 * written. Voltage and current settings are in microvolts and microamps.
 * Never triggers a transfer or extends the cache lifetime.
 */
int c4_mt6370_peek_settings(u32 *cv_uv, u32 *mivr_uv, u32 *ichg_ua, u32 *ieoc_ua);
/* Process context only. Returns true while MT6370 OTG 5V VBUS boost is active. */
bool c4_mt6370_is_otg(void);
#endif
