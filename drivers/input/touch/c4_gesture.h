/* SPDX-License-Identifier: GPL-2.0-only */
/* Time comparisons are valid across jiffies rollover. The line may repeat
 * the same key-down snapshot while held. Only transitions start a timer. */
enum c4_phase { IDLE, DOWN, WAIT_SECOND, SECOND_DOWN, HELD };
struct c4_gesture {
	enum c4_phase phase;
	unsigned long deadline;
};
#define C4_DOUBLE_MS 260
#define C4_LONG_MS 550
static unsigned int c4_expire(struct c4_gesture *g, unsigned long now)
{
	if (time_before(now, g->deadline))
		return 0;
	switch (g->phase) {
	case WAIT_SECOND:
		g->phase = IDLE;
		return KEY_BACK;
	case DOWN:
	case SECOND_DOWN:
		g->phase = HELD;
		return KEY_APPSELECT;
	default:
		return 0;
	}
}
static unsigned int c4_edge(struct c4_gesture *g, bool down, unsigned long now)
{
	unsigned int action = c4_expire(g, now);
	if (down && (g->phase == IDLE || g->phase == WAIT_SECOND)) {
		g->phase = g->phase == WAIT_SECOND ? SECOND_DOWN : DOWN;
		g->deadline = now + msecs_to_jiffies(C4_LONG_MS);
	} else if (!down) {
		if (g->phase == DOWN) {
			g->phase = WAIT_SECOND;
			g->deadline = now + msecs_to_jiffies(C4_DOUBLE_MS);
		} else if (g->phase == SECOND_DOWN) {
			g->phase = IDLE;
			return KEY_HOMEPAGE;
		} else if (g->phase == HELD) {
			g->phase = IDLE;
		}
	}
	return action;
}
