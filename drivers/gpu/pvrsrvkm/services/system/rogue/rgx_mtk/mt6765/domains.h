// SPDX-License-Identifier: GPL-2.0-only
/* Two-cycle C4 dual domain test, with no masters, clients or MMIO
 * behind the GPU bus. No direct CORE0 or BG3D write is issued.
 * C4 kernel MTKEnableMfgClock -> mt_gpufreq_enable_MTCMOS(1).
 */
#define ASYNC_CTL 0x334
#define MFG_CTL 0x338
#define CORE_CTL 0x34c
#define STA_A 0x180
#define STA_B 0x184
#define ASYNC_BIT BIT(23)
#define MFG_BIT BIT(4)
#define CORE_BIT BIT(7)
#define PROTECT_A BIT(25)
#define PROTECT_B (BIT(21)|BIT(22))
#define PROTECT (PROTECT_A|PROTECT_B)
#define MASK_DOM (ASYNC_BIT|MFG_BIT|CORE_BIT)
#define CHECK_STEP(call) do { int rc_=(call); if(rc_) return rc_; } while (0)
static int inspect(struct board *b, unsigned int level, unsigned int prot)
{
	u32 a, m, c, s, t, st, va, vm, expected, req;
	CHECK_STEP(regmap_read(b->spm, ASYNC_CTL, &a));
	CHECK_STEP(regmap_read(b->spm, MFG_CTL, &m));
	CHECK_STEP(regmap_read(b->spm, CORE_CTL, &c));
	CHECK_STEP(regmap_read(b->spm, STA_A, &s));
	CHECK_STEP(regmap_read(b->spm, STA_B, &t));
	CHECK_STEP(regmap_read(b->infra, 0x228, &st));
	CHECK_STEP(regmap_read(b->infra, 0x220, &req));
	expected=level==2 ? ASYNC_BIT|MFG_BIT : level ? ASYNC_BIT : 0;
	va=level ? 0xd : 0x12;
	vm=level==2 ? 0xd : 0x1112;
	if (b->count<5) pr_notice("domains level=%u con=%x/%x/%x status=%x/%x req=%x ack=%x\n",
		  level, a&31, m&0x111f, c&0x111f, (u32)(s&MASK_DOM), (u32)(t&MASK_DOM),
		  (u32)(req&PROTECT),(u32)(st&PROTECT));
	if ((a&31)!=va || (m&0x111f)!=vm || (c&0x111f)!=0x1112 ||
	    (s&MASK_DOM)!=expected || (t&MASK_DOM)!=expected ||
	    (st&PROTECT)!=prot || (req&PROTECT)!=prot)
		return -EUCLEAN;
	return constraints(b);
}
/* Simultaneously check both power status bits. Stop on hardware or
 * supply failure. Bound all waits, even when the secondary bit sticks. */
static int until(struct board *b, struct regmap *map, u32 reg, u32 mask, u32 need)
{
	u32 a, d;
	ktime_t end=ktime_add_us(ktime_get(),20000);
	for (;;) {
		CHECK_STEP(regmap_read(map,reg,&a));
		d=a;
		if (reg==STA_A)
			CHECK_STEP(regmap_read(map,STA_B,&d));
		if ((a&mask)==need && (d&mask)==need)
			return 0;
		if (ktime_compare(ktime_get(),end)>=0) {
			pr_notice("timeout reg=%x mask=%x want=%x seen=%x/%x\n",reg,mask,need,a&mask,d&mask);
			return -ETIMEDOUT;
		}
		usleep_range(10,25);
	}
}
static int ctl(struct board *b,u32 reg,u32 mask,bool set)
{
	int rc=regmap_update_bits(b->spm,reg,mask,set?mask:0);
	mb();
	return rc;
}
static int bus(struct board *b,u32 mask,bool protect)
{
	int rc=regmap_write(b->infra,protect?0x2a0:0x2a4,mask);
	mb();
	if (rc || !protect)
		return rc;
	return until(b,b->infra,0x228,mask,mask);
}
static int switch_pair(struct board *b,bool mfg,bool on)
{
	u32 reg=mfg?MFG_CTL:ASYNC_CTL;
	u32 bit=mfg?MFG_BIT:ASYNC_BIT;
	if (on) {
		CHECK_STEP(ctl(b,reg,4,true));
		CHECK_STEP(ctl(b,reg,8,true));
		CHECK_STEP(until(b,b->spm,STA_A,bit,bit));
		CHECK_STEP(ctl(b,reg,16,false));
		CHECK_STEP(ctl(b,reg,2,false));
		CHECK_STEP(ctl(b,reg,1,true));
		if (mfg) {
			CHECK_STEP(ctl(b,reg,256,false));
			CHECK_STEP(until(b,b->spm,reg,4096,0));
			CHECK_STEP(bus(b,PROTECT_B,false));
			CHECK_STEP(bus(b,PROTECT_A,false));
			CHECK_STEP(until(b,b->infra,0x228,PROTECT,0));
		}
	} else {
		if (mfg) {
			CHECK_STEP(bus(b,PROTECT_A,true));
			CHECK_STEP(bus(b,PROTECT_B,true));
			CHECK_STEP(until(b,b->infra,0x228,PROTECT,PROTECT));
			CHECK_STEP(ctl(b,reg,256,true));
			CHECK_STEP(until(b,b->spm,reg,4096,4096));
		}
		CHECK_STEP(ctl(b,reg,2,true));
		CHECK_STEP(ctl(b,reg,16,true));
		CHECK_STEP(ctl(b,reg,1,false));
		CHECK_STEP(ctl(b,reg,4,false));
		CHECK_STEP(ctl(b,reg,8,false));
		CHECK_STEP(until(b,b->spm,STA_A,bit,0));
	}
	return 0;
}

static int auto_init(struct board *b)
{
	static const struct { u32 reg, word; } init[] = {
#include "apm-table.h"
	};
	unsigned int i;
	u32 errors=0, before, after;
	CHECK_STEP(inspect(b,2,0));
	before=readl(b->cfg+0x1c);
	for (i=0;i<ARRAY_SIZE(init);i++) {
		mb();
		writel(init[i].word,b->cfg+init[i].reg);
		mb();
	}
	for (i=0;i<10;i++)
		if (readl(b->cfg+init[i].reg)!=init[i].word)
			errors |= BIT(i);
	after=readl(b->cfg+0x1c);
	if (b->count<5) pr_notice("HWAPM control readback mismatch=%x state=%x/%x\n",errors,before,after);
	b->mismatch |= errors;
	/* No jobs. Do not power down behind an active core. */
	CHECK_STEP(until(b,b->spm,STA_A,CORE_BIT,0));
	return inspect(b,2,0);
}

#undef CHECK_STEP
