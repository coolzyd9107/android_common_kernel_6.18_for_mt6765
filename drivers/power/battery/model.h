/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef C4_POWER_MODEL_H
#define C4_POWER_MODEL_H
#define C4_ROWS 100
#define C4_CELLS (3 * C4_ROWS)

static int c4_curve_valid(const unsigned int *curve)
{
	int i;

	if (curve[0] || curve[1] != 41950 ||
	    curve[C4_CELLS - 3] != 25000 || curve[C4_CELLS - 2] != 34150)
		return 0;
	for (i = 3; i < C4_CELLS; i += 3)
		if (curve[i] <= curve[i-3] || curve[i+1] >= curve[i-2])
			return 0;
	return 1;
}

/* Normalized depth of discharge from the board's 25 C reference table.
 * DOD values are relative, not a statement of the installed cell's Ah.
 */
/* High-resolution SOC (0..100000 = 0.000%..100.000%) from 25 C OCV table. */
static int c4_percent_milli(const unsigned int *t, int uv)
{
	int i, high, low, drop, dod;
	const int span = t[C4_CELLS-3];
	int v = (uv + 50) / 100;

	if (v >= (int)t[1])
		return 100000;
	for (i = 3; i < C4_CELLS; i += 3) {
		low = t[i+1];
		if (v < low)
			continue;
		high = t[i-2];
		drop = (int)t[i] - (int)t[i-3];
		dod = (int)t[i-3] + ((high - v) * drop + (high - low) / 2) / (high - low);
		return (int)(((long long)(span - dod) * 100000LL + span / 2) / span);
	}
	return 0;
}

static inline int c4_percent(const unsigned int *t, int uv)
{
	return (c4_percent_milli(t, uv) + 500) / 1000;
}

/* Effective internal + meter resistance (mOhm) from profile col 2 (0.1 mOhm) + 75 mOhm board. */
static int c4_rbat_mohm(const unsigned int *t, int uv)
{
	int i, v = (uv + 50) / 100;
	int r_tenth = (int)t[2];

	if (v < (int)t[1]) {
		r_tenth = (int)t[C4_CELLS - 1];
		for (i = 3; i < C4_CELLS; i += 3) {
			if (v >= (int)t[i + 1]) {
				r_tenth = (int)(t[i - 1] + t[i + 2]) / 2;
				break;
			}
		}
	}
	/* Cell R_bat + FG_METER_RESISTANCE (75 mOhm from C4 mtk_gauge DT) */
	return clamp(r_tenth / 10 + 75, 80, 260);
}

/* C4 LK and 4.19.191 use the same 10k NTC points at 5 C spacing.
 * Return tenths of a degree or -1000 for a sensor outside the table.
 */
static int c4_ntc(int raw)
{
	static const int ntc[] = {
		195652,148171,113347,87559,68237,53650,42506,33892,27219,
		22021,17926,14674,12081,10000,8315,6948,5834,4917,4161,3535,3014
	};
	int i, r, d;

	if (raw <= 0 || raw >= 4095)
		return -1000;
	r = (16900 * raw + (4096 - raw) / 2) / (4096 - raw);
	if (r > ntc[0])
		return -1000;
	for (i = 1; i < 21; i++) {
		if (r < ntc[i])
			continue;
		d = ntc[i-1] - ntc[i];
		return -400 + (i-1) * 50 + ((ntc[i-1] - r) * 50 + d/2) / d;
	}
	return -1000;
}

static int c4_median(int a, int b, int c)
{
	int t;

	if (a > b) {
		t = a; a = b; b = t;
	}
	if (b > c)
		b = c;
	return b > a ? b : a;
}
#endif
