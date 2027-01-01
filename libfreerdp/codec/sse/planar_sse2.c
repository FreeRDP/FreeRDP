/**
 * FreeRDP: A Remote Desktop Protocol Implementation
 * RDP6 Planar Codec SSE2 Optimizations
 *
 * Copyright 2026 Caomengxuan Cao <114896873+caomengxuan666@users.noreply.github.com>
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

#include <winpr/cast.h>

#include "../planar_delta.h"
#include "planar_sse2.h"
#include "../../core/simd.h"

#if defined(SSE_AVX_INTRINSICS_ENABLED)
#include <emmintrin.h>
#include <winpr/sysinfo.h>
#endif

#if defined(SSE_AVX_INTRINSICS_ENABLED)
static BOOL planar_delta_encode_sse2_available(void)
{
	return IsProcessorFeaturePresent(PF_SSE2_INSTRUCTIONS_AVAILABLE);
}

static inline __m128i planar_load(const BYTE* src)
{
	return _mm_loadu_si128(WINPR_PACKED_ALIGN_CAST(const __m128i*, src));
}

static inline void planar_store(BYTE* dst, __m128i value)
{
	_mm_storeu_si128(WINPR_PACKED_ALIGN_CAST(__m128i*, dst), value);
}

static void planar_delta_decode_sse2(BYTE* plane, size_t width, size_t height)
{
	const __m128i one = _mm_set1_epi8(0x01);
	const __m128i low = _mm_set1_epi8(0x7F);

	for (size_t y = 1; y < height; y++)
	{
		const BYTE* WINPR_RESTRICT above = &plane[(y - 1) * width];
		BYTE* WINPR_RESTRICT row = &plane[y * width];
		size_t x = 0;

		for (; width - x >= 16; x += 16)
		{
			const __m128i delta = planar_load(&row[x]);
			const __m128i half = _mm_and_si128(_mm_srli_epi16(delta, 1), low);
			const __m128i sign = _mm_sub_epi8(_mm_setzero_si128(), _mm_and_si128(delta, one));
			const __m128i value = _mm_add_epi8(planar_load(&above[x]), _mm_xor_si128(half, sign));
			planar_store(&row[x], value);
		}

		planar_delta_decode_row_scalar(row, above, x, width);
	}
}

static void planar_interleave_sse2(BYTE* WINPR_RESTRICT dst, ptrdiff_t step,
                                   const BYTE* const planes[4], size_t width, size_t height)
{
	/* The byte of a fourth plane that is missing. Set in the pixels: the unpack of a constant 0xFF
	 * is something that clang makes twice as long. */
	const __m128i fill = planes[3] ? _mm_setzero_si128() : _mm_slli_epi32(_mm_set1_epi32(0xFF), 24);

	for (size_t y = 0; y < height; y++)
	{
		const size_t offset = y * width;
		size_t x = 0;

		for (; width - x >= 16; x += 16)
		{
			const __m128i first = planar_load(&planes[0][offset + x]);
			const __m128i second = planar_load(&planes[1][offset + x]);
			const __m128i third = planar_load(&planes[2][offset + x]);
			const __m128i fourth =
			    planes[3] ? planar_load(&planes[3][offset + x]) : _mm_setzero_si128();

			const __m128i low0 = _mm_unpacklo_epi8(first, second);
			const __m128i low1 = _mm_unpackhi_epi8(first, second);
			const __m128i high0 = _mm_unpacklo_epi8(third, fourth);
			const __m128i high1 = _mm_unpackhi_epi8(third, fourth);
			BYTE* pixels = &dst[4 * x];
			planar_store(&pixels[0], _mm_or_si128(_mm_unpacklo_epi16(low0, high0), fill));
			planar_store(&pixels[16], _mm_or_si128(_mm_unpackhi_epi16(low0, high0), fill));
			planar_store(&pixels[32], _mm_or_si128(_mm_unpacklo_epi16(low1, high1), fill));
			planar_store(&pixels[48], _mm_or_si128(_mm_unpackhi_epi16(low1, high1), fill));
		}

		planar_interleave_row_scalar(dst, planes, offset, x, width);
		dst += step;
	}
}
#endif

void planar_init_sse2_int(WINPR_ATTR_UNUSED PLANAR_DECODE_FUNCTIONS* WINPR_RESTRICT decode)
{
#if defined(SSE_AVX_INTRINSICS_ENABLED)
	WLog_VRB(PRIM_TAG, "SSE2 optimizations");
	decode->deltaDecode = planar_delta_decode_sse2;
	decode->interleave = planar_interleave_sse2;
#else
	WLog_VRB(PRIM_TAG, "undefined WITH_SIMD or SSE2 intrinsics not available");
#endif
}

void planar_delta_encode(const BYTE* WINPR_RESTRICT src, const BYTE* WINPR_RESTRICT reference,
                         BYTE* WINPR_RESTRICT dst, size_t count)
{
#if defined(SSE_AVX_INTRINSICS_ENABLED)
	if (planar_delta_encode_sse2_available())
	{
		size_t offset = 0;
		const __m128i zero = _mm_setzero_si128();

		while ((count - offset) >= 16)
		{
			const __m128i current =
			    _mm_loadu_si128(WINPR_PACKED_ALIGN_CAST(const __m128i*, &src[offset]));
			const __m128i previous =
			    _mm_loadu_si128(WINPR_PACKED_ALIGN_CAST(const __m128i*, &reference[offset]));
			const __m128i delta = _mm_sub_epi8(current, previous);
			const __m128i sign = _mm_cmplt_epi8(delta, zero);
			const __m128i doubled = _mm_add_epi8(delta, delta);
			const __m128i zigzag = _mm_xor_si128(doubled, sign);
			_mm_storeu_si128(WINPR_PACKED_ALIGN_CAST(__m128i*, &dst[offset]), zigzag);
			offset += 16;
		}

		if (offset < count)
		{
			freerdp_bitmap_planar_delta_encode_scalar(&src[offset], &reference[offset],
			                                          &dst[offset], count - offset);
		}
		return;
	}
#endif
	freerdp_bitmap_planar_delta_encode_scalar(src, reference, dst, count);
}
