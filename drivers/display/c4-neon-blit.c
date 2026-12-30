// SPDX-License-Identifier: GPL-2.0-only
/*
 * ARM64 NEON non-temporal streaming scanout blit directly into write-combined
 * LK VRAM. Uses LDNP/STNP 32-byte pairs to avoid polluting Cortex-A53's 512 KiB
 * L2 cache with 3.69 MiB/frame pixel traffic while sustaining full DRAM burst
 * bandwidth. Caller must hold scoped_ksimd() and guarantee width == 720 pixels
 * (45 x 64-byte chunks per row).
 */
#include <linux/types.h>

void c4_neon_blit_rows(u8 *dst_base, u32 dst_pitch,
		       const u8 *src_base, u32 src_pitch,
		       u32 y_start, u32 y_end, bool swap_rb);

void c4_neon_blit_rows(u8 *dst_base, u32 dst_pitch,
		       const u8 *src_base, u32 src_pitch,
		       u32 y_start, u32 y_end, bool swap_rb)
{
	static const u8 rb_mask[16] __aligned(16) = {
		2, 1, 0, 3, 6, 5, 4, 7, 10, 9, 8, 11, 14, 13, 12, 15
	};
	u32 y;

	for (y = y_start; y < y_end; y++) {
		const u8 *s = src_base + (size_t)y * src_pitch;
		u8 *d = dst_base + (size_t)y * dst_pitch;
		u32 chunks = 45; /* 45 * 64 = 2880 bytes = 720 * 4 */

		if (swap_rb) {
			asm volatile(
				"ld1	{v4.16b}, [%[mask]]\n\t"
				"movi	v5.4s, #0xff, lsl #24\n\t"
				"1:\n\t"
				"prfm	pldl1strm, [%[s], #256]\n\t"
				"ldnp	q0, q1, [%[s], #0]\n\t"
				"ldnp	q2, q3, [%[s], #32]\n\t"
				"add	%[s], %[s], #64\n\t"
				"tbl	v0.16b, {v0.16b}, v4.16b\n\t"
				"tbl	v1.16b, {v1.16b}, v4.16b\n\t"
				"tbl	v2.16b, {v2.16b}, v4.16b\n\t"
				"tbl	v3.16b, {v3.16b}, v4.16b\n\t"
				"orr	v0.16b, v0.16b, v5.16b\n\t"
				"orr	v1.16b, v1.16b, v5.16b\n\t"
				"orr	v2.16b, v2.16b, v5.16b\n\t"
				"orr	v3.16b, v3.16b, v5.16b\n\t"
				"stnp	q0, q1, [%[d], #0]\n\t"
				"stnp	q2, q3, [%[d], #32]\n\t"
				"add	%[d], %[d], #64\n\t"
				"subs	%w[n], %w[n], #1\n\t"
				"b.ne	1b\n\t"
				: [s] "+r" (s), [d] "+r" (d), [n] "+r" (chunks)
				: [mask] "r" (rb_mask)
				: "v0", "v1", "v2", "v3", "v4", "v5", "cc", "memory"
			);
		} else {
			asm volatile(
				"movi	v5.4s, #0xff, lsl #24\n\t"
				"1:\n\t"
				"prfm	pldl1strm, [%[s], #256]\n\t"
				"ldnp	q0, q1, [%[s], #0]\n\t"
				"ldnp	q2, q3, [%[s], #32]\n\t"
				"add	%[s], %[s], #64\n\t"
				"orr	v0.16b, v0.16b, v5.16b\n\t"
				"orr	v1.16b, v1.16b, v5.16b\n\t"
				"orr	v2.16b, v2.16b, v5.16b\n\t"
				"orr	v3.16b, v3.16b, v5.16b\n\t"
				"stnp	q0, q1, [%[d], #0]\n\t"
				"stnp	q2, q3, [%[d], #32]\n\t"
				"add	%[d], %[d], #64\n\t"
				"subs	%w[n], %w[n], #1\n\t"
				"b.ne	1b\n\t"
				: [s] "+r" (s), [d] "+r" (d), [n] "+r" (chunks)
				:
				: "v0", "v1", "v2", "v3", "v5", "cc", "memory"
			);
		}
	}
}
