/* SPDX-License-Identifier: GPL-2.0-only */
/* Pure, fixed 44.1 kHz stereo S16_LE framing. Never read more than ALSA posted. */
#ifndef C4_SOURCE_STREAM_H
#define C4_SOURCE_STREAM_H
#define C4_AUDIO_RATE 44100U
#define C4_FRAME_BYTES 4U
#define C4_REQ_BYTES 256U
#define C4_REQ_COUNT 4U
#define C4_BUFFER_MAX 65536U
#define C4_MIN_PERIOD 256U

struct c4_cursor {
	unsigned long logical;
	unsigned int pos, period_pos, residue;
};

static inline unsigned int c4_next(struct c4_cursor *c)
{
	unsigned int frames = 44;

	c->residue += 100;
	if (c->residue >= 1000) {
		c->residue -= 1000;
		frames++;
	}
	return frames;
}

/* Length in sample frames. The destination always contains silence for any
 * bytes outside the posted range, including the final short application tail.
 */
static inline int c4_transfer(struct c4_cursor *c, unsigned char *dst,
			     unsigned int frames, const unsigned char *data,
			     unsigned int capacity, unsigned int period,
			     unsigned long appl, unsigned long boundary)
{
	unsigned long ready;
	unsigned int n, first;

	if (!frames || frames > 45)
		return -EINVAL;
	memset(dst, 0, frames * C4_FRAME_BYTES);
	if (!data || capacity > C4_BUFFER_MAX / C4_FRAME_BYTES ||
	    capacity < frames || period < C4_MIN_PERIOD / C4_FRAME_BYTES ||
	    period > capacity || c->pos >= capacity || c->period_pos >= period ||
	    boundary < 2UL * capacity || boundary % capacity || appl >= boundary ||
	    c->logical >= boundary)
		return -EINVAL;
	ready = appl >= c->logical ? appl - c->logical : boundary - c->logical + appl;
	n = ready > capacity ? 0 : (ready > frames ? frames : (unsigned int)ready);
	first = capacity - c->pos;
	if (first > n)
		first = n;
	if (first)
		memcpy(dst, data + c->pos * C4_FRAME_BYTES, first * C4_FRAME_BYTES);
	if (n > first)
		memcpy(dst + first * C4_FRAME_BYTES, data, (n - first) * C4_FRAME_BYTES);
	c->pos += frames;
	if (c->pos >= capacity)
		c->pos -= capacity;
	if (boundary - c->logical <= frames)
		c->logical = frames - (boundary - c->logical);
	else
		c->logical += frames;
	c->period_pos += frames;
	if (c->period_pos < period)
		return 0;
	c->period_pos -= period;
	return 1;
}

static inline bool c4_product(unsigned int vendor, unsigned int product)
{
	return vendor == 0x18d1 && product >= 0x2d02 && product <= 0x2d05;
}

static inline int c4_interface_alt(unsigned int ac, unsigned int as,
				    unsigned int intf, unsigned int alt)
{
	if (intf == ac && !alt)
		return 0;
	if (intf != as || alt > 1)
		return -EINVAL;
	return alt ? 2 : 1;
}
#endif
