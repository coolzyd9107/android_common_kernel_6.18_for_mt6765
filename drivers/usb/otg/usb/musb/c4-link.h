/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef C4_MUSB_LINK_H
#define C4_MUSB_LINK_H

/*
 * One peripheral-only controller on C4. The controller lock protects this
 * state. Do not change struct musb, shared with the existing MTK glue.
 * Timed requests also expire when a cable removal interrupt is lost.
 */
static struct {
	struct musb *owner;
	struct wakeup_source *ws;
	struct delayed_work poll;
	unsigned int generation;
	bool configured, watching;
} c4_link;

static bool c4_link_active(struct musb *m)
{
	return c4_link.owner == m && c4_link.configured && m->gadget_driver &&
		m->softconnect && !m->is_suspended && !is_host_active(m) &&
		(m->port_mode == MUSB_PERIPHERAL || m->port_mode == MUSB_OTG) &&
		musb_get_state(m) == OTG_STATE_B_PERIPHERAL &&
		m->g.speed != USB_SPEED_UNKNOWN;
}

static void c4_link_pause(struct musb *m, bool forget, const char *why)
{
	if (c4_link.owner != m)
		return;
	if (forget)
		c4_link.configured = false;
	c4_link.generation++;
	if (!c4_link.watching)
		return;
	c4_link.watching = false;
	cancel_delayed_work(&c4_link.poll);
	__pm_relax(c4_link.ws);
	dev_notice(m->controller, "C4 USB link idle (%s)\n", why);
}

static void c4_link_kick(struct musb *m)
{
	if (!c4_link_active(m) || c4_link.watching)
		return;
	c4_link.generation++;
	c4_link.watching = true;
	__pm_wakeup_event(c4_link.ws, 5000);
	schedule_delayed_work(&c4_link.poll, msecs_to_jiffies(1000));
	dev_notice(m->controller, "C4 USB link configured, watching SOF\n");
}

void c4_musb_configured(struct musb *m, bool enabled)
{
	if (c4_link.owner != m)
		return;
	if (!enabled) {
		c4_link_pause(m, true, "unconfigured");
		return;
	}
	c4_link.configured = true;
	c4_link_kick(m);
}

static void c4_link_poll(struct work_struct *work)
{
	/* The owner stays valid until cancel_delayed_work_sync returns. */
	struct musb *m = c4_link.owner;
	struct device *dev = m->controller;
	unsigned long flags;
	unsigned int gen;
	int ret;
	u16 a, b;

	spin_lock_irqsave(&m->lock, flags);
	if (!c4_link.watching) {
		spin_unlock_irqrestore(&m->lock, flags);
		return;
	}
	gen = c4_link.generation;
	spin_unlock_irqrestore(&m->lock, flags);
	ret = pm_runtime_resume_and_get(dev);
	spin_lock_irqsave(&m->lock, flags);
	if (gen != c4_link.generation)
		goto out;
	if (ret < 0 || !c4_link_active(m)) {
		c4_link_pause(m, false, "inactive");
		goto out;
	}
	/* Compare within one runtime-PM reference. No continuous SOF IRQ.
	 * VBUSVALID alone is not reliable on the C4 PHY. */
	a = musb_readw(m->mregs, MUSB_FRAME) & 0x7ff;
	spin_unlock_irqrestore(&m->lock, flags);
	usleep_range(3000, 5000);
	spin_lock_irqsave(&m->lock, flags);
	if (gen != c4_link.generation)
		goto out;
	b = musb_readw(m->mregs, MUSB_FRAME) & 0x7ff;
	if (a != b && c4_link_active(m)) {
		__pm_wakeup_event(c4_link.ws, 5000);
		schedule_delayed_work(&c4_link.poll, msecs_to_jiffies(1500));
		dev_notice_once(dev, "C4 USB active SOF confirmed\n");
	} else {
		c4_link_pause(m, false, "no SOF");
	}
out:
	spin_unlock_irqrestore(&m->lock, flags);
	if (ret >= 0) {
		pm_runtime_mark_last_busy(dev);
		pm_runtime_put_autosuspend(dev);
	}
}

static void c4_link_setup(struct musb *m)
{
	if ((m->port_mode != MUSB_PERIPHERAL && m->port_mode != MUSB_OTG) ||
	    !of_device_is_compatible(of_root, "keenplus,c4"))
		return;
	c4_link.ws = wakeup_source_register(m->controller, "c4-usb-link");
	if (!c4_link.ws) {
		dev_warn(m->controller, "C4 USB link wake source unavailable\n");
		return;
	}
	INIT_DELAYED_WORK(&c4_link.poll, c4_link_poll);
	c4_link.owner = m;
}

static void c4_link_cleanup(struct musb *m)
{
	unsigned long flags;
	struct wakeup_source *ws;

	if (c4_link.owner != m)
		return;
	spin_lock_irqsave(&m->lock, flags);
	c4_link_pause(m, true, "cleanup");
	ws = c4_link.ws;
	spin_unlock_irqrestore(&m->lock, flags);
	cancel_delayed_work_sync(&c4_link.poll);
	spin_lock_irqsave(&m->lock, flags);
	c4_link.owner = NULL;
	c4_link.ws = NULL;
	spin_unlock_irqrestore(&m->lock, flags);
	wakeup_source_unregister(ws);
}

static void c4_link_suspend_sync(struct musb *m)
{
	if (c4_link.owner == m)
		cancel_delayed_work_sync(&c4_link.poll);
}
#endif
