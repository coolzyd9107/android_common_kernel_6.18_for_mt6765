// SPDX-License-Identifier: GPL-2.0-only
/*
 * ARM64 NEON single-pass scanout blit directly into write-combined LK VRAM.
 * Caller must hold scoped_ksimd() and guarantee src/dst are 4-byte aligned,
 * width == 720 pixels (45 x 64-byte chunks per row).
 */
#include <asm/neon-intrinsics.h>
#include <linux/types.h>

void c4_neon_blit_rows(u8 *dst_base, u32 dst_pitch,
		       const u8 *src_base, u32 src_pitch,
		       u32 y_start, u32 y_end, bool swap_rb);

void c4_neon_blit_rows(u8 *dst_base, u32 dst_pitch,
		       const u8 *src_base, u32 src_pitch,
		       u32 y_start, u32 y_end, bool swap_rb)
{
	static const u8 rb_mask[16] = {
		2, 1, 0, 3, 6, 5, 4, 7, 10, 9, 8, 11, 14, 13, 12, 15
	};
	const uint8x16_t mask = vld1q_u8(rb_mask);
	const uint32x4_t alpha = vdupq_n_u32(0xff000000U);
	u32 y;

	for (y = y_start; y < y_end; y++) {
		const u8 *s = src_base + (size_t)y * src_pitch;
		u8 *d = dst_base + (size_t)y * dst_pitch;
		u32 off;

		if (swap_rb) {
			for (off = 0; off < 2880; off += 64) {
				if (off + 128 < 2880)
					__builtin_prefetch(s + off + 128, 0, 0);
				uint8x16_t a0 = vld1q_u8(s + off + 0);
				uint8x16_t a1 = vld1q_u8(s + off + 16);
				uint8x16_t a2 = vld1q_u8(s + off + 32);
				uint8x16_t a3 = vld1q_u8(s + off + 48);

				a0 = vreinterpretq_u8_u32(vorrq_u32(
					vreinterpretq_u32_u8(vqtbl1q_u8(a0, mask)), alpha));
				a1 = vreinterpretq_u8_u32(vorrq_u32(
					vreinterpretq_u32_u8(vqtbl1q_u8(a1, mask)), alpha));
				a2 = vreinterpretq_u8_u32(vorrq_u32(
					vreinterpretq_u32_u8(vqtbl1q_u8(a2, mask)), alpha));
				a3 = vreinterpretq_u8_u32(vorrq_u32(
					vreinterpretq_u32_u8(vqtbl1q_u8(a3, mask)), alpha));

				vst1q_u8(d + off + 0, a0);
				vst1q_u8(d + off + 16, a1);
				vst1q_u8(d + off + 32, a2);
				vst1q_u8(d + off + 48, a3);
			}
		} else {
			for (off = 0; off < 2880; off += 64) {
				if (off + 128 < 2880)
					__builtin_prefetch(s + off + 128, 0, 0);
				uint32x4_t a0 = vld1q_u32((const u32 *)(s + off + 0));
				uint32x4_t a1 = vld1q_u32((const u32 *)(s + off + 16));
				uint32x4_t a2 = vld1q_u32((const u32 *)(s + off + 32));
				uint32x4_t a3 = vld1q_u32((const u32 *)(s + off + 48));

				vst1q_u32((u32 *)(d + off + 0), vorrq_u32(a0, alpha));
				vst1q_u32((u32 *)(d + off + 16), vorrq_u32(a1, alpha));
				vst1q_u32((u32 *)(d + off + 32), vorrq_u32(a2, alpha));
				vst1q_u32((u32 *)(d + off + 48), vorrq_u32(a3, alpha));
			}
		}
	}
}
