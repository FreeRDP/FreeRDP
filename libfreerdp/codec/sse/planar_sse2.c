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
#endif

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
