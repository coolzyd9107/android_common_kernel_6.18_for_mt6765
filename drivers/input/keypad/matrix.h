/* SPDX-License-Identifier: GPL-2.0-only */
#define C4_KP_WORDS 5
#define C4_KP_BITS 72
/* The C4 firmware lists the original Linux codes. Use the standard
 * media codes for GSI, where 100/103/108 mean Alt/Up/Down. */
static const u32 stock_map[C4_KP_BITS] = {
	[0] = 114, [1] = 115, [3] = 108, [5] = 100, [7] = 103,
};
static const u16 android_map[C4_KP_BITS] = {
	[0] = KEY_VOLUMEDOWN, [1] = KEY_VOLUMEUP, [3] = KEY_NEXTSONG,
	[5] = KEY_PLAYPAUSE, [7] = KEY_PREVIOUSSONG,
};
static void c4_kpd_scan(struct input_dev *input, u16 *last, const u16 *now)
{
	unsigned int i;
	for (i = 0; i < C4_KP_BITS; i++) {
		unsigned int word = i / 16;
		u16 bit = (u16)(1U << (i % 16));
		if (!android_map[i] || !((last[word] ^ now[word]) & bit))
			continue;
		input_report_key(input, android_map[i], !(now[word] & bit));
		input_sync(input);
	}
	memcpy(last, now, sizeof(u16) * C4_KP_WORDS);
}
