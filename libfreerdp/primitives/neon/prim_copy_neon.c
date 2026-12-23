/**
 * FreeRDP: A Remote Desktop Protocol Implementation
 * Optimized image copy operations using NEON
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

#include <freerdp/types.h>
#include <freerdp/primitives.h>
#include <freerdp/codec/color.h>
#include <winpr/sysinfo.h>

#include "prim_internal.h"
#include "prim_copy.h"

#if defined(NEON_INTRINSICS_ENABLED)
#include <arm_neon.h>

static primitives_t* generic = nullptr;

typedef void (*copy_row_fkt_t)(BYTE* WINPR_RESTRICT dst, const BYTE* WINPR_RESTRICT src,
                               size_t width);

static inline void neon_copy_pixel_keep_alpha(BYTE* WINPR_RESTRICT dst,
                                              const BYTE* WINPR_RESTRICT src)
{
	dst[0] = src[0];
	dst[1] = src[1];
	dst[2] = src[2];
}

static inline void neon_blend4_keep_alpha(BYTE* WINPR_RESTRICT dst, const BYTE* WINPR_RESTRICT src,
                                          uint8x16_t alphaMask)
{
	vst1q_u8(dst, vbslq_u8(alphaMask, vld1q_u8(dst), vld1q_u8(src)));
}

static inline void neon_copy_row_32_to_32(BYTE* WINPR_RESTRICT dst, const BYTE* WINPR_RESTRICT src,
                                          size_t width)
{
	static const BYTE alpha[16] = { 0, 0, 0, 0xFF, 0, 0, 0, 0xFF, 0, 0, 0, 0xFF, 0, 0, 0, 0xFF };
	const uint8x16_t alphaMask = vld1q_u8(alpha);
	size_t x = 0;

	for (; x + 16 <= width; x += 16)
	{
		neon_blend4_keep_alpha(&dst[4 * x], &src[4 * x], alphaMask);
		neon_blend4_keep_alpha(&dst[4 * x + 16], &src[4 * x + 16], alphaMask);
		neon_blend4_keep_alpha(&dst[4 * x + 32], &src[4 * x + 32], alphaMask);
		neon_blend4_keep_alpha(&dst[4 * x + 48], &src[4 * x + 48], alphaMask);
	}

	for (; x + 4 <= width; x += 4)
		neon_blend4_keep_alpha(&dst[4 * x], &src[4 * x], alphaMask);

	for (; x < width; x++)
		neon_copy_pixel_keep_alpha(&dst[4 * x], &src[4 * x]);
}

static inline void neon_copy_row_24_to_32(BYTE* WINPR_RESTRICT dst, const BYTE* WINPR_RESTRICT src,
                                          size_t width)
{
	size_t x = 0;

	for (; x + 16 <= width; x += 16)
	{
		const uint8x16x3_t color = vld3q_u8(&src[3 * x]);
		uint8x16x4_t pixel = vld4q_u8(&dst[4 * x]);
		pixel.val[0] = color.val[0];
		pixel.val[1] = color.val[1];
		pixel.val[2] = color.val[2];
		vst4q_u8(&dst[4 * x], pixel);
	}

	for (; x + 8 <= width; x += 8)
	{
		const uint8x8x3_t color = vld3_u8(&src[3 * x]);
		uint8x8x4_t pixel = vld4_u8(&dst[4 * x]);
		pixel.val[0] = color.val[0];
		pixel.val[1] = color.val[1];
		pixel.val[2] = color.val[2];
		vst4_u8(&dst[4 * x], pixel);
	}

	for (; x < width; x++)
		neon_copy_pixel_keep_alpha(&dst[4 * x], &src[3 * x]);
}

/* Returns nullptr if there is no optimized function for the format combination */
static copy_row_fkt_t neon_get_copy_row_keep_alpha(DWORD SrcFormat, DWORD DstFormat)
{
	switch (SrcFormat)
	{
		case PIXEL_FORMAT_BGR24:
			return (DstFormat == PIXEL_FORMAT_BGRA32) ? neon_copy_row_24_to_32 : nullptr;
		case PIXEL_FORMAT_BGRX32:
		case PIXEL_FORMAT_BGRA32:
			return (DstFormat == PIXEL_FORMAT_BGRA32) ? neon_copy_row_32_to_32 : nullptr;
		case PIXEL_FORMAT_RGBX32:
		case PIXEL_FORMAT_RGBA32:
			return (DstFormat == PIXEL_FORMAT_RGBA32) ? neon_copy_row_32_to_32 : nullptr;
		default:
			return nullptr;
	}
}

static pstatus_t neon_image_copy_no_overlap(BYTE* WINPR_RESTRICT pDstData, DWORD DstFormat,
                                            UINT32 nDstStep, UINT32 nXDst, UINT32 nYDst,
                                            UINT32 nWidth, UINT32 nHeight,
                                            const BYTE* WINPR_RESTRICT pSrcData, DWORD SrcFormat,
                                            UINT32 nSrcStep, UINT32 nXSrc, UINT32 nYSrc,
                                            const gdiPalette* WINPR_RESTRICT palette, UINT32 flags)
{
	copy_row_fkt_t copy_row = nullptr;

	if ((flags & FREERDP_KEEP_DST_ALPHA) != 0)
		copy_row = neon_get_copy_row_keep_alpha(SrcFormat, DstFormat);

	if (!copy_row || !pDstData || !pSrcData || (nWidth > INT32_MAX) || (nHeight > INT32_MAX))
		return generic->copy_no_overlap(pDstData, DstFormat, nDstStep, nXDst, nYDst, nWidth,
		                                nHeight, pSrcData, SrcFormat, nSrcStep, nXSrc, nYSrc,
		                                palette, flags);

	const size_t srcByte = FreeRDPGetBytesPerPixel(SrcFormat);
	const size_t dstByte = FreeRDPGetBytesPerPixel(DstFormat);
	const int64_t srcStep = (nSrcStep != 0) ? nSrcStep : (int64_t)(nWidth * srcByte);
	const int64_t dstStep = (nDstStep != 0) ? nDstStep : (int64_t)(nWidth * dstByte);
	const BOOL vflip = (flags & FREERDP_FLIP_VERTICAL) != 0;

	for (int64_t y = 0; y < nHeight; y++)
	{
		const int64_t srcY = vflip ? (nHeight - 1ll - nYSrc - y) : (y + nYSrc);
		const BYTE* src = &pSrcData[srcY * srcStep] + nXSrc * srcByte;
		BYTE* dst = &pDstData[(y + nYDst) * dstStep] + nXDst * dstByte;
		copy_row(dst, src, nWidth);
	}

	return PRIMITIVES_SUCCESS;
}
#endif

/* ------------------------------------------------------------------------- */
void primitives_init_copy_neon_int(primitives_t* WINPR_RESTRICT prims)
{
#if defined(NEON_INTRINSICS_ENABLED)
	generic = primitives_get_generic();

	WLog_VRB(PRIM_TAG, "NEON optimizations");
	prims->copy_no_overlap = neon_image_copy_no_overlap;
#else
	WLog_VRB(PRIM_TAG, "undefined WITH_SIMD or neon intrinsics not available");
	WINPR_UNUSED(prims);
#endif
}
