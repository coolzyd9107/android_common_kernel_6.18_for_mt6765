// SPDX-License-Identifier: GPL-2.0-only
/*
 * KeenPlus C4 MT6765 + MT6357 ALSA SoC Machine Driver & Complete HAL Compat Shim.
 * Exposes stock PCM topology (0: DL1, 1: VUL, 5: MRGRX, 8: DL2, 21: FM_I2S,
 * 28: BTCVSD), manages MTKAIF and GPIO159 3-pulse external PA pinctrl, and
 * bridges audio_device.xml switches AND AudioMTKGainController PGA gains to
 * real upstream mt6357 DAPM widgets and hardware volume controls.
 */
#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/irqflags.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/pinctrl/consumer.h>
#include <linux/platform_device.h>
#include <sound/control.h>
#include <sound/soc.h>

#include "links.h"
#include "nodes.h"

/*
 * Live HAL PCM topology matching /vendor/lib/hw/audio.primary.mt6765.so:
 * - Primary|Fast (flag=6) looks up "I2S0DL1_PLayback" (DL1, PCM 0)
 * - Deep Buffer (flag=8) looks up "Deep_Buffer_PLayback" (DL2, PCM 8)
 * - Normal Capture looks up "MultiMedia1_Capture" (VUL, PCM 1)
 */
static const struct c4_path c4_live_links[] = {
	{ "DL1",        "I2S0DL1_PLayback",      0, C4_DL },
	{ "VUL",        "MultiMedia1_Capture",   1, C4_UL },
	{ "MRGRX",      "MRGRX_PLayback",        5, C4_LOOP },
	{ "DL2",        "Deep_Buffer_PLayback",  8, C4_DL },
	{ "FM_I2S",     "FM_I2S_Playback",      21, C4_LOOP },
	{ "BTCVSD_DAI", "BTCVSD",               28, C4_BTCVSD },
	{ "ADDA",       "MT6357 ADDA",           0, C4_BE },
};

enum c4_mtkaif_state {
	PIN_MTKAIF_OFF  = 0,
	PIN_MTKAIF_MOSI = 1,
	PIN_MTKAIF_MISO = 2,
	PIN_MTKAIF_BOTH = 3,
	PIN_MTKAIF_COUNT,
};

static const char *const c4_mtkaif_names[PIN_MTKAIF_COUNT] = {
	[PIN_MTKAIF_OFF]  = "mtkaif_off",
	[PIN_MTKAIF_MOSI] = "mtkaif_mosi",
	[PIN_MTKAIF_MISO] = "mtkaif_miso",
	[PIN_MTKAIF_BOTH] = "mtkaif_both",
};

enum c4_pinctrl_id {
	PIN_CLK_MOSI_OFF,
	PIN_CLK_MOSI_ON,
	PIN_CLK_MISO_OFF,
	PIN_CLK_MISO_ON,
	PIN_DAT_MOSI_OFF,
	PIN_DAT_MOSI_ON,
	PIN_DAT_MISO_OFF,
	PIN_DAT_MISO_ON,
	PIN_EXTAMP_HIGH,
	PIN_EXTAMP_LOW,
	PIN_COUNT,
};

static const char *const c4_pin_names[PIN_COUNT] = {
	[PIN_CLK_MOSI_OFF] = "aud_clk_mosi_off",
	[PIN_CLK_MOSI_ON]  = "aud_clk_mosi_on",
	[PIN_CLK_MISO_OFF] = "aud_clk_miso_off",
	[PIN_CLK_MISO_ON]  = "aud_clk_miso_on",
	[PIN_DAT_MOSI_OFF] = "aud_dat_mosi_off",
	[PIN_DAT_MOSI_ON]  = "aud_dat_mosi_on",
	[PIN_DAT_MISO_OFF] = "aud_dat_miso_off",
	[PIN_DAT_MISO_ON]  = "aud_dat_miso_on",
	[PIN_EXTAMP_HIGH]  = "extamp-pullhigh",
	[PIN_EXTAMP_LOW]   = "extamp-pulllow",
};

struct c4_card_priv {
	struct snd_soc_card card;
	struct snd_soc_dai_link links[ARRAY_SIZE(c4_live_links)];
	struct snd_soc_dai_link_component cpu[ARRAY_SIZE(c4_live_links)];
	struct snd_soc_dai_link_component platform[ARRAY_SIZE(c4_live_links)];
	struct snd_soc_dai_link_component codec;
	struct device_node *afe, *pmic, *btcvsd;
	struct pinctrl *pinctrl;
	struct pinctrl_state *mtkaif_pins[PIN_MTKAIF_COUNT];
	struct pinctrl_state *pins[PIN_COUNT];
	struct gpio_desc *extamp_gpio;

	struct mutex lock;        /* protects cached mixer state & refcounts only */
	struct mutex apply_lock;  /* serializes DAPM/mux apply outside lock */
	struct mutex extamp_lock; /* serializes GPIO159 3-pulse sequence (leaf lock) */
	unsigned int mosi_users;
	unsigned int miso_users;
	unsigned int dac_rate;
	unsigned int adc_rate;

	bool extamp_on;
	bool extamp_hw_on;
	bool spk_on;
	bool hp_l_on;
	bool hp_r_on;
	bool voice_on;
	bool hp_spk_on;
	bool adc1_on;
	bool adc2_on;
	unsigned int mic_source;
	unsigned int mic_source2;
	unsigned int mic_mode[4];  /* MIC1..MIC4 */
	unsigned int preamp1;
	unsigned int preamp2;
	unsigned int adc1_sel;
	unsigned int adc2_sel;

	/* Stock MT6357 PGA gain indices (0 = +8dB, 8 = 0dB, 18 = -10dB, 19/31 = -40dB) */
	unsigned int hp_pga_l;
	unsigned int hp_pga_r;
	unsigned int hs_pga;
	unsigned int lo_pga_l;
	unsigned int lo_pga_r;
	unsigned int mic_pga1;     /* 0=0dB .. 5=30dB */
	unsigned int mic_pga2;

	/* Auxiliary HAL switches/settings */
	unsigned int sidetone_sw;
	long sidetone_gain;
	long sidetone_pos_db;
	unsigned int clk_buf_sw;
	unsigned int rcv_spk_sw;
	unsigned int dctrim_sw;
	unsigned int amic_dcc;
	unsigned int ul_lr_swap;
	unsigned int mic_pwr_mode;
	unsigned int hp_imp_set;
	unsigned int hp_plugged;
	unsigned int fast_dl_hd;
	unsigned int deep_dl_hd;
	unsigned int i2s0dl1_hd;
	unsigned int i2s0_hd;
};

static int c4_select_pin(struct c4_card_priv *p, enum c4_pinctrl_id id)
{
	if (!p->pinctrl || !p->pins[id])
		return 0;
	return pinctrl_select_state(p->pinctrl, p->pins[id]);
}

static void c4_update_mtkaif_pins_locked(struct c4_card_priv *p)
{
	unsigned int idx = (p->mosi_users ? 1U : 0U) | (p->miso_users ? 2U : 0U);

	if (!p->pinctrl)
		return;

	if (p->mtkaif_pins[idx]) {
		pinctrl_select_state(p->pinctrl, p->mtkaif_pins[idx]);
		return;
	}

	/* Legacy fallback if combined mtkaif_* states are absent from DTB */
	c4_select_pin(p, p->mosi_users ? PIN_CLK_MOSI_ON : PIN_CLK_MOSI_OFF);
	c4_select_pin(p, p->mosi_users ? PIN_DAT_MOSI_ON : PIN_DAT_MOSI_OFF);
	c4_select_pin(p, p->miso_users ? PIN_CLK_MISO_ON : PIN_CLK_MISO_OFF);
	c4_select_pin(p, p->miso_users ? PIN_DAT_MISO_ON : PIN_DAT_MISO_OFF);
}

/*
 * Exact KeenPlus C4 stock AudDrv_GPIO_EXTAMP_Select(enable, mode=3).
 * Uses gpiod (atomic MMIO bit toggle, zero pinctrl clobbering) when available.
 */
static void c4_extamp_hw(struct c4_card_priv *p, bool enable)
{
	unsigned long flags;
	int i;

	mutex_lock(&p->extamp_lock);
	if (p->extamp_hw_on == enable) {
		mutex_unlock(&p->extamp_lock);
		return;
	}
	p->extamp_hw_on = enable;

	if (p->extamp_gpio) {
		if (enable) {
			gpiod_set_value_cansleep(p->extamp_gpio, 0);
			usleep_range(1000, 2000);
			if (!gpiod_cansleep(p->extamp_gpio)) {
				local_irq_save(flags);
				for (i = 0; i < 3; i++) {
					gpiod_set_value(p->extamp_gpio, 0);
					udelay(2);
					gpiod_set_value(p->extamp_gpio, 1);
					udelay(2);
				}
				local_irq_restore(flags);
			} else {
				gpiod_set_value_cansleep(p->extamp_gpio, 1);
			}
			usleep_range(5000, 10000);
		} else {
			gpiod_set_value_cansleep(p->extamp_gpio, 0);
			usleep_range(1000, 2000);
		}
	} else if (p->pinctrl && p->pins[PIN_EXTAMP_HIGH] && p->pins[PIN_EXTAMP_LOW]) {
		if (enable) {
			pinctrl_select_state(p->pinctrl, p->pins[PIN_EXTAMP_LOW]);
			usleep_range(1000, 2000);
			for (i = 0; i < 3; i++) {
				pinctrl_select_state(p->pinctrl, p->pins[PIN_EXTAMP_LOW]);
				udelay(2);
				pinctrl_select_state(p->pinctrl, p->pins[PIN_EXTAMP_HIGH]);
				udelay(2);
			}
			usleep_range(5000, 10000);
		} else {
			pinctrl_select_state(p->pinctrl, p->pins[PIN_EXTAMP_LOW]);
			usleep_range(1000, 2000);
		}
	}
	mutex_unlock(&p->extamp_lock);
}

static int c4_extspk_dapm_event(struct snd_soc_dapm_widget *w,
				struct snd_kcontrol *kcontrol, int event)
{
	struct c4_card_priv *p = snd_soc_card_get_drvdata(w->dapm->card);

	if (event & SND_SOC_DAPM_POST_PMU) {
		if (READ_ONCE(p->extamp_on))
			c4_extamp_hw(p, true);
	} else if (event & SND_SOC_DAPM_PRE_PMD) {
		c4_extamp_hw(p, false);
	}
	return 0;
}

static int c4_set_enum(struct snd_soc_card *card, const char *ctl_name,
		       unsigned int item)
{
	struct snd_kcontrol *kctl;
	struct snd_ctl_elem_value *val;
	int ret;

	kctl = snd_soc_card_get_kcontrol(card, ctl_name);
	if (!kctl || !kctl->put) {
		dev_warn_ratelimited(card->dev, "missing enum kcontrol '%s'\n", ctl_name);
		return -ENOENT;
	}

	val = kzalloc(sizeof(*val), GFP_KERNEL);
	if (!val)
		return -ENOMEM;

	val->value.enumerated.item[0] = item;
	ret = kctl->put(kctl, val);
	if (ret > 0) {
		snd_ctl_notify(card->snd_card, SNDRV_CTL_EVENT_MASK_VALUE,
			       &kctl->id);
		ret = 0;
	}
	kfree(val);
	return ret;
}

static void c4_set_vol(struct snd_soc_card *card, const char *ctl_name,
		       long left, long right)
{
	struct snd_kcontrol *kctl;
	struct snd_ctl_elem_value *val;

	kctl = snd_soc_card_get_kcontrol(card, ctl_name);
	if (!kctl || !kctl->put) {
		dev_warn_ratelimited(card->dev, "missing vol kcontrol '%s'\n", ctl_name);
		return;
	}

	val = kzalloc(sizeof(*val), GFP_KERNEL);
	if (!val)
		return;

	val->value.integer.value[0] = left;
	val->value.integer.value[1] = right;
	if (kctl->put(kctl, val) > 0)
		snd_ctl_notify(card->snd_card, SNDRV_CTL_EVENT_MASK_VALUE, &kctl->id);
	kfree(val);
}

/* Convert stock inverted dB enum index (0=+8dB .. 18=-10dB, >=19=-40dB)
 * to upstream mt6357.c inverted volume register value (0=-10dB .. 18=+8dB).
 */
static long c4_dl_pga_to_hw(unsigned int idx)
{
	return idx >= 18 ? 0L : (long)(18U - idx);
}

static unsigned int c4_map_mic_type(unsigned int hal_mode)
{
	switch (hal_mode) {
	case 0:  return 1; /* ACCMODE -> ACC */
	case 1:  return 3; /* DCCMODE -> DCC */
	case 2:  return 2; /* DMIC -> DMIC */
	case 3:  return 4; /* DCCECMDIFFMODE -> DCC_ECM_DIFF */
	case 4:  return 5; /* DCCECMSINGLEMODE -> DCC_ECM_SINGLE */
	default: return 3;
	}
}

static void c4_apply_outputs(struct c4_card_priv *p)
{
	struct snd_soc_card *card = &p->card;
	bool lo, hpl, hpr, hs, extamp;

	mutex_lock(&p->apply_lock);

	mutex_lock(&p->lock);
	lo = p->spk_on || p->hp_spk_on;
	hpl = p->hp_l_on || p->hp_spk_on;
	hpr = p->hp_r_on || p->hp_spk_on;
	hs = p->voice_on;
	extamp = p->extamp_on;
	mutex_unlock(&p->lock);

	/* Mute external Class-D PA BEFORE tearing down DAC to avoid pop */
	if (!extamp)
		c4_extamp_hw(p, false);

	/* Upstream mt6357.c registers DAPM mux kcontrols by widget name */
	c4_set_enum(card, "Line Out Source", lo ? 2 : 0);
	c4_set_enum(card, "Headphone Left Source", hpl ? 2 : 0);
	c4_set_enum(card, "Headphone Right Source", hpr ? 2 : 0);
	c4_set_enum(card, "Handset Source", hs ? 2 : 0);

	if (lo || extamp)
		snd_soc_dapm_enable_pin(&card->dapm, "Ext Speaker");
	else
		snd_soc_dapm_disable_pin(&card->dapm, "Ext Speaker");

	if (hpl || hpr)
		snd_soc_dapm_enable_pin(&card->dapm, "Headphone");
	else
		snd_soc_dapm_disable_pin(&card->dapm, "Headphone");

	if (hs)
		snd_soc_dapm_enable_pin(&card->dapm, "Earpiece");
	else
		snd_soc_dapm_disable_pin(&card->dapm, "Earpiece");

	snd_soc_dapm_sync(&card->dapm);

	/* Unmute external Class-D PA AFTER DAC & Line out have powered up */
	if (extamp)
		c4_extamp_hw(p, true);

	mutex_unlock(&p->apply_lock);
}

static void c4_apply_inputs(struct c4_card_priv *p)
{
	struct snd_soc_card *card = &p->card;
	bool active, ain0, ain1, ain2;
	unsigned int pga_l, pga_r, mic_mode;

	mutex_lock(&p->apply_lock);

	mutex_lock(&p->lock);
	active = p->adc1_on || p->adc2_on;
	pga_l = p->adc1_on ? p->preamp1 : 0;
	pga_r = p->adc2_on ? p->preamp2 : 0;
	ain0 = active && (pga_l == 1 || pga_r == 1);
	ain1 = active && (pga_l == 2 || pga_r == 2);
	ain2 = active && (pga_l == 3 || pga_r == 3);
	mic_mode = (p->mic_source == 1 || (!ain0 && ain1)) ? p->mic_mode[1]
							   : p->mic_mode[0];
	mutex_unlock(&p->lock);

	/* Upstream mt6357.c registers DAPM mux kcontrols by widget name */
	c4_set_enum(card, "PGA L Mux", pga_l);
	c4_set_enum(card, "PGA R Mux", pga_r);
	c4_set_enum(card, "Mic Type Mux",
		    active ? c4_map_mic_type(mic_mode) : 0);

	if (ain0)
		snd_soc_dapm_enable_pin(&card->dapm, "Main Mic");
	else
		snd_soc_dapm_disable_pin(&card->dapm, "Main Mic");

	if (ain1)
		snd_soc_dapm_enable_pin(&card->dapm, "Headset Mic");
	else
		snd_soc_dapm_disable_pin(&card->dapm, "Headset Mic");

	if (ain2)
		snd_soc_dapm_enable_pin(&card->dapm, "Back Mic");
	else
		snd_soc_dapm_disable_pin(&card->dapm, "Back Mic");

	snd_soc_dapm_sync(&card->dapm);
	mutex_unlock(&p->apply_lock);
}

static int c4_adda_startup(struct snd_pcm_substream *substream)
{
	struct snd_soc_pcm_runtime *rtd = snd_soc_substream_to_rtd(substream);
	struct c4_card_priv *p = snd_soc_card_get_drvdata(rtd->card);

	mutex_lock(&p->lock);
	if (substream->stream == SNDRV_PCM_STREAM_PLAYBACK)
		p->mosi_users++;
	else
		p->miso_users++;
	c4_update_mtkaif_pins_locked(p);
	mutex_unlock(&p->lock);
	return 0;
}

static void c4_adda_shutdown(struct snd_pcm_substream *substream)
{
	struct snd_soc_pcm_runtime *rtd = snd_soc_substream_to_rtd(substream);
	struct c4_card_priv *p = snd_soc_card_get_drvdata(rtd->card);

	mutex_lock(&p->lock);
	if (substream->stream == SNDRV_PCM_STREAM_PLAYBACK) {
		if (p->mosi_users)
			p->mosi_users--;
	} else {
		if (p->miso_users)
			p->miso_users--;
	}
	c4_update_mtkaif_pins_locked(p);
	mutex_unlock(&p->lock);
}

static const struct snd_soc_ops c4_adda_card_ops = {
	.startup = c4_adda_startup,
	.shutdown = c4_adda_shutdown,
};

/* --- Exact Stock MT6357 & HAL Mixer Compatibility Tables --- */
static const char *const on_off_texts[] = { "Off", "On" };
static const char *const spk_type_texts[] = {
	"MTK_SPK_NOT_SMARTPA",
	"MTK_SPK_RICHTEK_RT5509",
	"MTK_SPK_MTK_MT6660",
};
static const char *const spk_class_texts[] = { "CLASSAB", "RECEIVER" };
static const char *const mic_source_texts[] = { "ADC1", "ADC2", "ADC3", "ADC4" };
static const char *const mic_mode_texts[] = {
	"ACCMODE", "DCCMODE", "DMIC", "DCCECMDIFFMODE", "DCCECMSINGLEMODE"
};
static const char *const preamp_texts[] = { "OPEN", "IN_ADC1", "IN_ADC2", "IN_ADC3" };
static const char *const adc_sel_texts[] = { "idle", "AIN", "Preamp" };
static const char *const mic_pwr_texts[] = { "normal", "lowpower" };

static const char *const hp_pga_texts[] = {
	"8Db", "7Db", "6Db", "5Db", "4Db", "3Db", "2Db", "1Db", "0Db",
	"-1Db", "-2Db", "-3Db", "-4Db", "-5Db", "-6Db", "-7Db", "-8Db",
	"-9Db", "-10Db", "-11Db", "-12Db", "-13Db", "-14Db", "-15Db",
	"-16Db", "-17Db", "-18Db", "-19Db", "-20Db", "-21Db", "-22Db", "-40Db",
};

static const char *const lo_hs_pga_texts[] = {
	"8Db", "7Db", "6Db", "5Db", "4Db", "3Db", "2Db", "1Db", "0Db",
	"-1Db", "-2Db", "-3Db", "-4Db", "-5Db", "-6Db", "-7Db", "-8Db",
	"-9Db", "-10Db", "-40Db",
};

static const char *const ul_pga_texts[] = {
	"0Db", "6Db", "12Db", "18Db", "24Db", "30Db",
};

enum c4_ctl_id {
	CTL_EXT_SPK_AMP,
	CTL_SPK_AMP,
	CTL_HP_L_AMP,
	CTL_HP_R_AMP,
	CTL_VOICE_AMP,
	CTL_HP_SPK_AMP,
	CTL_ADC_1,
	CTL_ADC_2,
	CTL_MIC_SOURCE1,
	CTL_MIC_SOURCE2,
	CTL_MIC1_MODE,
	CTL_MIC2_MODE,
	CTL_MIC3_MODE,
	CTL_MIC4_MODE,
	CTL_PREAMP1,
	CTL_PREAMP2,
	CTL_ADC1_SEL,
	CTL_ADC2_SEL,
	CTL_HP_PGAL,
	CTL_HP_PGAR,
	CTL_HS_PGA,
	CTL_LO_PGAL,
	CTL_LO_PGAR,
	CTL_UL_PGA1,
	CTL_UL_PGA2,
	CTL_SIDETONE_SW,
	CTL_CLK_BUF_SW,
	CTL_RCV_SPK_SW,
	CTL_DCTRIM_SW,
	CTL_AMIC_DCC,
	CTL_UL_LR_SWAP,
	CTL_MIC_PWR_MODE,
	CTL_HP_PLUGGED,
	CTL_FAST_DL_HD,
	CTL_DEEP_DL_HD,
	CTL_I2S0DL1_HD,
	CTL_I2S0_HD,
};

static int c4_enum_info(struct snd_kcontrol *k, struct snd_ctl_elem_info *uinfo,
			const char *const *texts, unsigned int n)
{
	return snd_ctl_enum_info(uinfo, 1, n, texts);
}

static int c4_onoff_info(struct snd_kcontrol *k, struct snd_ctl_elem_info *u)
{ return c4_enum_info(k, u, on_off_texts, ARRAY_SIZE(on_off_texts)); }

static int c4_spktype_info(struct snd_kcontrol *k, struct snd_ctl_elem_info *u)
{ return c4_enum_info(k, u, spk_type_texts, ARRAY_SIZE(spk_type_texts)); }

static int c4_spkclass_info(struct snd_kcontrol *k, struct snd_ctl_elem_info *u)
{ return c4_enum_info(k, u, spk_class_texts, ARRAY_SIZE(spk_class_texts)); }

static int c4_micsrc_info(struct snd_kcontrol *k, struct snd_ctl_elem_info *u)
{ return c4_enum_info(k, u, mic_source_texts, ARRAY_SIZE(mic_source_texts)); }

static int c4_micmode_info(struct snd_kcontrol *k, struct snd_ctl_elem_info *u)
{ return c4_enum_info(k, u, mic_mode_texts, ARRAY_SIZE(mic_mode_texts)); }

static int c4_preamp_info(struct snd_kcontrol *k, struct snd_ctl_elem_info *u)
{ return c4_enum_info(k, u, preamp_texts, ARRAY_SIZE(preamp_texts)); }

static int c4_adcsel_info(struct snd_kcontrol *k, struct snd_ctl_elem_info *u)
{ return c4_enum_info(k, u, adc_sel_texts, ARRAY_SIZE(adc_sel_texts)); }

static int c4_micpwr_info(struct snd_kcontrol *k, struct snd_ctl_elem_info *u)
{ return c4_enum_info(k, u, mic_pwr_texts, ARRAY_SIZE(mic_pwr_texts)); }

static int c4_hppga_info(struct snd_kcontrol *k, struct snd_ctl_elem_info *u)
{ return c4_enum_info(k, u, hp_pga_texts, ARRAY_SIZE(hp_pga_texts)); }

static int c4_lohspga_info(struct snd_kcontrol *k, struct snd_ctl_elem_info *u)
{ return c4_enum_info(k, u, lo_hs_pga_texts, ARRAY_SIZE(lo_hs_pga_texts)); }

static int c4_ulpga_info(struct snd_kcontrol *k, struct snd_ctl_elem_info *u)
{ return c4_enum_info(k, u, ul_pga_texts, ARRAY_SIZE(ul_pga_texts)); }

static int c4_hal_enum_get(struct snd_kcontrol *k, struct snd_ctl_elem_value *u)
{
	struct snd_soc_card *card = snd_kcontrol_chip(k);
	struct c4_card_priv *p = snd_soc_card_get_drvdata(card);
	unsigned int v = 0;

	mutex_lock(&p->lock);
	switch (k->private_value) {
	case CTL_EXT_SPK_AMP:  v = p->extamp_on; break;
	case CTL_SPK_AMP:      v = p->spk_on; break;
	case CTL_HP_L_AMP:     v = p->hp_l_on; break;
	case CTL_HP_R_AMP:     v = p->hp_r_on; break;
	case CTL_VOICE_AMP:    v = p->voice_on; break;
	case CTL_HP_SPK_AMP:   v = p->hp_spk_on; break;
	case CTL_ADC_1:        v = p->adc1_on; break;
	case CTL_ADC_2:        v = p->adc2_on; break;
	case CTL_MIC_SOURCE1:  v = p->mic_source; break;
	case CTL_MIC_SOURCE2:  v = p->mic_source2; break;
	case CTL_MIC1_MODE:    v = p->mic_mode[0]; break;
	case CTL_MIC2_MODE:    v = p->mic_mode[1]; break;
	case CTL_MIC3_MODE:    v = p->mic_mode[2]; break;
	case CTL_MIC4_MODE:    v = p->mic_mode[3]; break;
	case CTL_PREAMP1:      v = p->preamp1; break;
	case CTL_PREAMP2:      v = p->preamp2; break;
	case CTL_ADC1_SEL:     v = p->adc1_sel; break;
	case CTL_ADC2_SEL:     v = p->adc2_sel; break;
	case CTL_HP_PGAL:      v = p->hp_pga_l; break;
	case CTL_HP_PGAR:      v = p->hp_pga_r; break;
	case CTL_HS_PGA:       v = p->hs_pga; break;
	case CTL_LO_PGAL:      v = p->lo_pga_l; break;
	case CTL_LO_PGAR:      v = p->lo_pga_r; break;
	case CTL_UL_PGA1:      v = p->mic_pga1; break;
	case CTL_UL_PGA2:      v = p->mic_pga2; break;
	case CTL_SIDETONE_SW:  v = p->sidetone_sw; break;
	case CTL_CLK_BUF_SW:   v = p->clk_buf_sw; break;
	case CTL_RCV_SPK_SW:   v = p->rcv_spk_sw; break;
	case CTL_DCTRIM_SW:    v = p->dctrim_sw; break;
	case CTL_AMIC_DCC:     v = p->amic_dcc; break;
	case CTL_UL_LR_SWAP:   v = p->ul_lr_swap; break;
	case CTL_MIC_PWR_MODE: v = p->mic_pwr_mode; break;
	case CTL_HP_PLUGGED:   v = p->hp_plugged; break;
	case CTL_FAST_DL_HD:   v = p->fast_dl_hd; break;
	case CTL_DEEP_DL_HD:   v = p->deep_dl_hd; break;
	case CTL_I2S0DL1_HD:   v = p->i2s0dl1_hd; break;
	case CTL_I2S0_HD:      v = p->i2s0_hd; break;
	}
	mutex_unlock(&p->lock);
	u->value.enumerated.item[0] = v;
	return 0;
}

static int c4_hal_enum_put(struct snd_kcontrol *k, struct snd_ctl_elem_value *u)
{
	struct snd_soc_card *card = snd_kcontrol_chip(k);
	struct c4_card_priv *p = snd_soc_card_get_drvdata(card);
	unsigned int v = u->value.enumerated.item[0];
	bool changed = false, do_out = false, do_in = false;
	const char *vol_ctl = NULL;
	long vol_l = 0, vol_r = 0;

	mutex_lock(&p->lock);
	switch (k->private_value) {
	case CTL_EXT_SPK_AMP:
		changed = p->extamp_on != !!v;
		WRITE_ONCE(p->extamp_on, !!v);
		do_out = changed;
		break;
	case CTL_SPK_AMP:
		changed = p->spk_on != !!v;
		p->spk_on = !!v;
		do_out = changed;
		break;
	case CTL_HP_L_AMP:
		changed = p->hp_l_on != !!v;
		p->hp_l_on = !!v;
		do_out = changed;
		break;
	case CTL_HP_R_AMP:
		changed = p->hp_r_on != !!v;
		p->hp_r_on = !!v;
		do_out = changed;
		break;
	case CTL_VOICE_AMP:
		changed = p->voice_on != !!v;
		p->voice_on = !!v;
		do_out = changed;
		break;
	case CTL_HP_SPK_AMP:
		changed = p->hp_spk_on != !!v;
		p->hp_spk_on = !!v;
		do_out = changed;
		break;
	case CTL_ADC_1:
		changed = p->adc1_on != !!v;
		p->adc1_on = !!v;
		do_in = changed;
		break;
	case CTL_ADC_2:
		changed = p->adc2_on != !!v;
		p->adc2_on = !!v;
		do_in = changed;
		break;
	case CTL_MIC_SOURCE1:
		changed = p->mic_source != v;
		p->mic_source = v;
		do_in = changed;
		break;
	case CTL_MIC_SOURCE2:
		changed = p->mic_source2 != v;
		p->mic_source2 = v;
		break;
	case CTL_MIC1_MODE:
		changed = p->mic_mode[0] != v;
		p->mic_mode[0] = v;
		do_in = changed;
		break;
	case CTL_MIC2_MODE:
		changed = p->mic_mode[1] != v;
		p->mic_mode[1] = v;
		do_in = changed;
		break;
	case CTL_MIC3_MODE:
		changed = p->mic_mode[2] != v;
		p->mic_mode[2] = v;
		break;
	case CTL_MIC4_MODE:
		changed = p->mic_mode[3] != v;
		p->mic_mode[3] = v;
		break;
	case CTL_PREAMP1:
		changed = p->preamp1 != v;
		p->preamp1 = v;
		do_in = changed;
		break;
	case CTL_PREAMP2:
		changed = p->preamp2 != v;
		p->preamp2 = v;
		do_in = changed;
		break;
	case CTL_ADC1_SEL:
		changed = p->adc1_sel != v;
		p->adc1_sel = v;
		break;
	case CTL_ADC2_SEL:
		changed = p->adc2_sel != v;
		p->adc2_sel = v;
		break;
	case CTL_HP_PGAL:
		if (v >= ARRAY_SIZE(hp_pga_texts)) { mutex_unlock(&p->lock); return -EINVAL; }
		changed = p->hp_pga_l != v;
		p->hp_pga_l = v;
		if (changed) {
			vol_ctl = "Headphone Volume";
			vol_l = c4_dl_pga_to_hw(p->hp_pga_l);
			vol_r = c4_dl_pga_to_hw(p->hp_pga_r);
		}
		break;
	case CTL_HP_PGAR:
		if (v >= ARRAY_SIZE(hp_pga_texts)) { mutex_unlock(&p->lock); return -EINVAL; }
		changed = p->hp_pga_r != v;
		p->hp_pga_r = v;
		if (changed) {
			vol_ctl = "Headphone Volume";
			vol_l = c4_dl_pga_to_hw(p->hp_pga_l);
			vol_r = c4_dl_pga_to_hw(p->hp_pga_r);
		}
		break;
	case CTL_HS_PGA:
		if (v >= ARRAY_SIZE(lo_hs_pga_texts)) { mutex_unlock(&p->lock); return -EINVAL; }
		changed = p->hs_pga != v;
		p->hs_pga = v;
		if (changed) {
			vol_ctl = "Handset Volume";
			vol_l = c4_dl_pga_to_hw(p->hs_pga);
			vol_r = vol_l;
		}
		break;
	case CTL_LO_PGAL:
		if (v >= ARRAY_SIZE(lo_hs_pga_texts)) { mutex_unlock(&p->lock); return -EINVAL; }
		changed = p->lo_pga_l != v;
		p->lo_pga_l = v;
		if (changed) {
			vol_ctl = "Lineout Volume";
			vol_l = c4_dl_pga_to_hw(p->lo_pga_l);
			vol_r = c4_dl_pga_to_hw(p->lo_pga_r);
		}
		break;
	case CTL_LO_PGAR:
		if (v >= ARRAY_SIZE(lo_hs_pga_texts)) { mutex_unlock(&p->lock); return -EINVAL; }
		changed = p->lo_pga_r != v;
		p->lo_pga_r = v;
		if (changed) {
			vol_ctl = "Lineout Volume";
			vol_l = c4_dl_pga_to_hw(p->lo_pga_l);
			vol_r = c4_dl_pga_to_hw(p->lo_pga_r);
		}
		break;
	case CTL_UL_PGA1:
		if (v >= ARRAY_SIZE(ul_pga_texts)) { mutex_unlock(&p->lock); return -EINVAL; }
		changed = p->mic_pga1 != v;
		p->mic_pga1 = v;
		if (changed) {
			vol_ctl = "Mic Volume";
			vol_l = min_t(long, p->mic_pga1, 4L);
			vol_r = min_t(long, p->mic_pga2, 4L);
		}
		break;
	case CTL_UL_PGA2:
		if (v >= ARRAY_SIZE(ul_pga_texts)) { mutex_unlock(&p->lock); return -EINVAL; }
		changed = p->mic_pga2 != v;
		p->mic_pga2 = v;
		if (changed) {
			vol_ctl = "Mic Volume";
			vol_l = min_t(long, p->mic_pga1, 4L);
			vol_r = min_t(long, p->mic_pga2, 4L);
		}
		break;
	case CTL_SIDETONE_SW:  changed = p->sidetone_sw != !!v; p->sidetone_sw = !!v; break;
	case CTL_CLK_BUF_SW:   changed = p->clk_buf_sw != !!v; p->clk_buf_sw = !!v; break;
	case CTL_RCV_SPK_SW:   changed = p->rcv_spk_sw != !!v; p->rcv_spk_sw = !!v; break;
	case CTL_DCTRIM_SW:    changed = p->dctrim_sw != !!v; p->dctrim_sw = !!v; break;
	case CTL_AMIC_DCC:     changed = p->amic_dcc != !!v; p->amic_dcc = !!v; break;
	case CTL_UL_LR_SWAP:   changed = p->ul_lr_swap != !!v; p->ul_lr_swap = !!v; break;
	case CTL_MIC_PWR_MODE: changed = p->mic_pwr_mode != !!v; p->mic_pwr_mode = !!v; break;
	case CTL_HP_PLUGGED:   changed = p->hp_plugged != !!v; p->hp_plugged = !!v; break;
	case CTL_FAST_DL_HD:   changed = p->fast_dl_hd != !!v; p->fast_dl_hd = !!v; break;
	case CTL_DEEP_DL_HD:   changed = p->deep_dl_hd != !!v; p->deep_dl_hd = !!v; break;
	case CTL_I2S0DL1_HD:   changed = p->i2s0dl1_hd != !!v; p->i2s0dl1_hd = !!v; break;
	case CTL_I2S0_HD:      changed = p->i2s0_hd != !!v; p->i2s0_hd = !!v; break;
	}
	mutex_unlock(&p->lock);

	/* Apply DAPM / hardware changes outside p->lock to prevent callback deadlock */
	if (do_out)
		c4_apply_outputs(p);
	if (do_in)
		c4_apply_inputs(p);
	if (vol_ctl)
		c4_set_vol(card, vol_ctl, vol_l, vol_r);

	return changed ? 1 : 0;
}

static int c4_spktype_get(struct snd_kcontrol *k, struct snd_ctl_elem_value *u)
{
	u->value.enumerated.item[0] = 0; /* MTK_SPK_NOT_SMARTPA */
	return 0;
}

static int c4_spkclass_get(struct snd_kcontrol *k, struct snd_ctl_elem_value *u)
{
	u->value.enumerated.item[0] = 0;
	return 0;
}

static int c4_spkclass_put(struct snd_kcontrol *k, struct snd_ctl_elem_value *u)
{
	return 0;
}

static int c4_int_info(struct snd_kcontrol *k, struct snd_ctl_elem_info *u)
{
	u->type = SNDRV_CTL_ELEM_TYPE_INTEGER;
	u->count = 1;
	u->value.integer.min = 0;
	u->value.integer.max = 0x100000;
	return 0;
}

static int c4_int_get(struct snd_kcontrol *k, struct snd_ctl_elem_value *u)
{
	struct c4_card_priv *p = snd_soc_card_get_drvdata(snd_kcontrol_chip(k));
	long v = 0;

	mutex_lock(&p->lock);
	switch (k->private_value) {
	case 0: v = p->dac_rate; break;
	case 1: v = p->adc_rate; break;
	case 2: v = p->sidetone_gain; break;
	case 3: v = p->sidetone_pos_db; break;
	case 4: v = p->hp_imp_set; break;
	}
	mutex_unlock(&p->lock);
	u->value.integer.value[0] = v;
	return 0;
}

static int c4_int_put(struct snd_kcontrol *k, struct snd_ctl_elem_value *u)
{
	struct c4_card_priv *p = snd_soc_card_get_drvdata(snd_kcontrol_chip(k));
	long v = u->value.integer.value[0];
	bool changed = false;

	if (v < 0 || v > 0x100000)
		return -EINVAL;
	mutex_lock(&p->lock);
	switch (k->private_value) {
	case 0: changed = p->dac_rate != (unsigned int)v; p->dac_rate = v; break;
	case 1: changed = p->adc_rate != (unsigned int)v; p->adc_rate = v; break;
	case 2: changed = p->sidetone_gain != v; p->sidetone_gain = v; break;
	case 3: changed = p->sidetone_pos_db != v; p->sidetone_pos_db = v; break;
	case 4: changed = p->hp_imp_set != (unsigned int)v; p->hp_imp_set = v; break;
	}
	mutex_unlock(&p->lock);
	return changed ? 1 : 0;
}

#define C4_HAL_ENUM(xname, xinfo, xid) { \
	.iface = SNDRV_CTL_ELEM_IFACE_MIXER, \
	.name = xname, \
	.access = SNDRV_CTL_ELEM_ACCESS_READWRITE, \
	.info = xinfo, \
	.get = c4_hal_enum_get, \
	.put = c4_hal_enum_put, \
	.private_value = xid, \
}

#define C4_HAL_INT(xname, xid) { \
	.iface = SNDRV_CTL_ELEM_IFACE_MIXER, \
	.name = xname, \
	.access = SNDRV_CTL_ELEM_ACCESS_READWRITE, \
	.info = c4_int_info, \
	.get = c4_int_get, \
	.put = c4_int_put, \
	.private_value = xid, \
}

static const struct snd_kcontrol_new c4_card_controls[] = {
	SOC_DAPM_PIN_SWITCH("Ext Speaker"),
	SOC_DAPM_PIN_SWITCH("Headphone"),
	SOC_DAPM_PIN_SWITCH("Earpiece"),
	SOC_DAPM_PIN_SWITCH("Main Mic"),
	SOC_DAPM_PIN_SWITCH("Headset Mic"),
	SOC_DAPM_PIN_SWITCH("Back Mic"),

	C4_HAL_ENUM("Ext_Speaker_Amp_Switch", c4_onoff_info, CTL_EXT_SPK_AMP),
	C4_HAL_ENUM("Speaker_Amp_Switch", c4_onoff_info, CTL_SPK_AMP),
	C4_HAL_ENUM("Audio_Amp_L_Switch", c4_onoff_info, CTL_HP_L_AMP),
	C4_HAL_ENUM("Audio_Amp_R_Switch", c4_onoff_info, CTL_HP_R_AMP),
	C4_HAL_ENUM("Voice_Amp_Switch", c4_onoff_info, CTL_VOICE_AMP),
	C4_HAL_ENUM("Headset_Speaker_Amp_Switch", c4_onoff_info, CTL_HP_SPK_AMP),

	/* Stock MT6357 hardware PGA gain controls bridged to upstream mt6357 */
	C4_HAL_ENUM("Headset_PGAL_GAIN", c4_hppga_info, CTL_HP_PGAL),
	C4_HAL_ENUM("Headset_PGAR_GAIN", c4_hppga_info, CTL_HP_PGAR),
	C4_HAL_ENUM("Handset_PGA_GAIN", c4_lohspga_info, CTL_HS_PGA),
	C4_HAL_ENUM("Lineout_PGAL_GAIN", c4_lohspga_info, CTL_LO_PGAL),
	C4_HAL_ENUM("Lineout_PGAR_GAIN", c4_lohspga_info, CTL_LO_PGAR),
	C4_HAL_ENUM("Audio_PGA1_Setting", c4_ulpga_info, CTL_UL_PGA1),
	C4_HAL_ENUM("Audio_PGA2_Setting", c4_ulpga_info, CTL_UL_PGA2),

	C4_HAL_ENUM("Audio_ADC_1_Switch", c4_onoff_info, CTL_ADC_1),
	C4_HAL_ENUM("Audio_ADC_2_Switch", c4_onoff_info, CTL_ADC_2),
	C4_HAL_ENUM("Audio_ADC_1_Sel", c4_adcsel_info, CTL_ADC1_SEL),
	C4_HAL_ENUM("Audio_ADC_2_Sel", c4_adcsel_info, CTL_ADC2_SEL),
	C4_HAL_ENUM("Audio_MicSource1_Setting", c4_micsrc_info, CTL_MIC_SOURCE1),
	C4_HAL_ENUM("Audio_MicSource2_Setting", c4_micsrc_info, CTL_MIC_SOURCE2),
	C4_HAL_ENUM("Audio_MIC1_Mode_Select", c4_micmode_info, CTL_MIC1_MODE),
	C4_HAL_ENUM("Audio_MIC2_Mode_Select", c4_micmode_info, CTL_MIC2_MODE),
	C4_HAL_ENUM("Audio_MIC3_Mode_Select", c4_micmode_info, CTL_MIC3_MODE),
	C4_HAL_ENUM("Audio_MIC4_Mode_Select", c4_micmode_info, CTL_MIC4_MODE),
	C4_HAL_ENUM("Audio_Preamp1_Switch", c4_preamp_info, CTL_PREAMP1),
	C4_HAL_ENUM("Audio_Preamp2_Switch", c4_preamp_info, CTL_PREAMP2),

	C4_HAL_ENUM("Audio_Sidetone_Switch", c4_onoff_info, CTL_SIDETONE_SW),
	C4_HAL_ENUM("AUD_CLK_BUF_Switch", c4_onoff_info, CTL_CLK_BUF_SW),
	C4_HAL_ENUM("Receiver_Speaker_Switch", c4_onoff_info, CTL_RCV_SPK_SW),
	C4_HAL_ENUM("Dctrim_Control_Switch", c4_onoff_info, CTL_DCTRIM_SW),
	C4_HAL_ENUM("Audio_AMIC_DCC_Setting", c4_onoff_info, CTL_AMIC_DCC),
	C4_HAL_ENUM("Audio_UL_LR_Swap", c4_onoff_info, CTL_UL_LR_SWAP),
	C4_HAL_ENUM("Audio_Mic_Power_Mode", c4_micpwr_info, CTL_MIC_PWR_MODE),
	C4_HAL_ENUM("Headphone Plugged In", c4_onoff_info, CTL_HP_PLUGGED),
	C4_HAL_ENUM("fast_dl_hd_Switch", c4_onoff_info, CTL_FAST_DL_HD),
	C4_HAL_ENUM("deep_buffer_dl_hd_Switch", c4_onoff_info, CTL_DEEP_DL_HD),
	C4_HAL_ENUM("Audio_I2S0dl1_hd_Switch", c4_onoff_info, CTL_I2S0DL1_HD),
	C4_HAL_ENUM("Audio_i2s0_hd_Switch", c4_onoff_info, CTL_I2S0_HD),

	{
		.iface = SNDRV_CTL_ELEM_IFACE_MIXER,
		.name = "MTK_SPK_TYPE_GET",
		.access = SNDRV_CTL_ELEM_ACCESS_READ,
		.info = c4_spktype_info,
		.get = c4_spktype_get,
	},
	{
		.iface = SNDRV_CTL_ELEM_IFACE_MIXER,
		.name = "Audio_Speaker_class_Switch",
		.access = SNDRV_CTL_ELEM_ACCESS_READWRITE,
		.info = c4_spkclass_info,
		.get = c4_spkclass_get,
		.put = c4_spkclass_put,
	},
	C4_HAL_INT("Codec_DAC_SampleRate", 0),
	C4_HAL_INT("Codec_ADC_SampleRate", 1),
	C4_HAL_INT("Sidetone_Gain", 2),
	C4_HAL_INT("Sidetone_Positive_Gain_dB", 3),
	C4_HAL_INT("Audio HP ImpeDance Setting", 4),
};

static const struct snd_soc_dapm_widget c4_card_widgets[] = {
	SND_SOC_DAPM_SPK("Ext Speaker", c4_extspk_dapm_event),
	SND_SOC_DAPM_HP("Headphone", NULL),
	SND_SOC_DAPM_SPK("Earpiece", NULL),
	SND_SOC_DAPM_MIC("Main Mic", NULL),
	SND_SOC_DAPM_MIC("Headset Mic", NULL),
	SND_SOC_DAPM_MIC("Back Mic", NULL),
};

static const struct snd_soc_dapm_route c4_card_routes[] = {
	{"Ext Speaker", NULL, "Line out"},
	{"Headphone", NULL, "Headphones"},
	{"Earpiece", NULL, "Hansdet"},
	{"AIN0", NULL, "Main Mic"},
	{"AIN1", NULL, "Headset Mic"},
	{"AIN2", NULL, "Back Mic"},
};

static int c4_card_late_probe(struct snd_soc_card *card)
{
	struct c4_card_priv *p = snd_soc_card_get_drvdata(card);

	/* Nominal 0 dB playback (idx 8 -> hw 10) and +12 dB mic PGA defaults */
	down_read(&card->snd_card->controls_rwsem);
	c4_set_vol(card, "Lineout Volume",
		   c4_dl_pga_to_hw(p->lo_pga_l), c4_dl_pga_to_hw(p->lo_pga_r));
	c4_set_vol(card, "Headphone Volume",
		   c4_dl_pga_to_hw(p->hp_pga_l), c4_dl_pga_to_hw(p->hp_pga_r));
	c4_set_vol(card, "Handset Volume",
		   c4_dl_pga_to_hw(p->hs_pga), c4_dl_pga_to_hw(p->hs_pga));
	c4_set_vol(card, "Mic Volume",
		   min_t(long, p->mic_pga1, 4L), min_t(long, p->mic_pga2, 4L));
	up_read(&card->snd_card->controls_rwsem);

	snd_soc_dapm_disable_pin(&card->dapm, "Ext Speaker");
	snd_soc_dapm_disable_pin(&card->dapm, "Headphone");
	snd_soc_dapm_disable_pin(&card->dapm, "Earpiece");
	snd_soc_dapm_disable_pin(&card->dapm, "Main Mic");
	snd_soc_dapm_disable_pin(&card->dapm, "Headset Mic");
	snd_soc_dapm_disable_pin(&card->dapm, "Back Mic");
	snd_soc_dapm_sync(&card->dapm);
	return 0;
}

static void c4_make_links(struct c4_card_priv *p)
{
	size_t i, out = 0;

	p->card.name = C4_CARD_NAME;
	p->card.owner = THIS_MODULE;
	p->card.dai_link = p->links;
	p->card.controls = c4_card_controls;
	p->card.num_controls = ARRAY_SIZE(c4_card_controls);
	p->card.dapm_widgets = c4_card_widgets;
	p->card.num_dapm_widgets = ARRAY_SIZE(c4_card_widgets);
	p->card.dapm_routes = c4_card_routes;
	p->card.num_dapm_routes = ARRAY_SIZE(c4_card_routes);
	p->card.late_probe = c4_card_late_probe;

	p->codec.of_node = p->pmic;
	p->codec.dai_name = C4_CODEC_DAI;

	for (i = 0; i < ARRAY_SIZE(c4_live_links); i++) {
		struct snd_soc_dai_link *l;

		if (c4_live_links[i].direction == C4_BTCVSD && !p->btcvsd)
			continue;

		l = &p->links[out];
		l->name = c4_live_links[i].stream;
		l->stream_name = c4_live_links[i].stream;
		l->id = c4_live_links[i].pcm;
		l->num_cpus = 1;
		l->num_platforms = 1;
		l->num_codecs = 1;

		if (c4_live_links[i].direction == C4_BTCVSD) {
			p->cpu[out].of_node = p->afe;
			p->cpu[out].dai_name = c4_live_links[i].cpu;
			p->platform[out].of_node = p->btcvsd;
			l->cpus = &p->cpu[out];
			l->codecs = &snd_soc_dummy_dlc;
			l->platforms = &p->platform[out];
		} else if (c4_live_links[i].direction == C4_BE) {
			p->cpu[out].of_node = p->afe;
			p->cpu[out].dai_name = c4_live_links[i].cpu;
			p->platform[out].of_node = p->afe;
			l->cpus = &p->cpu[out];
			l->platforms = &p->platform[out];
			l->codecs = &p->codec;
			l->no_pcm = 1;
			l->ignore_suspend = 1;
			l->ops = &c4_adda_card_ops;
		} else if (c4_live_links[i].direction == C4_LOOP) {
			p->cpu[out].of_node = p->afe;
			p->cpu[out].dai_name = c4_live_links[i].cpu;
			l->cpus = &p->cpu[out];
			l->platforms = &snd_soc_dummy_dlc;
			l->codecs = &snd_soc_dummy_dlc;
			l->dynamic = 1;
			l->trigger[0] = SND_SOC_DPCM_TRIGGER_PRE;
			l->trigger[1] = SND_SOC_DPCM_TRIGGER_PRE;
			l->dpcm_merged_rate = 1;
			l->playback_only = 1;
		} else {
			p->cpu[out].of_node = p->afe;
			p->cpu[out].dai_name = c4_live_links[i].cpu;
			p->platform[out].of_node = p->afe;
			l->cpus = &p->cpu[out];
			l->platforms = &p->platform[out];
			l->codecs = &snd_soc_dummy_dlc;
			l->dynamic = 1;
			l->trigger[0] = SND_SOC_DPCM_TRIGGER_PRE;
			l->trigger[1] = SND_SOC_DPCM_TRIGGER_PRE;
			l->dpcm_merged_rate = 1;
			l->playback_only = c4_live_links[i].direction == C4_DL;
			l->capture_only = c4_live_links[i].direction == C4_UL;
		}
		out++;
	}
	p->card.num_links = out;
}

static void c4_put_nodes(void *data)
{
	struct c4_card_priv *p = data;

	of_node_put(p->afe);
	of_node_put(p->pmic);
	of_node_put(p->btcvsd);
}

static int c4_card_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct device_node *n = dev->of_node;
	struct c4_card_priv *p;
	int i, ret;

	if (!c4_node(n, C4_CARD_NODE, C4_CARD_COMPAT))
		return -ENODEV;

	p = devm_kzalloc(dev, sizeof(*p), GFP_KERNEL);
	if (!p)
		return -ENOMEM;

	mutex_init(&p->lock);
	mutex_init(&p->apply_lock);
	mutex_init(&p->extamp_lock);
	p->dac_rate = 48000;
	p->adc_rate = 48000;
	p->mic_mode[0] = 1; /* DCCMODE default (Main Mic) */
	p->mic_mode[1] = 0; /* ACCMODE default (Headset Mic, accdet-mic-mode=1) */
	p->mic_mode[2] = 1;
	p->mic_mode[3] = 1;
	p->hp_pga_l = 0;    /* +8 dB hardware max (matches MTK HAL default) */
	p->hp_pga_r = 0;
	p->hs_pga = 0;
	p->lo_pga_l = 0;
	p->lo_pga_r = 0;
	p->mic_pga1 = 2;    /* +12 dB */
	p->mic_pga2 = 2;

	p->afe = of_parse_phandle(n, "mediatek,platform", 0);
	p->pmic = of_parse_phandle(n, "audio-codec", 0);
	p->btcvsd = of_find_node_by_path(C4_BTCVSD_NODE);
	if (p->btcvsd && (!of_device_is_available(p->btcvsd) ||
			  !of_device_is_compatible(p->btcvsd, "mediatek,mtk-btcvsd-snd"))) {
		of_node_put(p->btcvsd);
		p->btcvsd = NULL;
	}
	ret = devm_add_action_or_reset(dev, c4_put_nodes, p);
	if (ret)
		return ret;

	if (!c4_node(p->afe, C4_AFE_NODE, C4_AFE_COMPAT) ||
	    !c4_node(p->pmic, C4_CODEC_NODE, "mediatek,mt6357-sound"))
		return -ENODEV;

	p->extamp_gpio = devm_gpiod_get_optional(dev, "extamp", GPIOD_OUT_LOW);
	if (IS_ERR(p->extamp_gpio))
		return dev_err_probe(dev, PTR_ERR(p->extamp_gpio),
				     "failed to get extamp gpio\n");

	p->pinctrl = devm_pinctrl_get(dev);
	if (!IS_ERR(p->pinctrl)) {
		for (i = 0; i < PIN_MTKAIF_COUNT; i++) {
			struct pinctrl_state *st =
				pinctrl_lookup_state(p->pinctrl, c4_mtkaif_names[i]);
			p->mtkaif_pins[i] = IS_ERR(st) ? NULL : st;
		}
		for (i = 0; i < PIN_COUNT; i++) {
			struct pinctrl_state *st =
				pinctrl_lookup_state(p->pinctrl, c4_pin_names[i]);
			p->pins[i] = IS_ERR(st) ? NULL : st;
		}
		mutex_lock(&p->lock);
		c4_update_mtkaif_pins_locked(p);
		mutex_unlock(&p->lock);
		if (!p->extamp_gpio)
			c4_select_pin(p, PIN_EXTAMP_LOW);
	} else {
		p->pinctrl = NULL;
	}

	c4_make_links(p);
	p->card.dev = dev;
	snd_soc_card_set_drvdata(&p->card, p);

	return devm_snd_soc_register_card(dev, &p->card);
}

static const struct of_device_id c4_card_match[] = {
	{ .compatible = C4_CARD_COMPAT },
	{ }
};
MODULE_DEVICE_TABLE(of, c4_card_match);

static struct platform_driver c4_card_driver = {
	.probe = c4_card_probe,
	.driver = {
		.name = "c4-mt6357-card",
		.of_match_table = c4_card_match,
	},
};
module_platform_driver(c4_card_driver);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("KeenPlus C4 MT6765+MT6357 Complete Sound Card and HAL Compat Driver");
