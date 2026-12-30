// SPDX-License-Identifier: GPL-2.0
// Generic ARM64 4K GKI Zstd decompressor stub for KeenPlus C4.
// Works with any intact prebuilt GKI Image up to 52 MiB uncompressed / 18 MiB compressed.
#include <linux/zstd.h>
#include "filter.h"
#include "memory.inc"
static uint64_t area[65536];
int decode(void){
 const size_t size=(uintptr_t)packed_end-(uintptr_t)packed_data;
 uint32_t *out=(uint32_t *)0x40200000UL;
 if(size<16 || size>0x01200000UL || !(packed_data[4]&4U))return 1;
 if(ZSTD_estimateDCtxSize()>sizeof(area))return 2;
 ZSTD_DCtx *ctx=ZSTD_initStaticDCtx(area,sizeof(area));
 if(!ctx)return 3;
 size_t n=ZSTD_decompressDCtx(ctx,out,0x03400000UL,packed_data,size);
 if(ZSTD_isError(n) || n<64 || n>0x03400000UL || (n&3U))return 4;
 filter(out,n/4,0);
 uint64_t img_size=(uint64_t)out[4] | ((uint64_t)out[5]<<32);
 /* Validate standard ARM64 4K LE GKI Image header (magic=ARM\x64, text_offset=0, flags=0xa) */
 if(out[14]!=0x644d5241U || out[2] || out[3] ||
    out[6]!=10U || out[7] || img_size<n || img_size>0x07600000ULL)return 5;
 return 0;
}
extern void check_fail(void);
void __warn_printk(const char *fmt,...){
 (void)fmt;
 check_fail();
 __builtin_unreachable();
}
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
 /* 0x40200000..0x43600000 (52 MiB) RW/XN output buffer */
 for(unsigned i=1;i<27;i++)l2[i]=(0x40000000UL+((uintptr_t)i<<21))|0x701UL|xn;
 /* 0x43600000..0x44800000 (18 MiB) RO/XN compressed payload */
 for(unsigned i=27;i<36;i++)l2[i]=(0x40000000UL+((uintptr_t)i<<21))|0x701UL|xn|ro;
}
