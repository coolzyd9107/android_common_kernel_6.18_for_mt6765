// QEMU-only handoff model for C4 LK.
.text
.global _start
_start:
 mov x0,#0x47880000
 mov x1,xzr
 mov x2,xzr
 mov x3,xzr
 b _start + 0x1000
