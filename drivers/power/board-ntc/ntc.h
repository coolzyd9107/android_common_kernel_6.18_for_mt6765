/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef C4_AP_NTC_H
#define C4_AP_NTC_H

struct c4_ntc_point { int celsius, ohms; };
#include "curve.h"

static inline int c4_convert_mv(int mv, int *mc)
{
	int r, i;
	if (mv <= 0 || mv >= 1500)
		return -ERANGE;
	r = 390000 * mv / (1800 - mv);
	if (r > curve[0].ohms)
		return -ERANGE;
	for (i = 1; i < (int)(sizeof(curve) / sizeof(curve[0])); i++) {
		int upper = curve[i - 1].ohms;
		int lower = curve[i].ohms;
		if (r >= lower) {
			long long step = (curve[i].celsius - curve[i - 1].celsius) * 1000;
			*mc = curve[i - 1].celsius * 1000 +
				(int)(step * (upper - r) / (upper - lower));
			return 0;
		}
	}
	return -ERANGE;
}
#endif
