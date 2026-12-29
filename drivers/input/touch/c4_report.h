/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef C4_REPORT_H
#define C4_REPORT_H

#ifdef __KERNEL__
#include <linux/types.h>
#include <linux/errno.h>
#else
#include <errno.h>
#include <stdint.h>
typedef uint8_t u8;
typedef uint16_t u16;
#endif

enum {
	C4_FINGERS = 5, C4_WIDTH = 720, C4_HEIGHT = 1280,
	C4_HEAD = 7, C4_CHUNK = 6, C4_POINT = 5,
	C4_KEY = 0x80, C4_TAIL = (C4_FINGERS - 1) * C4_POINT + 3,
	C4_END = 0xab
};

/* One complete snapshot. IDs come from a nibble, they are not array indices. */
struct c4_finger {
	u16 x, y;
	u8 id, width;
};

enum c4_kind { C4_TOUCH_ONLY, C4_KEY_ONLY, C4_MIXED };

struct c4_frame {
	struct c4_finger down[C4_FINGERS];
	u8 count, kind, back_down;
};

/*
 * Three fixed operations only. All lengths are counts in bytes, including
 * finish (3 bytes). The transport has no generic command or register API.
 */
struct c4_stream {
	void *ctx;
	int (*header)(void *ctx, u8 *buf);
	int (*next)(void *ctx, u8 offset, u8 *buf, u8 len);
	int (*finish)(void *ctx);
};

int c4_read_frame(const struct c4_stream *stream, struct c4_frame *out);

#endif
