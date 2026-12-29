/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef C4_LK_LIGHT_H
#define C4_LK_LIGHT_H

/* Serialize the non-sleeping LED callback with DRM blank, frame and PM.
 * The spinlock covers only bookkeeping and a short fixed MMIO transaction.
 */
static void c4_light_event(struct c4_display *d, enum c4_event event, u32 level)
{
	unsigned long flags;
	u32 old_duty, duty;
	bool lit, ok, before, after, changed;

	spin_lock_irqsave(&d->pwm_lock, flags);
	old_duty = d->pwm.con >> 16;
	before = d->pwm.enabled && old_duty;
	ok = c4_event(&d->pwm, event, level);
	duty = d->pwm.con >> 16;
	after = d->pwm.enabled && duty;
	/* con is updated from hardware readback. Suppress cached requests,
	 * blank/unblank at unchanged brightness, retries and ordinary flips.
	 */
	changed = ok && (event == C4_LEVEL || event == C4_FRAME) &&
		old_duty != duty && duty == d->pwm.target && duty != d->pwm.applied;
	if (changed)
		d->pwm.applied = duty;
	lit = d->pwm.active;
	spin_unlock_irqrestore(&d->pwm_lock, flags);
	if (changed)
		dev_notice_ratelimited(d->drm.dev,
			"C4 PWM committed level=%u duty=%u/1023 en=%u via=%s\n",
			c4_level(duty), duty, after, event == C4_LEVEL ? "slider" : "frame");
	if (!ok)
		dev_warn_ratelimited(d->drm.dev, "C4 PWM event %u state mismatch\n", event);
	else if (before && !after)
		dev_notice_ratelimited(d->drm.dev, "C4 PWM off\n");
	else if (!before && after && lit)
		dev_notice_ratelimited(d->drm.dev, "C4 PWM restored after frame\n");
}

static void c4_led_set(struct led_classdev *led, enum led_brightness level)
{
	struct c4_display *d = container_of(led, struct c4_display, led);

	c4_light_event(d, C4_LEVEL, level);
}

static void c4_led_register(struct c4_display *d)
{
	struct platform_device *pdev;
	unsigned long flags;
	int ret;

	if (!d->pwm.base)
		return;
	/* The C4 stock 4.19 platform device mt65xx_leds_device is named
	 * leds-mt65xx, id=-1. Represent only the board's LCD LED.
	 */
	pdev = platform_device_register_simple("leds-mt65xx", PLATFORM_DEVID_NONE, NULL, 0);
	if (IS_ERR(pdev)) {
		dev_warn(d->drm.dev, "LCD LED device unavailable: %ld\n", PTR_ERR(pdev));
		return;
	}
	d->led.name = "lcd-backlight";
	d->led.flags = LED_RETAIN_AT_SHUTDOWN | LED_REJECT_NAME_CONFLICT;
	d->led.max_brightness = C4_LED_MAX;
	spin_lock_irqsave(&d->pwm_lock, flags);
	d->led.brightness = c4_level(d->pwm.target);
	spin_unlock_irqrestore(&d->pwm_lock, flags);
	d->led.brightness_set = c4_led_set;
	ret = led_classdev_register(&pdev->dev, &d->led);
	if (ret) {
		dev_warn(d->drm.dev, "LCD LED registration failed: %d\n", ret);
		platform_device_unregister(pdev);
		return;
	}
	d->led_pdev = pdev;
	dev_info(d->drm.dev, "C4 lcd-backlight registered, range 0..255\n");
}

static void c4_led_remove(struct c4_display *d)
{
	c4_light_event(d, C4_STOP, 0);
	if (d->led_pdev) {
		led_classdev_unregister(&d->led);
		platform_device_unregister(d->led_pdev);
		d->led_pdev = NULL;
	}
}

static int c4_suspend(struct device *dev)
{
	struct c4_display *d = dev_get_drvdata(dev);

	c4_rdma_quiesce(d);
	hrtimer_cancel(&d->vblank_timer);
	c4_light_event(d, C4_FREEZE, 0);
	return 0;
}

static int c4_resume(struct device *dev)
{
	c4_light_event(dev_get_drvdata(dev), C4_THAW, 0);
	return 0;
}

static DEFINE_SIMPLE_DEV_PM_OPS(c4_pm_ops, c4_suspend, c4_resume);
#endif
