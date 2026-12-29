/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef C4_R33_IO_H
#define C4_R33_IO_H

#include "c4_report.h"
#ifdef __KERNEL__
#include <linux/i2c.h>
#endif

/* One serialized frame at a time in sleepable context. Each master call
 * issues one I2C message. Keep the STOP between selector and data.
 * The only callers supply fixed report selectors and validated lengths.
 */
static inline int r33_segment(struct i2c_client *client, u8 offset,
			      u8 *buf, u8 len)
{
	const u8 selector[2] = { 0xd0, offset };
	int ret, retry;

	if (!buf)
		return -EINVAL;
	switch (offset) {
	case 0:
		if (len != C4_HEAD)
			return -EINVAL;
		break;
	case 7:
		if (len != 6)
			return -EINVAL;
		break;
	case 13:
		if (len != 2 && len != 5 && len != 6)
			return -EINVAL;
		break;
	case 19:
		if (len != 1 && len != 4 && len != 6)
			return -EINVAL;
		break;
	case 25:
		if (len != 3 && len != 5)
			return -EINVAL;
		break;
	default:
		return -EINVAL;
	}

	for (retry = 0; retry < 2; retry++) {
		ret = i2c_master_send(client, (const char *)selector, 2);
		if (ret > 0)
			break;
	}
	if (ret != 2)
		return ret < 0 ? ret : -EIO;
	for (retry = 0; retry < 2; retry++) {
		ret = i2c_master_recv(client, (char *)buf, len);
		if (ret > 0)
			break;
	}
	return ret == len || ret < 0 ? ret : -EIO;
}

static inline int r33_header(void *ctx, u8 *buf)
{
	return r33_segment(ctx, 0, buf, C4_HEAD);
}

static inline int r33_next(void *ctx, u8 offset, u8 *buf, u8 len)
{
	if (!offset)
		return -EINVAL;
	return r33_segment(ctx, offset, buf, len);
}

static inline int r33_finish(void *ctx)
{
	const u8 done[3] = { 0xd0, 0x00, 0xab };
	int retry, ret;

	for (retry = 0; retry < 2; retry++) {
		ret = i2c_master_send(ctx, (const char *)done, 3);
		if (ret > 0)
			break;
	}
	return ret == 3 || ret < 0 ? ret : -EIO;
}

static inline int r33_read_frame(struct i2c_client *client, struct c4_frame *out)
{
	const struct c4_stream stream = {
		.ctx = client,
		.header = r33_header,
		.next = r33_next,
		.finish = r33_finish,
	};

	if (!client || !client->adapter || client->addr != 0x5a ||
	    (client->flags & I2C_CLIENT_TEN))
		return -EINVAL;
	return c4_read_frame(&stream, out);
}

#endif /* C4_R33_IO_H */
