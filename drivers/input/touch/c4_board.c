// SPDX-License-Identifier: GPL-2.0-only
/* C4 controller normal operation. No firmware or configuration endpoints. */
#include <linux/interrupt.h>
#include <linux/input/mt.h>
#include <linux/delay.h>
#include "c4_report.h"
#include "r33_io.h"
#define FREE_ID 0xff
#include <linux/module.h>
#include <linux/i2c.h>
#include <linux/of.h>
#include <linux/of_irq.h>
#include <linux/pinctrl/consumer.h>
#include <linux/platform_device.h>
#include <linux/regulator/consumer.h>
#include <linux/slab.h>

#include <linux/workqueue.h>
#include <linux/mutex.h>
#include "c4_gesture.h"
static unsigned int double_tap_ms = C4_DOUBLE_MS_DEFAULT;
module_param(double_tap_ms, uint, 0644);
MODULE_PARM_DESC(double_tap_ms, "Double-tap Home window in ms (default 160, 0=instant Back)");
static unsigned int long_press_ms = C4_LONG_MS_DEFAULT;
module_param(long_press_ms, uint, 0644);
MODULE_PARM_DESC(long_press_ms, "Long-press Recents threshold in ms (default 450)");
struct c4_panel {
	struct mutex serial;
	struct delayed_work timer;
	struct c4_gesture gesture;
	struct device *dev;
	struct regulator *supply;
	struct pinctrl *pins;
	struct pinctrl_state *state[5];
	struct i2c_client *slave;
	int irq;
	struct input_dev *input;
	u8 owner[C4_FINGERS];
	unsigned int failures;
	bool seen, contact, release, back, suspended;
	bool saw_key, saw_mixed, saw_multitouch;
};
enum { EINT_IN, EINT_ZERO, EINT_ONE, RESET_LOW, RESET_HIGH };
static const char * const states[] = {
	"state_eint_as_int", "state_eint_output0", "state_eint_output1",
	"state_rst_output0", "state_rst_output1",
};

static int resources(struct c4_panel *t)
{
	struct device *dev = t->dev;
	struct device_node *np = dev->of_node, *target, *rail;
	struct i2c_client *primary;
	u32 range[2], supply, max;
	int i, uv, enabled, ret;

	target = of_find_node_by_path("/touch");
	ret = !target || np != target || !of_device_is_available(np);
	of_node_put(target);
	if (ret || of_property_read_bool(np,"tpd-use-ext-gpio") ||
	    of_property_read_u32_array(np,"tpd-resolution",range,2) ||
	    range[0] != 720 || range[1] != 1280 ||
	    of_property_read_u32(np,"tpd-max-touch-num",&max) || max != 5)
		return -ENODEV;

	rail = of_find_node_by_path("/pwrap@1000d000/main_pmic/regulators/ldo-vldo28");
	ret = !rail || of_property_read_u32(np,"vtouch-supply",&supply) ||
	      !supply || supply != rail->phandle;
	of_node_put(rail);
	if (ret)
		return -EINVAL;
	t->supply = devm_regulator_get_optional(dev,"vtouch");
	if (IS_ERR(t->supply))
		return PTR_ERR(t->supply);
	uv = regulator_get_voltage(t->supply);
	enabled = regulator_is_enabled(t->supply);
	dev_notice(dev,"C4TP rail vldo28 enabled=%d uV=%d\n",enabled,uv);

	t->pins = devm_pinctrl_get(dev);
	if (IS_ERR(t->pins))
		return PTR_ERR(t->pins);
	for (i = 0; i < ARRAY_SIZE(states); ++i) {
		t->state[i] = pinctrl_lookup_state(t->pins,states[i]);
		if (IS_ERR(t->state[i])) {
			dev_notice(dev,"C4TP missing pin state %d\n",i);
			return PTR_ERR(t->state[i]);
		}
	}
	t->irq = of_irq_get(np,0);
	dev_notice(dev,"C4TP five states resolved irq=%d\n",t->irq);
	if (t->irq <= 0)
		return t->irq ?: -ENXIO;
	target = of_find_node_by_path("/i2c0@11007000/cap_touch@5d");
	if (!target)
		return -ENODEV;
	if (!of_device_is_compatible(target,"mediatek,cap_touch") ||
	    !of_device_is_available(target)) {
		of_node_put(target);
		return -EINVAL;
	}
	primary = of_find_i2c_device_by_node(target);
	of_node_put(target);
	if (!primary)
		return -EPROBE_DEFER;
	if (primary->adapter->nr != 0 || primary->addr != 0x5d ||
	    primary->dev.driver ||
	    !i2c_check_functionality(primary->adapter,I2C_FUNC_I2C)) {
		ret = -EBUSY;
		goto put;
	}
	t->slave = devm_i2c_new_dummy_device(dev,primary->adapter,0x5a);
	ret = PTR_ERR_OR_ZERO(t->slave);
	if (!ret)
		dev_notice(dev,"C4TP i2c0 005d unbound, reserved 005a\n");
put:
	put_device(&primary->dev);
	return ret;
}
#include "gesture-work.inc"
static void submit(struct c4_panel *ts, const struct c4_frame *frame, bool valid)
{
	struct input_dev *dev = ts->input;
	unsigned int i, slot, active = 0;
	/* Like the stock driver, never turn a swipe into a new BACK
	 * press on a mixed report. A key-only press owns the gesture
	 * until released or replaced by an ordinary touch.
	 */
	bool back = frame->back_down &&
		    (frame->kind == C4_KEY_ONLY || ts->back);
	unsigned int count = back ? 0 : frame->count;

	mutex_lock(&ts->serial);
	if (!valid) {
		ts->back = false;
		ts->gesture.phase = IDLE;
	} else if (back != ts->back) {
		ts->back = back;
		c4_action(ts, c4_edge_cfg(&ts->gesture, back, jiffies, clamp(double_tap_ms, 0U, 500U), clamp(long_press_ms, 250U, 1500U)));
		c4_arm(ts);
	}

	for (i = 0; i < count; ++i)
		active |= 1U << frame->down[i].id;
	/* Retire old tracking IDs before reusing their slots in the same frame. */
	for (slot = 0; slot < C4_FINGERS; ++slot) {
		if (ts->owner[slot] == FREE_ID || (active & (1U << ts->owner[slot])))
			continue;
		input_mt_slot(dev, slot);
		input_mt_report_slot_state(dev, MT_TOOL_FINGER, false);
		ts->owner[slot] = FREE_ID;
	}
	for (i = 0; i < count; ++i) {
		const struct c4_finger *finger = &frame->down[i];

		for (slot = 0; slot < C4_FINGERS; ++slot)
			if (ts->owner[slot] == finger->id)
				break;
		if (slot == C4_FINGERS) {
			/* At most five distinct contacts, all stale owners retired. */
			for (slot = 0; slot < C4_FINGERS; ++slot)
				if (ts->owner[slot] == FREE_ID)
					break;
			if (slot == C4_FINGERS)
				continue;
			ts->owner[slot] = finger->id;
		}
		input_mt_slot(dev, slot);
		input_mt_report_slot_state(dev, MT_TOOL_FINGER, true);
		input_report_abs(dev, ABS_MT_POSITION_X, finger->x);
		input_report_abs(dev, ABS_MT_POSITION_Y, finger->y);
		input_report_abs(dev, ABS_MT_TOUCH_MAJOR, finger->width);
		input_report_abs(dev, ABS_MT_WIDTH_MAJOR, finger->width);
	}
	input_mt_sync_frame(dev);
	input_sync(dev);
	mutex_unlock(&ts->serial);
}

static int c4_check_rail(struct c4_panel *t)
{
	int enabled = regulator_is_enabled(t->supply);
	int uv = regulator_get_voltage(t->supply);

	/* Shared rail: never request a different setpoint or force-disable. */
	if (enabled < 0 || uv != 2800000)
		return -ERANGE;
	return 0;
}

static void c4_release(void *priv)
{
	struct c4_panel *t = priv;
	int ret = regulator_disable(t->supply);

	if (ret)
		dev_notice(t->dev, "C4TP rail reference release rc=%d\n", ret);
}
static int c4_acquire(struct c4_panel *t)
{
	int rc = regulator_enable(t->supply);

	if (rc)
		return rc;
	rc = devm_add_action_or_reset(t->dev, c4_release, t);
	if (rc)
		return rc;
	return regulator_is_enabled(t->supply) > 0 &&
		regulator_get_voltage(t->supply) == 2800000 ? 0 : -ERANGE;
}
static int c4_state(struct c4_panel *t, int i)
{
	int rc = pinctrl_select_state(t->pins,t->state[i]);
	if (rc)
		dev_notice(t->dev,"C4TP pin state %d rc=%d\n",i,rc);
	return rc;
}
static void c4_wait(int ms)
{
	msleep(ms);
}
static int c4_normal_start(struct c4_panel *t)
{
	const u8 init[] = { 0xd1, 0x06 };
	int rc = i2c_master_send(t->slave,(const char *)init,sizeof(init));

	dev_notice(t->dev,"C4TP startup transfer rc=%d\n",rc);
	return rc;
}
#include "c4-sequence.h"

static irqreturn_t c4_irq(int irq, void *arg)
{
	struct c4_panel *t = arg;
	struct c4_frame frame = {};
	int rc = r33_read_frame(t->slave,&frame);

	if (rc) {
		submit(t, &frame, false);
		if (!t->failures)
			dev_notice(t->dev, "C4TP invalid frame rc=%d\n", rc);
		if (t->failures < 5)
			t->failures++;
		/* ONESHOT masks the IRQ within this thread. Bound the
		 * fault rate without disabling the touchscreen for good.
		 */
		if (t->failures == 5)
			msleep(100);
		return IRQ_HANDLED;
	}
	if (t->failures == 5)
		dev_notice(t->dev, "C4TP frame stream recovered\n");
	t->failures = 0;
	if (frame.kind == C4_KEY_ONLY && !t->saw_key) {
		t->saw_key = true;
		dev_notice(t->dev, "C4TP first key report\n");
	}
	if (frame.kind == C4_MIXED && !t->saw_mixed) {
		t->saw_mixed = true;
		dev_notice(t->dev, "C4TP first mixed report\n");
	}
	if (frame.count > 1 && !t->saw_multitouch) {
		t->saw_multitouch = true;
		dev_notice(t->dev, "C4TP first multitouch report\n");
	}
	if (!t->seen && frame.kind == C4_TOUCH_ONLY) {
		t->seen = true;
		dev_notice(t->dev,"C4TP first valid ordinary frame\n");
	}
	if (frame.count && !t->contact) {
		t->contact = true;
		dev_notice(t->dev,"C4TP first valid contact\n");
	} else if (!frame.count && t->contact && !t->release) {
		t->release = true;
		dev_notice(t->dev,"C4TP first release\n");
	}
	submit(t, &frame, true);
	return IRQ_HANDLED;
}

/* The MT6765 adapter suspends at noirq and resumes before normal
 * device resume. Drain any running handler first, release active slots
 * and BACK, and leave the shared 2.8 V supply and panel mode alone.
 */
static int c4_suspend(struct device *dev)
{
	struct c4_panel *t = dev_get_drvdata(dev);
	const struct c4_frame up = {};

	if (!t->suspended) {
		disable_irq(t->irq);
		t->suspended = true;
		c4_cancel(t);
		submit(t, &up, false);
	}
	return 0;
}

static int c4_resume(struct device *dev)
{
	struct c4_panel *t = dev_get_drvdata(dev);

	if (t->suspended) {
		t->suspended = false;
		enable_irq(t->irq);
	}
	return 0;
}

static int c4_start_input(struct c4_panel *t)
{
	struct input_dev *input;
	int ret;

	input = devm_input_allocate_device(t->dev);
	if (!input)
		return -ENOMEM;
	t->input = input;
	memset(t->owner, FREE_ID, sizeof(t->owner));
	input->name = "mtk-tpd";
	input->phys = "i2c-0/005a/input0";
	input->id.bustype = BUS_I2C;
	mutex_init(&t->serial);
	INIT_DELAYED_WORK(&t->timer, c4_timer);
	input_set_capability(input, EV_KEY, KEY_BACK);
	input_set_capability(input, EV_KEY, KEY_HOMEPAGE);
	input_set_capability(input, EV_KEY, KEY_APPSELECT);
	input_set_abs_params(input, ABS_MT_POSITION_X, 0, C4_WIDTH - 1, 0, 0);
	input_set_abs_params(input, ABS_MT_POSITION_Y, 0, C4_HEIGHT - 1, 0, 0);
	input_set_abs_params(input, ABS_MT_TOUCH_MAJOR, 0, 127, 0, 0);
	input_set_abs_params(input, ABS_MT_WIDTH_MAJOR, 0, 127, 0, 0);
	ret = input_mt_init_slots(input, C4_FINGERS, INPUT_MT_DIRECT);
	if (ret)
		return ret;
	ret = c4_bringup(t);
	if (ret)
		return ret;
	ret = input_register_device(input);
	if (ret)
		return ret;
	ret = devm_add_action_or_reset(t->dev, c4_cancel, t);
	if (ret)
		return ret;
	/* Serialize frame reads with IRQF_ONESHOT. No hard IRQ bus traffic. */
	ret = devm_request_threaded_irq(t->dev,t->irq,NULL,c4_irq,
			IRQF_ONESHOT | IRQF_TRIGGER_RISING, "c4-cst3xx", t);
	if (!ret)
		dev_notice(t->dev,"C4TP input ready, rising edge\n");
	return ret;
}

static int c4_probe(struct platform_device *pdev)
{
	struct c4_panel *t;
	int ret;

	t = devm_kzalloc(&pdev->dev,sizeof(*t),GFP_KERNEL);
	if (!t)
		return -ENOMEM;
	t->dev = &pdev->dev;
	platform_set_drvdata(pdev, t);
	ret = resources(t);
	if (!ret)
		ret = c4_start_input(t);
	dev_notice(t->dev,"C4TP normal probe rc=%d\n",ret);
	return ret;
}
static const struct of_device_id c4_match[] = {
	{ .compatible = "mediatek,cap_touch" }, { }
};
static DEFINE_SIMPLE_DEV_PM_OPS(c4_pm, c4_suspend, c4_resume);
static struct platform_driver c4_drv = {
	.driver = { .name = "c4-tpd", .of_match_table = c4_match,
		    .pm = pm_sleep_ptr(&c4_pm), .suppress_bind_attrs = true },
	.probe = c4_probe,
};
static int __init c4_start(void)
{
	if (!of_device_is_compatible(of_root,"keenplus,c4")) {
		pr_notice("C4TP non-C4 skipped\n");
		return 0;
	}
	pr_notice("C4TP C4 normal mode\n");
	return platform_driver_register(&c4_drv);
}
static void __exit c4_end(void)
{
	if (of_device_is_compatible(of_root,"keenplus,c4"))
		platform_driver_unregister(&c4_drv);
}
module_init(c4_start);
module_exit(c4_end);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("KeenPlus C4 CST3xx touch");
