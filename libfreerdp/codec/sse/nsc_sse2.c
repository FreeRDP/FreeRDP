/**
 * FreeRDP: A Remote Desktop Protocol Implementation
 * NSCodec Library - SSE2 Optimizations
 *
 * Copyright 2012 Vic Lee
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

#include <winpr/assert.h>
#include <winpr/cast.h>
#include <winpr/platform.h>
#include <freerdp/config.h>

#include "../nsc_types.h"
#include "../nsc_decode.h"
#include "nsc_sse2.h"

#include "../../core/simd.h"
#include "../../primitives/sse/prim_avxsse.h"

#if defined(SSE_AVX_INTRINSICS_ENABLED)
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <xmmintrin.h>
#include <emmintrin.h>

#include <freerdp/codec/color.h>
#include <winpr/crt.h>
#include <winpr/sysinfo.h>

static BOOL nsc_decode_sse2_available(void)
{
	return IsProcessorFeaturePresent(PF_SSE2_INSTRUCTIONS_AVAILABLE);
}

static inline __m128i nsc_decode_load8_zero(const BYTE* WINPR_RESTRICT src, size_t offset)
{
	const __m128i zero = _mm_setzero_si128();
	const __m128i value = _mm_loadl_epi64(WINPR_PACKED_ALIGN_CAST(const __m128i*, &src[offset]));
	return _mm_unpacklo_epi8(value, zero);
}

static inline __m128i nsc_decode_restore_chroma(__m128i value, BYTE shift)
{
	value = _mm_slli_epi16(value, shift);
	value = _mm_slli_epi16(value, 8);
	return _mm_srai_epi16(value, 8);
}

static inline __m128i nsc_decode_load8_chroma(const BYTE* WINPR_RESTRICT src, size_t offset,
                                              BYTE shift)
{
	return nsc_decode_restore_chroma(nsc_decode_load8_zero(src, offset), shift);
}

static inline __m128i nsc_decode_load8_chroma_subsampled(const BYTE* WINPR_RESTRICT src,
                                                         size_t offset, BYTE shift)
{
	int chunk = 0;
	memcpy(&chunk, &src[offset], sizeof(chunk));

	const __m128i zero = _mm_setzero_si128();
	const __m128i packed = _mm_cvtsi32_si128(chunk);
	const __m128i duplicated = _mm_unpacklo_epi8(packed, packed);
	const __m128i value = _mm_unpacklo_epi8(duplicated, zero);
	return nsc_decode_restore_chroma(value, shift);
}

static inline void nsc_decode_store8_bgra(BYTE* WINPR_RESTRICT dst, __m128i b_val, __m128i g_val,
                                          __m128i r_val, __m128i a_val)
{
	const __m128i b8 = _mm_packus_epi16(b_val, b_val);
	const __m128i g8 = _mm_packus_epi16(g_val, g_val);
	const __m128i r8 = _mm_packus_epi16(r_val, r_val);
	const __m128i a8 = _mm_packus_epi16(a_val, a_val);
	const __m128i bg = _mm_unpacklo_epi8(b8, g8);
	const __m128i ra = _mm_unpacklo_epi8(r8, a8);

	_mm_storeu_si128(WINPR_PACKED_ALIGN_CAST(__m128i*, &dst[0]), _mm_unpacklo_epi16(bg, ra));
	_mm_storeu_si128(WINPR_PACKED_ALIGN_CAST(__m128i*, &dst[16]), _mm_unpackhi_epi16(bg, ra));
}

static BOOL nsc_decode_sse2_int(NSC_CONTEXT* WINPR_RESTRICT context)
{
	if (!context)
		return FALSE;

	BYTE* WINPR_RESTRICT bmpdata = context->BitmapData;
	if (!bmpdata)
		return FALSE;

	const UINT32 width = context->width;
	const UINT32 height = context->height;
	const UINT64 required = 4ull * width * height;
	if (required > context->BitmapDataLength)
		return FALSE;

	const UINT16 rw = ROUND_UP_TO(context->width, 8);
	WINPR_ASSERT(context->ColorLossLevel >= 1);
	const BYTE shift = WINPR_ASSERTING_INT_CAST(BYTE, context->ColorLossLevel - 1);
	const BOOL subsampled = context->ChromaSubsamplingLevel != 0;

	for (size_t y = 0; y < height; y++)
	{
		const BYTE* yplane = nullptr;
		const BYTE* coplane = nullptr;
		const BYTE* cgplane = nullptr;
		const BYTE* aplane = context->priv->PlaneBuffers[3] + y * width; /* A */
		BYTE* dst = bmpdata + y * width * 4;

		if (subsampled)
		{
			yplane = context->priv->PlaneBuffers[0] + y * rw;                /* Y */
			coplane = context->priv->PlaneBuffers[1] + (y >> 1) * (rw >> 1); /* Co */
			cgplane = context->priv->PlaneBuffers[2] + (y >> 1) * (rw >> 1); /* Cg */
		}
		else
		{
			yplane = context->priv->PlaneBuffers[0] + y * width;  /* Y */
			coplane = context->priv->PlaneBuffers[1] + y * width; /* Co */
			cgplane = context->priv->PlaneBuffers[2] + y * width; /* Cg */
		}

		UINT32 x = 0;
		for (; x + 8 <= width; x += 8)
		{
			const size_t cx = subsampled ? x / 2 : x;
			const __m128i y_val = nsc_decode_load8_zero(yplane, x);
			const __m128i co_val = subsampled
			                           ? nsc_decode_load8_chroma_subsampled(coplane, cx, shift)
			                           : nsc_decode_load8_chroma(coplane, cx, shift);
			const __m128i cg_val = subsampled
			                           ? nsc_decode_load8_chroma_subsampled(cgplane, cx, shift)
			                           : nsc_decode_load8_chroma(cgplane, cx, shift);
			const __m128i a_val = nsc_decode_load8_zero(aplane, x);
			const __m128i r_val = _mm_sub_epi16(_mm_add_epi16(y_val, co_val), cg_val);
			const __m128i g_val = _mm_add_epi16(y_val, cg_val);
			const __m128i b_val = _mm_sub_epi16(_mm_sub_epi16(y_val, co_val), cg_val);

			nsc_decode_store8_bgra(&dst[4ull * x], b_val, g_val, r_val, a_val);
		}

		for (; x < width; x++)
		{
			const size_t cx = subsampled ? x / 2 : x;
			const INT16 y_val = (INT16)yplane[x];
			const INT16 co_val = (INT16)(INT8)(((INT16)coplane[cx]) << shift);
			const INT16 cg_val = (INT16)(INT8)(((INT16)cgplane[cx]) << shift);
			const INT16 r_val = WINPR_ASSERTING_INT_CAST(int16_t, y_val + co_val - cg_val);
			const INT16 g_val = WINPR_ASSERTING_INT_CAST(int16_t, y_val + cg_val);
			const INT16 b_val = WINPR_ASSERTING_INT_CAST(int16_t, y_val - co_val - cg_val);
			BYTE* out = &dst[4ull * x];

			out[0] = MINMAX(b_val, 0, 0xFF);
			out[1] = MINMAX(g_val, 0, 0xFF);
			out[2] = MINMAX(r_val, 0, 0xFF);
			out[3] = aplane[x];
		}
	}

	return TRUE;
}

static inline size_t nsc_encode_next_bgrx32(const BYTE* src, __m128i* r_val, __m128i* g_val,
                                            __m128i* b_val, __m128i* a_val)
{
	*b_val = _mm_set_epi16(*(src + 28), *(src + 24), *(src + 20), *(src + 16), *(src + 12),
	                       *(src + 8), *(src + 4), *src);
	*g_val = _mm_set_epi16(*(src + 29), *(src + 25), *(src + 21), *(src + 17), *(src + 13),
	                       *(src + 9), *(src + 5), *(src + 1));
	*r_val = _mm_set_epi16(*(src + 30), *(src + 26), *(src + 22), *(src + 18), *(src + 14),
	                       *(src + 10), *(src + 6), *(src + 2));
	*a_val = _mm_set1_epi16(0xFF);
	return 32;
}

static inline size_t nsc_encode_next_bgra32(const BYTE* src, __m128i* r_val, __m128i* g_val,
                                            __m128i* b_val, __m128i* a_val)
{
	*b_val = _mm_set_epi16(*(src + 28), *(src + 24), *(src + 20), *(src + 16), *(src + 12),
	                       *(src + 8), *(src + 4), *src);
	*g_val = _mm_set_epi16(*(src + 29), *(src + 25), *(src + 21), *(src + 17), *(src + 13),
	                       *(src + 9), *(src + 5), *(src + 1));
	*r_val = _mm_set_epi16(*(src + 30), *(src + 26), *(src + 22), *(src + 18), *(src + 14),
	                       *(src + 10), *(src + 6), *(src + 2));
	*a_val = _mm_set_epi16(*(src + 31), *(src + 27), *(src + 23), *(src + 19), *(src + 15),
	                       *(src + 11), *(src + 7), *(src + 3));
	return 32;
}

static inline size_t nsc_encode_next_rgbx32(const BYTE* src, __m128i* r_val, __m128i* g_val,
                                            __m128i* b_val, __m128i* a_val)
{
	*r_val = _mm_set_epi16(*(src + 28), *(src + 24), *(src + 20), *(src + 16), *(src + 12),
	                       *(src + 8), *(src + 4), *src);
	*g_val = _mm_set_epi16(*(src + 29), *(src + 25), *(src + 21), *(src + 17), *(src + 13),
	                       *(src + 9), *(src + 5), *(src + 1));
	*b_val = _mm_set_epi16(*(src + 30), *(src + 26), *(src + 22), *(src + 18), *(src + 14),
	                       *(src + 10), *(src + 6), *(src + 2));
	*a_val = _mm_set1_epi16(0xFF);
	return 32;
}

static inline size_t nsc_encode_next_rgba32(const BYTE* src, __m128i* r_val, __m128i* g_val,
                                            __m128i* b_val, __m128i* a_val)
{
	*r_val = _mm_set_epi16(*(src + 28), *(src + 24), *(src + 20), *(src + 16), *(src + 12),
	                       *(src + 8), *(src + 4), *src);
	*g_val = _mm_set_epi16(*(src + 29), *(src + 25), *(src + 21), *(src + 17), *(src + 13),
	                       *(src + 9), *(src + 5), *(src + 1));
	*b_val = _mm_set_epi16(*(src + 30), *(src + 26), *(src + 22), *(src + 18), *(src + 14),
	                       *(src + 10), *(src + 6), *(src + 2));
	*a_val = _mm_set_epi16(*(src + 31), *(src + 27), *(src + 23), *(src + 19), *(src + 15),
	                       *(src + 11), *(src + 7), *(src + 3));
	return 32;
}

static inline size_t nsc_encode_next_bgr24(const BYTE* src, __m128i* r_val, __m128i* g_val,
                                           __m128i* b_val, __m128i* a_val)
{
	*b_val = _mm_set_epi16(*(src + 21), *(src + 18), *(src + 15), *(src + 12), *(src + 9),
	                       *(src + 6), *(src + 3), *src);
	*g_val = _mm_set_epi16(*(src + 22), *(src + 19), *(src + 16), *(src + 13), *(src + 10),
	                       *(src + 7), *(src + 4), *(src + 1));
	*r_val = _mm_set_epi16(*(src + 23), *(src + 20), *(src + 17), *(src + 14), *(src + 11),
	                       *(src + 8), *(src + 5), *(src + 2));
	*a_val = _mm_set1_epi16(0xFF);
	return 24;
}

static inline size_t nsc_encode_next_rgb24(const BYTE* src, __m128i* r_val, __m128i* g_val,
                                           __m128i* b_val, __m128i* a_val)
{
	*r_val = _mm_set_epi16(*(src + 21), *(src + 18), *(src + 15), *(src + 12), *(src + 9),
	                       *(src + 6), *(src + 3), *src);
	*g_val = _mm_set_epi16(*(src + 22), *(src + 19), *(src + 16), *(src + 13), *(src + 10),
	                       *(src + 7), *(src + 4), *(src + 1));
	*b_val = _mm_set_epi16(*(src + 23), *(src + 20), *(src + 17), *(src + 14), *(src + 11),
	                       *(src + 8), *(src + 5), *(src + 2));
	*a_val = _mm_set1_epi16(0xFF);
	return 24;
}

static inline size_t nsc_encode_next_bgr16(const BYTE* src, __m128i* r_val, __m128i* g_val,
                                           __m128i* b_val, __m128i* a_val)
{
	*b_val = _mm_set_epi16(
	    WINPR_ASSERTING_INT_CAST(INT16, ((*(src + 15)) & 0xF8) | ((*(src + 15)) >> 5)),
	    WINPR_ASSERTING_INT_CAST(INT16, ((*(src + 13)) & 0xF8) | ((*(src + 13)) >> 5)),
	    WINPR_ASSERTING_INT_CAST(INT16, ((*(src + 11)) & 0xF8) | ((*(src + 11)) >> 5)),
	    WINPR_ASSERTING_INT_CAST(INT16, ((*(src + 9)) & 0xF8) | ((*(src + 9)) >> 5)),
	    WINPR_ASSERTING_INT_CAST(INT16, ((*(src + 7)) & 0xF8) | ((*(src + 7)) >> 5)),
	    WINPR_ASSERTING_INT_CAST(INT16, ((*(src + 5)) & 0xF8) | ((*(src + 5)) >> 5)),
	    WINPR_ASSERTING_INT_CAST(INT16, ((*(src + 3)) & 0xF8) | ((*(src + 3)) >> 5)),
	    WINPR_ASSERTING_INT_CAST(INT16, ((*(src + 1)) & 0xF8) | ((*(src + 1)) >> 5)));
	*g_val = _mm_set_epi16(
	    WINPR_ASSERTING_INT_CAST(INT16,
	                             (((*(src + 15)) & 0x07) << 5) | (((*(src + 14)) & 0xE0) >> 3)),
	    WINPR_ASSERTING_INT_CAST(INT16,
	                             (((*(src + 13)) & 0x07) << 5) | (((*(src + 12)) & 0xE0) >> 3)),
	    WINPR_ASSERTING_INT_CAST(INT16,
	                             (((*(src + 11)) & 0x07) << 5) | (((*(src + 10)) & 0xE0) >> 3)),
	    WINPR_ASSERTING_INT_CAST(INT16,
	                             (((*(src + 9)) & 0x07) << 5) | (((*(src + 8)) & 0xE0) >> 3)),
	    WINPR_ASSERTING_INT_CAST(INT16,
	                             (((*(src + 7)) & 0x07) << 5) | (((*(src + 6)) & 0xE0) >> 3)),
	    WINPR_ASSERTING_INT_CAST(INT16,
	                             (((*(src + 5)) & 0x07) << 5) | (((*(src + 4)) & 0xE0) >> 3)),
	    WINPR_ASSERTING_INT_CAST(INT16,
	                             (((*(src + 3)) & 0x07) << 5) | (((*(src + 2)) & 0xE0) >> 3)),
	    WINPR_ASSERTING_INT_CAST(INT16, (((*(src + 1)) & 0x07) << 5) | (((*src) & 0xE0) >> 3)));
	*r_val = _mm_set_epi16(
	    WINPR_ASSERTING_INT_CAST(INT16,
	                             (((*(src + 14)) & 0x1F) << 3) | (((*(src + 14)) >> 2) & 0x07)),
	    WINPR_ASSERTING_INT_CAST(INT16,
	                             (((*(src + 12)) & 0x1F) << 3) | (((*(src + 12)) >> 2) & 0x07)),
	    WINPR_ASSERTING_INT_CAST(INT16,
	                             (((*(src + 10)) & 0x1F) << 3) | (((*(src + 10)) >> 2) & 0x07)),
	    WINPR_ASSERTING_INT_CAST(INT16,
	                             (((*(src + 8)) & 0x1F) << 3) | (((*(src + 8)) >> 2) & 0x07)),
	    WINPR_ASSERTING_INT_CAST(INT16,
	                             (((*(src + 6)) & 0x1F) << 3) | (((*(src + 6)) >> 2) & 0x07)),
	    WINPR_ASSERTING_INT_CAST(INT16,
	                             (((*(src + 4)) & 0x1F) << 3) | (((*(src + 4)) >> 2) & 0x07)),
	    WINPR_ASSERTING_INT_CAST(INT16,
	                             (((*(src + 2)) & 0x1F) << 3) | (((*(src + 2)) >> 2) & 0x07)),
	    WINPR_ASSERTING_INT_CAST(INT16, (((*src) & 0x1F) << 3) | (((*src) >> 2) & 0x07)));
	*a_val = _mm_set1_epi16(0xFF);
	return 16;
}

static inline size_t nsc_encode_next_rgb16(const BYTE* src, __m128i* r_val, __m128i* g_val,
                                           __m128i* b_val, __m128i* a_val)
{
	*r_val = _mm_set_epi16(WINPR_ASSERTING_INT_CAST(INT16, ((src[15] & 0xF8) | (src[15] >> 5))),
	                       WINPR_ASSERTING_INT_CAST(INT16, ((src[13] & 0xF8) | (src[13] >> 5))),
	                       WINPR_ASSERTING_INT_CAST(INT16, ((src[11] & 0xF8) | (src[11] >> 5))),
	                       WINPR_ASSERTING_INT_CAST(INT16, ((src[9] & 0xF8) | (src[9] >> 5))),
	                       WINPR_ASSERTING_INT_CAST(INT16, ((src[7] & 0xF8) | (src[7] >> 5))),
	                       WINPR_ASSERTING_INT_CAST(INT16, ((src[5] & 0xF8) | (src[5] >> 5))),
	                       WINPR_ASSERTING_INT_CAST(INT16, ((src[3] & 0xF8) | (src[3] >> 5))),
	                       WINPR_ASSERTING_INT_CAST(INT16, ((src[1] & 0xF8) | (src[1] >> 5))));
	*g_val = _mm_set_epi16(
	    WINPR_ASSERTING_INT_CAST(INT16,
	                             (((*(src + 15)) & 0x07) << 5) | (((*(src + 14)) & 0xE0) >> 3)),
	    WINPR_ASSERTING_INT_CAST(INT16,
	                             (((*(src + 13)) & 0x07) << 5) | (((*(src + 12)) & 0xE0) >> 3)),
	    WINPR_ASSERTING_INT_CAST(INT16,
	                             (((*(src + 11)) & 0x07) << 5) | (((*(src + 10)) & 0xE0) >> 3)),
	    WINPR_ASSERTING_INT_CAST(INT16,
	                             (((*(src + 9)) & 0x07) << 5) | (((*(src + 8)) & 0xE0) >> 3)),
	    WINPR_ASSERTING_INT_CAST(INT16,
	                             (((*(src + 7)) & 0x07) << 5) | (((*(src + 6)) & 0xE0) >> 3)),
	    WINPR_ASSERTING_INT_CAST(INT16,
	                             (((*(src + 5)) & 0x07) << 5) | (((*(src + 4)) & 0xE0) >> 3)),
	    WINPR_ASSERTING_INT_CAST(INT16,
	                             (((*(src + 3)) & 0x07) << 5) | (((*(src + 2)) & 0xE0) >> 3)),
	    WINPR_ASSERTING_INT_CAST(INT16, (((*(src + 1)) & 0x07) << 5) | (((*src) & 0xE0) >> 3)));
	*b_val = _mm_set_epi16(
	    WINPR_ASSERTING_INT_CAST(INT16,
	                             (((*(src + 14)) & 0x1F) << 3) | (((*(src + 14)) >> 2) & 0x07)),
	    WINPR_ASSERTING_INT_CAST(INT16,
	                             (((*(src + 12)) & 0x1F) << 3) | (((*(src + 12)) >> 2) & 0x07)),
	    WINPR_ASSERTING_INT_CAST(INT16,
	                             (((*(src + 10)) & 0x1F) << 3) | (((*(src + 10)) >> 2) & 0x07)),
	    WINPR_ASSERTING_INT_CAST(INT16,
	                             (((*(src + 8)) & 0x1F) << 3) | (((*(src + 8)) >> 2) & 0x07)),
	    WINPR_ASSERTING_INT_CAST(INT16,
	                             (((*(src + 6)) & 0x1F) << 3) | (((*(src + 6)) >> 2) & 0x07)),
	    WINPR_ASSERTING_INT_CAST(INT16,
	                             (((*(src + 4)) & 0x1F) << 3) | (((*(src + 4)) >> 2) & 0x07)),
	    WINPR_ASSERTING_INT_CAST(INT16,
	                             (((*(src + 2)) & 0x1F) << 3) | (((*(src + 2)) >> 2) & 0x07)),
	    WINPR_ASSERTING_INT_CAST(INT16, (((*src) & 0x1F) << 3) | (((*src) >> 2) & 0x07)));
	*a_val = _mm_set1_epi16(0xFF);
	return 16;
}

static inline size_t nsc_encode_next_a4(const BYTE* src, const BYTE* palette, __m128i* r_val,
                                        __m128i* g_val, __m128i* b_val, __m128i* a_val)
{
	BYTE idx[8] = WINPR_C_ARRAY_INIT;

	for (int shift = 7; shift >= 0; shift--)
	{
		idx[shift] = ((*src) >> shift) & 1;
		idx[shift] |= (((*(src + 1)) >> shift) & 1) << 1;
		idx[shift] |= (((*(src + 2)) >> shift) & 1) << 2;
		idx[shift] |= (((*(src + 3)) >> shift) & 1) << 3;
		idx[shift] *= 3;
	}

	*r_val = _mm_set_epi16(palette[idx[0]], palette[idx[1]], palette[idx[2]], palette[idx[3]],
	                       palette[idx[4]], palette[idx[5]], palette[idx[6]], palette[idx[7]]);
	*g_val = _mm_set_epi16(palette[idx[0] + 1], palette[idx[1] + 1], palette[idx[2] + 1],
	                       palette[idx[3] + 1], palette[idx[4] + 1], palette[idx[5] + 1],
	                       palette[idx[6] + 1], palette[idx[7] + 1]);
	*b_val = _mm_set_epi16(palette[idx[0] + 2], palette[idx[1] + 2], palette[idx[2] + 2],
	                       palette[idx[3] + 2], palette[idx[4] + 2], palette[idx[5] + 2],
	                       palette[idx[6] + 2], palette[idx[7] + 2]);
	*a_val = _mm_set1_epi16(0xFF);
	return 4;
}

static inline size_t nsc_encode_next_rgb8(const BYTE* src, const BYTE* palette, __m128i* r_val,
                                          __m128i* g_val, __m128i* b_val, __m128i* a_val)
{
	*r_val = _mm_set_epi16(palette[(*(src + 7ULL)) * 3ULL], palette[(*(src + 6ULL)) * 3ULL],
	                       palette[(*(src + 5ULL)) * 3ULL], palette[(*(src + 4ULL)) * 3ULL],
	                       palette[(*(src + 3ULL)) * 3ULL], palette[(*(src + 2ULL)) * 3ULL],
	                       palette[(*(src + 1ULL)) * 3ULL], palette[(*src) * 3ULL]);
	*g_val = _mm_set_epi16(
	    palette[(*(src + 7ULL)) * 3ULL + 1ULL], palette[(*(src + 6ULL)) * 3ULL + 1ULL],
	    palette[(*(src + 5ULL)) * 3ULL + 1ULL], palette[(*(src + 4ULL)) * 3ULL + 1ULL],
	    palette[(*(src + 3ULL)) * 3ULL + 1ULL], palette[(*(src + 2ULL)) * 3ULL + 1ULL],
	    palette[(*(src + 1ULL)) * 3ULL + 1ULL], palette[(*src) * 3ULL + 1ULL]);
	*b_val = _mm_set_epi16(
	    palette[(*(src + 7ULL)) * 3ULL + 2ULL], palette[(*(src + 6ULL)) * 3ULL + 2ULL],
	    palette[(*(src + 5ULL)) * 3ULL + 2ULL], palette[(*(src + 4ULL)) * 3ULL + 2ULL],
	    palette[(*(src + 3ULL)) * 3ULL + 2ULL], palette[(*(src + 2ULL)) * 3ULL + 2ULL],
	    palette[(*(src + 1ULL)) * 3ULL + 2ULL], palette[(*src) * 3ULL + 2ULL]);
	*a_val = _mm_set1_epi16(0xFF);
	return 8;
}

static inline size_t nsc_encode_next_rgba(UINT32 format, const BYTE* src, const BYTE* palette,
                                          __m128i* r_val, __m128i* g_val, __m128i* b_val,
                                          __m128i* a_val)
{
	switch (format)
	{
		case PIXEL_FORMAT_BGRX32:
			return nsc_encode_next_bgrx32(src, r_val, g_val, b_val, a_val);

		case PIXEL_FORMAT_BGRA32:
			return nsc_encode_next_bgra32(src, r_val, g_val, b_val, a_val);

		case PIXEL_FORMAT_RGBX32:
			return nsc_encode_next_rgbx32(src, r_val, g_val, b_val, a_val);

		case PIXEL_FORMAT_RGBA32:
			return nsc_encode_next_rgba32(src, r_val, g_val, b_val, a_val);

		case PIXEL_FORMAT_BGR24:
			return nsc_encode_next_bgr24(src, r_val, g_val, b_val, a_val);

		case PIXEL_FORMAT_RGB24:
			return nsc_encode_next_rgb24(src, r_val, g_val, b_val, a_val);

		case PIXEL_FORMAT_BGR16:
			return nsc_encode_next_bgr16(src, r_val, g_val, b_val, a_val);

		case PIXEL_FORMAT_RGB16:
			return nsc_encode_next_rgb16(src, r_val, g_val, b_val, a_val);

		case PIXEL_FORMAT_A4:
			return nsc_encode_next_a4(src, palette, r_val, g_val, b_val, a_val);

		case PIXEL_FORMAT_RGB8:
			return nsc_encode_next_rgb8(src, palette, r_val, g_val, b_val, a_val);

		default:
			return 0;
	}
}

static BOOL nsc_encode_argb_to_aycocg_sse2(NSC_CONTEXT* context, const BYTE* data, UINT32 scanline)
{
	size_t y = 0;

	if (!context || !data || (scanline == 0))
		return FALSE;

	const UINT16 tempWidth = ROUND_UP_TO(context->width, 8);
	const UINT16 rw = (context->ChromaSubsamplingLevel > 0 ? tempWidth : context->width);

	const BYTE ccl = WINPR_ASSERTING_INT_CAST(BYTE, context->ColorLossLevel);

	const UINT16 w = context->width - context->width % 8;
	const UINT32 bpp = FreeRDPGetBytesPerPixel(context->format);
	switch (context->format)
	{
		case PIXEL_FORMAT_A4:
		case PIXEL_FORMAT_RGB8:
			if (!context->palette)
				return FALSE;
			break;
		default:
			break;
	}

	for (; y < context->height; y++)
	{
		const BYTE* src = data + (context->height - 1 - y) * scanline;
		BYTE* yplane = context->priv->PlaneBuffers[0] + y * rw;
		BYTE* coplane = context->priv->PlaneBuffers[1] + y * rw;
		BYTE* cgplane = context->priv->PlaneBuffers[2] + y * rw;
		BYTE* aplane = context->priv->PlaneBuffers[3] + y * context->width;

		UINT16 x = 0;
		for (; x < w; x += 8)
		{
			__m128i r_val = WINPR_C_ARRAY_INIT;
			__m128i g_val = WINPR_C_ARRAY_INIT;
			__m128i b_val = WINPR_C_ARRAY_INIT;
			__m128i a_val = WINPR_C_ARRAY_INIT;

			const size_t rc = nsc_encode_next_rgba(context->format, src, context->palette, &r_val,
			                                       &g_val, &b_val, &a_val);
			src += rc;

			__m128i y_val = _mm_srai_epi16(r_val, 2);
			y_val = _mm_add_epi16(y_val, _mm_srai_epi16(g_val, 1));
			y_val = _mm_add_epi16(y_val, _mm_srai_epi16(b_val, 2));
			__m128i co_val = _mm_sub_epi16(r_val, b_val);
			co_val = _mm_srai_epi16(co_val, ccl);
			__m128i cg_val = _mm_sub_epi16(g_val, _mm_srai_epi16(r_val, 1));
			cg_val = _mm_sub_epi16(cg_val, _mm_srai_epi16(b_val, 1));
			cg_val = _mm_srai_epi16(cg_val, ccl);
			y_val = _mm_packus_epi16(y_val, y_val);
			STORE_SI128(yplane, y_val);
			co_val = _mm_packs_epi16(co_val, co_val);
			STORE_SI128(coplane, co_val);
			cg_val = _mm_packs_epi16(cg_val, cg_val);
			STORE_SI128(cgplane, cg_val);
			a_val = _mm_packus_epi16(a_val, a_val);
			STORE_SI128(aplane, a_val);
			yplane += 8;
			coplane += 8;
			cgplane += 8;
			aplane += 8;
		}
		for (; x < context->width; x++)
		{
			BYTE r_val = 0;
			BYTE g_val = 0;
			BYTE b_val = 0;
			BYTE a_val = 0;

			if (context->format == PIXEL_FORMAT_A4)
			{
				const int shift = (7 - (x % 8));
				BYTE idx = ((*src) >> shift) & 1;
				idx |= (((*(src + 1)) >> shift) & 1) << 1;
				idx |= (((*(src + 2)) >> shift) & 1) << 2;
				idx |= (((*(src + 3)) >> shift) & 1) << 3;
				idx *= 3;
				r_val = context->palette[idx];
				g_val = context->palette[idx + 1];
				b_val = context->palette[idx + 2];
				a_val = 0xFF;
				if (shift == 0)
					src += 4;
			}
			else if (context->format == PIXEL_FORMAT_RGB8)
			{
				const size_t idx = (*src) * 3ull;
				r_val = context->palette[idx];
				g_val = context->palette[idx + 1];
				b_val = context->palette[idx + 2];
				a_val = 0xFF;
				src++;
			}
			else
			{
				const UINT32 color = FreeRDPReadColor(src, context->format);
				src += bpp;

				FreeRDPSplitColor(color, context->format, &r_val, &g_val, &b_val, &a_val, nullptr);
			}

			*yplane++ = (BYTE)((r_val >> 2) + (g_val >> 1) + (b_val >> 2));
			/* Perform color loss reduction here */
			*coplane++ = (BYTE)((r_val - b_val) >> ccl);
			*cgplane++ = (BYTE)((-(r_val >> 1) + g_val - (b_val >> 1)) >> ccl);
			*aplane++ = a_val;
		}

		if (context->ChromaSubsamplingLevel > 0 && (context->width % 2) == 1)
		{
			context->priv->PlaneBuffers[0][y * rw + context->width] =
			    context->priv->PlaneBuffers[0][y * rw + context->width - 1];
			context->priv->PlaneBuffers[1][y * rw + context->width] =
			    context->priv->PlaneBuffers[1][y * rw + context->width - 1];
			context->priv->PlaneBuffers[2][y * rw + context->width] =
			    context->priv->PlaneBuffers[2][y * rw + context->width - 1];
		}
	}

	if (context->ChromaSubsamplingLevel > 0 && (y % 2) == 1)
	{
		BYTE* yplane = context->priv->PlaneBuffers[0] + y * rw;
		BYTE* coplane = context->priv->PlaneBuffers[1] + y * rw;
		BYTE* cgplane = context->priv->PlaneBuffers[2] + y * rw;
		CopyMemory(yplane, yplane - rw, rw);
		CopyMemory(coplane, coplane - rw, rw);
		CopyMemory(cgplane, cgplane - rw, rw);
	}

	return TRUE;
}

static BOOL nsc_encode_subsampling_sse2(NSC_CONTEXT* context)
{
	__m128i mask = _mm_set1_epi16(0xFF);
	const UINT32 tempWidth = ROUND_UP_TO(context->width, 8);
	const UINT32 tempHeight = ROUND_UP_TO(context->height, 2);

	if (tempHeight == 0)
		return FALSE;

	if (tempWidth > context->priv->PlaneBuffersLength / tempHeight)
		return FALSE;

	for (size_t y = 0; y < tempHeight >> 1; y++)
	{
		BYTE* co_dst = context->priv->PlaneBuffers[1] + y * (tempWidth >> 1);
		BYTE* cg_dst = context->priv->PlaneBuffers[2] + y * (tempWidth >> 1);
		INT8* co_src0 = (INT8*)context->priv->PlaneBuffers[1] + (y << 1) * tempWidth;
		INT8* co_src1 = co_src0 + tempWidth;
		INT8* cg_src0 = (INT8*)context->priv->PlaneBuffers[2] + (y << 1) * tempWidth;
		INT8* cg_src1 = cg_src0 + tempWidth;

		for (UINT32 x = 0; x < tempWidth >> 1; x += 8)
		{
			{
				__m128i t = LOAD_SI128(co_src0);
				t = _mm_avg_epu8(t, LOAD_SI128(co_src1));
				__m128i val = _mm_and_si128(_mm_srli_si128(t, 1), mask);
				val = _mm_avg_epu16(val, _mm_and_si128(t, mask));
				val = _mm_packus_epi16(val, val);
				STORE_SI128(co_dst, val);
				co_dst += 8;
				co_src0 += 16;
				co_src1 += 16;
			}
			{
				__m128i t = LOAD_SI128(cg_src0);
				t = _mm_avg_epu8(t, LOAD_SI128(cg_src1));
				__m128i val = _mm_and_si128(_mm_srli_si128(t, 1), mask);
				val = _mm_avg_epu16(val, _mm_and_si128(t, mask));
				val = _mm_packus_epi16(val, val);
				STORE_SI128(cg_dst, val);
				cg_dst += 8;
				cg_src0 += 16;
				cg_src1 += 16;
			}
		}
	}
	return TRUE;
}

static BOOL nsc_encode_sse2(NSC_CONTEXT* WINPR_RESTRICT context, const BYTE* WINPR_RESTRICT data,
                            UINT32 scanline)
{
	if (!nsc_encode_argb_to_aycocg_sse2(context, data, scanline))
		return FALSE;

	if (context->ChromaSubsamplingLevel > 0)
		return nsc_encode_subsampling_sse2(context);

	return TRUE;
}
#endif

BOOL nsc_decode(NSC_CONTEXT* WINPR_RESTRICT context)
{
#if defined(SSE_AVX_INTRINSICS_ENABLED)
	if (nsc_decode_sse2_available())
		return nsc_decode_sse2_int(context);
#endif
	return nsc_decode_scalar(context);
}

void nsc_init_sse2_int(NSC_CONTEXT* WINPR_RESTRICT context)
{
#if defined(SSE_AVX_INTRINSICS_ENABLED)
	WLog_VRB(PRIM_TAG, "SSE2/SSE3 optimizations");
	PROFILER_RENAME(context->priv->prof_nsc_encode, "nsc_encode_sse2")
	context->encode = nsc_encode_sse2;
#else
	WLog_VRB(PRIM_TAG, "undefined WITH_SIMD or SSE2 intrinsics not available");
	WINPR_UNUSED(context);
#endif
}
