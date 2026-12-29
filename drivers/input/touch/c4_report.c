// SPDX-License-Identifier: GPL-2.0-only
/* C4 CST3xx frame decoder. Portable for deterministic host tests. */
#include "c4_report.h"

static int exact(int got, int needed)
{
	return got < 0 ? got : got == needed ? 0 : -EIO;
}

/* C4 stock touch_key_array has three entries, all KEY_BACK. Require
 * a valid 1-based index and the exact down code before asserting a key.
 * A release with a cleared selector can still retire an existing press.
 */
static int back_down(const u8 *key)
{
	unsigned int index = key[1] >> 4;

	return key[0] == 0x83 && index >= 1 && index <= 3;
}

static int receive(const struct c4_stream *stream, struct c4_frame *frame)
{
	u8 head[C4_HEAD] = { 0 }, tail[C4_TAIL] = { 0 };
	unsigned int i, n, extra, pos, seen = 0;
	int rc;

	rc = exact(stream->header(stream->ctx, head), C4_HEAD);
	if (rc)
		return rc;
	if (head[6] != C4_END)
		return -EBADMSG;
	if (head[5] == C4_KEY) {
		frame->kind = C4_KEY_ONLY;
		frame->back_down = back_down(head);
		return 0;
	}
	n = head[5] & 0x7f;
	if (n > C4_FINGERS)
		return -EBADMSG;
	if (!n)
		return 0;
	/* A single contact, including 0x81, is entirely in the header.
	 * For n >= 2 a mixed report appends two key bytes before AB.
	 */
	if (n > 1) {
		extra = C4_POINT * (n - 1) + 1;
		if (head[5] & C4_KEY) {
			frame->kind = C4_MIXED;
			extra += 2;
		}
		for (pos = 0; pos < extra; ) {
			u8 len = extra - pos > C4_CHUNK ? C4_CHUNK : extra - pos;

			rc = exact(stream->next(stream->ctx, C4_HEAD + pos,
						tail + pos, len), len);
			if (rc)
				return rc;
			pos += len;
		}
		if (tail[extra - 1] != C4_END)
			return -EBADMSG;
		if (frame->kind == C4_MIXED)
			frame->back_down = back_down(tail + extra - 3);
	}
	for (i = 0; i < n; i++) {
		const u8 *p = i ? tail + (i - 1) * C4_POINT : head;
		unsigned int id = p[0] >> 4;
		unsigned int state = p[0] & 0x0e;
		struct c4_finger *finger;

		if (seen & (1U << id))
			return -EBADMSG;
		seen |= 1U << id;
		if (!state)
			continue;
		if (state != 6)
			return -EBADMSG;
		finger = &frame->down[frame->count++];
		finger->id = id;
		finger->x = (p[1] << 4) | (p[3] >> 4);
		finger->y = (p[2] << 4) | (p[3] & 15);
		finger->width = p[4] >> 1;
		/* Factory input maxima are inclusive (720, 1280). Keep
		 * Android's 720x1280 logical range, including border touches.
		 */
		if (finger->x > C4_WIDTH || finger->y > C4_HEIGHT)
			return -ERANGE;
		if (finger->x == C4_WIDTH)
			--finger->x;
		if (finger->y == C4_HEIGHT)
			--finger->y;
	}
	return 0;
}

int c4_read_frame(const struct c4_stream *stream, struct c4_frame *out)
{
	struct c4_frame next_frame = { 0 };
	int rc, finish;

	if (!stream || !stream->header || !stream->next ||
	    !stream->finish || !out)
		return -EINVAL;
	rc = receive(stream, &next_frame);
	/* Exactly one end-of-report completion after each attempted header. */
	finish = exact(stream->finish(stream->ctx), 3);
	if (rc || finish)
		return rc ? rc : finish;
	*out = next_frame;
	return 0;
}
