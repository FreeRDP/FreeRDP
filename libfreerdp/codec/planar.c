/**
 * FreeRDP: A Remote Desktop Protocol Implementation
 * RDP6 Planar Codec
 *
 * Copyright 2013 Marc-Andre Moreau <marcandre.moreau@gmail.com>
 * Copyright 2016 Armin Novak <armin.novak@thincast.com>
 * Copyright 2016 Thincast Technologies GmbH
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

#include <winpr/crt.h>
#include <winpr/wtypes.h>
#include <winpr/assert.h>
#include <winpr/cast.h>
#include <winpr/print.h>

#include <freerdp/primitives.h>
#include <freerdp/log.h>
#include <freerdp/codec/bitmap.h>
#include <freerdp/codec/planar.h>

#include "planar_decode.h"
#include "sse/planar_sse2.h"
#include "neon/planar_neon.h"

#define TAG FREERDP_TAG("codec")

#define PLANAR_ALIGN(val, align) \
	((val) % (align) == 0) ? (val) : ((val) + (align) - (val) % (align))

typedef struct
{
	/**
	 * controlByte:
	 * [0-3]: nRunLength
	 * [4-7]: cRawBytes
	 */
	BYTE controlByte;
	BYTE* rawValues;
} RDP6_RLE_SEGMENT;

typedef struct
{
	UINT32 cSegments;
	RDP6_RLE_SEGMENT* segments;
} RDP6_RLE_SEGMENTS;

typedef struct
{
	/**
	 * formatHeader:
	 * [0-2]: Color Loss Level (CLL)
	 *  [3] : Chroma Subsampling (CS)
	 *  [4] : Run Length Encoding (RLE)
	 *  [5] : No Alpha (NA)
	 * [6-7]: Reserved
	 */
	BYTE formatHeader;
} RDP6_BITMAP_STREAM;

struct S_BITMAP_PLANAR_CONTEXT
{
	UINT32 maxWidth;
	UINT32 maxHeight;

	BOOL AllowSkipAlpha;
	BOOL AllowRunLengthEncoding;
	BOOL AllowColorSubsampling;
	BOOL AllowDynamicColorFidelity;

	UINT32 ColorLossLevel;

	BYTE* planes[4];
	BYTE* planesBuffer;

	BYTE* deltaPlanes[4];
	BYTE* deltaPlanesBuffer;

	BYTE* rlePlanes[4];
	BYTE* rlePlanesBuffer;

	BYTE* pTempData;

	size_t planesCapacity;
	size_t deltaCapacity;
	size_t rleCapacity;
	size_t tempCapacity;

	BOOL bgr;
	BOOL topdown;

	PLANAR_DECODE_FUNCTIONS decode;
};

/* Scratch buffers are sized to the bitmap being processed, not to the desktop.
 * Allocate before freeing so a failed growth leaves the old buffer intact. */
static BOOL planar_reserve(BYTE** buffer, size_t* capacity, size_t size)
{
	WINPR_ASSERT(buffer);
	WINPR_ASSERT(capacity);

	if (size <= *capacity)
		return TRUE;

	BYTE* tmp = winpr_aligned_calloc(size, 1, 32);
	if (!tmp)
		return FALSE;

	winpr_aligned_free(*buffer);
	*buffer = tmp;
	*capacity = size;
	return TRUE;
}

static BOOL planar_pixel_count(UINT32 width, UINT32 height, size_t* pixels)
{
	WINPR_ASSERT(pixels);

	/* 4 bytes per pixel must fit the UINT32 strides and offsets used below */
	if (!width || !height || (width > UINT32_MAX / 4 / height))
		return FALSE;
	*pixels = 1ull * width * height;
	return TRUE;
}

static inline BYTE PLANAR_CONTROL_BYTE(UINT32 nRunLength, UINT32 cRawBytes)
{
	return WINPR_ASSERTING_INT_CAST(UINT8, ((nRunLength & 0x0F) | ((cRawBytes & 0x0F) << 4)));
}

static inline BYTE PLANAR_CONTROL_BYTE_RUN_LENGTH(UINT32 controlByte)
{
	return (controlByte & 0x0F);
}
static inline BYTE PLANAR_CONTROL_BYTE_RAW_BYTES(UINT32 controlByte)
{
	return ((controlByte >> 4) & 0x0F);
}

static inline UINT32 planar_invert_format(BITMAP_PLANAR_CONTEXT* WINPR_RESTRICT planar, BOOL alpha,
                                          UINT32 DstFormat)
{
	WINPR_ASSERT(planar);
	if (planar->bgr && alpha)
	{
		switch (DstFormat)
		{
			case PIXEL_FORMAT_ARGB32:
				DstFormat = PIXEL_FORMAT_ABGR32;
				break;
			case PIXEL_FORMAT_XRGB32:
				DstFormat = PIXEL_FORMAT_XBGR32;
				break;
			case PIXEL_FORMAT_ABGR32:
				DstFormat = PIXEL_FORMAT_ARGB32;
				break;
			case PIXEL_FORMAT_XBGR32:
				DstFormat = PIXEL_FORMAT_XRGB32;
				break;
			case PIXEL_FORMAT_BGRA32:
				DstFormat = PIXEL_FORMAT_RGBA32;
				break;
			case PIXEL_FORMAT_BGRX32:
				DstFormat = PIXEL_FORMAT_RGBX32;
				break;
			case PIXEL_FORMAT_RGBA32:
				DstFormat = PIXEL_FORMAT_BGRA32;
				break;
			case PIXEL_FORMAT_RGBX32:
				DstFormat = PIXEL_FORMAT_BGRX32;
				break;
			case PIXEL_FORMAT_RGB24:
				DstFormat = PIXEL_FORMAT_BGR24;
				break;
			case PIXEL_FORMAT_BGR24:
				DstFormat = PIXEL_FORMAT_RGB24;
				break;
			case PIXEL_FORMAT_RGB16:
				DstFormat = PIXEL_FORMAT_BGR16;
				break;
			case PIXEL_FORMAT_BGR16:
				DstFormat = PIXEL_FORMAT_RGB16;
				break;
			case PIXEL_FORMAT_ARGB15:
				DstFormat = PIXEL_FORMAT_ABGR15;
				break;
			case PIXEL_FORMAT_RGB15:
				DstFormat = PIXEL_FORMAT_BGR15;
				break;
			case PIXEL_FORMAT_ABGR15:
				DstFormat = PIXEL_FORMAT_ARGB15;
				break;
			case PIXEL_FORMAT_BGR15:
				DstFormat = PIXEL_FORMAT_RGB15;
				break;
			default:
				break;
		}
	}
	return DstFormat;
}

static inline BOOL freerdp_bitmap_planar_compress_plane_rle(const BYTE* WINPR_RESTRICT inPlane,
                                                            UINT32 width, UINT32 height,
                                                            BYTE* WINPR_RESTRICT outPlane,
                                                            UINT32* WINPR_RESTRICT dstSize);
static inline BYTE* freerdp_bitmap_planar_delta_encode_plane(const BYTE* WINPR_RESTRICT inPlane,
                                                             UINT32 width, UINT32 height,
                                                             BYTE* WINPR_RESTRICT outPlane);

/* Expands the segments of a plane. A segment is up to 15 raw bytes and up to 15 repetitions of the
 * last one, or 16 to 47 repetitions alone. Returns where the plane ends in the source, or nullptr
 * if it is broken.
 *
 * Segments are short, so where the source and the buffer up to dstEnd have the room, they are
 * written in whole blocks, 48 bytes at most, instead of a loop or a call for a few bytes. The bytes
 * that are too many are those of the segments after it, which write them again. */
static const BYTE* planar_expand_plane(const BYTE* WINPR_RESTRICT src, const BYTE* srcEnd,
                                       BYTE* WINPR_RESTRICT dst, const BYTE* dstEnd, UINT32 width,
                                       UINT32 height)
{
	WINPR_ASSERT(src);
	WINPR_ASSERT(dst);

	for (UINT32 y = 0; y < height; y++)
	{
		const BYTE* const rowEnd = &dst[width];
		BYTE last = 0;

		while (dst < rowEnd)
		{
			if (src >= srcEnd)
			{
				WLog_ERR(TAG, "error reading input buffer");
				return nullptr;
			}

			const BYTE controlByte = *src++;
			size_t run = PLANAR_CONTROL_BYTE_RUN_LENGTH(controlByte);
			size_t raw = PLANAR_CONTROL_BYTE_RAW_BYTES(controlByte);

			if ((run == 1) || (run == 2))
			{
				run = raw + run * 16;
				raw = 0;
			}

			if (raw + run > (size_t)(rowEnd - dst))
			{
				WLog_ERR(TAG, "too many pixels in scanline");
				return nullptr;
			}

			if (((size_t)(srcEnd - src) >= 16) && ((size_t)(dstEnd - dst) >= 48))
			{
				memcpy(dst, src, 16);
				if (raw > 0)
					last = src[raw - 1];
				memset(&dst[raw], last, 16);
				if (run > 16)
					memset(&dst[raw + 16], last, 32);
			}
			else
			{
				if (raw > (size_t)(srcEnd - src))
				{
					WLog_ERR(TAG, "error reading input buffer");
					return nullptr;
				}

				memcpy(dst, src, raw);
				if (raw > 0)
					last = src[raw - 1];
				memset(&dst[raw], last, run);
			}
			src += raw;
			dst += raw + run;
		}
	}

	return src;
}

static inline BOOL planar_decompress_planes_raw(const BITMAP_PLANAR_CONTEXT* WINPR_RESTRICT planar,
                                                const BYTE* WINPR_RESTRICT pSrcData[4],
                                                BYTE* WINPR_RESTRICT pDstData, UINT32 DstFormat,
                                                UINT32 nDstStep, UINT32 nXDst, UINT32 nYDst,
                                                UINT32 nWidth, UINT32 nHeight, BOOL vFlip,
                                                UINT32 totalHeight)
{
	const UINT32 bpp = FreeRDPGetBytesPerPixel(DstFormat);
	const BYTE* planes[4] = { pSrcData[2], pSrcData[1], pSrcData[0], pSrcData[3] }; /* BGRA */

	switch (DstFormat)
	{
		case PIXEL_FORMAT_BGRA32:
			break;
		case PIXEL_FORMAT_BGRX32:
			planes[3] = nullptr;
			break;
		case PIXEL_FORMAT_RGBA32:
		case PIXEL_FORMAT_RGBX32:
			planes[0] = pSrcData[0];
			planes[2] = pSrcData[2];
			break;
		default:
			WLog_ERR(TAG, "planar planes can't be written as %s",
			         FreeRDPGetColorFormatName(DstFormat));
			return FALSE;
	}

	if (nYDst + nHeight > totalHeight)
	{
		WLog_ERR(TAG,
		         "planar plane destination Y %" PRIu32 " + height %" PRIu32
		         " exceeds totalHeight %" PRIu32,
		         nYDst, nHeight, totalHeight);
		return FALSE;
	}

	if ((1ull * nXDst + nWidth) * bpp > nDstStep)
	{
		WLog_ERR(TAG,
		         "planar plane destination (X %" PRIu32 " + width %" PRIu32 ") * bpp %" PRIu32
		         " exceeds stride %" PRIu32,
		         nXDst, nWidth, bpp, nDstStep);
		return FALSE;
	}

	const size_t top = (size_t)nDstStep * (nYDst + (vFlip ? nHeight - 1 : 0));
	const ptrdiff_t step = vFlip ? -(ptrdiff_t)nDstStep : (ptrdiff_t)nDstStep;
	planar->decode.interleave(&pDstData[top + (size_t)nXDst * bpp], step, planes, nWidth, nHeight);
	return TRUE;
}

static BOOL planar_subsample_expand(const BYTE* WINPR_RESTRICT plane, size_t planeLength,
                                    UINT32 nWidth, UINT32 nHeight, UINT32 nPlaneWidth,
                                    UINT32 nPlaneHeight, BYTE* WINPR_RESTRICT deltaPlane)
{
	WINPR_UNUSED(planeLength);

	WINPR_ASSERT(plane);
	WINPR_ASSERT(deltaPlane);

	if (nWidth > nPlaneWidth * 2)
	{
		WLog_ERR(TAG, "planar subsample width %" PRIu32 " > PlaneWidth %" PRIu32 " * 2", nWidth,
		         nPlaneWidth);
		return FALSE;
	}

	if (nHeight > nPlaneHeight * 2)
	{
		WLog_ERR(TAG, "planar subsample height %" PRIu32 " > PlaneHeight %" PRIu32 " * 2", nHeight,
		         nPlaneHeight);
		return FALSE;
	}

	for (size_t y = 0; y < nHeight; y++)
	{
		const BYTE* src = plane + y / 2 * nPlaneWidth;
		BYTE* dst = &deltaPlane[y * nWidth];

		if (y % 2)
		{
			memcpy(dst, dst - nWidth, nWidth);
			continue;
		}

		for (size_t x = 0; x < nWidth / 2; x++)
		{
			dst[2 * x] = src[x];
			dst[2 * x + 1] = src[x];
		}
		if (nWidth % 2)
			dst[nWidth - 1] = src[nWidth / 2];
	}

	return TRUE;
}

#if !defined(WITHOUT_FREERDP_3x_DEPRECATED)
BOOL planar_decompress(BITMAP_PLANAR_CONTEXT* WINPR_RESTRICT planar,
                       const BYTE* WINPR_RESTRICT pSrcData, UINT32 SrcSize, UINT32 nSrcWidth,
                       UINT32 nSrcHeight, BYTE* WINPR_RESTRICT pDstData, UINT32 DstFormat,
                       UINT32 nDstStep, UINT32 nXDst, UINT32 nYDst, UINT32 nDstWidth,
                       UINT32 nDstHeight, BOOL vFlip)
{
	return freerdp_bitmap_decompress_planar(planar, pSrcData, SrcSize, nSrcWidth, nSrcHeight,
	                                        pDstData, DstFormat, nDstStep, nXDst, nYDst, nDstWidth,
	                                        nDstHeight, vFlip);
}
#endif

BOOL freerdp_bitmap_decompress_planar(BITMAP_PLANAR_CONTEXT* WINPR_RESTRICT planar,
                                      const BYTE* WINPR_RESTRICT pSrcData, UINT32 SrcSize,
                                      UINT32 nSrcWidth, UINT32 nSrcHeight,
                                      BYTE* WINPR_RESTRICT pDstData, UINT32 DstFormat,
                                      UINT32 nDstStep, UINT32 nXDst, UINT32 nYDst, UINT32 nDstWidth,
                                      UINT32 nDstHeight, BOOL vFlip)
{
	BOOL useAlpha = FALSE;
	UINT32 rawSizes[4] = WINPR_C_ARRAY_INIT;
	UINT32 rawWidths[4] = WINPR_C_ARRAY_INIT;
	UINT32 rawHeights[4] = WINPR_C_ARRAY_INIT;
	const BYTE* planes[4] = WINPR_C_ARRAY_INIT;
	UINT32 w = MIN(nSrcWidth, nDstWidth);
	UINT32 h = MIN(nSrcHeight, nDstHeight);
	const primitives_t* prims = primitives_get();

	WINPR_ASSERT(planar);
	WINPR_ASSERT(prims);

	if (!w || !h)
		return TRUE;

	if (planar->maxWidth < nSrcWidth)
	{
		WLog_ERR(TAG, "planar->maxWidth %" PRIu32 " < nSrcWidth %" PRIu32, planar->maxWidth,
		         nSrcWidth);
		return FALSE;
	}
	if (planar->maxHeight < nSrcHeight)
	{
		WLog_ERR(TAG, "planar->maxHeight %" PRIu32 " < nSrcHeight %" PRIu32, planar->maxHeight,
		         nSrcHeight);
		return FALSE;
	}

	size_t pixels = 0;
	if (!planar_pixel_count(nSrcWidth, nSrcHeight, &pixels))
		return FALSE;

	const UINT32 bpp = FreeRDPGetBytesPerPixel(DstFormat);
	if (bpp == 0)
	{
		WLog_ERR(TAG, "Invalid destination format 0x%08" PRIx32, DstFormat);
		return FALSE;
	}

	const UINT64 minDstStep = 1ull * nDstWidth * bpp;
	if (minDstStep > UINT32_MAX)
	{
		WLog_ERR(TAG, "Destination width %" PRIu32 " overflows stride", nDstWidth);
		return FALSE;
	}
	if (nDstStep == 0)
		nDstStep = (UINT32)minDstStep;
	if (nDstStep < minDstStep)
	{
		WLog_ERR(TAG,
		         "Invalid argument nDstStep=%" PRIu32 " < nDstWidth=%" PRIu32 " * bpp=%" PRIu32,
		         nDstStep, nDstWidth, bpp);
		return FALSE;
	}

	const BYTE* srcp = pSrcData;

	if (!pSrcData || (SrcSize < 1))
	{
		WLog_ERR(TAG, "Invalid argument pSrcData=%p [size=%" PRIu32 "]",
		         WINPR_CXX_COMPAT_CAST(const void*, pSrcData), SrcSize);
		return FALSE;
	}

	if (!pDstData)
	{
		WLog_ERR(TAG, "Invalid argument pDstData=nullptr");
		return FALSE;
	}

	if (nXDst >= nDstWidth)
	{
		WLog_ERR(TAG, "Invalid argument nXDst=%" PRIu32 " >= nDstWidth=%" PRIu32, nXDst, nDstWidth);
		return FALSE;
	}

	if (nYDst >= nDstHeight)
	{
		WLog_ERR(TAG, "Invalid argument nYDst=%" PRIu32 " >= nDstHeight=%" PRIu32, nYDst,
		         nDstHeight);
		return FALSE;
	}

	/* nDstWidth/nDstHeight describe the whole destination buffer. Account for
	 * the destination offsets before deciding how much of the source is visible. */
	w = MIN(nSrcWidth, nDstWidth - nXDst);
	h = MIN(nSrcHeight, nDstHeight - nYDst);

	const BYTE FormatHeader = *srcp++;
	const BYTE cll = (FormatHeader & PLANAR_FORMAT_HEADER_CLL_MASK);
	const BYTE cs = (FormatHeader & PLANAR_FORMAT_HEADER_CS) != 0;
	const BYTE rle = (FormatHeader & PLANAR_FORMAT_HEADER_RLE) != 0;
	const BOOL alpha = !(FormatHeader & PLANAR_FORMAT_HEADER_NA);

	DstFormat = planar_invert_format(planar, alpha, DstFormat);

	if (alpha)
		useAlpha = FreeRDPColorHasAlpha(DstFormat);

	// WLog_INFO(TAG, "CLL: %"PRIu32" CS: %"PRIu8" RLE: %"PRIu8" ALPHA: %"PRIu8"", cll, cs, rle,
	// alpha);

	if (!cll && cs)
	{
		WLog_ERR(TAG, "Chroma subsampling requires YCoCg and does not work with RGB data");
		return FALSE; /* Chroma subsampling requires YCoCg */
	}

	const UINT32 subWidth = (nSrcWidth / 2) + (nSrcWidth % 2);
	const UINT32 subHeight = (nSrcHeight / 2) + (nSrcHeight % 2);
	const UINT32 planeSize = nSrcWidth * nSrcHeight;
	const UINT32 subSize = subWidth * subHeight;

	if (!cs)
	{
		rawSizes[0] = planeSize; /* LumaOrRedPlane */
		rawWidths[0] = nSrcWidth;
		rawHeights[0] = nSrcHeight;
		rawSizes[1] = planeSize; /* OrangeChromaOrGreenPlane */
		rawWidths[1] = nSrcWidth;
		rawHeights[1] = nSrcHeight;
		rawSizes[2] = planeSize; /* GreenChromaOrBluePlane */
		rawWidths[2] = nSrcWidth;
		rawHeights[2] = nSrcHeight;
		rawSizes[3] = planeSize; /* AlphaPlane */
		rawWidths[3] = nSrcWidth;
		rawHeights[3] = nSrcHeight;
	}
	else /* Chroma Subsampling */
	{
		rawSizes[0] = planeSize; /* LumaOrRedPlane */
		rawWidths[0] = nSrcWidth;
		rawHeights[0] = nSrcHeight;
		rawSizes[1] = subSize; /* OrangeChromaOrGreenPlane */
		rawWidths[1] = subWidth;
		rawHeights[1] = subHeight;
		rawSizes[2] = subSize; /* GreenChromaOrBluePlane */
		rawWidths[2] = subWidth;
		rawHeights[2] = subHeight;
		rawSizes[3] = planeSize; /* AlphaPlane */
		rawWidths[3] = nSrcWidth;
		rawHeights[3] = nSrcHeight;
	}

	const size_t diff = WINPR_ASSERTING_INT_CAST(size_t, (intptr_t)(srcp - pSrcData));
	if (SrcSize < diff)
	{
		WLog_ERR(TAG, "Size mismatch %" PRIu32 " < %" PRIuz, SrcSize, diff);
		return FALSE;
	}

	if (!rle) /* RAW */
	{

		UINT32 base = planeSize * 3;
		if (cs)
			base = planeSize + planeSize / 2;

		if (alpha)
		{
			if ((SrcSize - diff) < (planeSize + base))
			{
				WLog_ERR(TAG, "Alpha plane size mismatch %" PRIuz " < %" PRIu32, SrcSize - diff,
				         (planeSize + base));
				return FALSE;
			}

			planes[3] = srcp;                    /* AlphaPlane */
			planes[0] = planes[3] + rawSizes[3]; /* LumaOrRedPlane */
			planes[1] = planes[0] + rawSizes[0]; /* OrangeChromaOrGreenPlane */
			planes[2] = planes[1] + rawSizes[1]; /* GreenChromaOrBluePlane */

			if ((planes[2] + rawSizes[2]) > &pSrcData[SrcSize])
			{
				WLog_ERR(TAG, "plane size mismatch %p + %" PRIu32 " > %p",
				         WINPR_CXX_COMPAT_CAST(const void*, planes[2]), rawSizes[2],
				         WINPR_CXX_COMPAT_CAST(const void*, &pSrcData[SrcSize]));
				return FALSE;
			}
		}
		else
		{
			if ((SrcSize - diff) < base)
			{
				WLog_ERR(TAG, "plane size mismatch %" PRIuz " < %" PRIu32, SrcSize - diff, base);
				return FALSE;
			}

			planes[0] = srcp;                    /* LumaOrRedPlane */
			planes[1] = planes[0] + rawSizes[0]; /* OrangeChromaOrGreenPlane */
			planes[2] = planes[1] + rawSizes[1]; /* GreenChromaOrBluePlane */

			if ((planes[2] + rawSizes[2]) > &pSrcData[SrcSize])
			{
				WLog_ERR(TAG, "plane size mismatch %p + %" PRIu32 " > %p",
				         WINPR_CXX_COMPAT_CAST(const void*, planes[2]), rawSizes[2],
				         WINPR_CXX_COMPAT_CAST(const void*, &pSrcData[SrcSize]));
				return FALSE;
			}
		}
	}
	else /* RLE */
	{
		/* A byte of the source is at most a run of 47 pixels. A source that is too short for the
		 * planes is refused before there is memory reserved for them. */
		const UINT64 shortest = (alpha ? 2ull : 1ull) * rawHeights[0] * ((rawWidths[0] + 46) / 47) +
		                        2ull * rawHeights[1] * ((rawWidths[1] + 46) / 47);
		if (SrcSize - diff < shortest)
		{
			WLog_ERR(TAG, "Size mismatch %" PRIuz " < %" PRIu64, SrcSize - diff, shortest);
			return FALSE;
		}

		/* Decode all planes before the destination is touched, and handle them like raw data. They
		 * are stored in the order they come in, as planar_expand_plane writes past their end. */
		const size_t planesSize = pixels * (alpha ? 4 : 3);
		if (!planar_reserve(&planar->rlePlanesBuffer, &planar->rleCapacity, planesSize))
			return FALSE;

		BYTE* plane = planar->rlePlanesBuffer;
		const BYTE* planesEnd = &plane[planesSize];
		for (size_t i = alpha ? 0 : 1; i < 4; i++)
		{
			const size_t index = (i + 3) % 4; /* Alpha, LumaOrRed, OrangeOrGreen, GreenOrBlue */
			srcp = planar_expand_plane(srcp, &pSrcData[SrcSize], plane, planesEnd, rawWidths[index],
			                           rawHeights[index]);
			if (!srcp)
				return FALSE;

			planar->decode.deltaDecode(plane, rawWidths[index], rawHeights[index]);
			planes[index] = plane;
			plane += rawSizes[index];
		}
	}

	if (!cll) /* RGB */
	{
		UINT32 TempFormat = 0;
		BYTE* pTempData = pDstData;
		UINT32 nTempStep = nDstStep;
		UINT32 nTotalHeight = nDstHeight;
		UINT32 nXTemp = nXDst;
		UINT32 nYTemp = nYDst;

		if (useAlpha)
			TempFormat = PIXEL_FORMAT_BGRA32;
		else
			TempFormat = PIXEL_FORMAT_BGRX32;

		TempFormat = planar_invert_format(planar, alpha, TempFormat);

		if ((TempFormat != DstFormat) || (nSrcWidth != w) || (nSrcHeight != h))
		{
			if (!planar_reserve(&planar->pTempData, &planar->tempCapacity, pixels * 4))
				return FALSE;
			pTempData = planar->pTempData;
			nTempStep = nSrcWidth * 4;
			nTotalHeight = nSrcHeight;
			nXTemp = 0;
			nYTemp = 0;
		}

		/* Unlike raw planes, RLE planes are not swapped by freerdp_planar_switch_bgr */
		const UINT32 planeFormat =
		    !rle ? TempFormat : (useAlpha ? PIXEL_FORMAT_BGRA32 : PIXEL_FORMAT_BGRX32);
		if (!planar_decompress_planes_raw(planar, planes, pTempData, planeFormat, nTempStep, nXTemp,
		                                  nYTemp, nSrcWidth, nSrcHeight, vFlip, nTotalHeight))
			return FALSE;

		if (pTempData != pDstData)
		{
			if (!freerdp_image_copy_no_overlap(pDstData, DstFormat, nDstStep, nXDst, nYDst, w, h,
			                                   pTempData, TempFormat, nTempStep, nXTemp, nYTemp,
			                                   nullptr, FREERDP_FLIP_NONE))
			{
				WLog_ERR(TAG, "planar image copy failed");
				return FALSE;
			}
		}
	}
	else /* YCoCg */
	{
		UINT32 TempFormat = 0;
		const UINT32 nTempStep = nSrcWidth * 4;
		const UINT32 nTotalHeight = nSrcHeight;
		BYTE* dst =
		    &pDstData[1ull * nXDst * FreeRDPGetBytesPerPixel(DstFormat) + 1ull * nYDst * nDstStep];

		if (useAlpha)
			TempFormat = PIXEL_FORMAT_BGRA32;
		else
			TempFormat = PIXEL_FORMAT_BGRX32;

		if (!planar_reserve(&planar->pTempData, &planar->tempCapacity, pixels * 4))
			return FALSE;
		BYTE* pTempData = planar->pTempData;

		if (cs)
		{ /* Chroma subsampling for Co and Cg:
		   * Each pixel contains the value that should be expanded to
		   * [2x,2y;2x+1,2y;2x+1,2y+1;2x;2y+1] */
			if (!planar_reserve(&planar->deltaPlanesBuffer, &planar->deltaCapacity, pixels * 2))
				return FALSE;
			planar->deltaPlanes[0] = planar->deltaPlanesBuffer;
			planar->deltaPlanes[1] = planar->deltaPlanesBuffer + pixels;

			if (!planar_subsample_expand(planes[1], rawSizes[1], nSrcWidth, nSrcHeight,
			                             rawWidths[1], rawHeights[1], planar->deltaPlanes[0]))
				return FALSE;

			planes[1] = planar->deltaPlanes[0];
			rawSizes[1] = planeSize; /* OrangeChromaOrGreenPlane */
			rawWidths[1] = nSrcWidth;
			rawHeights[1] = nSrcHeight;

			if (!planar_subsample_expand(planes[2], rawSizes[2], nSrcWidth, nSrcHeight,
			                             rawWidths[2], rawHeights[2], planar->deltaPlanes[1]))
				return FALSE;

			planes[2] = planar->deltaPlanes[1];
			rawSizes[2] = planeSize; /* GreenChromaOrBluePlane */
			rawWidths[2] = nSrcWidth;
			rawHeights[2] = nSrcHeight;
		}

		if (!planar_decompress_planes_raw(planar, planes, pTempData, TempFormat, nTempStep, 0, 0,
		                                  nSrcWidth, nSrcHeight, vFlip, nTotalHeight))
			return FALSE;

		WINPR_ASSERT(prims->YCoCgToRGB_8u_AC4R);
		int rc = prims->YCoCgToRGB_8u_AC4R(
		    pTempData, WINPR_ASSERTING_INT_CAST(int32_t, nTempStep), dst, DstFormat,
		    WINPR_ASSERTING_INT_CAST(int32_t, nDstStep), w, h, cll, useAlpha);
		if (rc != PRIMITIVES_SUCCESS)
		{
			WLog_ERR(TAG, "YCoCgToRGB_8u_AC4R failed with %d", rc);
			return FALSE;
		}
	}

	return TRUE;
}

static inline BOOL freerdp_split_color_planes(BITMAP_PLANAR_CONTEXT* WINPR_RESTRICT planar,
                                              const BYTE* WINPR_RESTRICT data, UINT32 format,
                                              UINT32 width, UINT32 height, UINT32 scanline,
                                              BYTE* WINPR_RESTRICT planes[4])
{
	WINPR_ASSERT(planar);

	if ((width > INT32_MAX) || (height > INT32_MAX) || (scanline > INT32_MAX))
		return FALSE;

	if (scanline == 0)
		scanline = width * FreeRDPGetBytesPerPixel(format);

	if (planar->topdown)
	{
		UINT32 k = 0;
		for (UINT32 i = 0; i < height; i++)
		{
			const BYTE* pixel = &data[1ULL * scanline * i];

			for (UINT32 j = 0; j < width; j++)
			{
				const UINT32 color = FreeRDPReadColor(pixel, format);
				pixel += FreeRDPGetBytesPerPixel(format);
				FreeRDPSplitColor(color, format, &planes[1][k], &planes[2][k], &planes[3][k],
				                  &planes[0][k], nullptr);
				k++;
			}
		}
	}
	else
	{
		UINT32 k = 0;

		for (INT64 i = (INT64)height - 1; i >= 0; i--)
		{
			const BYTE* pixel = &data[1ULL * scanline * (UINT32)i];

			for (UINT32 j = 0; j < width; j++)
			{
				const UINT32 color = FreeRDPReadColor(pixel, format);
				pixel += FreeRDPGetBytesPerPixel(format);
				FreeRDPSplitColor(color, format, &planes[1][k], &planes[2][k], &planes[3][k],
				                  &planes[0][k], nullptr);
				k++;
			}
		}
	}
	return TRUE;
}

static inline UINT32 freerdp_bitmap_planar_write_rle_bytes(const BYTE* WINPR_RESTRICT pInBuffer,
                                                           UINT32 cRawBytes, UINT32 nRunLength,
                                                           BYTE* WINPR_RESTRICT pOutBuffer,
                                                           UINT32 outBufferSize)
{
	const BYTE* pInput = pInBuffer;
	BYTE* pOutput = pOutBuffer;
	BYTE controlByte = 0;
	UINT32 nBytesToWrite = 0;

	if (!cRawBytes && !nRunLength)
		return 0;

	if (nRunLength < 3)
	{
		cRawBytes += nRunLength;
		nRunLength = 0;
	}

	while (cRawBytes)
	{
		if (cRawBytes < 16)
		{
			if (nRunLength > 15)
			{
				if (nRunLength < 18)
				{
					controlByte = PLANAR_CONTROL_BYTE(13, cRawBytes);
					nRunLength -= 13;
					cRawBytes = 0;
				}
				else
				{
					controlByte = PLANAR_CONTROL_BYTE(15, cRawBytes);
					nRunLength -= 15;
					cRawBytes = 0;
				}
			}
			else
			{
				controlByte = PLANAR_CONTROL_BYTE(nRunLength, cRawBytes);
				nRunLength = 0;
				cRawBytes = 0;
			}
		}
		else
		{
			controlByte = PLANAR_CONTROL_BYTE(0, 15);
			cRawBytes -= 15;
		}

		if (outBufferSize < 1)
			return 0;

		outBufferSize--;
		*pOutput = controlByte;
		pOutput++;
		nBytesToWrite = (controlByte >> 4);

		if (nBytesToWrite)
		{
			if (outBufferSize < nBytesToWrite)
				return 0;

			outBufferSize -= nBytesToWrite;
			CopyMemory(pOutput, pInput, nBytesToWrite);
			pOutput += nBytesToWrite;
			pInput += nBytesToWrite;
		}
	}

	while (nRunLength)
	{
		if (nRunLength > 47)
		{
			if (nRunLength < 50)
			{
				controlByte = PLANAR_CONTROL_BYTE(2, 13);
				nRunLength -= 45;
			}
			else
			{
				controlByte = PLANAR_CONTROL_BYTE(2, 15);
				nRunLength -= 47;
			}
		}
		else if (nRunLength > 31)
		{
			controlByte = PLANAR_CONTROL_BYTE(2, (nRunLength - 32));
			nRunLength = 0;
		}
		else if (nRunLength > 15)
		{
			controlByte = PLANAR_CONTROL_BYTE(1, (nRunLength - 16));
			nRunLength = 0;
		}
		else
		{
			controlByte = PLANAR_CONTROL_BYTE(nRunLength, 0);
			nRunLength = 0;
		}

		if (outBufferSize < 1)
			return 0;

		--outBufferSize;
		*pOutput = controlByte;
		pOutput++;
	}

	const intptr_t diff = (pOutput - pOutBuffer);
	if ((diff < 0) || (diff > UINT32_MAX))
		return 0;
	return (UINT32)diff;
}

static inline UINT32 freerdp_bitmap_planar_encode_rle_bytes(const BYTE* WINPR_RESTRICT pInBuffer,
                                                            UINT32 inBufferSize,
                                                            BYTE* WINPR_RESTRICT pOutBuffer,
                                                            UINT32 outBufferSize)
{
	BYTE symbol = 0;
	const BYTE* pInput = pInBuffer;
	BYTE* pOutput = pOutBuffer;
	const BYTE* pBytes = nullptr;
	UINT32 cRawBytes = 0;
	UINT32 nRunLength = 0;
	UINT32 nBytesWritten = 0;
	UINT32 nTotalBytesWritten = 0;

	if (!outBufferSize)
		return 0;

	do
	{
		if (!inBufferSize)
			break;

		const UINT32 bSymbolMatch = (symbol == *pInput) != 0;
		symbol = *pInput;
		pInput++;
		inBufferSize--;

		if (nRunLength && !bSymbolMatch)
		{
			if (nRunLength < 3)
			{
				cRawBytes += nRunLength;
				nRunLength = 0;
			}
			else
			{
				pBytes = pInput - (cRawBytes + nRunLength + 1);
				nBytesWritten = freerdp_bitmap_planar_write_rle_bytes(pBytes, cRawBytes, nRunLength,
				                                                      pOutput, outBufferSize);
				nRunLength = 0;

				if (!nBytesWritten || (nBytesWritten > outBufferSize))
					return nRunLength;

				nTotalBytesWritten += nBytesWritten;
				outBufferSize -= nBytesWritten;
				pOutput += nBytesWritten;
				cRawBytes = 0;
			}
		}

		nRunLength += bSymbolMatch;
		cRawBytes += (!bSymbolMatch) != 0;
	} while (outBufferSize);

	if (cRawBytes || nRunLength)
	{
		pBytes = pInput - (cRawBytes + nRunLength);
		nBytesWritten = freerdp_bitmap_planar_write_rle_bytes(pBytes, cRawBytes, nRunLength,
		                                                      pOutput, outBufferSize);

		if (!nBytesWritten)
			return 0;

		nTotalBytesWritten += nBytesWritten;
	}

	if (inBufferSize)
		return 0;

	return nTotalBytesWritten;
}

BOOL freerdp_bitmap_planar_compress_plane_rle(const BYTE* WINPR_RESTRICT inPlane, UINT32 width,
                                              UINT32 height, BYTE* WINPR_RESTRICT outPlane,
                                              UINT32* WINPR_RESTRICT dstSize)
{
	if (!outPlane)
		return FALSE;

	UINT32 index = 0;
	const BYTE* pInput = inPlane;
	BYTE* pOutput = outPlane;
	UINT32 outBufferSize = *dstSize;
	UINT32 nTotalBytesWritten = 0;

	while (outBufferSize > 0)
	{
		const UINT32 nBytesWritten =
		    freerdp_bitmap_planar_encode_rle_bytes(pInput, width, pOutput, outBufferSize);

		if ((!nBytesWritten) || (nBytesWritten > outBufferSize))
			return FALSE;

		outBufferSize -= nBytesWritten;
		nTotalBytesWritten += nBytesWritten;
		pOutput += nBytesWritten;
		pInput += width;
		index++;

		if (index >= height)
			break;
	}

	*dstSize = nTotalBytesWritten;
	return TRUE;
}

static inline BOOL freerdp_bitmap_planar_compress_planes_rle(BYTE* WINPR_RESTRICT inPlanes[4],
                                                             UINT32 width, UINT32 height,
                                                             BYTE* WINPR_RESTRICT outPlanes,
                                                             UINT32* WINPR_RESTRICT dstSizes,
                                                             BOOL skipAlpha)
{
	UINT32 outPlanesSize = width * height * 4;

	/* AlphaPlane */
	if (skipAlpha)
	{
		dstSizes[0] = 0;
	}
	else
	{
		dstSizes[0] = outPlanesSize;

		if (!freerdp_bitmap_planar_compress_plane_rle(inPlanes[0], width, height, outPlanes,
		                                              &dstSizes[0]))
			return FALSE;

		outPlanes += dstSizes[0];
		outPlanesSize -= dstSizes[0];
	}

	/* LumaOrRedPlane */
	dstSizes[1] = outPlanesSize;

	if (!freerdp_bitmap_planar_compress_plane_rle(inPlanes[1], width, height, outPlanes,
	                                              &dstSizes[1]))
		return FALSE;

	outPlanes += dstSizes[1];
	outPlanesSize -= dstSizes[1];
	/* OrangeChromaOrGreenPlane */
	dstSizes[2] = outPlanesSize;

	if (!freerdp_bitmap_planar_compress_plane_rle(inPlanes[2], width, height, outPlanes,
	                                              &dstSizes[2]))
		return FALSE;

	outPlanes += dstSizes[2];
	outPlanesSize -= dstSizes[2];
	/* GreenChromeOrBluePlane */
	dstSizes[3] = outPlanesSize;

	return (freerdp_bitmap_planar_compress_plane_rle(inPlanes[3], width, height, outPlanes,
	                                                 &dstSizes[3]));
}

BYTE* freerdp_bitmap_planar_delta_encode_plane(const BYTE* WINPR_RESTRICT inPlane, UINT32 width,
                                               UINT32 height, BYTE* WINPR_RESTRICT outPlane)
{
	if (!outPlane)
	{
		if (width * height == 0)
			return nullptr;

		outPlane = (BYTE*)calloc(height, width);
		if (!outPlane)
			return nullptr;
	}

	// first line is copied as is
	CopyMemory(outPlane, inPlane, width);

	if (height > 1)
	{
		const size_t count = 1ull * width * (height - 1);
		planar_delta_encode(&inPlane[width], inPlane, &outPlane[width], count);
	}

	return outPlane;
}

static inline BOOL freerdp_bitmap_planar_delta_encode_planes(BYTE* WINPR_RESTRICT inPlanes[4],
                                                             UINT32 width, UINT32 height,
                                                             BYTE* WINPR_RESTRICT outPlanes[4])
{
	for (UINT32 i = 0; i < 4; i++)
	{
		outPlanes[i] =
		    freerdp_bitmap_planar_delta_encode_plane(inPlanes[i], width, height, outPlanes[i]);

		if (!outPlanes[i])
			return FALSE;
	}

	return TRUE;
}

BYTE* freerdp_bitmap_compress_planar(BITMAP_PLANAR_CONTEXT* WINPR_RESTRICT context,
                                     const BYTE* WINPR_RESTRICT data, UINT32 format, UINT32 width,
                                     UINT32 height, UINT32 scanline, BYTE* WINPR_RESTRICT dstData,
                                     UINT32* WINPR_RESTRICT pDstSize)
{
	UINT32 size = 0;
	BYTE* dstp = nullptr;
	UINT32 dstSizes[4] = WINPR_C_ARRAY_INIT;
	BYTE FormatHeader = 0;

	size_t pixels = 0;
	if (!context || !planar_pixel_count(width, height, &pixels))
		return nullptr;

	if (!planar_reserve(&context->planesBuffer, &context->planesCapacity, pixels * 4))
		return nullptr;
	for (size_t i = 0; i < 4; i++)
		context->planes[i] = &context->planesBuffer[pixels * i];

	if (context->AllowRunLengthEncoding)
	{
		if (!planar_reserve(&context->deltaPlanesBuffer, &context->deltaCapacity, pixels * 4) ||
		    !planar_reserve(&context->rlePlanesBuffer, &context->rleCapacity, pixels * 4))
			return nullptr;
		for (size_t i = 0; i < 4; i++)
			context->deltaPlanes[i] = &context->deltaPlanesBuffer[pixels * i];
	}

	if (context->AllowSkipAlpha)
		FormatHeader |= PLANAR_FORMAT_HEADER_NA;

	const UINT32 planeSize = width * height;

	if (!context->AllowSkipAlpha)
		format = planar_invert_format(context, TRUE, format);

	if (!freerdp_split_color_planes(context, data, format, width, height, scanline,
	                                context->planes))
		return nullptr;

	if (context->AllowRunLengthEncoding)
	{
		if (!freerdp_bitmap_planar_delta_encode_planes(context->planes, width, height,
		                                               context->deltaPlanes))
			return nullptr;

		if (!freerdp_bitmap_planar_compress_planes_rle(context->deltaPlanes, width, height,
		                                               context->rlePlanesBuffer, dstSizes,
		                                               context->AllowSkipAlpha))
			return nullptr;

		{
			uint32_t offset = 0;
			FormatHeader |= PLANAR_FORMAT_HEADER_RLE;
			context->rlePlanes[0] = &context->rlePlanesBuffer[offset];
			offset += dstSizes[0];
			context->rlePlanes[1] = &context->rlePlanesBuffer[offset];
			offset += dstSizes[1];
			context->rlePlanes[2] = &context->rlePlanesBuffer[offset];
			offset += dstSizes[2];
			context->rlePlanes[3] = &context->rlePlanesBuffer[offset];

#if defined(WITH_DEBUG_CODECS)
			WLog_DBG(TAG,
			         "R: [%" PRIu32 "/%" PRIu32 "] G: [%" PRIu32 "/%" PRIu32 "] B: [%" PRIu32
			         " / %" PRIu32 "] ",
			         dstSizes[1], planeSize, dstSizes[2], planeSize, dstSizes[3], planeSize);
#endif
		}
	}

	if (FormatHeader & PLANAR_FORMAT_HEADER_RLE)
	{
		if (!context->AllowRunLengthEncoding)
			return nullptr;

		if (context->rlePlanes[0] == nullptr)
			return nullptr;

		if (context->rlePlanes[1] == nullptr)
			return nullptr;

		if (context->rlePlanes[2] == nullptr)
			return nullptr;

		if (context->rlePlanes[3] == nullptr)
			return nullptr;
	}

	if (!dstData)
	{
		size = 1;

		if (!(FormatHeader & PLANAR_FORMAT_HEADER_NA))
		{
			if (FormatHeader & PLANAR_FORMAT_HEADER_RLE)
				size += dstSizes[0];
			else
				size += planeSize;
		}

		if (FormatHeader & PLANAR_FORMAT_HEADER_RLE)
			size += (dstSizes[1] + dstSizes[2] + dstSizes[3]);
		else
			size += (planeSize * 3);

		if (!(FormatHeader & PLANAR_FORMAT_HEADER_RLE))
			size++;

		dstData = malloc(size);

		if (!dstData)
			return nullptr;

		*pDstSize = size;
	}

	dstp = dstData;
	*dstp = FormatHeader; /* FormatHeader */
	dstp++;

	/* AlphaPlane */

	if (!(FormatHeader & PLANAR_FORMAT_HEADER_NA))
	{
		if (FormatHeader & PLANAR_FORMAT_HEADER_RLE)
		{
			CopyMemory(dstp, context->rlePlanes[0], dstSizes[0]); /* Alpha */
			dstp += dstSizes[0];
		}
		else
		{
			CopyMemory(dstp, context->planes[0], planeSize); /* Alpha */
			dstp += planeSize;
		}
	}

	/* LumaOrRedPlane */

	if (FormatHeader & PLANAR_FORMAT_HEADER_RLE)
	{
		CopyMemory(dstp, context->rlePlanes[1], dstSizes[1]); /* Red */
		dstp += dstSizes[1];
	}
	else
	{
		CopyMemory(dstp, context->planes[1], planeSize); /* Red */
		dstp += planeSize;
	}

	/* OrangeChromaOrGreenPlane */

	if (FormatHeader & PLANAR_FORMAT_HEADER_RLE)
	{
		CopyMemory(dstp, context->rlePlanes[2], dstSizes[2]); /* Green */
		dstp += dstSizes[2];
	}
	else
	{
		CopyMemory(dstp, context->planes[2], planeSize); /* Green */
		dstp += planeSize;
	}

	/* GreenChromeOrBluePlane */

	if (FormatHeader & PLANAR_FORMAT_HEADER_RLE)
	{
		CopyMemory(dstp, context->rlePlanes[3], dstSizes[3]); /* Blue */
		dstp += dstSizes[3];
	}
	else
	{
		CopyMemory(dstp, context->planes[3], planeSize); /* Blue */
		dstp += planeSize;
	}

	/* Pad1 (1 byte) */

	if (!(FormatHeader & PLANAR_FORMAT_HEADER_RLE))
	{
		*dstp = 0;
		dstp++;
	}

	const intptr_t diff = (dstp - dstData);
	if ((diff < 0) || (diff > UINT32_MAX))
	{
		free(dstData);
		return nullptr;
	}
	size = (UINT32)diff;
	*pDstSize = size;
	return dstData;
}

BOOL freerdp_bitmap_planar_context_reset(BITMAP_PLANAR_CONTEXT* WINPR_RESTRICT context,
                                         UINT32 width, UINT32 height)
{
	if (!context)
		return FALSE;

	context->bgr = FALSE;
	const UINT32 maxWidth = PLANAR_ALIGN(width, 4);
	const UINT32 maxHeight = PLANAR_ALIGN(height, 4);
	if (1ull * maxWidth * maxHeight > UINT32_MAX)
		return FALSE;

	memset((void*)context->planes, 0, sizeof(context->planes));
	memset((void*)context->rlePlanes, 0, sizeof(context->rlePlanes));
	memset((void*)context->deltaPlanes, 0, sizeof(context->deltaPlanes));

	winpr_aligned_free(context->planesBuffer);
	winpr_aligned_free(context->pTempData);
	winpr_aligned_free(context->deltaPlanesBuffer);
	winpr_aligned_free(context->rlePlanesBuffer);
	context->planesBuffer = nullptr;
	context->pTempData = nullptr;
	context->deltaPlanesBuffer = nullptr;
	context->rlePlanesBuffer = nullptr;
	context->planesCapacity = 0;
	context->tempCapacity = 0;
	context->deltaCapacity = 0;
	context->rleCapacity = 0;

	context->maxWidth = maxWidth;
	context->maxHeight = maxHeight;
	return TRUE;
}

BITMAP_PLANAR_CONTEXT* freerdp_bitmap_planar_context_new(DWORD flags, UINT32 maxWidth,
                                                         UINT32 maxHeight)
{
	BITMAP_PLANAR_CONTEXT* context =
	    (BITMAP_PLANAR_CONTEXT*)winpr_aligned_calloc(1, sizeof(BITMAP_PLANAR_CONTEXT), 32);

	if (!context)
		return nullptr;

	if (flags & PLANAR_FORMAT_HEADER_NA)
		context->AllowSkipAlpha = TRUE;

	if (flags & PLANAR_FORMAT_HEADER_RLE)
		context->AllowRunLengthEncoding = TRUE;

	if (flags & PLANAR_FORMAT_HEADER_CS)
		context->AllowColorSubsampling = TRUE;

	context->decode.deltaDecode = planar_delta_decode_scalar;
	context->decode.interleave = planar_interleave_scalar;
	planar_init_sse2(&context->decode);
	planar_init_neon(&context->decode);

	context->ColorLossLevel = flags & PLANAR_FORMAT_HEADER_CLL_MASK;

	if (context->ColorLossLevel)
		context->AllowDynamicColorFidelity = TRUE;

	if (!freerdp_bitmap_planar_context_reset(context, maxWidth, maxHeight))
	{
		WINPR_PRAGMA_DIAG_PUSH
		WINPR_PRAGMA_DIAG_IGNORED_MISMATCHED_DEALLOC
		freerdp_bitmap_planar_context_free(context);
		WINPR_PRAGMA_DIAG_POP
		return nullptr;
	}

	return context;
}

void freerdp_bitmap_planar_context_free(BITMAP_PLANAR_CONTEXT* context)
{
	if (!context)
		return;

	winpr_aligned_free(context->pTempData);
	winpr_aligned_free(context->planesBuffer);
	winpr_aligned_free(context->deltaPlanesBuffer);
	winpr_aligned_free(context->rlePlanesBuffer);
	winpr_aligned_free(context);
}

void freerdp_planar_switch_bgr(BITMAP_PLANAR_CONTEXT* WINPR_RESTRICT planar, BOOL bgr)
{
	WINPR_ASSERT(planar);
	planar->bgr = bgr;
}

void freerdp_planar_topdown_image(BITMAP_PLANAR_CONTEXT* WINPR_RESTRICT planar, BOOL topdown)
{
	WINPR_ASSERT(planar);
	planar->topdown = topdown;
}
