// SPDX-License-Identifier: GPL-2.0-only
#include <assert.h>
#include <stdbool.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include "sequence.h"

struct event { unsigned int port, data; };
struct mock {
	unsigned int ctrl, a, b, en, en1, ack, ack1;
	unsigned int reads, n, pauses, bad_read, bad_write;
	bool drop_ack2, stuck_tx, permanent_error, bad_after;
	struct event log[64];
};
static int rd(void *arg, bool spm, unsigned int r, unsigned int *v)
{
	struct mock *m = arg;
	if (++m->reads == m->bad_read || (m->permanent_error && m->n))
		return -EIO;
	assert(spm == (r == 0x180 || r == 0x184 || r == 0x32c));
	switch (r) {
	case 0x180: *v=m->a; break;
	case 0x184: *v=m->b; break;
	case 0x32c: *v=m->ctrl; break;
	case 0x220: *v=m->en; break;
	case 0x228: *v=m->ack; break;
	case 0x250: *v=m->en1; break;
	case 0x258: *v=m->ack1; break;
	default: assert(0);
	}
	return 0;
}
static int step(struct mock *m, unsigned int reg, unsigned int value)
{
	assert(m->n < 64);
	m->log[m->n++] = (struct event){reg,value};
	return (m->bad_write == m->n && !m->bad_after) ? -EIO : 0;
}
static int control(void *arg, unsigned int mask, bool value)
{
	struct mock *m = arg;
	unsigned int old = m->ctrl;
	assert(mask == 1 || mask == 2 || mask == 4 || mask == 8 || mask == 16);
	if (step(m, 0x32c, (value ? 0x100 : 0) | mask))
		return -EIO;
	if (!value && (mask == 4 || mask == 8)) {
		assert((m->en & 0x16000) == 0x16000 && (m->ack & 0x16000) == 0x16000);
		assert((m->en1 & 0x40000) && !(m->ack1 & 0x40000));
		assert((m->ctrl & 0x13) == 0x12);
	}
	m->ctrl = value ? (old | mask) : (old & ~mask);
	assert((m->ctrl & ~0x1fu) == (old & ~0x1fu));
	if ((m->ctrl & 12) == 12) {
		m->a |= 2;
		if (!m->drop_ack2)
			m->b |= 2;
	}
	if (!(m->ctrl & 12)) {
		m->a &= ~2u;
		m->b &= ~2u;
	}
	return m->bad_write == m->n ? -EIO : 0;
}
static int command(void *arg, unsigned int port, unsigned int mask)
{
	struct mock *m = arg;
	if (step(m, port, mask))
		return -EIO;
	if (port == 0x2a4 || port == 0x2ac)
		assert((m->ctrl & 31) == 13 && (m->a & 2) && (m->b & 2));
	switch (port) {
	case 0x2a0: m->en |= mask; m->ack |= mask; break;
	case 0x2a4: m->en &= ~mask; m->ack &= ~mask; break;
	case 0x2a8: m->en1 |= mask; if (!m->stuck_tx) m->ack1 &= ~mask; break;
	case 0x2ac: m->en1 &= ~mask; m->ack1 |= mask; break;
	default: assert(0);
	}
	return m->bad_write == m->n ? -EIO : 0;
}
static void tick(void *arg)
{
	struct mock *m = arg;
	m->pauses++;
}
static struct c4_sequence init(struct mock *m, bool cold)
{
	*m = (struct mock){.ctrl=0x80000112,.en=1,.en1=2,.ack=0x10001,.ack1=0x40002};
	if (!cold) { m->ctrl=0x8000010d; m->ack=1; m->a=2; m->b=2; }
	return (struct c4_sequence){.cookie=m,.read=rd,.control=control,.protect=command,.pause=tick,.cold=cold};
}
static void validate(struct mock *m, bool on)
{
	static const struct event up[] = {
		{0x32c,0x104},{0x32c,0x108},{0x32c,16},{0x32c,2},{0x32c,0x101},
		{0x2a4,0x14000},{0x2a4,0x2000},{0x2ac,0x40000}
	};
	static const struct event down[] = {
		{0x2a0,0x2000},{0x2a8,0x40000},{0x2a0,0x14000},
		{0x32c,0x102},{0x32c,0x110},{0x32c,1},{0x32c,4},{0x32c,8}
	};
	assert(m->n == 8 && !memcmp(m->log,on ? up : down,sizeof(up)));
	assert(m->en & 1);
	assert(m->en1 & 2);
	assert((m->ctrl & ~0x1fu) == 0x80000100);
}
int main(void)
{
	struct mock m;
	struct c4_sequence s;
	unsigned int i, j, start, reads, cases=0;
	s=init(&m,true);
	assert(!c4_stable(&s,false) && !m.n);
	for (i=0;i<128;i++) {
		m.n=0;
		assert(c4_transition(&s,true)==0);
		validate(&m,true);
		m.n=0;
		assert(c4_transition(&s,false)==0);
		validate(&m,false);
	}
	for (start=0;start<2;start++) {
		s=init(&m,start);
		assert(!c4_transition(&s,start));
		reads=m.reads;
		for (j=0;j<2;j++)
			for (i=1;i<=8;i++) {
				s=init(&m,start);
				m.bad_write=i;
				m.bad_after=j;
				assert(c4_transition(&s,start)<0 && !s.fault);
				assert(!c4_stable(&s,!start));
				cases++;
			}
		for (i=1;i<=reads;i++) {
			s=init(&m,start);
			m.bad_read=i;
			assert(c4_transition(&s,start)<0 && !s.fault);
			assert(!c4_stable(&s,!start));
			cases++;
		}
	}
	for (i=0;i<7;i++) {
		s=init(&m,true);
		unsigned int *words[]={&m.ctrl,&m.a,&m.b,&m.en,&m.ack,&m.en1,&m.ack1};
		unsigned int bits[]={1,2,2,0x2000,0x4000,0x40000,0x40000};
		*words[i] ^= bits[i];
		assert(c4_transition(&s,true)==-EUCLEAN && !m.n);
	}
	s=init(&m,true);
	m.a |= 1u<<30;
	assert(!c4_transition(&s,true) && (m.a & (1u<<30)));
	s=init(&m,true);
	m.drop_ack2=true;
	assert(c4_transition(&s,true)==-ETIMEDOUT && m.pauses==1000 && !s.fault);
	assert(!c4_stable(&s,false));
	s=init(&m,false);
	m.stuck_tx=true;
	assert(c4_transition(&s,false)==-ETIMEDOUT && m.pauses==1000 && !s.fault);
	assert(!c4_stable(&s,true));
	s=init(&m,true);
	m.permanent_error=true;
	assert(c4_transition(&s,true)==-EIO && s.fault && m.n==1);
	assert(c4_transition(&s,true)==-EIO && m.n==1);
	printf("PASS 128 cycles, %u injected failures, 7 invalid baselines, independent BIT30, 2 bounded timeouts, rollback latch\n",cases);
}
