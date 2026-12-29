/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef C4_LINKS_H
#define C4_LINKS_H
#define C4_AFE_COMPAT "keenplus,c4-mt6765-afe"
#define C4_CARD_COMPAT "keenplus,c4-mt6357-card"
#define C4_AFE_NODE "/mt_soc_dl1_pcm@11220000"
#define C4_CODEC_NODE "/pwrap@1000d000/main_pmic/pmic_codec"
#define C4_AUDSYS_NODE "/audclk@11220000"
#define C4_CARD_NODE "/audio_snd_card"
#define C4_BTCVSD_NODE "/mtk-btcvsd-snd@18050000"
#define C4_CODEC_DAI "mt6357-snd-codec-aif1"
#define C4_CARD_NAME "mt-snd-card"

/* Original stock MT6765 PCM numbering from C4 4.19.191 mt_soc_dai_common. */
enum c4_direction { C4_DL, C4_UL, C4_BE, C4_LOOP, C4_BTCVSD };
struct c4_path {
	const char *cpu, *stream;
	unsigned int pcm;
	enum c4_direction direction;
};

static const struct c4_path c4_links[] = {
	{ "DL1",    "MultiMedia1_PLayback",  0, C4_DL },
	{ "VUL",    "MultiMedia1_Capture",   1, C4_UL },
	{ "MRGRX",  "MRGRX_PLayback",        5, C4_LOOP },
	{ "DL2",    "Deep_Buffer_PLayback",  8, C4_DL },
	{ "FM_I2S", "FM_I2S_Playback",      21, C4_LOOP },
	{ "BTCVSD_DAI", "BTCVSD",           28, C4_BTCVSD },
	{ "ADDA",   "MT6357 ADDA",           0, C4_BE },
};

static inline int c4_block_link(struct snd_pcm_substream *substream)
{
	(void)substream;
	return -EOPNOTSUPP;
}

static inline int c4_block_dai(struct snd_pcm_substream *substream,
			       struct snd_soc_dai *dai)
{
	(void)dai;
	return c4_block_link(substream);
}

#endif
