// SPDX-License-Identifier: GPL-2.0-only
/*
 * KeenPlus C4 (MT6762 / MT6765) Complete SoC Thermal Driver.
 *
 * Binds /therm_ctrl@1100b000 ("mediatek,therm_ctrl") and exposes three
 * standard OF thermal zones (#thermal-sensor-cells = <1>):
 *   - Sensor 0 (mtktscpu):     5 on-die silicon sensors across TC0 (0x000:
 *                              TS_MCU1/2/3) & TC1 (0x100: TS_MCU4/5) using
 *                              exact stock MT6765 mtk_tc.c EFUSE calibration
 *                              (ADC_GE, ADC_OE, DEGC_CALI, O_SLOPE, 1534 slope).
 *   - Sensor 1 (mtktscharger): MT6370 sub-PMIC junction temp via IIO temp_jc.
 *   - Sensor 2 (mtktswmt):     MT6631 Connsys WMT die temp via
 *                              mtk_wcn_wmt_therm_ctrl() when WMT is active.
 */
#include <linux/clk.h>
#include <linux/delay.h>
#include <linux/iio/consumer.h>
#include <linux/io.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/nvmem-consumer.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/pm.h>
#include <linux/proc_fs.h>
#include <linux/seq_file.h>
#include <linux/slab.h>
#include <linux/thermal.h>

/* Stock MT6765 thermal controller registers */
#define TEMPMONCTL0		0x000
#define TEMPMONCTL1		0x004
#define TEMPMONCTL2		0x008
#define TEMPMONINT		0x010
#define TEMPMONIDET0		0x014
#define TEMPMONIDET1		0x018
#define TEMPMONIDET2		0x01c
#define TEMPMSRCTL0		0x038
#define TEMPMSRCTL1		0x03c
#define TEMPAHBPOLL		0x040
#define TEMPAHBTO		0x044
#define TEMPADCPNP0		0x048
#define TEMPADCPNP1		0x04c
#define TEMPADCPNP2		0x050
#define TEMPADCMUX		0x054
#define TEMPADCEN		0x060
#define TEMPPNPMUXADDR		0x064
#define TEMPADCMUXADDR		0x068
#define TEMPADCENADDR		0x074
#define TEMPADCVALIDADDR	0x078
#define TEMPADCVOLTADDR		0x07c
#define TEMPRDCTRL		0x080
#define TEMPADCVALIDMASK	0x084
#define TEMPADCVOLTAGESHIFT	0x088
#define TEMPADCWRITECTRL	0x08c
#define TEMPMSR0		0x090
#define TEMPMSR1		0x094
#define TEMPMSR2		0x098

/* Hardware physical bases on MT6765 */
#define MT6765_INFRACFG_PHYS	0x10001000UL
#define INFRA_GLOBALCON_RST0_S	0x120
#define INFRA_GLOBALCON_RST0_C	0x124

#define MT6765_APMIXED_PHYS	0x1000c000UL
#define APMIXED_TS_CON0		0x600
#define APMIXED_TS_CON1		0x604

#define MT6765_AUXADC_PHYS	0x11001000UL
#define AUXADC_CON0		0x000
#define AUXADC_CON1_SET		0x008
#define AUXADC_CON1_CLR		0x00c
#define AUXADC_DAT11		0x040

#define C4_NUM_DIODES		5
#define C4_TC_FAST_INIT_VAL	0xda1U
#define C4_TEMP_MIN_MC		(-20000)
#define C4_TEMP_MAX_MC		150000

/* WMT thermal export from wmt_drv.ko */
enum wmt_therm_type {
	WMTTHERM_ZERO = 0,
	WMTTHERM_ENABLE = 1,
	WMTTHERM_READ = 2,
	WMTTHERM_DISABLE = 3,
};
extern s8 mtk_wcn_wmt_therm_ctrl(enum wmt_therm_type eType);

struct c4_thermal;

struct c4_sensor_ctx {
	struct c4_thermal *t;
	int id;
	struct thermal_zone_device *tz;
};

struct c4_thermal {
	struct device *dev;
	struct clk *clk_therm;
	void __iomem *base;
	void __iomem *infracfg;
	void __iomem *apmixed;
	void __iomem *auxadc;

	struct mutex lock;
	bool suspended;

	/* Exact stock MT6765 calibration parameters */
	bool calibrated;
	s32 adc_ge_t;
	s32 adc_oe_t;
	s32 degc_cali;
	s32 o_slope;
	s32 o_slope_sign;
	s32 id_bit;
	s32 vts[C4_NUM_DIODES];
	s32 g_ge;
	s32 g_oe;
	s32 g_gain;
	s32 g_x_roomt[C4_NUM_DIODES];

	/* Last valid reading per diode */
	u32 last_raw[C4_NUM_DIODES];
	int last_mc[C4_NUM_DIODES];
	int last_max_mc;

	/* Optional MT6370 charger junction IIO channel */
	struct iio_channel *chg_temp_ch;

	/* Rate-limit WMT thermal queries while Connsys STP is offline */
	ktime_t wmt_next_probe;

	/* OF thermal sensors: 0=cpu, 1=charger, 2=wmt */
	struct c4_sensor_ctx sensors[3];
	struct proc_dir_entry *proc_dir;
};

static const u32 tc_offsets[2] = { 0x000, 0x100 };
static const u32 msr_offsets[C4_NUM_DIODES] = { 0x090, 0x094, 0x098, 0x190, 0x194 };

static void c4_therm_prepare_cal(struct c4_thermal *t, u32 efuse0, u32 efuse1, u32 efuse2)
{
	/*
	 * Live C4 /chosen/atag,devinfo @ 0x190..0x19b:
	 *   efuse0 (0x190) = mtk_tc temp1 (cali_en, degc, vts1, vts2, o_slope, sign)
	 *   efuse1 (0x194) = mtk_tc temp0 (adc_ge, adc_oe, id, vts3)
	 *   efuse2 (0x198) = mtk_tc temp2 (vts4, vtsabb, vts5)
	 */
	u32 temp1 = efuse0;
	u32 temp0 = efuse1;
	u32 temp2 = efuse2;
	int i;

	t->adc_ge_t = (temp0 >> 22) & 0x3ff;
	t->adc_oe_t = (temp0 >> 12) & 0x3ff;
	t->id_bit = (temp0 >> 9) & 0x1;

	t->vts[0] = (temp1 >> 17) & 0x1ff;
	t->vts[1] = (temp1 >> 8) & 0x1ff;
	t->vts[2] = temp0 & 0x1ff;
	t->vts[3] = (temp2 >> 23) & 0x1ff;
	t->vts[4] = (temp2 >> 5) & 0x1ff;

	t->degc_cali = (temp1 >> 1) & 0x3f;
	t->o_slope_sign = (temp1 >> 7) & 0x1;
	t->o_slope = (temp1 >> 26) & 0x3f;
	if (!t->id_bit)
		t->o_slope = 0;

	if ((temp1 & BIT(0)) && t->adc_ge_t >= 265 && t->adc_ge_t <= 758 &&
	    t->adc_oe_t >= 265 && t->adc_oe_t <= 758 &&
	    t->degc_cali >= 1 && t->degc_cali <= 63) {
		t->calibrated = true;
	} else {
		dev_warn(t->dev, "thermal efuse invalid (%08x,%08x,%08x), using defaults\n",
			 efuse0, efuse1, efuse2);
		t->calibrated = false;
		t->adc_ge_t = 512;
		t->adc_oe_t = 512;
		t->degc_cali = 40;
		t->o_slope = 0;
		t->o_slope_sign = 0;
		for (i = 0; i < C4_NUM_DIODES; i++)
			t->vts[i] = 260;
	}

	t->g_ge = ((t->adc_ge_t - 512) * 10000) / 4096;
	t->g_oe = t->adc_oe_t - 512;
	t->g_gain = 10000 + t->g_ge;
	for (i = 0; i < C4_NUM_DIODES; i++) {
		s32 fmt = t->vts[i] + 3350 - t->g_oe;

		t->g_x_roomt[i] = (((fmt * 10000) / 4096) * 10000) / t->g_gain;
	}
}

/* Exact stock MT6765 raw_to_temperature_roomt(), converted from 0.1 C to mC */
static int c4_raw_to_mcelsius(const struct c4_thermal *t, int idx, u32 raw)
{
	s32 format_1, format_2, format_3, format_4, denom;

	raw &= 0xfff;
	if (!raw || raw == 0xfff || raw == C4_TC_FAST_INIT_VAL)
		return THERMAL_TEMP_INVALID;

	format_1 = (t->degc_cali * 10) >> 1;
	format_2 = (s32)raw - t->g_oe;
	format_3 = ((((format_2 * 10000) >> 12) * 10000) / t->g_gain) -
		   t->g_x_roomt[idx];
	format_3 = (format_3 * 15) / 18;

	denom = t->o_slope_sign ? (1534 - t->o_slope * 10) :
				  (1534 + t->o_slope * 10);
	if (denom <= 0)
		return THERMAL_TEMP_INVALID;

	format_4 = (format_3 * 1000) / denom;
	format_4 = -format_4;

	return (format_1 + format_4) * 100;
}

static void c4_therm_hw_init_locked(struct c4_thermal *t)
{
	u32 v;
	int tc;

	/* Reset thermal controller via infracfg */
	if (t->infracfg) {
		v = readl(t->infracfg + INFRA_GLOBALCON_RST0_S);
		writel(v | BIT(0), t->infracfg + INFRA_GLOBALCON_RST0_S);
		udelay(50);
		v = readl(t->infracfg + INFRA_GLOBALCON_RST0_C);
		writel(v | BIT(0), t->infracfg + INFRA_GLOBALCON_RST0_C);
		udelay(50);
	}

	/* Power on APMIXED thermal sensor buffer (clear bits 29:28) */
	if (t->apmixed) {
		v = readl(t->apmixed + APMIXED_TS_CON0);
		writel(v & ~0x30000000U, t->apmixed + APMIXED_TS_CON0);
		udelay(200);
	}

	/* Configure AUXADC channel 11 for thermal AHB immediate mode */
	if (t->auxadc) {
		v = readl(t->auxadc + AUXADC_CON0);
		writel(v & ~BIT(11), t->auxadc + AUXADC_CON0);
		writel(BIT(11), t->auxadc + AUXADC_CON1_CLR);
	}

	/* Configure TC0 (TS_MCU1/2/3) and TC1 (TS_MCU4/5) identically to mtk_tc.c */
	for (tc = 0; tc < 2; tc++) {
		void __iomem *b = t->base + tc_offsets[tc];

		writel(0x00000000, b + TEMPMONCTL0);
		writel(0x0000000c, b + TEMPMONCTL1);
		writel(0x0001003b, b + TEMPMONCTL2);
		writel(0x0000030d, b + TEMPAHBPOLL);
		writel(0x00000492, b + TEMPMSRCTL0);
		writel(0xffffffff, b + TEMPAHBTO);
		writel(0x00000000, b + TEMPMONIDET0);
		writel(0x00000000, b + TEMPMONIDET1);
		writel(0x00000000, b + TEMPMONIDET2);
		writel(0x00000000, b + TEMPMONINT);

		writel(BIT(11), b + TEMPADCMUX);
		writel(MT6765_AUXADC_PHYS + AUXADC_CON1_CLR, b + TEMPADCMUXADDR);
		writel(BIT(11), b + TEMPADCEN);
		writel(MT6765_AUXADC_PHYS + AUXADC_CON1_SET, b + TEMPADCENADDR);
		writel(MT6765_AUXADC_PHYS + AUXADC_DAT11, b + TEMPADCVALIDADDR);
		writel(MT6765_AUXADC_PHYS + AUXADC_DAT11, b + TEMPADCVOLTADDR);
		writel(0x00000000, b + TEMPRDCTRL);
		writel(0x0000002c, b + TEMPADCVALIDMASK);
		writel(0x00000000, b + TEMPADCVOLTAGESHIFT);

		if (tc == 0) {
			writel(0, b + TEMPADCPNP0);
			writel(1, b + TEMPADCPNP1);
			writel(2, b + TEMPADCPNP2);
		} else {
			writel(3, b + TEMPADCPNP0);
			writel(4, b + TEMPADCPNP1);
		}

		writel(MT6765_APMIXED_PHYS + APMIXED_TS_CON1, b + TEMPPNPMUXADDR);
		writel(0x00000003, b + TEMPADCWRITECTRL);
	}

	if (t->auxadc)
		writel(BIT(11), t->auxadc + AUXADC_CON1_SET);

	/* Enable periodic sensing: TC0 = 3 diodes (0x7), TC1 = 2 diodes (0x3) */
	writel(0x7, t->base + tc_offsets[0] + TEMPMONCTL0);
	writel(0x3, t->base + tc_offsets[1] + TEMPMONCTL0);
}

static void c4_therm_hw_disable_locked(struct c4_thermal *t)
{
	writel(0x0, t->base + tc_offsets[0] + TEMPMONCTL0);
	writel(0x0, t->base + tc_offsets[1] + TEMPMONCTL0);
}

static int c4_read_cpu_temp(struct c4_thermal *t, int *out_mc)
{
	int i, valid = 0, tmax = C4_TEMP_MIN_MC;

	mutex_lock(&t->lock);
	if (t->suspended) {
		*out_mc = t->last_max_mc;
		mutex_unlock(&t->lock);
		return 0;
	}

	for (i = 0; i < C4_NUM_DIODES; i++) {
		u32 raw = readl(t->base + msr_offsets[i]) & 0xfff;
		int mc = c4_raw_to_mcelsius(t, i, raw);

		t->last_raw[i] = raw;
		if (mc >= C4_TEMP_MIN_MC && mc <= C4_TEMP_MAX_MC) {
			t->last_mc[i] = mc;
			if (mc > tmax)
				tmax = mc;
			valid++;
		}
	}

	if (valid) {
		t->last_max_mc = tmax;
		*out_mc = tmax;
		mutex_unlock(&t->lock);
		return 0;
	}

	*out_mc = t->last_max_mc;
	mutex_unlock(&t->lock);
	return t->last_max_mc > C4_TEMP_MIN_MC ? 0 : -EAGAIN;
}

static int c4_read_charger_temp(struct c4_thermal *t, int *out_mc)
{
	int val = 0, ret;

	if (IS_ERR_OR_NULL(t->chg_temp_ch))
		return -ENODEV;

	ret = iio_read_channel_processed(t->chg_temp_ch, &val);
	if (ret < 0)
		return ret;

	/* mt6370-adc processed temp_jc is in millidegrees C */
	if (val < -40000 || val > 150000)
		return -ERANGE;
	*out_mc = val;
	return 0;
}

static int c4_read_wmt_temp(struct c4_thermal *t, int *out_mc)
{
	ktime_t now = ktime_get();
	s8 val;

	if (t->wmt_next_probe && ktime_before(now, t->wmt_next_probe))
		return -ENODATA;

	val = mtk_wcn_wmt_therm_ctrl(WMTTHERM_READ);
	if (val <= 0 || val == 127 || val < -20) {
		/* Back off 15s while WMT STP is offline to keep dmesg clean */
		t->wmt_next_probe = ktime_add_ms(now, 15000);
		return -ENODATA;
	}
	t->wmt_next_probe = 0;
	*out_mc = (int)val * 1000;
	return 0;
}

static int c4_tz_get_temp(struct thermal_zone_device *tz, int *temp)
{
	struct c4_sensor_ctx *sc = thermal_zone_device_priv(tz);

	if (!sc || !sc->t)
		return -ENODEV;

	switch (sc->id) {
	case 0:
		return c4_read_cpu_temp(sc->t, temp);
	case 1:
		return c4_read_charger_temp(sc->t, temp);
	case 2:
		return c4_read_wmt_temp(sc->t, temp);
	default:
		return -EINVAL;
	}
}

static const struct thermal_zone_device_ops c4_tz_ops = {
	.get_temp = c4_tz_get_temp,
};

static int tzcpu_raw_show(struct seq_file *m, void *v)
{
	struct c4_thermal *t = m->private;
	int dummy, i, chg_mc = 0, wmt_mc = 0;

	c4_read_cpu_temp(t, &dummy);
	seq_printf(m, "calibrated=%d degc=%d(%.1d.%dC) adc_ge=%d adc_oe=%d o_slope=%d sign=%d gain=%d\n",
		   t->calibrated, t->degc_cali, t->degc_cali / 2, (t->degc_cali & 1) * 5,
		   t->adc_ge_t, t->adc_oe_t, t->o_slope, t->o_slope_sign, t->g_gain);
	seq_printf(m, "monctl0: tc0=0x%x tc1=0x%x\n",
		   readl(t->base + tc_offsets[0] + TEMPMONCTL0),
		   readl(t->base + tc_offsets[1] + TEMPMONCTL0));
	for (i = 0; i < C4_NUM_DIODES; i++)
		seq_printf(m, "TS_MCU%d: raw=0x%03x (%u) vts=%d x_roomt=%d temp=%d mC\n",
			   i + 1, t->last_raw[i], t->last_raw[i],
			   t->vts[i], t->g_x_roomt[i], t->last_mc[i]);
	seq_printf(m, "max_cpu=%d mC\n", t->last_max_mc);
	if (!c4_read_charger_temp(t, &chg_mc))
		seq_printf(m, "charger_jc=%d mC\n", chg_mc);
	if (!c4_read_wmt_temp(t, &wmt_mc))
		seq_printf(m, "wmt=%d mC\n", wmt_mc);
	return 0;
}

static int tzcpu_raw_open(struct inode *inode, struct file *file)
{
	return single_open(file, tzcpu_raw_show, pde_data(inode));
}

static const struct proc_ops tzcpu_raw_ops = {
	.proc_open	= tzcpu_raw_open,
	.proc_read	= seq_read,
	.proc_lseek	= seq_lseek,
	.proc_release	= single_release,
};

static int c4_thermal_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct c4_thermal *t;
	struct nvmem_cell *cell;
	u32 efuse[3] = { 0, 0, 0 };
	int i, ret, init_mc = 0;

	if (!of_machine_is_compatible("keenplus,c4"))
		return -ENODEV;

	t = devm_kzalloc(dev, sizeof(*t), GFP_KERNEL);
	if (!t)
		return -ENOMEM;

	t->dev = dev;
	t->last_max_mc = 35000;
	mutex_init(&t->lock);
	platform_set_drvdata(pdev, t);

	t->base = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(t->base))
		return PTR_ERR(t->base);

	t->clk_therm = devm_clk_get(dev, "therm-main");
	if (IS_ERR(t->clk_therm))
		return dev_err_probe(dev, PTR_ERR(t->clk_therm), "get therm-main\n");

	cell = nvmem_cell_get(dev, "thermal_efuse_cell");
	if (IS_ERR(cell))
		return dev_err_probe(dev, PTR_ERR(cell), "get thermal_efuse_cell\n");
	{
		size_t len = 0;
		void *buf = nvmem_cell_read(cell, &len);

		nvmem_cell_put(cell);
		if (!IS_ERR(buf)) {
			if (len >= sizeof(efuse))
				memcpy(efuse, buf, sizeof(efuse));
			kfree(buf);
		}
	}
	c4_therm_prepare_cal(t, efuse[0], efuse[1], efuse[2]);

	t->chg_temp_ch = devm_iio_channel_get(dev, "charger_temp");
	if (IS_ERR(t->chg_temp_ch)) {
		dev_warn(dev, "optional charger_temp IIO channel unavailable: %ld\n",
			 PTR_ERR(t->chg_temp_ch));
		t->chg_temp_ch = NULL;
	}

	t->infracfg = ioremap(MT6765_INFRACFG_PHYS, 0x1000);
	t->apmixed = ioremap(MT6765_APMIXED_PHYS, 0x1000);
	t->auxadc = ioremap(MT6765_AUXADC_PHYS, 0x1000);

	ret = clk_prepare_enable(t->clk_therm);
	if (ret)
		goto err_unmap;

	mutex_lock(&t->lock);
	c4_therm_hw_init_locked(t);
	mutex_unlock(&t->lock);

	/* Give TC0/TC1 ~25ms to complete initial 2-of-4 ADC conversion cycle */
	msleep(25);
	c4_read_cpu_temp(t, &init_mc);

	for (i = 0; i < 3; i++) {
		t->sensors[i].t = t;
		t->sensors[i].id = i;
		t->sensors[i].tz = devm_thermal_of_zone_register(dev, i,
								 &t->sensors[i],
								 &c4_tz_ops);
		if (IS_ERR(t->sensors[i].tz)) {
			dev_warn(dev, "OF thermal zone sensor %d skipped: %ld\n",
				 i, PTR_ERR(t->sensors[i].tz));
			t->sensors[i].tz = NULL;
		}
	}

	t->proc_dir = proc_mkdir("c4_thermal", NULL);
	if (t->proc_dir)
		proc_create_data("tzcpu_raw", 0444, t->proc_dir,
				 &tzcpu_raw_ops, t);

	dev_info(dev,
		 "C4 Thermal ready: cal=%d init_cpu=%d mC raw=[%03x,%03x,%03x,%03x,%03x] chg_iio=%d\n",
		 t->calibrated, init_mc,
		 t->last_raw[0], t->last_raw[1], t->last_raw[2],
		 t->last_raw[3], t->last_raw[4],
		 t->chg_temp_ch != NULL);
	return 0;

err_unmap:
	if (t->auxadc)
		iounmap(t->auxadc);
	if (t->apmixed)
		iounmap(t->apmixed);
	if (t->infracfg)
		iounmap(t->infracfg);
	return ret;
}

static void c4_thermal_remove(struct platform_device *pdev)
{
	struct c4_thermal *t = platform_get_drvdata(pdev);

	if (!t)
		return;
	if (t->proc_dir)
		proc_remove(t->proc_dir);
	mutex_lock(&t->lock);
	c4_therm_hw_disable_locked(t);
	mutex_unlock(&t->lock);
	clk_disable_unprepare(t->clk_therm);
	if (t->auxadc)
		iounmap(t->auxadc);
	if (t->apmixed)
		iounmap(t->apmixed);
	if (t->infracfg)
		iounmap(t->infracfg);
}

static int c4_thermal_suspend(struct device *dev)
{
	struct c4_thermal *t = dev_get_drvdata(dev);

	mutex_lock(&t->lock);
	t->suspended = true;
	c4_therm_hw_disable_locked(t);
	mutex_unlock(&t->lock);
	clk_disable_unprepare(t->clk_therm);
	return 0;
}

static int c4_thermal_resume(struct device *dev)
{
	struct c4_thermal *t = dev_get_drvdata(dev);
	int ret;

	ret = clk_prepare_enable(t->clk_therm);
	if (ret)
		return ret;
	mutex_lock(&t->lock);
	c4_therm_hw_init_locked(t);
	t->suspended = false;
	mutex_unlock(&t->lock);
	return 0;
}

static DEFINE_SIMPLE_DEV_PM_OPS(c4_thermal_pm_ops,
				c4_thermal_suspend, c4_thermal_resume);

static const struct of_device_id c4_thermal_of_match[] = {
	{ .compatible = "mediatek,therm_ctrl" },
	{ }
};
MODULE_DEVICE_TABLE(of, c4_thermal_of_match);

static struct platform_driver c4_thermal_driver = {
	.probe = c4_thermal_probe,
	.remove = c4_thermal_remove,
	.driver = {
		.name = "c4-thermal",
		.of_match_table = c4_thermal_of_match,
		.pm = pm_sleep_ptr(&c4_thermal_pm_ops),
	},
};
module_platform_driver(c4_thermal_driver);

MODULE_DESCRIPTION("KeenPlus C4 MT6762/MT6765 CPU/Charger/WMT Thermal Driver");
MODULE_LICENSE("GPL");
