/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef C4_BATTERY_WINDOW_H
#define C4_BATTERY_WINDOW_H
/* m->lock serializes the sample window and suspend invalidations. No ADC
 * transactions are performed in a property or thermal-zone callback. */
struct c4_window {
	int ring[8], total;
	unsigned int next, count;
	unsigned long long last;
};
static inline void c4_reset_window(struct c4_window *w)
{
	w->total = 0;
	w->next = w->count = 0;
	w->last = 0;
}
static inline int c4_mean_uv(const struct c4_window *w)
{
	return w->count < 2 ? -ENODATA :
		(w->total + (int)w->count / 2) / (int)w->count;
}
static inline void c4_add_uv(struct c4_window *w, int uv, unsigned long long now, bool transition)
{
	if (transition || (w->count && (now <= w->last || now - w->last > 15000000000ULL)))
		c4_reset_window(w);
	if (uv < 2000000 || uv > 5000000) {
		c4_reset_window(w);
		return;
	}
	if (w->count == 8)
		w->total -= w->ring[w->next];
	else
		w->count++;
	w->total += uv;
	w->ring[w->next] = uv;
	w->next = (w->next + 1) % 8;
	w->last = now;
}
static inline int c4_cell_mc(bool valid, int decic)
{
	return valid && decic >= -400 && decic <= 600 ?
		decic * 100 : C4_TEMP_MISSING;
}
#endif
