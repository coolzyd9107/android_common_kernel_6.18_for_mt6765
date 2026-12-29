/* SPDX-License-Identifier: GPL-2.0-only */
/* MediaTek userspace ABI observed in stock arm64 sensors.mt6765.so.
 * See ../hal/audit.py for independent offsets and slot sizes.
 */
#ifndef C4_MTK_PROTOCOL_H
#define C4_MTK_PROTOCOL_H

#define C4_DIVISOR 1000
#define C4_MIN_NS 8000000LL
#define C4_MAX_NS 1000000000LL
#define C4_DEPTH 128
#define C4_DATA 0
#define C4_FLUSH 1

struct c4_record {
	s64 time_ns;
	u8 handle;
	u8 action;
	u8 status;
	u8 reserved;
	s32 value[6];
} __packed;
static_assert(sizeof(struct c4_record) == 36);
static_assert(offsetof(struct c4_record, action) == 9);
static_assert(offsetof(struct c4_record, status) == 10);
static_assert(offsetof(struct c4_record, value) == 12);

static const char c4_names[7][16] = {
	"MSA311", "NULL", "NULL", "NULL", "NULL", "NULL", "NULL"
};
static_assert(sizeof(c4_names) == 112);

struct c4_stream {
	bool opened;
	bool enabled;
	s64 period_ns;
	u32 head;
	u32 nr;
	struct c4_record ring[C4_DEPTH];
};

static bool c4_running(const struct c4_stream *s)
{
	return s->opened && s->enabled;
}

static int c4_period(struct c4_stream *s, s64 ns)
{
	if (ns < 0)
		return -EINVAL;
	s->period_ns = ns < C4_MIN_NS ? C4_MIN_NS : ns > C4_MAX_NS ? C4_MAX_NS : ns;
	return 0;
}

static int c4_enqueue(struct c4_stream *s, const struct c4_record *r)
{
	if (!c4_running(s))
		return -EINVAL;
	/* Always reserve space for a flush; never evict a completion. */
	if (s->nr >= C4_DEPTH || (r->action == C4_DATA && s->nr >= C4_DEPTH - 1))
		return -ENOSPC;
	s->ring[(s->head + s->nr) % C4_DEPTH] = *r;
	s->nr++;
	return 0;
}

static int c4_data(struct c4_stream *s, const int raw[3], int micro, s64 stamp)
{
	struct c4_record r = { .time_ns = stamp, .action = C4_DATA };
	int i;

	if (stamp <= 0 || (micro != 9580 && micro != 19160 &&
			   micro != 38320 && micro != 76641))
		return -ERANGE;
	/* C4 R62 poses observed via stock Android. Screen, top edge and
	 * right edge facing up yielded negative Z, Y and X respectively.
	 * Apply only to MTK data. IIO remains in chip coordinates.
	 * Do not compensate offsets or claim calibration.
	 */
	for (i = 0; i < 3; i++) {
		int value;

		if (raw[i] < -2048 || raw[i] > 2047)
			return -ERANGE;
		value = -raw[i] * micro;
		r.value[i] = (value < 0 ? value - 500 : value + 500) / 1000;
	}
	return c4_enqueue(s, &r);
}

static int c4_flush(struct c4_stream *s, s64 stamp)
{
	struct c4_record r = { .time_ns = stamp, .action = C4_FLUSH };

	return c4_enqueue(s, &r);
}

static unsigned int c4_take(struct c4_stream *s, struct c4_record *out, unsigned int max)
{
	unsigned int n = 0;

	while (s->nr && n < max) {
		out[n++] = s->ring[s->head];
		s->head = (s->head + 1) % C4_DEPTH;
		s->nr--;
	}
	return n;
}

static void c4_disable(struct c4_stream *s)
{
	u32 i, keep = 0;

	s->enabled = false;
	/* Discard old samples. Deliver already acknowledged flush requests. */
	for (i = 0; i < s->nr; i++) {
		struct c4_record *item = &s->ring[(s->head + i) % C4_DEPTH];

		if (item->action == C4_FLUSH) {
			s->ring[(s->head + keep) % C4_DEPTH] = *item;
			keep++;
		}
	}
	s->nr = keep;
}

static void c4_close_stream(struct c4_stream *s)
{
	s->enabled = false;
	s->opened = false;
	s->head = 0;
	s->nr = 0;
	s->period_ns = 20000000LL;
}

/* Stock writes fixed-size buffers. Treat the first NUL as the end of text. */
static int c4_parse(const char *buf, size_t count, s64 *args, int n)
{
	char line[96], *cursor = line;
	size_t len;
	int i;

	if (!count || count > 128)
		return -EINVAL;
	len = strnlen(buf, count);
	if (!len || len >= sizeof(line))
		return -EINVAL;
	memcpy(line, buf, len);
	line[len] = '\0';
	for (i = 0; i < n; i++) {
		char *field = strsep(&cursor, ",");
		long long val;

		if (!field || !*field || kstrtoll(field, 10, &val))
			return -EINVAL;
		args[i] = val;
	}
	return cursor ? -EINVAL : 0;
}

static int c4_batch(struct c4_stream *s, const char *buf, size_t count)
{
	s64 args[4];

	/* Internal MTK ID 0, not Android's externally offset handle. */
	if (c4_parse(buf, count, args, 4) || args[0] || args[1] ||
	    args[2] < 0 || args[3] < 0)
		return -EINVAL;
	return c4_period(s, args[2]);
}
#endif
