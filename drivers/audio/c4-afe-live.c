// SPDX-License-Identifier: GPL-2.0
/*
 * KeenPlus C4 (MT6765) ALSA SoC AFE Platform, ADDA, FM_I2S & MRGRX Driver for Linux 6.18.
 * Reuses upstream mtk-afe-{fe-dai,platform-driver}.c and verified MT6765 AFE
 * register/clock/IRQ tables with balanced ASoC runtime PM, IRQ handling,
 * ADDA playback/capture, and Connsys FM_I2S / MRGRX hardware routing.
 */
#include <linux/clk.h>
#include <linux/dma-mapping.h>
#include <linux/interrupt.h>
#include <linux/mfd/syscon.h>
#include <linux/module.h>
#include <linux/of_address.h>
#include <linux/platform_device.h>
#include <linux/pm_runtime.h>
#include <linux/regmap.h>
#include <sound/control.h>
#include <sound/pcm_params.h>
#include <sound/soc.h>

#include "common/mtk-afe-fe-dai.h"
#include "common/mtk-afe-platform-driver.h"
#include "mt6765/mt6765-afe-common.h"
#include "mt6765/mt6765-reg.h"
#include "links.h"
#include "nodes.h"
#include "reference-data.h"

#define C4_PCM_RATES (SNDRV_PCM_RATE_8000_48000 | SNDRV_PCM_RATE_88200 | \
		      SNDRV_PCM_RATE_96000 | SNDRV_PCM_RATE_176400 | \
		      SNDRV_PCM_RATE_192000)

#define C4_PCM_FORMATS (SNDRV_PCM_FMTBIT_S16_LE | SNDRV_PCM_FMTBIT_S24_LE | \
			SNDRV_PCM_FMTBIT_S32_LE)

/* Verified MT6765 Connsys I2S, Merge & UL IIR registers (from C4 4.19.191 / MT8183) */
#define AFE_MRGIF_CON			0x003c
#define AFE_ADDA_IIR_COEF_02_01		0x0290
#define AFE_ADDA_IIR_COEF_04_03		0x0294
#define AFE_ADDA_IIR_COEF_06_05		0x0298
#define AFE_ADDA_IIR_COEF_08_07		0x029c
#define AFE_ADDA_IIR_COEF_10_09		0x02a0
#define AFE_CONNSYS_I2S_CON		0x0c78
#define I_MRG_I2S_CH1			15
#define I_MRG_I2S_CH2			16
#define I_CONNSYS_I2S_CH1		26
#define I_CONNSYS_I2S_CH2		27

/*
 * Enable bus/infra clocks BEFORE AUDSYS (0x11220000 AUDIO_TOP_CON0) gates so
 * writes to AUDIO_TOP_CON0 are never dropped by a gated AXI bus; reverse on suspend.
 */
static const unsigned int c4_clk_order[MT6765_CLK_NUM] = {
	MT6765_CLK_INFRA_AUDIO,
	MT6765_CLK_INFRA_AUDIO_26M,
	MT6765_CLK_AUD_AFE,
	MT6765_CLK_AUD_DAC,
	MT6765_CLK_AUD_DAC_PREDIS,
	MT6765_CLK_AUD_ADC,
	MT6765_CLK_AUD_22M,
	MT6765_CLK_AUD_APLL_TUNER,
	MT6765_CLK_AUD_TML,
};

enum {
	C4_DAI_FM_I2S = MT6765_DAI_NUM,
	C4_DAI_MRGRX,
	C4_DAI_BTCVSD,
	C4_DAI_TOTAL,
};

struct c4_afe {
	struct mtk_base_afe afe;
	struct mtk_base_afe_memif memif[MT6765_MEMIF_NUM];
	struct mtk_base_afe_irq irqs[MT6765_IRQ_NUM];
	struct snd_soc_dai_driver dais[C4_DAI_TOTAL];
	struct snd_soc_dai_ops fe_ops;
	struct clk *clock[MT6765_CLK_NUM];
	int irq;
	unsigned int fm_i2s_vol;
	unsigned int mrgrx_vol;
	unsigned int irq_cnt[4];
};

static unsigned int c4_adda_dl_rate_idx(unsigned int rate)
{
	switch (rate) {
	case 8000:   return 0;
	case 11025:  return 1;
	case 12000:  return 2;
	case 16000:  return 3;
	case 22050:  return 4;
	case 24000:  return 5;
	case 32000:  return 6;
	case 44100:  return 7;
	case 48000:  return 8;
	case 96000:  return 9;
	case 192000: return 10;
	default:     return 8;
	}
}

static unsigned int c4_adda_ul_rate_idx(unsigned int rate)
{
	switch (rate) {
	case 8000:   return 0;
	case 16000:  return 1;
	case 32000:  return 2;
	case 48000:  return 3;
	case 96000:  return 4;
	case 192000: return 5;
	default:     return 3;
	}
}

static int c4_rate_transform(struct device *dev, unsigned int rate)
{
	switch (rate) {
	case 8000:   return 0;
	case 11025:  return 1;
	case 12000:  return 2;
	case 16000:  return 4;
	case 22050:  return 5;
	case 24000:  return 6;
	case 32000:  return 8;
	case 44100:  return 9;
	case 48000:  return 10;
	case 88200:  return 11;
	case 96000:  return 12;
	case 176400: return 13;
	case 192000: return 14;
	default:
		dev_warn(dev, "unsupported rate %u\n", rate);
		return -EINVAL;
	}
}

static int c4_fs(struct snd_pcm_substream *substream, unsigned int rate)
{
	struct snd_soc_pcm_runtime *rtd = snd_soc_substream_to_rtd(substream);
	struct snd_soc_component *comp = snd_soc_rtdcom_lookup(rtd, AFE_PCM_NAME);
	struct mtk_base_afe *afe = snd_soc_component_get_drvdata(comp);

	return c4_rate_transform(afe->dev, rate);
}

/*
 * ASoC core (soc-pcm.c) holds runtime PM on every component's dev from
 * soc_pcm_open() through soc_pcm_clean(), so FE/BE DAI callbacks do not
 * duplicate pm_runtime_get/put (avoiding usage count underflow on DPCM close).
 */
static int c4_fe_startup(struct snd_pcm_substream *substream,
			 struct snd_soc_dai *dai)
{
	return mtk_afe_fe_startup(substream, dai);
}

static void c4_fe_shutdown(struct snd_pcm_substream *substream,
			   struct snd_soc_dai *dai)
{
	struct snd_soc_pcm_runtime *rtd = snd_soc_substream_to_rtd(substream);
	struct mtk_base_afe *afe = snd_soc_dai_get_drvdata(dai);
	int memif_num = snd_soc_rtd_to_cpu(rtd, 0)->id;

	mtk_afe_fe_shutdown(substream, dai);
	if (memif_num >= 0 && memif_num < afe->memif_size)
		afe->memif[memif_num].substream = NULL;
}

static void c4_adda_shutdown(struct snd_pcm_substream *substream,
			     struct snd_soc_dai *dai)
{
	struct mtk_base_afe *afe = snd_soc_dai_get_drvdata(dai);

	if (substream->stream == SNDRV_PCM_STREAM_CAPTURE)
		regmap_write(afe->regmap, AFE_AUD_PAD_TOP_CFG, 0x30);
}

static int c4_adda_hw_params(struct snd_pcm_substream *substream,
			     struct snd_pcm_hw_params *params,
			     struct snd_soc_dai *dai)
{
	struct mtk_base_afe *afe = snd_soc_dai_get_drvdata(dai);
	unsigned int rate = params_rate(params);
	int gen_idx;

	regmap_write(afe->regmap, AFE_ADDA_MTKAIF_CFG0, 0x0);

	if (substream->stream == SNDRV_PCM_STREAM_PLAYBACK) {
		unsigned int rate_idx = c4_adda_dl_rate_idx(rate);
		unsigned int up_mode;
		unsigned int con0;

		if (rate == 192000)
			up_mode = (0x01 << DL_2_OUTPUT_SEL_CTL_SFT) | BIT(14);
		else if (rate == 96000)
			up_mode = (0x02 << DL_2_OUTPUT_SEL_CTL_SFT) | BIT(14);
		else
			up_mode = (0x03 << DL_2_OUTPUT_SEL_CTL_SFT);

		con0 = (rate_idx << DL_2_INPUT_MODE_CTL_SFT) |
		       up_mode |
		       (0x03 << DL_2_MUTE_CH1_OFF_SFT) |
		       (0x01 << DL_2_GAIN_MODE_CTL_SFT);

		gen_idx = c4_rate_transform(afe->dev, rate);
		if (gen_idx < 0)
			return gen_idx;

		if (rate_idx == 0 || rate_idx == 3)
			con0 |= BIT(DL_2_VOICE_MODE_SFT);

		regmap_write(afe->regmap, AFE_ADDA_PREDIS_CON0, 0);
		regmap_write(afe->regmap, AFE_ADDA_PREDIS_CON1, 0);
		regmap_update_bits(afe->regmap, AFE_ADDA_DL_SRC2_CON0,
				   (u32)~BIT(DL_2_SRC_ON_TMP_CTL_PRE_SFT), con0);
		regmap_write(afe->regmap, AFE_ADDA_DL_SRC2_CON1, 0xffff0000);
		regmap_update_bits(afe->regmap, AFE_ADDA_DL_SDM_DCCOMP_CON,
				   AUD_SDM_LEVEL_MASK, 0x1d);
		regmap_update_bits(afe->regmap, AFE_I2S_CON1, (u32)~BIT(0),
				   ((unsigned int)gen_idx << 8) | BIT(3) | BIT(1));
	} else {
		unsigned int ul_rate = c4_adda_ul_rate_idx(rate);
		unsigned int ul_con0 = (ul_rate << 17) | BIT(10);

		regmap_write(afe->regmap, AFE_AUD_PAD_TOP_CFG, 0x31);
		regmap_update_bits(afe->regmap, AFE_ADDA_TOP_CON0, BIT(0), 0);
		/* 35Hz @ 48k IIR high-pass coefficients (avoid zero-coef silence) */
		regmap_write(afe->regmap, AFE_ADDA_IIR_COEF_02_01, 0x00000000);
		regmap_write(afe->regmap, AFE_ADDA_IIR_COEF_04_03, 0x00003fb8);
		regmap_write(afe->regmap, AFE_ADDA_IIR_COEF_06_05, 0x3fb80000);
		regmap_write(afe->regmap, AFE_ADDA_IIR_COEF_08_07, 0x3fb80000);
		regmap_write(afe->regmap, AFE_ADDA_IIR_COEF_10_09, 0x0000c048);
		regmap_update_bits(afe->regmap, AFE_ADDA_UL_SRC_CON0,
				   (u32)~BIT(UL_SRC_ON_TMP_CTL_SFT), ul_con0);
		regmap_update_bits(afe->regmap, AFE_ADDA_MTKAIF_RX_CFG0, BIT(0), 0);
	}

	return 0;
}

static const struct snd_soc_dai_ops c4_adda_ops = {
	.shutdown = c4_adda_shutdown,
	.hw_params = c4_adda_hw_params,
};

/* Hardware Connsys FM_I2S loopback DAI (MT6631 -> AFE_CONNSYS_I2S_CON -> ADDA) */
static int c4_fm_i2s_hw_params(struct snd_pcm_substream *substream,
			       struct snd_pcm_hw_params *params,
			       struct snd_soc_dai *dai)
{
	struct mtk_base_afe *afe = snd_soc_dai_get_drvdata(dai);
	int gen_idx = c4_rate_transform(afe->dev, params_rate(params));
	u32 con;

	if (gen_idx < 0)
		gen_idx = 8; /* 32 kHz FM default */

	/* Slave mode (bit 2), I2S format (bit 3), 16/32-bit wlen, rate in [31:28] */
	con = (((u32)gen_idx & 0xfU) << 28) | BIT(7) | BIT(3) | BIT(2);
	if (params_width(params) > 16)
		con |= BIT(1);
	regmap_update_bits(afe->regmap, AFE_CONNSYS_I2S_CON, (u32)~BIT(0), con);
	return 0;
}

static int c4_fm_i2s_trigger(struct snd_pcm_substream *substream, int cmd,
			     struct snd_soc_dai *dai)
{
	struct mtk_base_afe *afe = snd_soc_dai_get_drvdata(dai);

	switch (cmd) {
	case SNDRV_PCM_TRIGGER_START:
	case SNDRV_PCM_TRIGGER_RESUME:
		regmap_update_bits(afe->regmap, AFE_CONN3,
				   BIT(I_CONNSYS_I2S_CH1), BIT(I_CONNSYS_I2S_CH1));
		regmap_update_bits(afe->regmap, AFE_CONN4,
				   BIT(I_CONNSYS_I2S_CH2), BIT(I_CONNSYS_I2S_CH2));
		regmap_update_bits(afe->regmap, AFE_CONNSYS_I2S_CON, BIT(0), BIT(0));
		break;
	case SNDRV_PCM_TRIGGER_STOP:
	case SNDRV_PCM_TRIGGER_SUSPEND:
		regmap_update_bits(afe->regmap, AFE_CONNSYS_I2S_CON, BIT(0), 0);
		regmap_update_bits(afe->regmap, AFE_CONN3, BIT(I_CONNSYS_I2S_CH1), 0);
		regmap_update_bits(afe->regmap, AFE_CONN4, BIT(I_CONNSYS_I2S_CH2), 0);
		break;
	default:
		return -EINVAL;
	}
	return 0;
}

static const struct snd_soc_dai_ops c4_fm_i2s_ops = {
	.hw_params = c4_fm_i2s_hw_params,
	.trigger = c4_fm_i2s_trigger,
};

/* Hardware Connsys MRGRX loopback DAI (MT6631 Merge -> AFE_MRGIF_CON -> ADDA) */
static int c4_mrgrx_hw_params(struct snd_pcm_substream *substream,
			      struct snd_pcm_hw_params *params,
			      struct snd_soc_dai *dai)
{
	struct mtk_base_afe *afe = snd_soc_dai_get_drvdata(dai);
	int gen_idx = c4_rate_transform(afe->dev, params_rate(params));
	u32 mode = (gen_idx >= 0) ? ((u32)gen_idx & 0xfU) : 8U;

	regmap_update_bits(afe->regmap, AFE_MRGIF_CON, (0xfU << 20), mode << 20);
	return 0;
}

static int c4_mrgrx_trigger(struct snd_pcm_substream *substream, int cmd,
			    struct snd_soc_dai *dai)
{
	struct mtk_base_afe *afe = snd_soc_dai_get_drvdata(dai);

	switch (cmd) {
	case SNDRV_PCM_TRIGGER_START:
	case SNDRV_PCM_TRIGGER_RESUME:
		regmap_update_bits(afe->regmap, AFE_CONN3,
				   BIT(I_MRG_I2S_CH1), BIT(I_MRG_I2S_CH1));
		regmap_update_bits(afe->regmap, AFE_CONN4,
				   BIT(I_MRG_I2S_CH2), BIT(I_MRG_I2S_CH2));
		regmap_update_bits(afe->regmap, AFE_MRGIF_CON,
				   BIT(16) | BIT(0), BIT(16) | BIT(0));
		break;
	case SNDRV_PCM_TRIGGER_STOP:
	case SNDRV_PCM_TRIGGER_SUSPEND:
		regmap_update_bits(afe->regmap, AFE_MRGIF_CON,
				   BIT(16) | BIT(0), 0);
		regmap_update_bits(afe->regmap, AFE_CONN3, BIT(I_MRG_I2S_CH1), 0);
		regmap_update_bits(afe->regmap, AFE_CONN4, BIT(I_MRG_I2S_CH2), 0);
		break;
	default:
		return -EINVAL;
	}
	return 0;
}

static const struct snd_soc_dai_ops c4_mrgrx_ops = {
	.hw_params = c4_mrgrx_hw_params,
	.trigger = c4_mrgrx_trigger,
};

/* Volume controls expected by audio.primary.mt6765.so for FM_I2S / MRGRX */
static int c4_loop_vol_info(struct snd_kcontrol *k, struct snd_ctl_elem_info *u)
{
	u->type = SNDRV_CTL_ELEM_TYPE_INTEGER;
	u->count = 1;
	u->value.integer.min = 0;
	u->value.integer.max = 0x80000;
	return 0;
}

static int c4_loop_vol_get(struct snd_kcontrol *k, struct snd_ctl_elem_value *u)
{
	struct snd_soc_component *comp = snd_soc_kcontrol_component(k);
	struct mtk_base_afe *afe = snd_soc_component_get_drvdata(comp);
	struct c4_afe *c = afe->platform_priv;

	u->value.integer.value[0] = k->private_value ? c->mrgrx_vol : c->fm_i2s_vol;
	return 0;
}

static int c4_loop_vol_put(struct snd_kcontrol *k, struct snd_ctl_elem_value *u)
{
	struct snd_soc_component *comp = snd_soc_kcontrol_component(k);
	struct mtk_base_afe *afe = snd_soc_component_get_drvdata(comp);
	struct c4_afe *c = afe->platform_priv;
	long v = u->value.integer.value[0];
	unsigned int *dst;

	if (v < 0 || v > 0x80000)
		return -EINVAL;
	dst = k->private_value ? &c->mrgrx_vol : &c->fm_i2s_vol;
	if (*dst == (unsigned int)v)
		return 0;
	*dst = (unsigned int)v;
	return 1;
}

static int c4_irq_cnt_info(struct snd_kcontrol *k, struct snd_ctl_elem_info *u)
{
	u->type = SNDRV_CTL_ELEM_TYPE_INTEGER;
	u->count = 1;
	u->value.integer.min = 0;
	u->value.integer.max = 0x3ffff;
	return 0;
}

static int c4_irq_cnt_get(struct snd_kcontrol *k, struct snd_ctl_elem_value *u)
{
	struct snd_soc_component *comp = snd_soc_kcontrol_component(k);
	struct mtk_base_afe *afe = snd_soc_component_get_drvdata(comp);
	struct c4_afe *c = afe->platform_priv;

	u->value.integer.value[0] = c->irq_cnt[k->private_value & 3];
	return 0;
}

static int c4_irq_cnt_put(struct snd_kcontrol *k, struct snd_ctl_elem_value *u)
{
	struct snd_soc_component *comp = snd_soc_kcontrol_component(k);
	struct mtk_base_afe *afe = snd_soc_component_get_drvdata(comp);
	struct c4_afe *c = afe->platform_priv;
	long v = u->value.integer.value[0];
	unsigned int idx = k->private_value & 3;

	if (v < 0 || v > 0x3ffff)
		return -EINVAL;
	if (c->irq_cnt[idx] == (unsigned int)v)
		return 0;
	c->irq_cnt[idx] = (unsigned int)v;
	return 1;
}

#define C4_IRQ_CNT_CTL(xname, xidx) { \
	.iface = SNDRV_CTL_ELEM_IFACE_MIXER, \
	.name = xname, \
	.info = c4_irq_cnt_info, \
	.get = c4_irq_cnt_get, \
	.put = c4_irq_cnt_put, \
	.private_value = xidx, \
}

static const struct snd_kcontrol_new c4_afe_controls[] = {
	{
		.iface = SNDRV_CTL_ELEM_IFACE_MIXER,
		.name = "Audio FM I2S Volume",
		.info = c4_loop_vol_info,
		.get = c4_loop_vol_get,
		.put = c4_loop_vol_put,
		.private_value = 0,
	},
	{
		.iface = SNDRV_CTL_ELEM_IFACE_MIXER,
		.name = "Audio Mrgrx Volume",
		.info = c4_loop_vol_info,
		.get = c4_loop_vol_get,
		.put = c4_loop_vol_put,
		.private_value = 1,
	},
	C4_IRQ_CNT_CTL("Audio IRQ1 CNT", 0),
	C4_IRQ_CNT_CTL("Audio IRQ2 CNT", 1),
	C4_IRQ_CNT_CTL("deep_buffer_irq_cnt", 2),
	C4_IRQ_CNT_CTL("voip_rx_irq_cnt", 3),
};

/* Interconnect mixers matching stock C4 AFE_CONN3/4/9/10 */
static const struct snd_kcontrol_new c4_adda_dl_ch1_mix[] = {
	SOC_DAPM_SINGLE("DL1_CH1", AFE_CONN3, I_DL1_CH1, 1, 0),
	SOC_DAPM_SINGLE("DL2_CH1", AFE_CONN3, I_DL2_CH1, 1, 0),
	SOC_DAPM_SINGLE("FM_I2S_CH1", AFE_CONN3, I_CONNSYS_I2S_CH1, 1, 0),
	SOC_DAPM_SINGLE("MRGRX_CH1", AFE_CONN3, I_MRG_I2S_CH1, 1, 0),
};

static const struct snd_kcontrol_new c4_adda_dl_ch2_mix[] = {
	SOC_DAPM_SINGLE("DL1_CH2", AFE_CONN4, I_DL1_CH2, 1, 0),
	SOC_DAPM_SINGLE("DL2_CH2", AFE_CONN4, I_DL2_CH2, 1, 0),
	SOC_DAPM_SINGLE("FM_I2S_CH2", AFE_CONN4, I_CONNSYS_I2S_CH2, 1, 0),
	SOC_DAPM_SINGLE("MRGRX_CH2", AFE_CONN4, I_MRG_I2S_CH2, 1, 0),
};

static const struct snd_kcontrol_new c4_vul_ch1_mix[] = {
	SOC_DAPM_SINGLE("ADDA_UL_CH1", AFE_CONN9, I_ADDA_UL_CH1, 1, 0),
};

static const struct snd_kcontrol_new c4_vul_ch2_mix[] = {
	SOC_DAPM_SINGLE("ADDA_UL_CH2", AFE_CONN10, I_ADDA_UL_CH2, 1, 0),
};

static const struct snd_soc_dapm_widget c4_afe_widgets[] = {
	SND_SOC_DAPM_SUPPLY("AFE_ON", AFE_DAC_CON0, AFE_ON_SFT, 0, NULL, 0),
	SND_SOC_DAPM_SUPPLY("ADDA_AFE_ON", AFE_ADDA_UL_DL_CON0, ADDA_AFE_ON_SFT, 0, NULL, 0),
	SND_SOC_DAPM_SUPPLY("ADDA_DL_SRC_ON", AFE_ADDA_DL_SRC2_CON0,
			    DL_2_SRC_ON_TMP_CTL_PRE_SFT, 0, NULL, 0),
	SND_SOC_DAPM_SUPPLY("I2S1_DAC_ON", AFE_I2S_CON1, 0, 0, NULL, 0),
	SND_SOC_DAPM_SUPPLY("ADDA_UL_SRC_ON", AFE_ADDA_UL_SRC_CON0,
			    UL_SRC_ON_TMP_CTL_SFT, 0, NULL, 0),

	SND_SOC_DAPM_MIXER("ADDA_DL_CH1", SND_SOC_NOPM, 0, 0,
			   c4_adda_dl_ch1_mix, ARRAY_SIZE(c4_adda_dl_ch1_mix)),
	SND_SOC_DAPM_MIXER("ADDA_DL_CH2", SND_SOC_NOPM, 0, 0,
			   c4_adda_dl_ch2_mix, ARRAY_SIZE(c4_adda_dl_ch2_mix)),
	SND_SOC_DAPM_MIXER("VUL_CH1", SND_SOC_NOPM, 0, 0,
			   c4_vul_ch1_mix, ARRAY_SIZE(c4_vul_ch1_mix)),
	SND_SOC_DAPM_MIXER("VUL_CH2", SND_SOC_NOPM, 0, 0,
			   c4_vul_ch2_mix, ARRAY_SIZE(c4_vul_ch2_mix)),
};

static const struct snd_soc_dapm_route c4_afe_routes[] = {
	{"DL1", NULL, "AFE_ON"},
	{"DL2", NULL, "AFE_ON"},
	{"VUL", NULL, "AFE_ON"},
	{"FM_I2S Playback", NULL, "AFE_ON"},
	{"MRGRX Playback", NULL, "AFE_ON"},

	{"ADDA_DL_CH1", "DL1_CH1", "DL1"},
	{"ADDA_DL_CH2", "DL1_CH2", "DL1"},
	{"ADDA_DL_CH1", "DL2_CH1", "DL2"},
	{"ADDA_DL_CH2", "DL2_CH2", "DL2"},
	{"ADDA_DL_CH1", "FM_I2S_CH1", "FM_I2S Playback"},
	{"ADDA_DL_CH2", "FM_I2S_CH2", "FM_I2S Playback"},
	{"ADDA_DL_CH1", "MRGRX_CH1", "MRGRX Playback"},
	{"ADDA_DL_CH2", "MRGRX_CH2", "MRGRX Playback"},

	{"ADDA Playback", NULL, "ADDA_DL_CH1"},
	{"ADDA Playback", NULL, "ADDA_DL_CH2"},
	{"ADDA Playback", NULL, "ADDA_AFE_ON"},
	{"ADDA Playback", NULL, "ADDA_DL_SRC_ON"},
	{"ADDA Playback", NULL, "I2S1_DAC_ON"},

	{"VUL_CH1", "ADDA_UL_CH1", "ADDA Capture"},
	{"VUL_CH2", "ADDA_UL_CH2", "ADDA Capture"},
	{"VUL", NULL, "VUL_CH1"},
	{"VUL", NULL, "VUL_CH2"},
	{"ADDA Capture", NULL, "ADDA_AFE_ON"},
	{"ADDA Capture", NULL, "ADDA_UL_SRC_ON"},
};

static unsigned int c4_afe_comp_read(struct snd_soc_component *comp,
				     unsigned int reg)
{
	struct mtk_base_afe *afe = snd_soc_component_get_drvdata(comp);
	unsigned int val = 0;

	if (!pm_runtime_resume_and_get(afe->dev)) {
		regmap_read(afe->regmap, reg, &val);
		pm_runtime_put_autosuspend(afe->dev);
	}
	return val;
}

static int c4_afe_comp_write(struct snd_soc_component *comp,
			     unsigned int reg, unsigned int val)
{
	struct mtk_base_afe *afe = snd_soc_component_get_drvdata(comp);
	int ret;

	ret = pm_runtime_resume_and_get(afe->dev);
	if (ret)
		return ret;
	ret = regmap_write(afe->regmap, reg, val);
	pm_runtime_put_autosuspend(afe->dev);
	return ret;
}

static int c4_afe_dai_probe(struct snd_soc_component *comp)
{
	struct mtk_base_afe *afe = snd_soc_component_get_drvdata(comp);
	int ret;

	ret = pm_runtime_resume_and_get(afe->dev);
	if (ret)
		return ret;

	/* Pre-connect default DL1/DL2 -> ADDA and ADDA -> VUL crosspoints for HAL. */
	regmap_update_bits(afe->regmap, AFE_CONN3,
			   BIT(I_DL1_CH1) | BIT(I_DL2_CH1),
			   BIT(I_DL1_CH1) | BIT(I_DL2_CH1));
	regmap_update_bits(afe->regmap, AFE_CONN4,
			   BIT(I_DL1_CH2) | BIT(I_DL2_CH2),
			   BIT(I_DL1_CH2) | BIT(I_DL2_CH2));
	regmap_update_bits(afe->regmap, AFE_CONN9,
			   BIT(I_ADDA_UL_CH1), BIT(I_ADDA_UL_CH1));
	regmap_update_bits(afe->regmap, AFE_CONN10,
			   BIT(I_ADDA_UL_CH2), BIT(I_ADDA_UL_CH2));

	pm_runtime_put_autosuspend(afe->dev);
	return 0;
}

static const struct snd_soc_component_driver c4_dai_component = {
	.name = "c4-afe-dai",
	.debugfs_prefix = "afe-dai",
	.probe = c4_afe_dai_probe,
	.read = c4_afe_comp_read,
	.write = c4_afe_comp_write,
	.controls = c4_afe_controls,
	.num_controls = ARRAY_SIZE(c4_afe_controls),
	.dapm_widgets = c4_afe_widgets,
	.num_dapm_widgets = ARRAY_SIZE(c4_afe_widgets),
	.dapm_routes = c4_afe_routes,
	.num_dapm_routes = ARRAY_SIZE(c4_afe_routes),
	.use_dai_pcm_id = 1,
	.be_pcm_base = 32,
};

static irqreturn_t c4_afe_irq_handler(int irq_id, void *dev_id)
{
	struct mtk_base_afe *afe = dev_id;
	unsigned int status = 0, mcu_en = 0, status_mcu;
	int i;

	regmap_read(afe->regmap, AFE_IRQ_MCU_EN, &mcu_en);
	regmap_read(afe->regmap, AFE_IRQ_MCU_STATUS, &status);
	status_mcu = status & mcu_en & AFE_IRQ_STATUS_BITS;

	if (!status_mcu) {
		regmap_write(afe->regmap, AFE_IRQ_MCU_CLR, status & AFE_IRQ_STATUS_BITS);
		return IRQ_NONE;
	}

	for (i = 0; i < MT6765_MEMIF_NUM; i++) {
		struct mtk_base_afe_memif *memif = &afe->memif[i];
		struct mtk_base_afe_irq *irq;

		if (!memif->substream || memif->irq_usage < 0)
			continue;

		irq = &afe->irqs[memif->irq_usage];
		if (status_mcu & BIT(irq->irq_data->irq_clr_shift))
			snd_pcm_period_elapsed(memif->substream);
	}

	regmap_write(afe->regmap, AFE_IRQ_MCU_CLR, status_mcu);
	return IRQ_HANDLED;
}

static int c4_afe_runtime_resume(struct device *dev)
{
	struct mtk_base_afe *afe = dev_get_drvdata(dev);
	struct c4_afe *c = afe->platform_priv;
	int i, ret;

	for (i = 0; i < MT6765_CLK_NUM; i++) {
		unsigned int id = c4_clk_order[i];

		ret = clk_prepare_enable(c->clock[id]);
		if (ret) {
			dev_err(dev, "enable clk %s failed: %d\n",
				mt6765_clk_names[id], ret);
			while (--i >= 0)
				clk_disable_unprepare(c->clock[c4_clk_order[i]]);
			return ret;
		}
	}

	regmap_update_bits(afe->regmap, AFE_CONN_24BIT, BIT(3) | BIT(4),
			   BIT(3) | BIT(4));
	regmap_update_bits(afe->regmap, AFE_IRQ_MCU_EN, AFE_IRQ_STATUS_BITS,
			   AFE_IRQ_STATUS_BITS);
	return 0;
}

static int c4_afe_runtime_suspend(struct device *dev)
{
	struct mtk_base_afe *afe = dev_get_drvdata(dev);
	struct c4_afe *c = afe->platform_priv;
	int i;

	for (i = MT6765_CLK_NUM - 1; i >= 0; i--)
		clk_disable_unprepare(c->clock[c4_clk_order[i]]);
	return 0;
}

static const struct dev_pm_ops c4_afe_pm_ops = {
	SET_RUNTIME_PM_OPS(c4_afe_runtime_suspend, c4_afe_runtime_resume, NULL)
};

static void c4_assign_dais(struct c4_afe *c)
{
	static const struct snd_soc_pcm_stream dl_caps = {
		.channels_min = 1,
		.channels_max = 2,
		.rates = C4_PCM_RATES,
		.formats = C4_PCM_FORMATS,
	};
	static const struct snd_soc_pcm_stream ul_caps = {
		.channels_min = 1,
		.channels_max = 2,
		.rates = SNDRV_PCM_RATE_8000 | SNDRV_PCM_RATE_16000 |
			 SNDRV_PCM_RATE_32000 | SNDRV_PCM_RATE_48000,
		.formats = C4_PCM_FORMATS,
	};
	static const struct snd_soc_pcm_stream fm_caps = {
		.channels_min = 1,
		.channels_max = 2,
		.rates = SNDRV_PCM_RATE_32000 | SNDRV_PCM_RATE_44100 |
			 SNDRV_PCM_RATE_48000,
		.formats = C4_PCM_FORMATS,
	};
	int i;

	c->fe_ops = mtk_afe_fe_ops;
	c->fe_ops.startup = c4_fe_startup;
	c->fe_ops.shutdown = c4_fe_shutdown;

	for (i = 0; i < MT6765_MEMIF_NUM; i++) {
		struct snd_soc_dai_driver *dai = &c->dais[i];
		bool is_cap = (i == MT6765_MEMIF_VUL);
		struct snd_soc_pcm_stream *s = is_cap ? &dai->capture : &dai->playback;

		*s = dl_caps;
		s->stream_name = mt6765_memif_data[i].name;
		dai->name = mt6765_memif_data[i].name;
		dai->id = i;
		dai->ops = &c->fe_ops;
	}

	c->dais[MT6765_DAI_ADDA].id = MT6765_DAI_ADDA;
	c->dais[MT6765_DAI_ADDA].name = "ADDA";
	c->dais[MT6765_DAI_ADDA].ops = &c4_adda_ops;
	c->dais[MT6765_DAI_ADDA].playback = dl_caps;
	c->dais[MT6765_DAI_ADDA].playback.rates = SNDRV_PCM_RATE_8000_48000 |
						  SNDRV_PCM_RATE_96000 |
						  SNDRV_PCM_RATE_192000;
	c->dais[MT6765_DAI_ADDA].playback.stream_name = "ADDA Playback";
	c->dais[MT6765_DAI_ADDA].capture = ul_caps;
	c->dais[MT6765_DAI_ADDA].capture.stream_name = "ADDA Capture";

	c->dais[C4_DAI_FM_I2S].id = C4_DAI_FM_I2S;
	c->dais[C4_DAI_FM_I2S].name = "FM_I2S";
	c->dais[C4_DAI_FM_I2S].ops = &c4_fm_i2s_ops;
	c->dais[C4_DAI_FM_I2S].playback = fm_caps;
	c->dais[C4_DAI_FM_I2S].playback.stream_name = "FM_I2S Playback";

	c->dais[C4_DAI_MRGRX].id = C4_DAI_MRGRX;
	c->dais[C4_DAI_MRGRX].name = "MRGRX";
	c->dais[C4_DAI_MRGRX].ops = &c4_mrgrx_ops;
	c->dais[C4_DAI_MRGRX].playback = fm_caps;
	c->dais[C4_DAI_MRGRX].playback.stream_name = "MRGRX Playback";

	c->dais[C4_DAI_BTCVSD].id = C4_DAI_BTCVSD;
	c->dais[C4_DAI_BTCVSD].name = "BTCVSD_DAI";
	c->dais[C4_DAI_BTCVSD].playback.stream_name = "BTCVSD Playback";
	c->dais[C4_DAI_BTCVSD].playback.channels_min = 1;
	c->dais[C4_DAI_BTCVSD].playback.channels_max = 2;
	c->dais[C4_DAI_BTCVSD].playback.rates = SNDRV_PCM_RATE_8000 | SNDRV_PCM_RATE_16000 |
						SNDRV_PCM_RATE_48000;
	c->dais[C4_DAI_BTCVSD].playback.formats = SNDRV_PCM_FMTBIT_S16_LE;
	c->dais[C4_DAI_BTCVSD].capture.stream_name = "BTCVSD Capture";
	c->dais[C4_DAI_BTCVSD].capture.channels_min = 1;
	c->dais[C4_DAI_BTCVSD].capture.channels_max = 2;
	c->dais[C4_DAI_BTCVSD].capture.rates = SNDRV_PCM_RATE_8000 | SNDRV_PCM_RATE_16000 |
					       SNDRV_PCM_RATE_48000;
	c->dais[C4_DAI_BTCVSD].capture.formats = SNDRV_PCM_FMTBIT_S16_LE;
}

static void c4_init_memif(struct c4_afe *c)
{
	struct mtk_base_afe *afe = &c->afe;
	int i;

	INIT_LIST_HEAD(&afe->sub_dais);
	mutex_init(&afe->irq_alloc_lock);
	afe->memif = c->memif;
	afe->memif_size = MT6765_MEMIF_NUM;
	afe->irqs = c->irqs;
	afe->irqs_size = MT6765_IRQ_NUM;

	for (i = 0; i < MT6765_MEMIF_NUM; i++) {
		c->memif[i].data = &mt6765_memif_data[i];
		c->memif[i].const_irq = 1;
	}
	c->memif[MT6765_MEMIF_DL1].irq_usage = MT6765_IRQ_1;
	c->memif[MT6765_MEMIF_DL2].irq_usage = MT6765_IRQ_2;
	c->memif[MT6765_MEMIF_VUL].irq_usage = MT6765_IRQ_0;

	for (i = 0; i < MT6765_IRQ_NUM; i++)
		c->irqs[i].irq_data = &mt6765_irq_data[i];

	afe->mtk_afe_hardware = &mt6765_afe_hardware;
	afe->memif_fs = c4_fs;
	afe->irq_fs = c4_fs;
	afe->runtime_resume = c4_afe_runtime_resume;
	afe->runtime_suspend = c4_afe_runtime_suspend;
	afe->preallocate_buffers = true;
	afe->dai_drivers = c->dais;
	afe->num_dai_drivers = ARRAY_SIZE(c->dais);
}

static bool c4_audio_range(struct device_node *n)
{
	struct resource r;

	return !of_address_to_resource(n, 0, &r) && r.start == 0x11220000 &&
	       resource_size(&r) == 0x1000;
}

static int c4_afe_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct device_node *n = dev->of_node, *syscon;
	struct c4_afe *c;
	u32 irq[3];
	bool match;
	int i, ret;

	if (!c4_node(n, C4_AFE_NODE, C4_AFE_COMPAT) || !c4_audio_range(n) ||
	    of_property_count_u32_elems(n, "interrupts") != 3 ||
	    of_property_read_u32_array(n, "interrupts", irq, 3) ||
	    irq[0] || irq[1] != 153 || irq[2] != 8)
		return -ENODEV;

	syscon = of_parse_phandle(n, "mediatek,audsys", 0);
	match = c4_node(syscon, C4_AUDSYS_NODE, "mediatek,mt6765-audsys") &&
		of_device_is_compatible(syscon, "syscon") && c4_audio_range(syscon);
	of_node_put(syscon);
	if (!match)
		return -ENODEV;

	c = devm_kzalloc(dev, sizeof(*c), GFP_KERNEL);
	if (!c)
		return -ENOMEM;

	c->fm_i2s_vol = 0x80000;
	c->mrgrx_vol = 0x80000;
	c->afe.dev = dev;
	c->afe.platform_priv = c;
	c->afe.regmap = syscon_regmap_lookup_by_phandle(n, "mediatek,audsys");
	if (IS_ERR(c->afe.regmap))
		return PTR_ERR(c->afe.regmap);

	for (i = 0; i < MT6765_CLK_NUM; i++) {
		if (of_property_match_string(n, "clock-names", mt6765_clk_names[i]) != i)
			return -EINVAL;
		c->clock[i] = devm_clk_get(dev, mt6765_clk_names[i]);
		if (IS_ERR(c->clock[i]))
			return dev_err_probe(dev, PTR_ERR(c->clock[i]),
					     "failed to get clk %s\n", mt6765_clk_names[i]);
	}

	c->irq = platform_get_irq(pdev, 0);
	if (c->irq < 0)
		return c->irq;

	ret = dma_set_mask_and_coherent(dev, DMA_BIT_MASK(32));
	if (ret)
		return ret;

	c4_init_memif(c);
	c4_assign_dais(c);
	platform_set_drvdata(pdev, &c->afe);

	pm_runtime_set_autosuspend_delay(dev, 50);
	pm_runtime_use_autosuspend(dev);
	ret = devm_pm_runtime_enable(dev);
	if (ret)
		return ret;

	ret = pm_runtime_resume_and_get(dev);
	if (ret)
		return ret;
	regmap_write(c->afe.regmap, AFE_IRQ_MCU_CLR, 0xffff);
	pm_runtime_put_autosuspend(dev);

	ret = devm_request_irq(dev, c->irq, c4_afe_irq_handler,
			       IRQF_TRIGGER_NONE, "c4-afe", &c->afe);
	if (ret)
		return ret;

	ret = devm_snd_soc_register_component(dev, &mtk_afe_pcm_platform, NULL, 0);
	if (ret)
		return ret;

	ret = devm_snd_soc_register_component(dev, &c4_dai_component,
					      c->dais, ARRAY_SIZE(c->dais));
	if (ret)
		return ret;

	dev_info(dev, "C4 MT6765 AFE PCM + ADDA + FM_I2S + MRGRX ready (irq=%d)\n", c->irq);
	return 0;
}

static const struct of_device_id c4_match[] = {
	{ .compatible = C4_AFE_COMPAT },
	{ }
};
MODULE_DEVICE_TABLE(of, c4_match);

static struct platform_driver c4_driver = {
	.probe = c4_afe_probe,
	.driver = {
		.name = "c4-mt6765-afe",
		.of_match_table = c4_match,
		.pm = &c4_afe_pm_ops,
	},
};
module_platform_driver(c4_driver);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("KeenPlus C4 MT6765 AFE PCM, ADDA, FM_I2S and MRGRX driver");
