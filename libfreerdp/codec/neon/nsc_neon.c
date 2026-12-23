/**
 * FreeRDP: A Remote Desktop Protocol Implementation
 * NSCodec Library - NEON Optimizations
 *
 * Copyright 2024 Armin Novak <anovak@thincast.com>
 * Copyright 2024 Thincast Technologies GmbH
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

#include <string.h>

#include <winpr/assert.h>
#include <winpr/cast.h>
#include <winpr/platform.h>
#include <winpr/sysinfo.h>
#include <freerdp/config.h>
#include <freerdp/codec/nsc.h>
#include <freerdp/log.h>

#include "../nsc_types.h"
#include "../nsc_decode.h"
#include "nsc_neon.h"

#include "../../core/simd.h"

#if defined(NEON_INTRINSICS_ENABLED)
#include <arm_neon.h>

typedef struct
{
	const BYTE* y;
	const BYTE* co;
	const BYTE* cg;
	const BYTE* a;
} NSC_ROW;

/* Duplicates each of the 8 chroma samples horizontally */
static inline uint8x16_t nsc_load16_chroma_subsampled(const BYTE* WINPR_RESTRICT src)
{
	const uint8x8_t value = vld1_u8(src);
	const uint8x8x2_t duplicated = vzip_u8(value, value);
	return vcombine_u8(duplicated.val[0], duplicated.val[1]);
}

/* Duplicates each of the 4 chroma samples horizontally */
static inline uint8x8_t nsc_load8_chroma_subsampled(const BYTE* WINPR_RESTRICT src)
{
	BYTE chunk[8] = WINPR_C_ARRAY_INIT;
	memcpy(chunk, src, 4);

	const uint8x8_t value = vld1_u8(chunk);
	return vzip_u8(value, value).val[0];
}

static inline uint8x8x3_t nsc_aycocg_to_bgr(uint8x8_t y, int8x8_t co, int8x8_t cg)
{
	const int16x8_t y_val = vreinterpretq_s16_u16(vmovl_u8(y));
	const int16x8_t y_minus_cg = vsubw_s8(y_val, cg);
	const uint8x8x3_t bgr = { { vqmovun_s16(vsubw_s8(y_minus_cg, co)),
		                        vqmovun_s16(vaddw_s8(y_val, cg)),
		                        vqmovun_s16(vaddw_s8(y_minus_cg, co)) } };
	return bgr;
}

static inline void nsc_decode16(BYTE* WINPR_RESTRICT dst, const NSC_ROW* WINPR_RESTRICT row,
                                size_t x, int8x16_t shift, BOOL subsampled)
{
	const uint8x16_t y = vld1q_u8(&row->y[x]);
	const uint8x16_t co_raw =
	    subsampled ? nsc_load16_chroma_subsampled(&row->co[x / 2]) : vld1q_u8(&row->co[x]);
	const uint8x16_t cg_raw =
	    subsampled ? nsc_load16_chroma_subsampled(&row->cg[x / 2]) : vld1q_u8(&row->cg[x]);
	const int8x16_t co = vreinterpretq_s8_u8(vshlq_u8(co_raw, shift));
	const int8x16_t cg = vreinterpretq_s8_u8(vshlq_u8(cg_raw, shift));

	const uint8x8x3_t low = nsc_aycocg_to_bgr(vget_low_u8(y), vget_low_s8(co), vget_low_s8(cg));
	const uint8x8x3_t high = nsc_aycocg_to_bgr(vget_high_u8(y), vget_high_s8(co), vget_high_s8(cg));
	const uint8x16x4_t bgra = { { vcombine_u8(low.val[0], high.val[0]),
		                          vcombine_u8(low.val[1], high.val[1]),
		                          vcombine_u8(low.val[2], high.val[2]), vld1q_u8(&row->a[x]) } };
	vst4q_u8(&dst[4 * x], bgra);
}

static inline void nsc_decode8(BYTE* WINPR_RESTRICT dst, const NSC_ROW* WINPR_RESTRICT row,
                               size_t x, int8x8_t shift, BOOL subsampled)
{
	const uint8x8_t co_raw =
	    subsampled ? nsc_load8_chroma_subsampled(&row->co[x / 2]) : vld1_u8(&row->co[x]);
	const uint8x8_t cg_raw =
	    subsampled ? nsc_load8_chroma_subsampled(&row->cg[x / 2]) : vld1_u8(&row->cg[x]);
	const int8x8_t co = vreinterpret_s8_u8(vshl_u8(co_raw, shift));
	const int8x8_t cg = vreinterpret_s8_u8(vshl_u8(cg_raw, shift));

	const uint8x8x3_t bgr = nsc_aycocg_to_bgr(vld1_u8(&row->y[x]), co, cg);
	const uint8x8x4_t bgra = { { bgr.val[0], bgr.val[1], bgr.val[2], vld1_u8(&row->a[x]) } };
	vst4_u8(&dst[4 * x], bgra);
}

static inline void nsc_decode_row(BYTE* WINPR_RESTRICT dst, const NSC_ROW* WINPR_RESTRICT row,
                                  size_t width, BYTE shift, BOOL subsampled)
{
	const int8x16_t vshift = vdupq_n_s8(WINPR_ASSERTING_INT_CAST(int8_t, shift));
	size_t x = 0;

	for (; x + 16 <= width; x += 16)
		nsc_decode16(dst, row, x, vshift, subsampled);

	for (; x + 8 <= width; x += 8)
		nsc_decode8(dst, row, x, vget_low_s8(vshift), subsampled);

	for (; x < width; x++)
	{
		const size_t cx = subsampled ? x / 2 : x;
		nsc_decode_pixel(&dst[4 * x], row->y[x], row->co[cx], row->cg[cx], row->a[x], shift);
	}
}

static BOOL nsc_decode_neon(NSC_CONTEXT* WINPR_RESTRICT context)
{
	if (!context)
		return FALSE;

	BYTE* WINPR_RESTRICT bmpdata = context->BitmapData;
	if (!bmpdata)
		return FALSE;

	const size_t width = context->width;
	const size_t height = context->height;
	const UINT64 required = 4ull * width * height;
	if (required > context->BitmapDataLength)
		return FALSE;

	WINPR_ASSERT(context->ColorLossLevel >= 1);
	/* colorloss recovery + YCoCg shift */
	const BYTE shift = WINPR_ASSERTING_INT_CAST(BYTE, context->ColorLossLevel - 1);
	const BOOL subsampled = context->ChromaSubsamplingLevel != 0;
	const size_t ystride = subsampled ? ROUND_UP_TO(width, 8) : width;
	const size_t cstride = subsampled ? ystride / 2 : width;
	BYTE* const* planes = context->priv->PlaneBuffers;

	for (size_t y = 0; y < height; y++)
	{
		const size_t cy = subsampled ? y / 2 : y;
		const NSC_ROW row = { .y = planes[0] + y * ystride,
			                  .co = planes[1] + cy * cstride,
			                  .cg = planes[2] + cy * cstride,
			                  .a = planes[3] + y * width };
		BYTE* dst = bmpdata + 4 * y * width;

		nsc_decode_row(dst, &row, width, shift, subsampled);
	}

	return TRUE;
}
#endif

void nsc_init_neon_int(NSC_CONTEXT* WINPR_RESTRICT context)
{
#if defined(NEON_INTRINSICS_ENABLED)
	WLog_VRB(PRIM_TAG, "NEON optimizations");
	PROFILER_RENAME(context->priv->prof_nsc_decode, "nsc_decode_neon")
	context->decode = nsc_decode_neon;
#else
	WLog_VRB(PRIM_TAG, "undefined WITH_SIMD or NEON intrinsics not available");
	WINPR_UNUSED(context);
#endif
}
