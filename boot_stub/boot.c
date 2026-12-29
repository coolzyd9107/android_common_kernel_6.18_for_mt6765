// SPDX-License-Identifier: GPL-2.0
// Engineering boot test. Only the original Image is passed to Linux.
#include <linux/zstd.h>
#include "filter.h"
#include "memory.inc"
static uint64_t area[65536];
int decode(void){
 const size_t size=(uintptr_t)packed_end-(uintptr_t)packed_data;
 const size_t length=43465216;
 uint32_t *out=(uint32_t *)0x40200000UL;
 if(size!=13612564 || !(packed_data[4]&4U))return 1;
 if(ZSTD_estimateDCtxSize()>sizeof(area))return 2;
 ZSTD_DCtx *ctx=ZSTD_initStaticDCtx(area,sizeof(area));
 if(!ctx)return 3;
 size_t n=ZSTD_decompressDCtx(ctx,out,length,packed_data,size);
 if(n!=length)return 4;
 filter(out,n/4,0);
 if(out[14]!=0x644d5241 || out[4]!=0x2a20000 || out[5] || out[6]!=10 || out[7] || out[2] || out[3])return 5;
 return 0;
}
// A kernel diagnostic cannot be printed before the guest has a console.
// Treat any internal warning as a fatal decompression failure.
extern void check_fail(void);
void __warn_printk(const char *fmt,...){
 (void)fmt;
 check_fail();
 __builtin_unreachable();
}
// Normal WBWA memory; EL0 access denied, text RO+X and all data XN.
// First level index 1 covers the 1 GiB window starting at 0x40000000.
extern const char text_end[];
void make_map(void){
 volatile uint64_t *l1=(void*)0x40120000UL;
 volatile uint64_t *l2=(void*)0x40121000UL;
 volatile uint64_t *l3=(void*)0x40122000UL;
 const uint64_t xn=(3ULL<<53),ro=1ULL<<7,uxn=1ULL<<54;
 for(unsigned i=0;i<512;i++){l1[i]=0;l2[i]=0;l3[i]=0;}
 l1[1]=0x40121003UL;
 l2[0]=0x40122003UL;
 for(unsigned i=128;i<480;i++){
  uintptr_t addr=0x40000000UL+((uintptr_t)i<<12);
  l3[i]=addr|0x703UL|(addr<(uintptr_t)text_end?(ro|uxn):xn);
 }
 for(unsigned i=1;i<22;i++)l2[i]=(0x40000000UL+((uintptr_t)i<<21))|0x701UL|xn;
 for(unsigned i=24;i<31;i++)l2[i]=(0x40000000UL+((uintptr_t)i<<21))|0x701UL|xn|ro;
}
