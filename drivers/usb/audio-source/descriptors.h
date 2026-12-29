/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * UAC1 fixed-rate source. The sample source is a PCM playback substream.
 * No microphone callback, OUT endpoint, feature control or adjustable rate.
 * AC class-specific total = 9 + 12 + 9. One actual AS interface.
 */
#ifndef C4_SOURCE_DESCRIPTORS_H
#define C4_SOURCE_DESCRIPTORS_H
struct c4_desc {
	unsigned char ac[9], header[9], input[12], output[9];
	unsigned char alt0[9], alt1[9], stream[7], format[11];
	unsigned char endpoint[9], cs_ep[7];
};
static inline void c4_layout(struct c4_desc *d, unsigned char ac,
			     unsigned char as, unsigned char ep, bool high)
{
	*d = (struct c4_desc) {
		.ac = { 9, 4, ac, 0, 0, 1, 1, 0, 0 },
		.header = { 9, 0x24, 1, 0, 1, 30, 0, 1, as },
		.input = { 12, 0x24, 2, 1, 1, 2, 0, 2, 3, 0, 0, 0 },
		.output = { 9, 0x24, 3, 3, 1, 1, 0, 1, 0 },
		.alt0 = { 9, 4, as, 0, 0, 1, 2, 0, 0 },
		.alt1 = { 9, 4, as, 1, 1, 1, 2, 0, 0 },
		.stream = { 7, 0x24, 1, 3, 1, 1, 0 },
		.format = { 11, 0x24, 2, 1, 2, 2, 16, 1, 0x44, 0xac, 0 },
		.endpoint = { 9, 5, ep, 0x0d, 0, 1, high ? 4 : 1, 0, 0 },
		.cs_ep = { 7, 0x25, 1, 0, 0, 0, 0 },
	};
}
#endif
