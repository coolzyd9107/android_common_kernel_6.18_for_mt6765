// SPDX-License-Identifier: 0BSD
// Reversible ARM64 BCJ filter adapted from XZ Embedded lib/xz/xz_dec_bcj.c.
#ifndef __KERNEL__
#include <stdint.h>
#include <stddef.h>
#endif
static inline void filter(uint32_t *words,size_t n,int encode){
 for(size_t i=0;i<n;i++) {
  uint32_t v=words[i],pos=(uint32_t)i;
  if(v>>26==0x25){
   uint32_t a=encode?v+pos:v-pos;
   words[i]=0x94000000|(a&0x3ffffff);
  }else if((v&0x9f000000)==0x90000000){
   uint32_t a=((v>>29)&3)|((v>>3)&0x1ffffc);
   if((a+0x20000)&0x1c0000)continue;
   a=encode?a+(pos>>10):a-(pos>>10);
   words[i]=(v&0x9000001f)|((a&3)<<29)|((a&0x3fffc)<<3)|((0u-(a&0x20000))&0xe00000);
  }
 }
}
