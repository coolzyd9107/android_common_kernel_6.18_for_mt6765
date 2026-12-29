// SPDX-License-Identifier: GPL-2.0-only
/*
 * KeenPlus C4 MT6357 ACCDET (3.5mm Jack & Media Button) Driver for Linux 6.18.
 * Binds to /accdet ("keenplus,c4-mt6357-accdet"), acquires parent MT6357
 * regmap + PMIC IRQs (MT6357_IRQ_ACCDET=133, MT6357_IRQ_ACCDET_EINT0=134),
 * programs exact stock MT6357 EINT0/ACCDET registers, reports standard
 * EV_SW/EV_KEY on "mt63xx-accdet Headset" AND Android /sys/class/switch/h2w
 * (/sys/devices/virtual/switch/h2w, labeled sysfs_switch by AOSP plat_sepolicy),
 * and provides /dev/accdet + driver state sysfs compatibility for audio HAL.
 */
#include <linux/delay.h>
#include <linux/device.h>
#include <linux/fs.h>
#include <linux/input.h>
#include <linux/interrupt.h>
#include <linux/kdev_t.h>
#include <linux/ktime.h>
#include <linux/mfd/mt6357/registers.h>
#include <linux/mfd/mt6397/core.h>
#include <linux/miscdevice.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/of_irq.h>
#include <linux/of_platform.h>
#include <linux/platform_device.h>
#include <linux/pm_wakeup.h>
#include <linux/regmap.h>
#include <linux/uaccess.h>
#include <linux/workqueue.h>

#define C4_PMIC_PATH   "/pwrap@1000d000/main_pmic"
#define C4_ACCDET_PATH "/pwrap@1000d000/main_pmic/pmic_accdet"

#define ACCDET_IOCTL_INIT      0x4100
#define ACCDET_IOCTL_SET_STATE 0x4101

/* MT6357 ACCDET_CON1 (0x230a) bits */
#define C4_CON1_ACCDET_EN      BIT(0)
#define C4_CON1_SEQ_INIT       BIT(1)
#define C4_CON1_EINT0_EN       BIT(2)
#define C4_CON1_EINT1_EN       BIT(4)

/* MT6357 ACCDET_CON2 (0x230c) bits */
#define C4_CON2_PWM_EN_MASK    0x0007U /* CMP, VTH, MBIAS PWM EN */
#define C4_CON2_EINT0_PWM_EN   BIT(3)
#define C4_CON2_EINT1_PWM_EN   BIT(4)
#define C4_CON2_PWM_IDLE_MASK  0x0700U /* CMP, VTH, MBIAS PWM IDLE */
#define C4_CON2_EINT0_PWM_IDLE BIT(11)
#define C4_CON2_EINT1_PWM_IDLE BIT(12)

/* MT6357 ACCDET_CON12 (0x2320) bits */
#define C4_CON12_ACCDET_IRQ    BIT(0)
#define C4_CON12_EINT0_IRQ     BIT(2)
#define C4_CON12_EINT1_IRQ     BIT(3)
#define C4_CON12_ACCDET_CLR    BIT(8)
#define C4_CON12_EINT0_CLR     BIT(10)
#define C4_CON12_EINT1_CLR     BIT(11)
#define C4_CON12_EINT0_POL     BIT(14)

/* MT6357 ACCDET_CON15 (0x2326) bits */
#define C4_CON15_EINT0_DEB_MASK 0x0078U
#define C4_CON15_EINT0_DEB_IN   (0x0eU << 3) /* 256 ms plug-in debounce */
#define C4_CON15_EINT0_DEB_OUT  (0x01U << 3) /* fast plug-out debounce */
#define C4_CON15_EINT0_PWM_CFG  0x2600U      /* stock EINT0 PWM width/thresh */

/* MT6357 AUD_TOP_INT_STATUS0 (0x20ae) W1C bits */
#define C4_TOP_INT_ACCDET      BIT(5)
#define C4_TOP_INT_EINT0       BIT(6)

enum c4_cable_type {
	C4_NO_DEVICE = 0,
	C4_HEADSET_MIC = 1,
	C4_HEADSET_NO_MIC = 2,
};

struct c4_accdet {
	struct device *dev;
	struct regmap *regmap;
	struct input_dev *input;
	struct class *switch_cls;
	struct device *h2w_dev;
	struct mutex lock;
	struct delayed_work accdet_work;
	struct delayed_work eint_work;

	int accdet_irq;
	int eint0_irq;
	int cur_eint_state;  /* 0 = plugged out, 1 = plugged in */
	enum c4_cable_type cable_type;
	int pre_key;
	int last_key_mv;
	unsigned int settle_retries;

	u32 mic_vol;
	u32 mic_mode;
	u32 eint_pol;        /* 8 = IRQ_TYPE_LEVEL_LOW (C4), 4 = LEVEL_HIGH */
	u32 pwm[8];
	u32 key_thresh[4];
};

static struct c4_accdet *g_c4_accdet;

static ssize_t h2w_name_show(struct device *dev, struct device_attribute *attr,
			     char *buf)
{
	return sysfs_emit(buf, "h2w\n");
}
static DEVICE_ATTR(name, 0444, h2w_name_show, NULL);

static ssize_t h2w_state_show(struct device *dev, struct device_attribute *attr,
			      char *buf)
{
	struct c4_accdet *a = dev_get_drvdata(dev);
	int st = a ? (int)READ_ONCE(a->cable_type) : 0;

	return sysfs_emit(buf, "%d\n", st);
}
static DEVICE_ATTR(state, 0444, h2w_state_show, NULL);

static struct attribute *c4_h2w_attrs[] = {
	&dev_attr_name.attr,
	&dev_attr_state.attr,
	NULL,
};
ATTRIBUTE_GROUPS(c4_h2w);

static void c4_accdet_report(struct c4_accdet *a, enum c4_cable_type type)
{
	bool hp = (type == C4_HEADSET_MIC || type == C4_HEADSET_NO_MIC);
	bool mic = (type == C4_HEADSET_MIC);

	WRITE_ONCE(a->cable_type, type);

	/* Standard EV_SW interface (used when config_useDevInputEventForAudioJack=true) */
	input_report_switch(a->input, SW_HEADPHONE_INSERT, hp ? 1 : 0);
	input_report_switch(a->input, SW_MICROPHONE_INSERT, mic ? 1 : 0);
	input_report_switch(a->input, SW_JACK_PHYSICAL_INSERT, hp ? 1 : 0);
	input_sync(a->input);

	/*
	 * Android WiredAccessoryObserver (/sys/devices/virtual/switch/h2w):
	 *   0 = unplugged, 1 = 4-pole headset (BIT_HEADSET),
	 *   2 = 3-pole headphone (BIT_HEADSET_NO_MIC).
	 * Labeled u:object_r:sysfs_switch:s0 by AOSP plat_sepolicy.cil on every ROM.
	 */
	if (a->h2w_dev) {
		char name_env[] = "SWITCH_NAME=h2w";
		char state_env[32];
		char *envp[3];

		snprintf(state_env, sizeof(state_env), "SWITCH_STATE=%d", (int)type);
		envp[0] = name_env;
		envp[1] = state_env;
		envp[2] = NULL;
		kobject_uevent_env(&a->h2w_dev->kobj, KOBJ_CHANGE, envp);
	}
}

static void c4_accdet_clear_accdet_irq(struct c4_accdet *a)
{
	unsigned int val = 0;
	int i;

	regmap_update_bits(a->regmap, MT6357_ACCDET_CON12,
			   C4_CON12_ACCDET_CLR, C4_CON12_ACCDET_CLR);
	for (i = 0; i < 40; i++) {
		regmap_read(a->regmap, MT6357_ACCDET_CON12, &val);
		if (!(val & C4_CON12_ACCDET_IRQ))
			break;
		udelay(50);
	}
	regmap_update_bits(a->regmap, MT6357_ACCDET_CON12,
			   C4_CON12_ACCDET_CLR, 0);
	regmap_update_bits(a->regmap, MT6357_AUD_TOP_INT_STATUS0,
			   C4_TOP_INT_ACCDET, C4_TOP_INT_ACCDET);
}

/*
 * Match stock MT6357 eint_polarity_reverse():
 *   eint_pol == 8 (LEVEL_LOW, KeenPlus C4):
 *     unplugged (plugged_in == false) -> bit14 = 0 (trigger on LOW = plug-in)
 *     plugged   (plugged_in == true)  -> bit14 = 1 (trigger on HIGH = plug-out)
 *   eint_pol == 4 (LEVEL_HIGH): inverted.
 */
static void c4_accdet_set_eint0_pol(struct c4_accdet *a, bool plugged_in)
{
	bool high_pol = (a->eint_pol == 4) ? !plugged_in : plugged_in;

	regmap_update_bits(a->regmap, MT6357_ACCDET_CON12, C4_CON12_EINT0_POL,
			   high_pol ? C4_CON12_EINT0_POL : 0);
}

static void c4_accdet_clear_eint0_irq(struct c4_accdet *a)
{
	unsigned int val = 0;
	int i;

	regmap_update_bits(a->regmap, MT6357_ACCDET_CON12,
			   C4_CON12_EINT0_CLR, C4_CON12_EINT0_CLR);
	for (i = 0; i < 40; i++) {
		regmap_read(a->regmap, MT6357_ACCDET_CON12, &val);
		if (!(val & C4_CON12_EINT0_IRQ))
			break;
		udelay(50);
	}
	regmap_update_bits(a->regmap, MT6357_ACCDET_CON12,
			   C4_CON12_EINT0_CLR, 0);
	regmap_update_bits(a->regmap, MT6357_AUD_TOP_INT_STATUS0,
			   C4_TOP_INT_EINT0, C4_TOP_INT_EINT0);
}

static int c4_accdet_read_key_mv(struct c4_accdet *a)
{
	unsigned int val = 0;
	int ret;

	/* MT6357 AUXADC ch5 (ACCDET): 12-bit, 1800 mV full-scale, atomic request */
	ret = regmap_write(a->regmap, MT6357_AUXADC_RQST0_SET, BIT(5));
	if (ret)
		return ret;
	usleep_range(80, 200);
	ret = regmap_read_poll_timeout(a->regmap, MT6357_AUXADC_ADC5, val,
				       val & BIT(15), 100, 32000);
	if (ret)
		return ret;
	return (int)((val & 0x0fffU) * 1800U / 4096U);
}

static int c4_accdet_map_key(struct c4_accdet *a, int mv)
{
	if (mv < 0)
		return 0;
	if (mv <= (int)a->key_thresh[1])
		return KEY_PLAYPAUSE;
	if (mv <= (int)a->key_thresh[2])
		return KEY_VOLUMEUP;
	if (mv <= (int)a->key_thresh[3])
		return KEY_VOLUMEDOWN;
	return 0;
}

static void c4_accdet_enable_cmp(struct c4_accdet *a, bool enable)
{
	if (enable) {
		/* Re-assert MICBIAS1 VREF in case mt6357 async probe ran after init */
		regmap_update_bits(a->regmap, MT6357_AUDENC_ANA_CON9, 0x0070,
				   (a->mic_vol & 0x7) << 4);

		/* Stock eint_work_callback plug-in sequence */
		regmap_update_bits(a->regmap, MT6357_ACCDET_CON1,
				   C4_CON1_SEQ_INIT, C4_CON1_SEQ_INIT);
		usleep_range(2000, 3000);
		regmap_update_bits(a->regmap, MT6357_ACCDET_CON1,
				   C4_CON1_SEQ_INIT, 0);
		usleep_range(1000, 1500);

		regmap_write(a->regmap, MT6357_ACCDET_CON6, a->pwm[4]);
		regmap_write(a->regmap, MT6357_ACCDET_CON7, a->pwm[5]);
		regmap_write(a->regmap, MT6357_ACCDET_CON9, a->pwm[6]);
		regmap_write(a->regmap, MT6357_ACCDET_CON10, a->pwm[7]);

		/* Keep CMP/VTH/MBIAS + EINT0 PWM IDLE continuous during detection */
		regmap_update_bits(a->regmap, MT6357_ACCDET_CON2,
				   C4_CON2_PWM_IDLE_MASK | C4_CON2_EINT0_PWM_IDLE,
				   C4_CON2_PWM_IDLE_MASK | C4_CON2_EINT0_PWM_IDLE);
		regmap_update_bits(a->regmap, MT6357_ACCDET_CON2,
				   C4_CON2_PWM_EN_MASK, C4_CON2_PWM_EN_MASK);
		regmap_update_bits(a->regmap, MT6357_ACCDET_CON1,
				   C4_CON1_ACCDET_EN, C4_CON1_ACCDET_EN);
	} else {
		/* Stock eint_work_callback / dis_micbias plug-out sequence */
		regmap_update_bits(a->regmap, MT6357_ACCDET_CON2,
				   C4_CON2_PWM_IDLE_MASK, 0);
		c4_accdet_clear_accdet_irq(a);
		regmap_write(a->regmap, MT6357_ACCDET_CON6, a->pwm[4]);
		regmap_write(a->regmap, MT6357_ACCDET_CON9, a->pwm[6]);
		regmap_update_bits(a->regmap, MT6357_ACCDET_CON1,
				   C4_CON1_ACCDET_EN, 0);
		regmap_update_bits(a->regmap, MT6357_ACCDET_CON2,
				   C4_CON2_PWM_EN_MASK, 0);
	}
}

static void c4_eint_work(struct work_struct *work)
{
	struct c4_accdet *a = container_of(to_delayed_work(work),
					   struct c4_accdet, eint_work);

	mutex_lock(&a->lock);
	if (a->cur_eint_state) {
		/* Plug-in event: arm ACCDET comparator to classify 3/4-pole. */
		a->settle_retries = 0;
		c4_accdet_enable_cmp(a, true);
		mod_delayed_work(system_wq, &a->accdet_work, msecs_to_jiffies(300));
	} else {
		/* Plug-out event: release any key and clear jack state. */
		cancel_delayed_work(&a->accdet_work);
		if (a->pre_key) {
			input_report_key(a->input, a->pre_key, 0);
			a->pre_key = 0;
		}
		c4_accdet_enable_cmp(a, false);
		c4_accdet_report(a, C4_NO_DEVICE);
		dev_info(a->dev, "accdet: jack unplugged\n");
	}
	mutex_unlock(&a->lock);
}

static void c4_accdet_work(struct work_struct *work)
{
	struct c4_accdet *a = container_of(to_delayed_work(work),
					   struct c4_accdet, accdet_work);
	unsigned int con14 = 0, ab;

	mutex_lock(&a->lock);
	if (!a->cur_eint_state)
		goto out;

	regmap_read(a->regmap, MT6357_ACCDET_CON14, &con14);
	ab = (con14 >> 6) & 0x3;

	if (a->cable_type == C4_NO_DEVICE) {
		if (ab == 0) {
			c4_accdet_report(a, C4_HEADSET_NO_MIC);
			c4_accdet_enable_cmp(a, false);
			dev_info(a->dev, "accdet: 3-pole headphone detected\n");
		} else if (ab == 1) {
			c4_accdet_report(a, C4_HEADSET_MIC);
			/* Stock button-detection debounce (CON9=deb3*30, CON6=0x400) */
			regmap_write(a->regmap, MT6357_ACCDET_CON9, a->pwm[6] * 30U);
			regmap_write(a->regmap, MT6357_ACCDET_CON6, 0x0400);
			dev_info(a->dev, "accdet: 4-pole headset detected\n");
		} else if (a->settle_retries < 2) {
			a->settle_retries++;
			mod_delayed_work(system_wq, &a->accdet_work,
					 msecs_to_jiffies(300));
		} else {
			/* Still plugged in after settling -> headphone fallback */
			c4_accdet_report(a, C4_HEADSET_NO_MIC);
			c4_accdet_enable_cmp(a, false);
			dev_info(a->dev, "accdet: AB=%u settled -> 3-pole headphone\n", ab);
		}
	} else if (a->cable_type == C4_HEADSET_MIC) {
		if (ab == 0) {
			int mv = a->last_key_mv >= 0 ? a->last_key_mv
						     : c4_accdet_read_key_mv(a);
			int key = c4_accdet_map_key(a, mv);

			a->last_key_mv = -1;
			if (key && key != a->pre_key) {
				if (a->pre_key)
					input_report_key(a->input, a->pre_key, 0);
				input_report_key(a->input, key, 1);
				input_sync(a->input);
				a->pre_key = key;
			}
		} else if (ab == 1 && a->pre_key) {
			input_report_key(a->input, a->pre_key, 0);
			input_sync(a->input);
			a->pre_key = 0;
		}
	}
out:
	mutex_unlock(&a->lock);
}

static irqreturn_t c4_eint0_irq_handler(int irq, void *data)
{
	struct c4_accdet *a = data;
	unsigned int con12 = 0;

	regmap_read(a->regmap, MT6357_ACCDET_CON12, &con12);
	if (!(con12 & C4_CON12_EINT0_IRQ))
		return IRQ_NONE;

	mutex_lock(&a->lock);
	a->cur_eint_state = !a->cur_eint_state;

	/*
	 * EINT0 is level-sensitive: reverse polarity BEFORE clearing IRQ so the
	 * active level cannot immediately re-latch C4_CON12_EINT0_IRQ.
	 */
	c4_accdet_set_eint0_pol(a, a->cur_eint_state != 0);
	c4_accdet_clear_eint0_irq(a);

	/* Stock EINT0 hardware debounce: fast on plug-out, 256 ms on plug-in */
	regmap_update_bits(a->regmap, MT6357_ACCDET_CON15,
			   C4_CON15_EINT0_DEB_MASK,
			   a->cur_eint_state ? C4_CON15_EINT0_DEB_OUT
					     : C4_CON15_EINT0_DEB_IN);
	if (!a->cur_eint_state)
		regmap_write(a->regmap, MT6357_ACCDET_CON9, a->pwm[6]);
	mutex_unlock(&a->lock);

	pm_wakeup_event(a->dev, 2000);
	mod_delayed_work(system_wq, &a->eint_work, 0);
	return IRQ_HANDLED;
}

static irqreturn_t c4_accdet_irq_handler(int irq, void *data)
{
	struct c4_accdet *a = data;
	unsigned int con12 = 0;

	regmap_read(a->regmap, MT6357_ACCDET_CON12, &con12);
	if (!(con12 & C4_CON12_ACCDET_IRQ))
		return IRQ_NONE;

	/* Sample key voltage before release on 4-pole headset clicks */
	if (READ_ONCE(a->cable_type) == C4_HEADSET_MIC)
		a->last_key_mv = c4_accdet_read_key_mv(a);
	else
		a->last_key_mv = -1;

	c4_accdet_clear_accdet_irq(a);
	mod_delayed_work(system_wq, &a->accdet_work, 0);
	return IRQ_HANDLED;
}

static void c4_accdet_hw_init(struct c4_accdet *a)
{
	/* Release ACCDET clock power-down */
	regmap_update_bits(a->regmap, MT6357_AUD_TOP_CKPDN_CON0, 0x0001, 0);

	/* Stock accdet_late_init FSM reset */
	regmap_update_bits(a->regmap, MT6357_ACCDET_CON1,
			   C4_CON1_SEQ_INIT, C4_CON1_SEQ_INIT);
	usleep_range(2000, 3000);
	regmap_update_bits(a->regmap, MT6357_ACCDET_CON1,
			   C4_CON1_SEQ_INIT, 0);
	usleep_range(1000, 1500);

	/* Stock accdet_init_once module reset */
	regmap_update_bits(a->regmap, MT6357_AUD_TOP_RST_CON0, 0x0002, 0x0002);
	regmap_update_bits(a->regmap, MT6357_AUD_TOP_RST_CON0, 0x0002, 0);

	/* Stock PWM & debounce timings (CON5=(pwm[2]<<15)|pwm[3], CON9=deb3, CON10=deb4) */
	regmap_write(a->regmap, MT6357_ACCDET_CON3, a->pwm[0] ? a->pwm[0] - 1 : 0x4ff);
	regmap_write(a->regmap, MT6357_ACCDET_CON4, a->pwm[1] ? a->pwm[1] - 1 : 0x4ff);
	regmap_write(a->regmap, MT6357_ACCDET_CON5,
		     ((a->pwm[2] & 1U) << 15) | (a->pwm[3] & 0x7fffU));
	regmap_write(a->regmap, MT6357_ACCDET_CON6, a->pwm[4] ?: 0x800);
	regmap_write(a->regmap, MT6357_ACCDET_CON7, a->pwm[5] ?: 0x800);
	regmap_write(a->regmap, MT6357_ACCDET_CON9, a->pwm[6] ?: 0x20);
	regmap_write(a->regmap, MT6357_ACCDET_CON10, a->pwm[7] ?: 0x44);

	/* Analog micbias VREF (6 = 2.6V), ACC pull-lows (CON10), spare (CON6=0xa0) */
	regmap_update_bits(a->regmap, MT6357_AUDENC_ANA_CON9, 0x0070,
			   (a->mic_vol & 0x7) << 4);
	if (a->mic_mode == 6) {
		regmap_update_bits(a->regmap, MT6357_AUDENC_ANA_CON10, 0x0887, 0x0887);
		regmap_update_bits(a->regmap, MT6357_AUDENC_ANA_CON9, 0x0100, 0x0100);
	} else if (a->mic_mode == 2) {
		regmap_update_bits(a->regmap, MT6357_AUDENC_ANA_CON10, 0x0887, 0x0887);
	} else {
		regmap_update_bits(a->regmap, MT6357_AUDENC_ANA_CON10, 0x0887, 0x0807);
	}
	regmap_update_bits(a->regmap, MT6357_AUDENC_ANA_CON6, 0x00a0, 0x00a0);

	/* Clear stale ACCDET IRQ and set initial unplugged EINT0 polarity before enabling EINT0 */
	c4_accdet_clear_accdet_irq(a);
	c4_accdet_set_eint0_pol(a, false);

	/*
	 * Enable PMIC EINT0 (headset-eint-num = 0) and ensure EINT1 is disabled.
	 * If a 3.5mm jack is already plugged in at boot, enabling EINT0 after
	 * IRQ registration immediately fires c4_eint0_irq_handler().
	 */
	regmap_update_bits(a->regmap, MT6357_ACCDET_CON15,
			   C4_CON15_EINT0_PWM_CFG | C4_CON15_EINT0_DEB_MASK,
			   C4_CON15_EINT0_PWM_CFG | C4_CON15_EINT0_DEB_IN);
	regmap_update_bits(a->regmap, MT6357_ACCDET_CON2,
			   C4_CON2_EINT0_PWM_EN | C4_CON2_EINT0_PWM_IDLE |
			   C4_CON2_EINT1_PWM_EN | C4_CON2_EINT1_PWM_IDLE,
			   C4_CON2_EINT0_PWM_EN | C4_CON2_EINT0_PWM_IDLE);
	regmap_update_bits(a->regmap, MT6357_ACCDET_CON1,
			   C4_CON1_EINT0_EN | C4_CON1_EINT1_EN,
			   C4_CON1_EINT0_EN);
	regmap_update_bits(a->regmap, MT6357_ACCDET_CON24, 0x0014, 0x0010);
}

static long c4_accdet_ioctl(struct file *filp, unsigned int cmd, unsigned long arg)
{
	return 0;
}

static const struct file_operations c4_accdet_fops = {
	.owner = THIS_MODULE,
	.unlocked_ioctl = c4_accdet_ioctl,
	.compat_ioctl = c4_accdet_ioctl,
};

static struct miscdevice c4_accdet_misc = {
	.minor = MISC_DYNAMIC_MINOR,
	.name = "accdet",
	.fops = &c4_accdet_fops,
};

static ssize_t state_show(struct device_driver *drv, char *buf)
{
	int st = g_c4_accdet ? (int)g_c4_accdet->cable_type : 0;

	return sysfs_emit(buf, "%d\n", st);
}
static DRIVER_ATTR_RO(state);

static int c4_accdet_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct device_node *pmic_np = NULL, *acc_np = NULL;
	struct platform_device *pmic_pdev = NULL;
	struct mt6397_chip *chip;
	struct c4_accdet *a;
	int ret;

	if (!of_device_is_compatible(of_root, "keenplus,c4"))
		return -ENODEV;

	pmic_np = of_find_node_by_path(C4_PMIC_PATH);
	acc_np = of_find_node_by_path(C4_ACCDET_PATH);
	if (!pmic_np || !acc_np || !of_device_is_available(acc_np)) {
		of_node_put(acc_np);
		of_node_put(pmic_np);
		return -ENODEV;
	}

	pmic_pdev = of_find_device_by_node(pmic_np);
	of_node_put(pmic_np);
	if (!pmic_pdev) {
		of_node_put(acc_np);
		return -EPROBE_DEFER;
	}

	chip = dev_get_drvdata(&pmic_pdev->dev);
	if (!chip || !chip->regmap) {
		put_device(&pmic_pdev->dev);
		of_node_put(acc_np);
		return -EPROBE_DEFER;
	}

	a = devm_kzalloc(dev, sizeof(*a), GFP_KERNEL);
	if (!a) {
		put_device(&pmic_pdev->dev);
		of_node_put(acc_np);
		return -ENOMEM;
	}

	a->dev = dev;
	a->regmap = chip->regmap;
	a->last_key_mv = -1;
	put_device(&pmic_pdev->dev);

	mutex_init(&a->lock);
	INIT_DELAYED_WORK(&a->accdet_work, c4_accdet_work);
	INIT_DELAYED_WORK(&a->eint_work, c4_eint_work);

	a->mic_vol = 6;
	a->mic_mode = 1;
	a->eint_pol = 8;
	of_property_read_u32(acc_np, "accdet-mic-vol", &a->mic_vol);
	of_property_read_u32(acc_np, "accdet-mic-mode", &a->mic_mode);
	of_property_read_u32(acc_np, "headset-eint-level-pol", &a->eint_pol);
	if (of_property_read_u32_array(acc_np, "headset-mode-setting", a->pwm, 8)) {
		u32 defs[8] = { 0x500, 0x500, 1, 0x1f0, 0x800, 0x800, 0x20, 0x44 };
		memcpy(a->pwm, defs, sizeof(defs));
	}
	if (of_property_read_u32_array(acc_np, "headset-three-key-threshold", a->key_thresh, 4)) {
		u32 kd[4] = { 0, 80, 220, 400 };
		memcpy(a->key_thresh, kd, sizeof(kd));
	}

	a->accdet_irq = irq_of_parse_and_map(acc_np, 0);
	a->eint0_irq = irq_of_parse_and_map(acc_np, 1);
	of_node_put(acc_np);

	if (a->accdet_irq <= 0 || a->eint0_irq <= 0) {
		dev_err(dev, "missing ACCDET IRQs (%d, %d)\n", a->accdet_irq, a->eint0_irq);
		return -ENODEV;
	}

	a->input = devm_input_allocate_device(dev);
	if (!a->input)
		return -ENOMEM;

	a->input->name = "mt63xx-accdet Headset";
	a->input->id.bustype = BUS_HOST;
	set_bit(EV_SW, a->input->evbit);
	set_bit(SW_HEADPHONE_INSERT, a->input->swbit);
	set_bit(SW_MICROPHONE_INSERT, a->input->swbit);
	set_bit(SW_JACK_PHYSICAL_INSERT, a->input->swbit);
	set_bit(EV_KEY, a->input->evbit);
	set_bit(KEY_PLAYPAUSE, a->input->keybit);
	set_bit(KEY_VOLUMEUP, a->input->keybit);
	set_bit(KEY_VOLUMEDOWN, a->input->keybit);

	ret = input_register_device(a->input);
	if (ret)
		return ret;

	a->switch_cls = class_create("switch");
	if (IS_ERR(a->switch_cls))
		return PTR_ERR(a->switch_cls);

	a->h2w_dev = device_create_with_groups(a->switch_cls, NULL, MKDEV(0, 0),
					       a, c4_h2w_groups, "h2w");
	if (IS_ERR(a->h2w_dev)) {
		ret = PTR_ERR(a->h2w_dev);
		class_destroy(a->switch_cls);
		a->switch_cls = NULL;
		a->h2w_dev = NULL;
		return ret;
	}

	device_init_wakeup(dev, true);
	g_c4_accdet = a;
	platform_set_drvdata(pdev, a);

	/*
	 * Register IRQs BEFORE enabling EINT0 hardware so an already-inserted
	 * 3.5mm jack at boot triggers detection immediately.
	 */
	ret = devm_request_threaded_irq(dev, a->accdet_irq, NULL,
					c4_accdet_irq_handler,
					IRQF_ONESHOT, "c4-accdet", a);
	if (ret) {
		g_c4_accdet = NULL;
		device_destroy(a->switch_cls, MKDEV(0, 0));
		class_destroy(a->switch_cls);
		return ret;
	}

	ret = devm_request_threaded_irq(dev, a->eint0_irq, NULL,
					c4_eint0_irq_handler,
					IRQF_ONESHOT, "c4-accdet-eint0", a);
	if (ret) {
		g_c4_accdet = NULL;
		device_destroy(a->switch_cls, MKDEV(0, 0));
		class_destroy(a->switch_cls);
		return ret;
	}

	c4_accdet_hw_init(a);

	ret = misc_register(&c4_accdet_misc);
	if (ret)
		dev_warn(dev, "accdet misc register failed: %d\n", ret);
	ret = driver_create_file(dev->driver, &driver_attr_state);
	if (ret)
		dev_warn(dev, "accdet state sysfs failed: %d\n", ret);

	dev_info(dev, "C4 MT6357 ACCDET ready (irq=%d eint0=%d pol=%u)\n",
		 a->accdet_irq, a->eint0_irq, a->eint_pol);
	return 0;
}

static void c4_accdet_remove(struct platform_device *pdev)
{
	struct c4_accdet *a = platform_get_drvdata(pdev);

	regmap_update_bits(a->regmap, MT6357_ACCDET_CON1,
			   C4_CON1_ACCDET_EN | C4_CON1_EINT0_EN, 0);
	regmap_update_bits(a->regmap, MT6357_ACCDET_CON2,
			   C4_CON2_PWM_EN_MASK | C4_CON2_PWM_IDLE_MASK |
			   C4_CON2_EINT0_PWM_EN | C4_CON2_EINT0_PWM_IDLE, 0);
	disable_irq(a->eint0_irq);
	disable_irq(a->accdet_irq);
	cancel_delayed_work_sync(&a->eint_work);
	cancel_delayed_work_sync(&a->accdet_work);
	driver_remove_file(pdev->dev.driver, &driver_attr_state);
	misc_deregister(&c4_accdet_misc);
	if (a->switch_cls) {
		device_destroy(a->switch_cls, MKDEV(0, 0));
		class_destroy(a->switch_cls);
		a->h2w_dev = NULL;
		a->switch_cls = NULL;
	}
	g_c4_accdet = NULL;
}

static const struct of_device_id c4_accdet_match[] = {
	{ .compatible = "keenplus,c4-mt6357-accdet" },
	{ }
};
MODULE_DEVICE_TABLE(of, c4_accdet_match);

static struct platform_driver c4_accdet_driver = {
	.probe = c4_accdet_probe,
	.remove = c4_accdet_remove,
	.driver = {
		.name = "Accdet_Driver",
		.of_match_table = c4_accdet_match,
	},
};
module_platform_driver(c4_accdet_driver);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("KeenPlus C4 MT6357 ACCDET Wired Headset Driver");
