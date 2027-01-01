/**
 * FreeRDP: A Remote Desktop Protocol Implementation
 * RDP6 Planar Codec: NEON optimizations
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */
#include <freerdp/config.h>

#include "planar_neon.h"
#include "../../core/simd.h"

#if defined(NEON_INTRINSICS_ENABLED)
#include <arm_neon.h>

static void planar_delta_decode_neon(BYTE* plane, size_t width, size_t height)
{
	const uint8x16_t one = vdupq_n_u8(0x01);

	for (size_t y = 1; y < height; y++)
	{
		const BYTE* WINPR_RESTRICT above = &plane[(y - 1) * width];
		BYTE* WINPR_RESTRICT row = &plane[y * width];
		size_t x = 0;

		for (; width - x >= 16; x += 16)
		{
			const uint8x16_t delta = vld1q_u8(&row[x]);
			const uint8x16_t half = vshrq_n_u8(delta, 1);
			const uint8x16_t sign = vtstq_u8(delta, one);
			vst1q_u8(&row[x], vaddq_u8(vld1q_u8(&above[x]), veorq_u8(half, sign)));
		}

		planar_delta_decode_row_scalar(row, above, x, width);
	}
}

static void planar_interleave_neon(BYTE* WINPR_RESTRICT dst, ptrdiff_t step,
                                   const BYTE* const planes[4], size_t width, size_t height)
{
	uint8x16x4_t pixels;
	pixels.val[3] = vdupq_n_u8(0xFF);

	for (size_t y = 0; y < height; y++)
	{
		const size_t offset = y * width;
		size_t x = 0;

		for (; width - x >= 16; x += 16)
		{
			pixels.val[0] = vld1q_u8(&planes[0][offset + x]);
			pixels.val[1] = vld1q_u8(&planes[1][offset + x]);
			pixels.val[2] = vld1q_u8(&planes[2][offset + x]);
			if (planes[3])
				pixels.val[3] = vld1q_u8(&planes[3][offset + x]);
			vst4q_u8(&dst[4 * x], pixels);
		}

		planar_interleave_row_scalar(dst, planes, offset, x, width);
		dst += step;
	}
}
#endif

void planar_init_neon_int(WINPR_ATTR_UNUSED PLANAR_DECODE_FUNCTIONS* WINPR_RESTRICT decode)
{
#if defined(NEON_INTRINSICS_ENABLED)
	WLog_VRB(PRIM_TAG, "NEON optimizations");
	decode->deltaDecode = planar_delta_decode_neon;
	decode->interleave = planar_interleave_neon;
#else
	WLog_VRB(PRIM_TAG, "undefined WITH_SIMD or NEON intrinsics not available");
#endif
}
