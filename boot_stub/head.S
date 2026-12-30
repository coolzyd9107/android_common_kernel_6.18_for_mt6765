// SPDX-License-Identifier: 0BSD
// Generic short-lived EL1 identity map for the Zstd GKI decoder in the C4
// kernel reservation. Supports any ARM64 4K GKI Image up to 52 MiB.
// No MMIO. No device access. The intact GKI Image enters with SCTLR_EL1 restored.
.section .text.entry,"ax"
.global entry,check_ok,check_fail,cache_on,cache_off
entry:
 b start
 .word 0
 .quad 0x80000
 .quad 0x4780000
 .quad 10
 .zero 24
 .ascii "ARM\x64"
 .word 0
start:
 mov x19,x0
 mrs x9,CurrentEL
 cmp x9,#4
 b.ne check_fail
 mrs x20,sctlr_el1
 tbnz x20,#0,check_fail
 tbnz x20,#2,check_fail
 tbnz x20,#25,check_fail
 mrs x21,ttbr0_el1
 mrs x22,tcr_el1
 mrs x23,mair_el1
 mrs x24,ctr_el0
 ubfx x24,x24,#16,#4
 mov x9,#4
 lsl x24,x9,x24
 cmp x24,#256
 b.hi check_fail
 mov x9,#0x401e0000
 mov sp,x9
 // Materialize the three translation tables with uncached, aligned stores.
 bl make_map
 dsb sy
 mov x9,#0x40120000
 add x10,x9,#3,lsl #12
1:
 dc ivac,x9
 add x9,x9,x24
 cmp x9,x10
 b.lo 1b
 dsb sy
 mov x9,#0xff
 msr mair_el1,x9
 mov x9,#0x3519
 movk x9,#0x8099,lsl #16
 msr tcr_el1,x9
 mov x9,#0x40120000
 msr ttbr0_el1,x9
 isb
 tlbi vmalle1
 dsb sy
 isb
 orr x9,x20,#1
 orr x9,x9,#4
 orr x9,x9,#0x1000
 msr sctlr_el1,x9
 isb
cache_on:
 bl decode
 mov w25,w0
 // Clean and invalidate modified working data and decompressed output to PoC.
 mov x9,#0x40080000
 mov x10,#0x401e0000
 bl clean
 mov x9,#0x40200000
 mov x10,#0x43600000
 bl clean
 dsb sy
 msr sctlr_el1,x20
 isb
cache_off:
 tlbi vmalle1
 dsb sy
 isb
 msr ttbr0_el1,x21
 msr tcr_el1,x22
 msr mair_el1,x23
 isb
 ic iallu
 dsb sy
 isb
 cbnz w25,check_fail
check_ok:
 mov x0,x19
 mov x1,xzr
 mov x2,xzr
 mov x3,xzr
 b gki_entry
check_fail:
 wfe
 b check_fail
clean:
 dc civac,x9
 add x9,x9,x24
 cmp x9,x10
 b.lo clean
 ret
.section .c4payload,"a"
.global packed_data,packed_end
packed_data:
 .incbin "Image.zst"
packed_end:
