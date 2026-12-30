/* SPDX-License-Identifier: GPL-2.0-only */
static void c4_action(struct c4_panel *ts, unsigned int action)
{
	if (!action)
		return;
	input_report_key(ts->input, action, 1);
	input_sync(ts->input);
	input_report_key(ts->input, action, 0);
	input_sync(ts->input);
}
static void c4_arm(struct c4_panel *ts)
{
	struct c4_gesture *g = &ts->gesture;
	unsigned long now = jiffies;
	if (g->phase == DOWN || g->phase == WAIT_SECOND || g->phase == SECOND_DOWN)
		mod_delayed_work(system_highpri_wq, &ts->timer,
			time_before(now, g->deadline) ? g->deadline - now : 0);
	else
		cancel_delayed_work(&ts->timer);
}
static void c4_timer(struct work_struct *work)
{
	struct c4_panel *ts = container_of(to_delayed_work(work), struct c4_panel, timer);
	mutex_lock(&ts->serial);
	c4_action(ts, c4_expire(&ts->gesture, jiffies));
	c4_arm(ts);
	mutex_unlock(&ts->serial);
}
/* The IRQ has been drained by devres or by suspend before this runs. */
static void c4_cancel(void *data)
{
	struct c4_panel *ts = data;
	mutex_lock(&ts->serial);
	ts->gesture.phase = IDLE;
	ts->back = false;
	mutex_unlock(&ts->serial);
	cancel_delayed_work_sync(&ts->timer);
}
