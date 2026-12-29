/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef C4_TELEMETRY_H
#define C4_TELEMETRY_H

/* MT6357 uses an integer mV result before applying calibration. */
static inline int c4_vbus_uv(int adc)
{
	int mv;

	if (adc <= 0 || adc >= 4095)
		return -1;
	mv = (adc * 1800 / 4096) * (330 + 39) / 39;
	return mv >= 1000 && mv <= 16000 ? mv * 1000 : -1;
}

#define C4_TEMP_MISSING (-274000)
/* ELR6..11 are read-only calibration shadows. No fuse operations.
 * MediaTek uses separate slope corrections for offset and live reading.
 */
static inline int c4_die_mc(const unsigned int *elr, int sensor, int adc)
{
	int f, offset_mv, n, k, t, slope, measured_mv;

	if (sensor < 0 || sensor > 2 || adc <= 0 || adc >= 4095 ||
	    !(elr[0] & 0x100))
		return C4_TEMP_MISSING;
	n = (int)(elr[sensor == 0 ? 1 : 3 + sensor] & 0x1fff);
	if (!n || n >= 4095)
		return C4_TEMP_MISSING;
	k = elr[0] & 63;
	if (k < 38 || k > 60)
		k = 53;
	slope = (elr[3] & 16) ? (int)(elr[2] & 63) : 0;
	if (elr[2] & 256)
		slope = -slope;
	f = sensor == 0 ? 1681 : 1863;
	offset_mv = n * 1800 / 4096;
	measured_mv = adc * 1800 / 4096;
	t = k * 500 + offset_mv * 1000000 / (f + 10 * slope)
	    - measured_mv * 1000000 / (f + slope);
	return (t < -50000 || t > 150000) ? C4_TEMP_MISSING : t;
}
#endif
