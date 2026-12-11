/**
 * FreeRDP: A Remote Desktop Protocol Implementation
 * Primitives copy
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

#ifndef FREERDP_LIB_PRIM_YUV_H
#define FREERDP_LIB_PRIM_YUV_H

#include <string.h>

#include <winpr/wtypes.h>
#include <winpr/sysinfo.h>

#include <freerdp/config.h>
#include <freerdp/primitives.h>

#include "prim_internal.h"

/**
 * AVC444 (v1) auxiliary frame, B4 and B5: the odd rows of the 4:4:4 U and V planes are stored as
 * the luma plane of the auxiliary frame, in blocks of 16 rows: 8 rows of U, then 8 rows of V.
 *
 * The block grid starts at row 0 of the frame, not at the top of the region, so the source row of
 * an odd destination row d is found from d itself:
 *   k = (d - 1) / 2, U from row 16 * (k / 8) + k % 8, V from that row + 8.
 *
 * Only rows inside roi are written; a source row at or below roi->bottom is not read (as before for
 * regions starting on a block boundary).
 */
static inline void prim_ChromaV1ToYUV444_B4B5(const BYTE* WINPR_RESTRICT pAuxY, UINT32 auxStep,
                                              BYTE* WINPR_RESTRICT pDstU, UINT32 dstStepU,
                                              BYTE* WINPR_RESTRICT pDstV, UINT32 dstStepV,
                                              const RECTANGLE_16* WINPR_RESTRICT roi)
{
	const size_t nWidth = 1ull * roi->right - roi->left;

	for (size_t d = 1ull * roi->top | 1u; d < roi->bottom; d += 2)
	{
		const size_t k = (d - 1) / 2;
		const size_t uRow = 16 * (k / 8) + k % 8;
		const size_t vRow = uRow + 8;

		if (uRow < roi->bottom)
			memcpy(pDstU + d * dstStepU + roi->left, pAuxY + uRow * auxStep + roi->left, nWidth);
		if (vRow < roi->bottom)
			memcpy(pDstV + d * dstStepV + roi->left, pAuxY + vRow * auxStep + roi->left, nWidth);
	}
}

FREERDP_LOCAL void primitives_init_YUV_sse41_int(primitives_t* WINPR_RESTRICT prims);
static inline void primitives_init_YUV_sse41(primitives_t* WINPR_RESTRICT prims)
{
	if (!IsProcessorFeaturePresentEx(PF_EX_SSE41) ||
	    !IsProcessorFeaturePresent(PF_SSE4_1_INSTRUCTIONS_AVAILABLE))
		return;

	primitives_init_YUV_sse41_int(prims);
}

FREERDP_LOCAL void primitives_init_YUV_avx2_int(primitives_t* WINPR_RESTRICT prims);
static inline void primitives_init_YUV_avx2(primitives_t* WINPR_RESTRICT prims)
{
#if defined(WITH_AVX2)
	if (!IsProcessorFeaturePresent(PF_AVX2_INSTRUCTIONS_AVAILABLE))
		return;

	primitives_init_YUV_avx2_int(prims);
#else
	WINPR_UNUSED(prims);
#endif
}

FREERDP_LOCAL void primitives_init_YUV_neon_int(primitives_t* WINPR_RESTRICT prims);
static inline void primitives_init_YUV_neon(primitives_t* WINPR_RESTRICT prims)
{
	if (!IsProcessorFeaturePresent(PF_ARM_NEON_INSTRUCTIONS_AVAILABLE))
		return;

	primitives_init_YUV_neon_int(prims);
}

#endif
