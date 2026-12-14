/**
 * FreeRDP: A Remote Desktop Protocol Implementation
 * H.264 Bitmap Compression
 *
 * Copyright 2014 Mike McDonald <Mike.McDonald@software.dell.com>
 * Copyright 2017 David Fort <contact@hardening-consulting.com>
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
#include <winpr/print.h>
#include <winpr/library.h>
#include <winpr/bitstream.h>
#include <winpr/synch.h>

#include <freerdp/primitives.h>
#include <freerdp/codec/h264.h>
#include <freerdp/codec/yuv.h>
#include <freerdp/log.h>
#include <freerdp/codec/region.h>
#include <freerdp/codecs.h>

#include "h264.h"

#define TAG FREERDP_TAG("codec")

/* codedWidth is the width of the picture the encoder codes, at least the frame width */
WINPR_ATTR_NODISCARD
static BOOL yuv_ensure_buffer(H264_CONTEXT* h264, UINT32 stride, UINT32 width, UINT32 height,
                              UINT32 codedWidth)
{
	BOOL isNull = FALSE;
	UINT32 pheight = height;

	if (!h264)
		return FALSE;

	if (stride == 0)
	{
		const UINT32 pad = width % 16;
		stride = width;
		if (pad > 0)
			width += 16 - pad;
	}
	codedWidth = MAX(codedWidth, width);
	stride = MAX(stride, codedWidth);

	/* Add padding lines. Allows relaxing bounds checks in decoder functions */
	stride += 32 - stride % 16;
	pheight += 32 - pheight % 16;

	/* The buffers hold I420 whatever the subsystem: yuv420_context_encode and
	 * yuv444_context_encode write three planes, and every Compress takes them. */
	const size_t nPlanes = 3;

	for (size_t x = 0; x < nPlanes; x++)
	{
		if (!h264->pYUVData[x] || !h264->pOldYUVData[x])
			isNull = TRUE;
	}

	if (pheight == 0)
		return FALSE;
	if (stride == 0)
		return FALSE;

	if (isNull || (codedWidth != h264->width) || (width != h264->frameWidth) ||
	    (height != h264->height) || (stride != h264->iStride[0]))
	{
		const UINT32 iStride[3] = { stride, (stride + 1) / 2, (stride + 1) / 2 };

		for (size_t x = 0; x < nPlanes; x++)
		{
			BYTE* tmp1 = winpr_aligned_recalloc(h264->pYUVData[x], iStride[x], pheight, 16);
			BYTE* tmp2 = winpr_aligned_recalloc(h264->pOldYUVData[x], iStride[x], pheight, 16);
			if (tmp1)
				h264->pYUVData[x] = tmp1;
			if (tmp2)
				h264->pOldYUVData[x] = tmp2;
			if (!tmp1 || !tmp2)
				return FALSE;
		}
		/* An encoder takes the frame size from its caller, so the YUV context must follow it:
		 * AVC444v2 converts whole rows of that width (yuv444_context_encode) and would read the
		 * source beside the frame with a stale, wider one. A decoder keeps its surface size. */
		if (h264->Compressor && !yuv_context_reset(h264->yuv, width, height))
			return FALSE;
		/* Only update the strides after the buffers were successfully allocated */
		memcpy(h264->iStride, iStride, sizeof(h264->iStride));
		h264->width = codedWidth;
		h264->frameWidth = width;
		h264->height = height;
		h264->firstLumaFrameDone = FALSE;
	}

	return TRUE;
}

BOOL avc420_ensure_buffer(H264_CONTEXT* h264, UINT32 stride, UINT32 width, UINT32 height)
{
	return yuv_ensure_buffer(h264, stride, width, height, width);
}

void h264_i420_picture_free(H264_I420_PICTURE* picture)
{
	if (!picture)
		return;
	winpr_aligned_free(picture->data);
	const H264_I420_PICTURE empty = WINPR_C_ARRAY_INIT;
	*picture = empty;
}

/* Lays the planes out for width x height, padded like yuv_ensure_buffer: the conversion
 * primitives may touch a few columns and rows beyond the picture. Grows only. */
WINPR_ATTR_NODISCARD
static BOOL h264_i420_picture_ensure(H264_I420_PICTURE* picture, UINT32 width, UINT32 height)
{
	WINPR_ASSERT(picture);

	if ((width == 0) || (height == 0) || (width > UINT16_MAX) || (height > UINT16_MAX))
		return FALSE;

	const size_t lumaStride = (width + 15ull) / 16ull * 16ull + 32ull;
	const size_t chromaStride = lumaStride / 2ull;
	const size_t lumaRows = (height + 1ull) / 2ull * 2ull + 32ull;
	const size_t chromaRows = lumaRows / 2ull;
	const size_t lumaSize = lumaStride * lumaRows;
	const size_t chromaSize = chromaStride * chromaRows;
	const size_t size = lumaSize + 2ull * chromaSize;

	if (picture->capacity < size)
	{
		BYTE* data = winpr_aligned_calloc(size, 1, 32);
		if (!data)
			return FALSE;
		winpr_aligned_free(picture->data);
		picture->data = data;
		picture->capacity = size;
	}

	picture->plane[0] = picture->data;
	picture->plane[1] = picture->data + lumaSize;
	picture->plane[2] = picture->data + lumaSize + chromaSize;
	picture->stride[0] = (UINT32)lumaStride;
	picture->stride[1] = (UINT32)chromaStride;
	picture->stride[2] = (UINT32)chromaStride;
	return TRUE;
}

/* Splits n Cb/Cr pairs into the two chroma planes */
static void h264_deinterleave_row(const BYTE* WINPR_RESTRICT uv, BYTE* WINPR_RESTRICT u,
                                  BYTE* WINPR_RESTRICT v, size_t n)
{
	for (size_t x = 0; x < n; x++)
	{
		u[x] = uv[2 * x];
		v[x] = uv[2 * x + 1];
	}
}

BOOL h264_i420_picture_from_nv12(H264_I420_PICTURE* WINPR_RESTRICT picture,
                                 const BYTE* WINPR_RESTRICT pY, UINT32 yStride,
                                 const BYTE* WINPR_RESTRICT pUV, UINT32 uvStride, UINT32 width,
                                 UINT32 height)
{
	if (!picture || !pY || !pUV)
		return FALSE;

	const size_t chromaWidth = (width + 1ull) / 2ull;
	const size_t chromaHeight = (height + 1ull) / 2ull;
	if ((yStride < width) || (uvStride < 2ull * chromaWidth))
		return FALSE;

	if (!h264_i420_picture_ensure(picture, width, height))
		return FALSE;

	for (size_t y = 0; y < height; y++)
		memcpy(&picture->plane[0][y * picture->stride[0]], &pY[y * yStride], width);

	for (size_t y = 0; y < chromaHeight; y++)
		h264_deinterleave_row(&pUV[y * uvStride], &picture->plane[1][y * picture->stride[1]],
		                      &picture->plane[2][y * picture->stride[2]], chromaWidth);
	return TRUE;
}

void h264_set_decoded_i420(H264_CONTEXT* h264, BYTE* const plane[3], const UINT32 stride[3],
                           UINT32 width, UINT32 height)
{
	WINPR_ASSERT(h264);
	WINPR_ASSERT(!h264->Compressor);
	WINPR_ASSERT(plane);
	WINPR_ASSERT(stride);

	for (size_t x = 0; x < 3; x++)
	{
		h264->pYUVData[x] = plane[x];
		h264->iStride[x] = stride[x];
	}
	h264->YUVWidth = width;
	h264->YUVHeight = height;
	h264->yuv444 = FALSE;
	h264->nv12 = FALSE;
}

void h264_set_decoded_nv12(H264_CONTEXT* h264, BYTE* pY, UINT32 yStride, BYTE* pUV, UINT32 uvStride,
                           UINT32 width, UINT32 height)
{
	WINPR_ASSERT(h264);
	WINPR_ASSERT(!h264->Compressor);

	h264->pYUVData[0] = pY;
	h264->pYUVData[1] = pUV;
	h264->pYUVData[2] = nullptr;
	h264->iStride[0] = yStride;
	h264->iStride[1] = uvStride;
	h264->iStride[2] = 0;
	h264->YUVWidth = width;
	h264->YUVHeight = height;
	h264->yuv444 = FALSE;
	h264->nv12 = TRUE;
}

void h264_clear_decoded(H264_CONTEXT* h264)
{
	WINPR_ASSERT(h264);
	WINPR_ASSERT(!h264->Compressor);

	for (size_t x = 0; x < 3; x++)
	{
		h264->pYUVData[x] = nullptr;
		h264->iStride[x] = 0;
	}
	h264->YUVWidth = 0;
	h264->YUVHeight = 0;
	h264->nv12 = FALSE;
}

WINPR_ATTR_NODISCARD
static BOOL isRectValid(wLog* log, size_t pos, UINT32 width, UINT32 height,
                        const RECTANGLE_16* rect)
{
	WINPR_ASSERT(rect);
	if ((rect->left > width) || (rect->right > width) || (rect->left >= rect->right) ||
	    (rect->top > height) || (rect->bottom > height) || (rect->top >= rect->bottom))
	{
		char buffer[64] = WINPR_C_ARRAY_INIT;
		WLog_Print(log, WLOG_WARN,
		           "Rectangle %" PRIuz " %s outside of bounding frame %" PRIu32 "x%" PRIu32, pos,
		           rectangle_to_string(rect, buffer, sizeof(buffer)), width, height);
		return FALSE;
	}

	return TRUE;
}

WINPR_ATTR_NODISCARD
static BOOL areRectsValid(wLog* log, UINT32 width, UINT32 height, const RECTANGLE_16* rects,
                          UINT32 count)
{
	WINPR_ASSERT(rects || (count == 0));
	for (size_t x = 0; x < count; x++)
	{
		const RECTANGLE_16* rect = &rects[x];
		if (!isRectValid(log, x, width, height, rect))
			return FALSE;
	}
	return TRUE;
}

/* The most region rectangles of a frame isRegionWorkValid does not bound: the most 3.34.0 to
 * 3.34.2 accept */
#define H264_MAX_UNBOUNDED_RECTS 1080

/* How many times over more region rectangles may touch the 16x16 blocks of the destination, see
 * isRegionWorkValid */
#define H264_MAX_REGION_COVERAGE 4ull

/**
 * Bound the work the region rectangles of a frame make the colour conversion do.
 *
 * MS-RDPEGFX does not limit the number of rectangles of a RDPGFX_H264_METABLOCK. They may overlap,
 * and be as thin as a pixel: converting costs per rectangle as well as per pixel. Beyond
 * H264_MAX_UNBOUNDED_RECTS of them, count the 16x16 blocks each one touches, and allow them to
 * touch the blocks of width x height up to H264_MAX_REGION_COVERAGE times over. This bounds both
 * their number and the pixels they make the conversion write. The rectangles must be within
 * width x height (areRectsValid).
 */
WINPR_ATTR_NODISCARD
static BOOL isRegionWorkValid(wLog* log, UINT32 width, UINT32 height, const RECTANGLE_16* rects,
                              UINT32 count)
{
	WINPR_ASSERT(rects || (count == 0));

	if (count <= H264_MAX_UNBOUNDED_RECTS)
		return TRUE;

	const UINT64 max = H264_MAX_REGION_COVERAGE * ((width + 15ull) / 16) * ((height + 15ull) / 16);
	UINT64 blocks = 0;
	for (size_t x = 0; x < count; x++)
	{
		const RECTANGLE_16* rect = &rects[x];
		blocks += (((rect->right + 15ull) / 16) - (rect->left / 16)) *
		          (((rect->bottom + 15ull) / 16) - (rect->top / 16));
		if (blocks > max)
		{
			WLog_Print(log, WLOG_WARN,
			           "%" PRIu32 " rectangles touch the 16x16 blocks of %" PRIu32 "x%" PRIu32
			           " pixels more than %llu times over",
			           count, width, height, H264_MAX_REGION_COVERAGE);
			return FALSE;
		}
	}
	return TRUE;
}

WINPR_ATTR_NODISCARD
static int log_decompress(H264_CONTEXT* h264, const BYTE* pSrcData, UINT32 SrcSize,
                          const RECTANGLE_16* rects, UINT32 nrRects)
{
	WINPR_ASSERT(h264);
	WINPR_ASSERT(h264->subsystem);
	WINPR_ASSERT(h264->subsystem->Decompress);

	const int status = h264->subsystem->Decompress(h264, pSrcData, SrcSize);
	if (status < 0)
	{
		WLog_Print(h264->log, WLOG_WARN, "H264 decompress failed with %d", status);
		return status;
	}

	/* no picture decoded, nothing to validate */
	if (status == 0)
		return 0;

	/* some server implementations (krdc) use H264 frames smaller than the surface sizes,
	 * validate the regions against this size as well */
	if (!areRectsValid(h264->log, h264->YUVWidth, h264->YUVHeight, rects, nrRects))
		return -1015;
	if (!areRectsValid(h264->log, h264->width, h264->height, rects, nrRects))
		return -1016;
	return status;
}

/* A full resolution 4:4:4 picture (HEVC 4:4:4): every pixel has its own chroma sample, convert
 * only the updated regions. The colour is BT.709 full range as for 4:2:0. */
WINPR_ATTR_NODISCARD
static BOOL yuv444_planes_decode(H264_CONTEXT* h264, DWORD DstFormat, BYTE* pDstData,
                                 UINT32 nDstStep, const RECTANGLE_16* regionRects,
                                 UINT32 numRegionRects)
{
	WINPR_ASSERT(h264);

	primitives_t* prims = primitives_get();
	if (!prims || !prims->I444ToRGB_8u)
		return FALSE;

	const size_t bpp = FreeRDPGetBytesPerPixel(DstFormat);
	for (UINT32 x = 0; x < numRegionRects; x++)
	{
		const RECTANGLE_16* rect = &regionRects[x];
		const prim_size_t roi = { .width = rect->right - rect->left,
			                      .height = rect->bottom - rect->top };
		const BYTE* pSrc[3] = WINPR_C_ARRAY_INIT;
		for (size_t p = 0; p < 3; p++)
			pSrc[p] = &h264->pYUVData[p][1ull * rect->top * h264->iStride[p] + rect->left];
		BYTE* pDst = &pDstData[1ull * rect->top * nDstStep + rect->left * bpp];

		if (prims->I444ToRGB_8u(pSrc, h264->iStride, pDst, nDstStep, DstFormat, &roi) !=
		    PRIMITIVES_SUCCESS)
			return FALSE;
	}
	return TRUE;
}

/* A failure is what remains unless the decode gets to its end */
static void h264_last_decode_begin(H264_CONTEXT* h264)
{
	WINPR_ASSERT(h264);
	const FREERDP_DECODE_RESULT result = { .status = FREERDP_DECODE_FAILED,
		                                   .backend =
		                                       h264->subsystem ? h264->subsystem->name : nullptr };
	h264->lastDecode = result;
}

BOOL h264_context_get_last_decode(const H264_CONTEXT* h264, FREERDP_DECODE_RESULT* result)
{
	if (!h264 || !result)
		return FALSE;
	*result = h264->lastDecode;
	return TRUE;
}

INT32 avc420_decompress(H264_CONTEXT* h264, const BYTE* pSrcData, UINT32 SrcSize, BYTE* pDstData,
                        DWORD DstFormat, UINT32 nDstStep, UINT32 nDstWidth, UINT32 nDstHeight,
                        const RECTANGLE_16* regionRects, UINT32 numRegionRects)
{
	return h26X_decompress(h264, pSrcData, SrcSize, pDstData, DstFormat, nDstStep, nDstWidth,
	                       nDstHeight, regionRects, numRegionRects);
}

INT32 h26X_decompress(H264_CONTEXT* h264, const BYTE* pSrcData, UINT32 SrcSize, BYTE* pDstData,
                      DWORD DstFormat, UINT32 nDstStep, WINPR_ATTR_UNUSED UINT32 nDstWidth,
                      WINPR_ATTR_UNUSED UINT32 nDstHeight, const RECTANGLE_16* regionRects,
                      UINT32 numRegionRects)
{
	int status = 0;
	const BYTE* pYUVData[3];

	if (!h264)
		return -1001;

	h264_last_decode_begin(h264);

	if (h264->Compressor)
		return -1001;

	if (!areRectsValid(h264->log, nDstWidth, nDstHeight, regionRects, numRegionRects))
		return -1013;
	if (!isRegionWorkValid(h264->log, nDstWidth, nDstHeight, regionRects, numRegionRects))
		return -1017;

	status = log_decompress(h264, pSrcData, SrcSize, regionRects, numRegionRects);

	if (status == 0)
	{
		h264->lastDecode.status = FREERDP_DECODE_NO_PICTURE;
		return 1;
	}

	if (status < 0)
		return status;

	if (h264->yuv444)
	{
		if (!yuv444_planes_decode(h264, DstFormat, pDstData, nDstStep, regionRects, numRegionRects))
			return -1002;
		h264->lastDecode.status = FREERDP_DECODE_PICTURE;
		return 1;
	}

	if (h264->nv12)
	{
		const BYTE* pNV12[2] = { h264->pYUVData[0], h264->pYUVData[1] };
		const UINT32 nv12Stride[2] = { h264->iStride[0], h264->iStride[1] };
		if (!yuv420_context_decode_nv12(h264->yuv, pNV12, nv12Stride, h264->YUVHeight, DstFormat,
		                                pDstData, nDstStep, regionRects, numRegionRects))
			return -1002;
		h264->lastDecode.status = FREERDP_DECODE_PICTURE;
		return 1;
	}

	pYUVData[0] = h264->pYUVData[0];
	pYUVData[1] = h264->pYUVData[1];
	pYUVData[2] = h264->pYUVData[2];
	if (!yuv420_context_decode(h264->yuv, pYUVData, h264->iStride, h264->YUVHeight, DstFormat,
	                           pDstData, nDstStep, regionRects, numRegionRects))
		return -1002;

	h264->lastDecode.status = FREERDP_DECODE_PICTURE;
	return 1;
}

WINPR_ATTR_NODISCARD
BOOL allocate_h264_metablock(UINT32 QP, RECTANGLE_16* rectangles, RDPGFX_H264_METABLOCK* meta,
                             size_t count)
{
	/* [MS-RDPEGFX] 2.2.4.4.2 RDPGFX_AVC420_QUANT_QUALITY */
	if (!meta || (QP > UINT8_MAX))
	{
		free(rectangles);
		return FALSE;
	}

	meta->regionRects = rectangles;
	if (count == 0)
		return TRUE;

	if (count > UINT32_MAX)
		return FALSE;

	meta->quantQualityVals = calloc(count, sizeof(RDPGFX_H264_QUANT_QUALITY));

	if (!meta->quantQualityVals || !meta->regionRects)
		return FALSE;
	meta->numRegionRects = (UINT32)count;
	for (size_t x = 0; x < count; x++)
	{
		RDPGFX_H264_QUANT_QUALITY* cur = &meta->quantQualityVals[x];
		cur->qp = (UINT8)QP;

		/* qpVal bit 6 and 7 are flags, so mask them out here.
		 * qualityVal is [0-100] so 100 - qpVal [0-64] is always in range */
		cur->qualityVal = 100 - (QP & 0x3F);
	}
	return TRUE;
}

WINPR_ATTR_NODISCARD
static inline BOOL diff_tile(const RECTANGLE_16* regionRect, BYTE* pYUVData[3],
                             BYTE* pOldYUVData[3], UINT32 const iStride[3])
{
	size_t size = 0;

	if (!regionRect || !pYUVData || !pOldYUVData || !iStride)
		return FALSE;
	size = regionRect->right - regionRect->left;
	if (regionRect->right > iStride[0])
		return FALSE;
	if (regionRect->right / 2u > iStride[1])
		return FALSE;
	if (regionRect->right / 2u > iStride[2])
		return FALSE;

	for (size_t y = regionRect->top; y < regionRect->bottom; y++)
	{
		const BYTE* cur0 = &pYUVData[0][y * iStride[0]];
		const BYTE* old0 = &pOldYUVData[0][y * iStride[0]];

		if (memcmp(&cur0[regionRect->left], &old0[regionRect->left], size) != 0)
			return TRUE;
	}

	/* the U and V planes have half the rows: the tile's chroma is on rows top / 2 to
	 * (bottom + 1) / 2. Row y of them is screen row 2 * y, so reading row y here compared
	 * another part of the screen (and past the planes' content below half height). */
	const size_t uvLeft = regionRect->left / 2u;
	const size_t uvSize = (regionRect->right + 1u) / 2u - uvLeft;
	for (size_t y = regionRect->top / 2u; y < (regionRect->bottom + 1u) / 2u; y++)
	{
		const BYTE* cur1 = &pYUVData[1][y * iStride[1]];
		const BYTE* cur2 = &pYUVData[2][y * iStride[2]];
		const BYTE* old1 = &pOldYUVData[1][y * iStride[1]];
		const BYTE* old2 = &pOldYUVData[2][y * iStride[2]];

		if (memcmp(&cur1[uvLeft], &old1[uvLeft], uvSize) != 0)
			return TRUE;
		if (memcmp(&cur2[uvLeft], &old2[uvLeft], uvSize) != 0)
			return TRUE;
	}
	return FALSE;
}

/* The AVC444v2 auxiliary view keeps the chroma detail of screen columns [left, right) in two
 * halves (MS-RDPEGFX 3.3.8.3.3): in its Y plane at [left / 2, right / 2) and, width / 2 further,
 * at [width / 2 + left / 2, width / 2 + right / 2) on the same rows; in its U and V planes at a
 * quarter of those columns on half the rows. Comparing the tile's own columns there, as
 * diff_tile does, looks at other pixels, so a tile whose chroma changed could go unreported
 * and the client kept its old colours. */
WINPR_ATTR_NODISCARD
static inline BOOL diff_tile_avc444v2_aux(const RECTANGLE_16* tile, UINT32 width, BYTE* pYUVData[3],
                                          BYTE* pOldYUVData[3], UINT32 const iStride[3])
{
	if (!tile || !pYUVData || !pOldYUVData || !iStride || (tile->right <= tile->left))
		return FALSE;

	const size_t l2 = tile->left / 2u;
	const size_t n2 = (tile->right + 1u) / 2u - l2;
	const size_t h2 = width / 2u;
	const size_t l4 = tile->left / 4u;
	const size_t n4 = (tile->right + 3u) / 4u - l4;
	const size_t h4 = width / 4u;

	if ((h2 + l2 + n2 > iStride[0]) || (h4 + l4 + n4 > iStride[1]) || (h4 + l4 + n4 > iStride[2]))
		return TRUE; /* can't tell: send it */

	for (size_t y = tile->top; y < tile->bottom; y++)
	{
		const BYTE* cur = &pYUVData[0][y * iStride[0]];
		const BYTE* old = &pOldYUVData[0][y * iStride[0]];
		if ((memcmp(&cur[l2], &old[l2], n2) != 0) ||
		    (memcmp(&cur[h2 + l2], &old[h2 + l2], n2) != 0))
			return TRUE;
	}

	for (size_t y = tile->top / 2u; y < (tile->bottom + 1u) / 2u; y++)
	{
		for (size_t p = 1; p < 3; p++)
		{
			const BYTE* cur = &pYUVData[p][y * iStride[p]];
			const BYTE* old = &pOldYUVData[p][y * iStride[p]];
			if ((memcmp(&cur[l4], &old[l4], n4) != 0) ||
			    (memcmp(&cur[h4 + l4], &old[h4 + l4], n4) != 0))
				return TRUE;
		}
	}
	return FALSE;
}

BOOL detect_changes(BOOL firstFrameDone, UINT32 QP, const RECTANGLE_16* regionRect,
                    BYTE* pYUVData[3], BYTE* pOldYUVData[3], UINT32 const iStride[3],
                    UINT32 v2AuxWidth, RDPGFX_H264_METABLOCK* meta)
{
	size_t count = 0;
	size_t wc = 0;
	size_t hc = 0;
	RECTANGLE_16* rectangles = nullptr;

	if (!regionRect || !pYUVData || !pOldYUVData || !iStride || !meta)
		return FALSE;

	wc = (regionRect->right - regionRect->left) / 64 + 1;
	hc = (regionRect->bottom - regionRect->top) / 64 + 1;
	rectangles = calloc(wc * hc, sizeof(RECTANGLE_16));
	if (!rectangles)
		return FALSE;

	if (firstFrameDone)
	{
		for (size_t y = 0; y < regionRect->bottom - regionRect->top; y += 64)
		{
			for (size_t x = 0; x < regionRect->right - regionRect->left; x += 64)
			{
				RECTANGLE_16 rect = {
					.left = (UINT16)MIN(UINT16_MAX, regionRect->left + x),
					.top = (UINT16)MIN(UINT16_MAX, regionRect->top + y),
					.right =
					    (UINT16)MIN(UINT16_MAX, MIN(regionRect->left + x + 64, regionRect->right)),
					.bottom =
					    (UINT16)MIN(UINT16_MAX, MIN(regionRect->top + y + 64, regionRect->bottom))
				};
				const BOOL changed =
				    v2AuxWidth
				        ? diff_tile_avc444v2_aux(&rect, v2AuxWidth, pYUVData, pOldYUVData, iStride)
				        : diff_tile(&rect, pYUVData, pOldYUVData, iStride);
				if (changed)
					rectangles[count++] = rect;
			}
		}
	}
	if (!firstFrameDone || (count > 1080))
	{
		rectangles[0] = *regionRect;
		count = 1;
	}
	if (!allocate_h264_metablock(QP, rectangles, meta, count))
		return FALSE;
	return TRUE;
}

/* [MS-RDPEGFX] needs every picture back from the client's decoder as soon as it is decoded: an
 * AVC444 frame is two pictures of one stream, combined right away, and the client shows an AVC420
 * picture as it arrives. Without a VUI bitstream_restriction a decoder has to assume frame
 * reordering up to the DPB size of the stream's level (H.264 E.2.1, C.4.5.3) and holds that many
 * pictures before it outputs one (5 at 3840x2160, level 5.1); mstsc then shows old pictures, and
 * main and auxiliary views of different frames. VideoToolbox writes no VUI, other encoders may
 * omit the restriction too, B frames or not. Declare that no picture is reordered in every SPS
 * an encoder hands out; the encoders here code no B frames (baseline profile, no reordering). */
typedef struct
{
	const uint8_t* data;
	size_t size; /* bytes */
	size_t pos;  /* bits */
	int error;
} H264_SPS_READER;

typedef struct
{
	uint8_t* data;
	size_t size; /* bytes allocated */
	size_t pos;  /* bits */
} H264_SPS_WRITER;

static uint32_t h264_sps_rd_u(H264_SPS_READER* r, unsigned n)
{
	uint32_t v = 0;
	for (unsigned i = 0; i < n; i++)
	{
		if (r->pos >= r->size * 8)
		{
			r->error = 1;
			return 0;
		}
		v = (v << 1) | ((r->data[r->pos / 8] >> (7 - (r->pos % 8))) & 1);
		r->pos++;
	}
	return v;
}

static uint32_t h264_sps_rd_ue(H264_SPS_READER* r)
{
	unsigned zeros = 0;
	while (!r->error && (h264_sps_rd_u(r, 1) == 0))
	{
		if (++zeros > 31)
		{
			r->error = 1;
			return 0;
		}
	}
	if (r->error)
		return 0;
	return (uint32_t)(((1ull << zeros) - 1) + h264_sps_rd_u(r, zeros));
}

static int32_t h264_sps_rd_se(H264_SPS_READER* r)
{
	const uint32_t k = h264_sps_rd_ue(r);
	return (k & 1) ? (int32_t)((k + 1) / 2) : -(int32_t)(k / 2);
}

static void h264_sps_wr_u(H264_SPS_WRITER* w, uint32_t v, unsigned n)
{
	for (unsigned i = n; i > 0; i--, w->pos++)
	{
		if ((v >> (i - 1)) & 1)
			w->data[w->pos / 8] |= (uint8_t)(0x80 >> (w->pos % 8));
	}
}

static void h264_sps_wr_ue(H264_SPS_WRITER* w, uint32_t v)
{
	const uint64_t x = (uint64_t)v + 1;
	unsigned bits = 0;
	while ((x >> bits) > 1)
		bits++;
	h264_sps_wr_u(w, 0, bits);
	h264_sps_wr_u(w, (uint32_t)x, bits + 1);
}

static void h264_sps_skip_hrd(H264_SPS_READER* r)
{
	const uint32_t count = h264_sps_rd_ue(r) + 1; /* cpb_cnt_minus1 */
	if (count > 32)
	{
		r->error = 1;
		return;
	}
	h264_sps_rd_u(r, 8); /* bit_rate_scale, cpb_size_scale */
	for (uint32_t i = 0; i < count; i++)
	{
		h264_sps_rd_ue(r);   /* bit_rate_value_minus1 */
		h264_sps_rd_ue(r);   /* cpb_size_value_minus1 */
		h264_sps_rd_u(r, 1); /* cbr_flag */
	}
	h264_sps_rd_u(r, 20); /* four 5 bit delay/length fields */
}

WINPR_ATTR_NODISCARD
/* nal: one SPS NAL unit, header byte included, no start code.
 * Returns a new NAL unit in *out (free() it), or 0 with *out = nullptr when the SPS already
 * declares bitstream_restriction (send it as it is), or -1 on a parse error. */
static int h264_sps_no_reorder(const uint8_t* nal, size_t size, uint8_t** out, size_t* outSize)
{
	*out = nullptr;
	*outSize = 0;
	if ((size < 4) || ((nal[0] & 0x1F) != 7))
		return -1;

	/* RBSP: drop emulation prevention bytes */
	uint8_t* rbsp = malloc(size);
	if (!rbsp)
		return -1;
	size_t rbspSize = 0;
	unsigned zeros = 0;
	for (size_t i = 1; i < size; i++)
	{
		if ((zeros >= 2) && (nal[i] == 3))
		{
			zeros = 0;
			continue;
		}
		zeros = (nal[i] == 0) ? zeros + 1 : 0;
		rbsp[rbspSize++] = nal[i];
	}

	H264_SPS_READER r = { rbsp, rbspSize, 0, 0 };
	const uint32_t profile = h264_sps_rd_u(&r, 8);
	h264_sps_rd_u(&r, 16); /* constraint flags, level_idc */
	h264_sps_rd_ue(&r);    /* seq_parameter_set_id */
	switch (profile)
	{
		case 100:
		case 110:
		case 122:
		case 244:
		case 44:
		case 83:
		case 86:
		case 118:
		case 128:
		case 138:
		case 139:
		case 134:
		case 135:
		{
			const uint32_t chroma = h264_sps_rd_ue(&r);
			if (chroma == 3)
				h264_sps_rd_u(&r, 1); /* separate_colour_plane_flag */
			h264_sps_rd_ue(&r);       /* bit_depth_luma_minus8 */
			h264_sps_rd_ue(&r);       /* bit_depth_chroma_minus8 */
			h264_sps_rd_u(&r, 1);     /* qpprime_y_zero_transform_bypass_flag */
			if (h264_sps_rd_u(&r, 1)) /* seq_scaling_matrix_present_flag */
			{
				for (unsigned i = 0; i < ((chroma != 3) ? 8u : 12u); i++)
				{
					if (!h264_sps_rd_u(&r, 1))
						continue;
					int last = 8;
					int next = 8;
					for (unsigned j = 0; j < ((i < 6) ? 16u : 64u); j++)
					{
						if (next != 0)
							next = (last + h264_sps_rd_se(&r) + 256) % 256;
						last = (next == 0) ? last : next;
					}
				}
			}
			break;
		}
		default:
			break;
	}
	h264_sps_rd_ue(&r); /* log2_max_frame_num_minus4 */
	const uint32_t pocType = h264_sps_rd_ue(&r);
	if (pocType == 0)
		h264_sps_rd_ue(&r); /* log2_max_pic_order_cnt_lsb_minus4 */
	else if (pocType == 1)
	{
		h264_sps_rd_u(&r, 1);
		h264_sps_rd_se(&r);
		h264_sps_rd_se(&r);
		const uint32_t n = h264_sps_rd_ue(&r);
		for (uint32_t i = 0; (i < n) && !r.error; i++)
			h264_sps_rd_se(&r);
	}
	const uint32_t refFrames = h264_sps_rd_ue(&r); /* max_num_ref_frames */
	h264_sps_rd_u(&r, 1);                          /* gaps_in_frame_num_value_allowed_flag */
	h264_sps_rd_ue(&r);                            /* pic_width_in_mbs_minus1 */
	h264_sps_rd_ue(&r);                            /* pic_height_in_map_units_minus1 */
	if (!h264_sps_rd_u(&r, 1))                     /* frame_mbs_only_flag */
		h264_sps_rd_u(&r, 1);                      /* mb_adaptive_frame_field_flag */
	h264_sps_rd_u(&r, 1);                          /* direct_8x8_inference_flag */
	if (h264_sps_rd_u(&r, 1))                      /* frame_cropping_flag */
	{
		for (unsigned i = 0; i < 4; i++)
			h264_sps_rd_ue(&r);
	}

	/* keep is the number of bits copied unchanged; the flag after them becomes 1 */
	size_t keep = r.pos;
	const int hasVui = (int)h264_sps_rd_u(&r, 1);
	if (hasVui)
	{
		if (h264_sps_rd_u(&r, 1) &&
		    (h264_sps_rd_u(&r, 8) == 255)) /* aspect_ratio_info, Extended_SAR */
			h264_sps_rd_u(&r, 32);
		if (h264_sps_rd_u(&r, 1)) /* overscan_info_present_flag */
			h264_sps_rd_u(&r, 1);
		if (h264_sps_rd_u(&r, 1)) /* video_signal_type_present_flag */
		{
			h264_sps_rd_u(&r, 4);
			if (h264_sps_rd_u(&r, 1)) /* colour_description_present_flag */
				h264_sps_rd_u(&r, 24);
		}
		if (h264_sps_rd_u(&r, 1)) /* chroma_loc_info_present_flag */
		{
			h264_sps_rd_ue(&r);
			h264_sps_rd_ue(&r);
		}
		if (h264_sps_rd_u(&r, 1)) /* timing_info_present_flag */
		{
			h264_sps_rd_u(&r, 32);
			h264_sps_rd_u(&r, 32);
			h264_sps_rd_u(&r, 1);
		}
		const uint32_t nalHrd = h264_sps_rd_u(&r, 1);
		if (nalHrd)
			h264_sps_skip_hrd(&r);
		const uint32_t vclHrd = h264_sps_rd_u(&r, 1);
		if (vclHrd)
			h264_sps_skip_hrd(&r);
		if (nalHrd || vclHrd)
			h264_sps_rd_u(&r, 1); /* low_delay_hrd_flag */
		h264_sps_rd_u(&r, 1);     /* pic_struct_present_flag */
		keep = r.pos;
		if (h264_sps_rd_u(&r, 1)) /* bitstream_restriction_flag: already declared */
		{
			free(rbsp);
			return r.error ? -1 : 0;
		}
	}
	if (r.error)
	{
		free(rbsp);
		return -1;
	}

	/* the new RBSP is at most a few bytes longer: the VUI below is under 8 bytes */
	H264_SPS_WRITER w = { calloc(1, rbspSize + 16), rbspSize + 16, 0 };
	if (!w.data)
	{
		free(rbsp);
		return -1;
	}
	for (size_t i = 0; i < keep; i++)
		h264_sps_wr_u(&w, (rbsp[i / 8] >> (7 - (i % 8))) & 1, 1);
	free(rbsp);
	if (!hasVui)
	{
		h264_sps_wr_u(&w, 1, 1); /* vui_parameters_present_flag */
		h264_sps_wr_u(&w, 0, 8); /* aspect ratio .. pic_struct: none present */
	}
	h264_sps_wr_u(&w, 1, 1); /* bitstream_restriction_flag */
	h264_sps_wr_u(&w, 1, 1); /* motion_vectors_over_pic_boundaries_flag */
	h264_sps_wr_ue(&w, 2);   /* max_bytes_per_pic_denom (the inferred default) */
	h264_sps_wr_ue(&w, 1);   /* max_bits_per_mb_denom (the inferred default) */
	h264_sps_wr_ue(&w, 15);  /* log2_max_mv_length_horizontal (the inferred default) */
	h264_sps_wr_ue(&w, 15);  /* log2_max_mv_length_vertical (the inferred default) */
	h264_sps_wr_ue(&w, 0);   /* max_num_reorder_frames */
	h264_sps_wr_ue(&w, (refFrames > 0) ? refFrames : 1); /* max_dec_frame_buffering */
	h264_sps_wr_u(&w, 1, 1); /* rbsp_stop_one_bit, then zero bits to the byte boundary */
	const size_t newRbsp = (w.pos + 7) / 8;

	/* NAL unit: header, RBSP with emulation prevention bytes put back */
	uint8_t* dst = malloc(1 + newRbsp * 3 / 2 + 1);
	if (!dst)
	{
		free(w.data);
		return -1;
	}
	size_t n = 0;
	dst[n++] = nal[0];
	zeros = 0;
	for (size_t i = 0; i < newRbsp; i++)
	{
		if ((zeros >= 2) && (w.data[i] <= 3))
		{
			dst[n++] = 3;
			zeros = 0;
		}
		zeros = (w.data[i] == 0) ? zeros + 1 : 0;
		dst[n++] = w.data[i];
	}
	free(w.data);
	*out = dst;
	*outSize = n;
	return 1;
}

/* Every SPS in the Annex B frame gets the bitstream_restriction (h264_sps_no_reorder), into
 * h264->spsData; the frame stays where it is when none needs it */
WINPR_ATTR_NODISCARD
static BOOL h264_declare_no_reorder(H264_CONTEXT* h264, BYTE** ppDstData, UINT32* pDstSize)
{
	WINPR_ASSERT(h264);
	WINPR_ASSERT(ppDstData);
	WINPR_ASSERT(pDstSize);

	const BYTE* data = *ppDstData;
	const size_t size = *pDstSize;
	if (!data || (size == 0))
		return TRUE;

	BYTE* out = nullptr;
	size_t outSize = 0;
	size_t copied = 0; /* bytes of data in out (or, while out is nullptr, unchanged) */
	size_t offset = 0;
	while (offset + 3 <= size)
	{
		if ((data[offset] != 0) || (data[offset + 1] != 0) || (data[offset + 2] != 1))
		{
			offset++;
			continue;
		}
		const size_t start = offset + 3;
		size_t end = start;
		while ((end + 3 <= size) &&
		       ((data[end] != 0) || (data[end + 1] != 0) || (data[end + 2] != 1)))
			end++;
		if (end + 3 > size)
			end = size;
		offset = end;
		/* zero bytes before the next start code belong to it (or are trailing_zero_8bits) */
		size_t last = end;
		while ((last > start) && (data[last - 1] == 0))
			last--;
		if ((last == start) || ((data[start] & 0x1F) != 7))
			continue;

		BYTE* sps = nullptr;
		size_t spsSize = 0;
		const int rc = h264_sps_no_reorder(&data[start], last - start, &sps, &spsSize);
		if (rc < 0)
			WLog_Print(h264->log, WLOG_WARN, "H264 encoder: SPS not understood, sent as it is");
		if (rc <= 0)
			continue;

		/* the new SPS is a few bytes longer; room for the frame and all of them */
		const size_t need = outSize + (start - copied) + spsSize + (size - last);
		if (need > h264->spsDataSize)
		{
			BYTE* tmp = realloc(h264->spsData, need + 64);
			if (!tmp)
			{
				free(sps);
				return FALSE;
			}
			h264->spsData = tmp;
			h264->spsDataSize = need + 64;
		}
		out = h264->spsData;
		memcpy(&out[outSize], &data[copied], start - copied);
		outSize += start - copied;
		memcpy(&out[outSize], sps, spsSize);
		outSize += spsSize;
		free(sps);
		copied = last;
	}
	if (!out)
		return TRUE;

	memcpy(&out[outSize], &data[copied], size - copied);
	outSize += size - copied;
	if (outSize > UINT32_MAX)
		return FALSE;
	*ppDstData = out;
	*pDstSize = (UINT32)outSize;
	return TRUE;
}

/* the subsystem's Compress; an H.264 frame it returns declares that no picture is reordered */
WINPR_ATTR_NODISCARD
static INT32 h264_subsystem_compress(H264_CONTEXT* h264, const BYTE** pcYUVData,
                                     const UINT32* iStride, BYTE** ppDstData, UINT32* pDstSize)
{
	WINPR_ASSERT(h264);
	WINPR_ASSERT(h264->subsystem);
	WINPR_ASSERT(h264->subsystem->Compress);

	const INT32 rc = h264->subsystem->Compress(h264, pcYUVData, iStride, ppDstData, pDstSize);
	if ((rc <= 0) || h264->hevc || h264->hevc444)
		return rc;
	if (!h264_declare_no_reorder(h264, ppDstData, pDstSize))
		return -1;
	return rc;
}

INT32 h264_get_yuv_buffer(H264_CONTEXT* h264, UINT32 nSrcStride, UINT32 nSrcWidth,
                          UINT32 nSrcHeight, BYTE* YUVData[3], UINT32 stride[3])
{
	if (!h264 || !h264->Compressor || !h264->subsystem || !h264->subsystem->Compress)
		return -1;

	if (!yuv_ensure_buffer(h264, nSrcStride, nSrcWidth, nSrcHeight, nSrcWidth))
		return -1;

	for (size_t x = 0; x < 3; x++)
	{
		YUVData[x] = h264->pYUVData[x];
		stride[x] = h264->iStride[x];
	}

	return 0;
}

INT32 h264_compress(H264_CONTEXT* h264, BYTE** ppDstData, UINT32* pDstSize)
{
	if (!h264 || !h264->Compressor || !h264->subsystem || !h264->subsystem->Compress)
		return -1;

	const BYTE* pcYUVData[3] = { h264->pYUVData[0], h264->pYUVData[1], h264->pYUVData[2] };

	return h264_subsystem_compress(h264, pcYUVData, h264->iStride, ppDstData, pDstSize);
}

/* The region to encode, rounded out to the 16 pixel macroblock grid inside the frame.
 * Clients rebuild AVC444 colours relative to each region's corner: the odd chroma columns and
 * rows, and every fourth sample in AVC444v2 (MS-RDPEGFX 3.3.8.3.2, 3.3.8.3.3), are counted from
 * left and top. A region starting at an odd or unaligned column or row (the shadow server sends
 * the bounding box of what changed, at any pixel) put those samples one pixel off. Encoders work
 * on 16x16 macroblocks anyway, so the wider region costs no bits. */
static RECTANGLE_16 h264_align_region(const RECTANGLE_16* rect, UINT32 width, UINT32 height)
{
	WINPR_ASSERT(rect);
	const UINT32 right = MIN(width, ((UINT32)rect->right + 15u) & ~15u);
	const UINT32 bottom = MIN(height, ((UINT32)rect->bottom + 15u) & ~15u);
	const RECTANGLE_16 aligned = { (UINT16)(rect->left & ~15u), (UINT16)(rect->top & ~15u),
		                           (UINT16)MAX(rect->right, right),
		                           (UINT16)MAX(rect->bottom, bottom) };
	return aligned;
}

/* The encoder alternates between two sets of planes: the one it converts into this frame held
 * the frame before last, and only the region is converted. Outside the region the encoder then
 * saw that older picture, a change every frame where nothing changed, which costs bits (and
 * takes them from what did change). Start from the last frame, unless the region is all of it. */
static void h264_keep_last_frame(const RECTANGLE_16* region, UINT32 width, UINT32 height,
                                 BYTE* dst[3], BYTE* const src[3], const size_t size[3])
{
	WINPR_ASSERT(region);
	if ((region->left == 0) && (region->top == 0) && (region->right >= width) &&
	    (region->bottom >= height))
		return;

	for (size_t x = 0; x < 3; x++)
	{
		if (dst[x] && src[x] && (size[x] > 0))
			memcpy(dst[x], src[x], size[x]);
	}
}

/* the size of the 4:2:0 planes, as yuv_ensure_buffer allocates them */
static void h264_yuv420_plane_sizes(const H264_CONTEXT* h264, size_t size[3])
{
	const size_t rows = h264->height + 32u - h264->height % 16u;
	for (size_t x = 0; x < 3; x++)
		size[x] = 1ull * h264->iStride[x] * rows;
}

INT32 avc420_compress(H264_CONTEXT* h264, const BYTE* pSrcData, DWORD SrcFormat, UINT32 nSrcStep,
                      UINT32 nSrcWidth, UINT32 nSrcHeight, const RECTANGLE_16* regionRect,
                      BYTE** ppDstData, UINT32* pDstSize, RDPGFX_H264_METABLOCK* meta)
{
	INT32 rc = -1;
	BYTE* pYUVData[3] = WINPR_C_ARRAY_INIT;
	const BYTE* pcYUVData[3] = WINPR_C_ARRAY_INIT;
	BYTE* pOldYUVData[3] = WINPR_C_ARRAY_INIT;

	if (!h264 || !regionRect || !meta || !h264->Compressor)
		return -1;

	if (!h264->subsystem->Compress)
		return -1;

	if (!avc420_ensure_buffer(h264, nSrcStep, nSrcWidth, nSrcHeight))
		return -1;

	if (h264->encodingBuffer)
	{
		for (size_t x = 0; x < 3; x++)
		{
			pYUVData[x] = h264->pYUVData[x];
			pOldYUVData[x] = h264->pOldYUVData[x];
		}
	}
	else
	{
		for (size_t x = 0; x < 3; x++)
		{
			pYUVData[x] = h264->pOldYUVData[x];
			pOldYUVData[x] = h264->pYUVData[x];
		}
	}
	h264->encodingBuffer = !h264->encodingBuffer;
	{
		size_t size420[3] = WINPR_C_ARRAY_INIT;
		h264_yuv420_plane_sizes(h264, size420);
		h264_keep_last_frame(regionRect, nSrcWidth, nSrcHeight, pYUVData, pOldYUVData, size420);
	}

	const RECTANGLE_16 aligned = h264_align_region(regionRect, nSrcWidth, nSrcHeight);
	if (!yuv420_context_encode(h264->yuv, pSrcData, nSrcStep, SrcFormat, h264->iStride, pYUVData,
	                           &aligned, 1))
		goto fail;

	if (!detect_changes(h264->firstLumaFrameDone, h264->QP, &aligned, pYUVData, pOldYUVData,
	                    h264->iStride, 0, meta))
		goto fail;

	if (meta->numRegionRects == 0)
	{
		rc = 0;
		goto fail;
	}

	for (size_t x = 0; x < 3; x++)
		pcYUVData[x] = pYUVData[x];

	rc = h264_subsystem_compress(h264, pcYUVData, h264->iStride, ppDstData, pDstSize);
	if ((rc == 0) && h264->compressDropped)
	{
		/* A rate-control drop must not advance the input-reference buffers: the
		 * encoder reference is still the last frame it actually received. Return 2
		 * so callers can requeue the damage instead of mistaking it for no change. */
		h264->encodingBuffer = !h264->encodingBuffer;
		rc = 2;
	}
	else if (rc >= 0)
		h264->firstLumaFrameDone = TRUE;

fail:
	if (rc < 0)
		free_h264_metablock(meta);
	return rc;
}

INT32 avc444_compress(H264_CONTEXT* h264, const BYTE* pSrcData, DWORD SrcFormat, UINT32 nSrcStep,
                      UINT32 nSrcWidth, UINT32 nSrcHeight, BYTE version, const RECTANGLE_16* region,
                      BYTE* op, BYTE** ppDstData, UINT32* pDstSize, BYTE** ppAuxDstData,
                      UINT32* pAuxDstSize, RDPGFX_H264_METABLOCK* meta,
                      RDPGFX_H264_METABLOCK* auxMeta)
{
	int rc = -1;
	BYTE* coded = nullptr;
	UINT32 codedSize = 0;
	BYTE** pYUV444Data = nullptr;
	BYTE** pOldYUV444Data = nullptr;
	BYTE** pYUVData = nullptr;
	BYTE** pOldYUVData = nullptr;

	if (!h264 || !h264->Compressor)
		return -1;

	if (!h264->subsystem->Compress)
		return -1;

	/* Clients read the V half of the AVC444v2 auxiliary view at half the 32 aligned width
	 * (MS-RDPEGFX 3.3.8.3.3, the combine in yuv.c), and Windows servers code such frames at that
	 * width: a 1360 pixel wide desktop as 1376. Coding the frame width put V at half of it,
	 * and every colour of a frame whose width is not a multiple of 32 came out wrong. Code the
	 * aligned width; yuv444_context_encode fills the columns beyond the frame. The region
	 * rectangles stay inside the frame, so clients show only its columns. */
	const UINT32 codedWidth = (version == 2) ? ((nSrcWidth + 31u) & ~31u) : nSrcWidth;
	if ((nSrcWidth > UINT16_MAX) || (codedWidth > UINT16_MAX))
		return -1;
	if (!yuv_ensure_buffer(h264, nSrcStep, nSrcWidth, nSrcHeight, codedWidth))
		return -1;

	if (!avc444_ensure_buffer(h264, nSrcHeight))
		return -1;

	if (h264->encodingBuffer)
	{
		pYUV444Data = h264->pOldYUV444Data;
		pOldYUV444Data = h264->pYUV444Data;
		pYUVData = h264->pOldYUVData;
		pOldYUVData = h264->pYUVData;
	}
	else
	{
		pYUV444Data = h264->pYUV444Data;
		pOldYUV444Data = h264->pOldYUV444Data;
		pYUVData = h264->pYUVData;
		pOldYUVData = h264->pOldYUVData;
	}
	h264->encodingBuffer = !h264->encodingBuffer;
	{
		size_t size420[3] = WINPR_C_ARRAY_INIT;
		size_t size444[3] = WINPR_C_ARRAY_INIT;
		h264_yuv420_plane_sizes(h264, size420);
		for (size_t x = 0; x < 3; x++)
			size444[x] = h264->iYUV444Size[x];
		h264_keep_last_frame(region, nSrcWidth, nSrcHeight, pYUVData, pOldYUVData, size420);
		h264_keep_last_frame(region, nSrcWidth, nSrcHeight, pYUV444Data, pOldYUV444Data, size444);
	}

	const RECTANGLE_16 aligned = h264_align_region(region, nSrcWidth, nSrcHeight);
	if (!yuv444_context_encode(h264->yuv, version, pSrcData, nSrcStep, SrcFormat, h264->iStride,
	                           pYUV444Data, pYUVData, &aligned, 1))
		goto fail;

	if (!detect_changes(h264->firstLumaFrameDone, h264->QP, &aligned, pYUV444Data, pOldYUV444Data,
	                    h264->iStride, 0, meta))
		goto fail;
	/* in AVC444v2 the auxiliary view is laid out by the coded width, not by screen position */
	if (!detect_changes(h264->firstChromaFrameDone, h264->QP, &aligned, pYUVData, pOldYUVData,
	                    h264->iStride, (version == 2) ? h264->width : 0, auxMeta))
		goto fail;

	/* [MS-RDPEGFX] 2.2.4.5 RFX_AVC444_BITMAP_STREAM
	 * LC:
	 * 0 ... Luma & Chroma
	 * 1 ... Luma
	 * 2 ... Chroma
	 */
	if ((meta->numRegionRects > 0) && (auxMeta->numRegionRects > 0))
		*op = 0;
	else if (meta->numRegionRects > 0)
		*op = 1;
	else if (auxMeta->numRegionRects > 0)
		*op = 2;
	else
	{
		WLog_Print(h264->log, WLOG_TRACE, "no changes detected for luma or chroma frame");
		rc = 0;
		goto fail;
	}

	/* AVC444 compresses luma and chroma as two inputs through the same encoder.
	 * Dropping only one of them would advance one reference sequence but not the
	 * other. Keep the MF frame-drop backstop scoped to AVC420 until AVC444 can
	 * make an all-or-nothing decision for the pair; adaptive QP still applies. */
	h264->compressDropDisabled = TRUE;

	if ((*op == 0) || (*op == 1))
	{
		const BYTE* pcYUV444Data[3] = { pYUV444Data[0], pYUV444Data[1], pYUV444Data[2] };

		if (h264_subsystem_compress(h264, pcYUV444Data, h264->iStride, &coded, &codedSize) < 0)
		{
			h264->compressDropDisabled = FALSE;
			goto fail;
		}
		h264->firstLumaFrameDone = TRUE;
		memcpy(h264->lumaData, coded, codedSize);
		*ppDstData = h264->lumaData;
		*pDstSize = codedSize;
	}

	if ((*op == 0) || (*op == 2))
	{
		const BYTE* pcYUVData[3] = { pYUVData[0], pYUVData[1], pYUVData[2] };

		if (h264_subsystem_compress(h264, pcYUVData, h264->iStride, &coded, &codedSize) < 0)
		{
			h264->compressDropDisabled = FALSE;
			goto fail;
		}
		h264->firstChromaFrameDone = TRUE;
		*ppAuxDstData = coded;
		*pAuxDstSize = codedSize;
	}

	h264->compressDropDisabled = FALSE;
	rc = 1;
fail:
	if (rc < 0)
	{
		free_h264_metablock(meta);
		free_h264_metablock(auxMeta);
	}
	return rc;
}

BOOL avc444_ensure_buffer(H264_CONTEXT* h264, DWORD nDstHeight)
{
	WINPR_ASSERT(h264);

	const UINT32* piMainStride = h264->iStride;
	UINT32* piDstSize = h264->iYUV444Size;
	UINT32* piDstStride = h264->iYUV444Stride;
	BYTE** ppYUVDstData = h264->pYUV444Data;
	BYTE** ppOldYUVDstData = h264->pOldYUV444Data;

	nDstHeight = MAX(h264->height, nDstHeight);
	const UINT32 pad = nDstHeight % 16;
	UINT32 padDstHeight = nDstHeight; /* Need alignment to 16x16 blocks */

	if (pad != 0)
		padDstHeight += 16 - pad;

	/* Add padding lines. Allows relaxing bounds checks in decoder functions */
	padDstHeight += 16;

	if ((piMainStride[0] == 0) || (padDstHeight == 0))
		return FALSE;

	const uint64_t dstsize = 1ull * piMainStride[0] * padDstHeight;
	if (dstsize > UINT32_MAX)
		return FALSE;

	if ((piMainStride[0] != piDstStride[0]) || (piDstSize[0] != dstsize))
	{
		const UINT32 size = WINPR_ASSERTING_INT_CAST(UINT32, dstsize);

		for (UINT32 x = 0; x < 3; x++)
		{
			BYTE* tmp1 = winpr_aligned_recalloc(ppYUVDstData[x], size, 1, 16);
			if (!tmp1)
				return FALSE;
			ppYUVDstData[x] = tmp1;
			BYTE* tmp2 = winpr_aligned_recalloc(ppOldYUVDstData[x], size, 1, 16);
			if (!tmp2)
				return FALSE;
			ppOldYUVDstData[x] = tmp2;
		}

		{
			BYTE* tmp = winpr_aligned_recalloc(h264->lumaData, size, 4, 16);
			if (!tmp)
				goto fail;
			h264->lumaData = tmp;
		}

		/* Only update stride and size after all buffers were successfully allocated,
		 * otherwise the next call would skip the reallocation and use too small planes */
		for (UINT32 x = 0; x < 3; x++)
		{
			piDstStride[x] = piMainStride[0];
			piDstSize[x] = size;
		}
	}

	for (UINT32 x = 0; x < 3; x++)
	{
		if (!ppOldYUVDstData[x] || !ppYUVDstData[x] || (piDstSize[x] == 0) || (piDstStride[x] == 0))
		{
			WLog_Print(h264->log, WLOG_ERROR,
			           "YUV buffer not initialized! check your decoder settings");
			goto fail;
		}
	}

	if (!h264->lumaData)
		goto fail;

	return TRUE;
fail:
	return FALSE;
}

WINPR_ATTR_NODISCARD
static BOOL avc444_process_rects(H264_CONTEXT* h264, const BYTE* pSrcData, UINT32 SrcSize,
                                 BYTE* pDstData, UINT32 DstFormat, UINT32 nDstStep,
                                 WINPR_ATTR_UNUSED UINT32 nDstWidth, UINT32 nDstHeight,
                                 const RECTANGLE_16* rects, UINT32 nrRects, avc444_frame_type type,
                                 BOOL* picture)
{
	const BYTE* pYUVData[3] = WINPR_C_ARRAY_INIT;
	BYTE* pYUVDstData[3] = WINPR_C_ARRAY_INIT;
	UINT32* piDstStride = h264->iYUV444Stride;
	BYTE** ppYUVDstData = h264->pYUV444Data;
	const UINT32* piStride = h264->iStride;

	const int status = log_decompress(h264, pSrcData, SrcSize, rects, nrRects);
	if (status < 0)
		return FALSE;
	if (status == 0)
		return TRUE;

	pYUVData[0] = h264->pYUVData[0];
	pYUVData[1] = h264->pYUVData[1];
	pYUVData[2] = h264->pYUVData[2];
	if (!avc444_ensure_buffer(h264, nDstHeight))
		return FALSE;

	pYUVDstData[0] = ppYUVDstData[0];
	pYUVDstData[1] = ppYUVDstData[1];
	pYUVDstData[2] = ppYUVDstData[2];
	if (h264->nv12)
	{
		const BYTE* pNV12[2] = { pYUVData[0], pYUVData[1] };
		const UINT32 nv12Stride[2] = { piStride[0], piStride[1] };
		if (!yuv444_context_decode_nv12(h264->yuv, (BYTE)type, pNV12, nv12Stride, h264->YUVHeight,
		                                pYUVDstData, piDstStride, DstFormat, pDstData, nDstStep,
		                                rects, nrRects))
			return FALSE;
	}
	else if (!yuv444_context_decode(h264->yuv, (BYTE)type, pYUVData, piStride, h264->YUVHeight,
	                                pYUVDstData, piDstStride, DstFormat, pDstData, nDstStep, rects,
	                                nrRects))
		return FALSE;

	*picture = TRUE;
	return TRUE;
}

#if defined(AVC444_FRAME_STAT)
static UINT64 op1 = 0;
static double op1sum = 0;
static UINT64 op2 = 0;
static double op2sum = 0;
static UINT64 op3 = 0;
static double op3sum = 0;
static double avg(UINT64* count, double old, double size)
{
	double tmp = size + *count * old;
	(*count)++;
	tmp = tmp / *count;
	return tmp;
}
#endif

INT32 avc444_decompress(H264_CONTEXT* h264, BYTE op, const RECTANGLE_16* regionRects,
                        UINT32 numRegionRects, const BYTE* pSrcData, UINT32 SrcSize,
                        const RECTANGLE_16* auxRegionRects, UINT32 numAuxRegionRect,
                        const BYTE* pAuxSrcData, UINT32 AuxSrcSize, BYTE* pDstData, DWORD DstFormat,
                        UINT32 nDstStep, UINT32 nDstWidth, UINT32 nDstHeight, UINT32 codecId)
{
	INT32 status = -1;
	BOOL picture = FALSE;
	avc444_frame_type chroma =
	    (codecId == RDPGFX_CODECID_AVC444) ? AVC444_CHROMAv1 : AVC444_CHROMAv2;

	if (!h264)
		return -1001;

	h264_last_decode_begin(h264);

	if (!regionRects || !pSrcData || !pDstData || h264->Compressor)
		return -1001;

	if (!areRectsValid(h264->log, nDstWidth, nDstHeight, regionRects, numRegionRects))
		return -1013;
	if (!areRectsValid(h264->log, nDstWidth, nDstHeight, auxRegionRects, numAuxRegionRect))
		return -1014;
	if (!isRegionWorkValid(h264->log, nDstWidth, nDstHeight, regionRects, numRegionRects))
		return -1017;
	if (!isRegionWorkValid(h264->log, nDstWidth, nDstHeight, auxRegionRects, numAuxRegionRect))
		return -1018;

	switch (op)
	{
		case 0: /* YUV420 in stream 1
		         * Chroma420 in stream 2 */
			if (!avc444_process_rects(h264, pSrcData, SrcSize, pDstData, DstFormat, nDstStep,
			                          nDstWidth, nDstHeight, regionRects, numRegionRects,
			                          AVC444_LUMA, &picture))
				status = -1;
			else if (!avc444_process_rects(h264, pAuxSrcData, AuxSrcSize, pDstData, DstFormat,
			                               nDstStep, nDstWidth, nDstHeight, auxRegionRects,
			                               numAuxRegionRect, chroma, &picture))
				status = -1;
			else
				status = 0;

			break;

		case 2: /* Chroma420 in stream 1 */
			if (!avc444_process_rects(h264, pSrcData, SrcSize, pDstData, DstFormat, nDstStep,
			                          nDstWidth, nDstHeight, regionRects, numRegionRects, chroma,
			                          &picture))
				status = -1;
			else
				status = 0;

			break;

		case 1: /* YUV420 in stream 1 */
			if (!avc444_process_rects(h264, pSrcData, SrcSize, pDstData, DstFormat, nDstStep,
			                          nDstWidth, nDstHeight, regionRects, numRegionRects,
			                          AVC444_LUMA, &picture))
				status = -1;
			else
				status = 0;

			break;

		default: /* WTF? */
			break;
	}

	if (status == 0)
		h264->lastDecode.status = picture ? FREERDP_DECODE_PICTURE : FREERDP_DECODE_NO_PICTURE;

#if defined(AVC444_FRAME_STAT)

	switch (op)
	{
		case 0:
			op1sum = avg(&op1, op1sum, SrcSize + AuxSrcSize);
			break;

		case 1:
			op2sum = avg(&op2, op2sum, SrcSize);
			break;

		case 2:
			op3sum = avg(&op3, op3sum, SrcSize);
			break;

		default:
			break;
	}

	WLog_Print(h264->log, WLOG_INFO,
	           "luma=%" PRIu64 " [avg=%lf] chroma=%" PRIu64 " [avg=%lf] combined=%" PRIu64
	           " [avg=%lf]",
	           op1, op1sum, op2, op2sum, op3, op3sum);
#endif
	return status;
}

#define MAX_SUBSYSTEMS 10
static INIT_ONCE subsystems_once = INIT_ONCE_STATIC_INIT;
static const H264_CONTEXT_SUBSYSTEM* subSystems[MAX_SUBSYSTEMS] = WINPR_C_ARRAY_INIT;

WINPR_ATTR_NODISCARD
static BOOL CALLBACK h264_register_subsystems(WINPR_ATTR_UNUSED PINIT_ONCE once,
                                              WINPR_ATTR_UNUSED PVOID param,
                                              WINPR_ATTR_UNUSED PVOID* context)
{
	int i = 0;

#ifdef WITH_MEDIACODEC
	{
		subSystems[i] = &g_Subsystem_mediacodec;
		i++;
	}
#endif
#if defined(_WIN32) && defined(WITH_MEDIA_FOUNDATION)
	{
		subSystems[i] = &g_Subsystem_MF;
		i++;
	}
#endif
#ifdef WITH_APPLE_VIDEOTOOLBOX
	{
		subSystems[i] = &g_Subsystem_VideoToolbox;
		i++;
	}
#endif
#ifdef WITH_OPENH264
	{
		subSystems[i] = &g_Subsystem_OpenH264;
		i++;
	}
#endif
#ifdef WITH_VIDEO_FFMPEG
	{
		subSystems[i] = &g_Subsystem_libavcodec;
		i++;
	}
#endif
#ifdef WITH_H264_WEBCODECS
	{
		subSystems[i] = &g_Subsystem_WebCodecs;
		i++;
	}
#endif
	return i > 0;
}

WINPR_ATTR_NODISCARD
static BOOL h264_context_init(H264_CONTEXT* h264)
{
	if (!h264)
		return FALSE;

	h264->subsystem = nullptr;
	h264->yuv444 = FALSE;
	h264->nv12 = FALSE;
	if (!InitOnceExecuteOnce(&subsystems_once, h264_register_subsystems, nullptr, nullptr))
		return FALSE;

	for (size_t i = 0; i < MAX_SUBSYSTEMS; i++)
	{
		const H264_CONTEXT_SUBSYSTEM* subsystem = subSystems[i];

		if (!subsystem || !subsystem->Init)
			break;

		if (subsystem->Init(h264))
		{
			h264->subsystem = subsystem;
			return TRUE;
		}
	}

	return FALSE;
}

static void h264_buffers_free(H264_CONTEXT* h264)
{
	WINPR_ASSERT(h264);
	for (size_t x = 0; x < 3; x++)
	{
		if (h264->Compressor)
		{
			winpr_aligned_free(h264->pYUVData[x]);
			winpr_aligned_free(h264->pOldYUVData[x]);
		}
		winpr_aligned_free(h264->pYUV444Data[x]);
		winpr_aligned_free(h264->pOldYUV444Data[x]);

		h264->pYUVData[x] = nullptr;
		h264->pOldYUVData[x] = nullptr;
		h264->pYUV444Data[x] = nullptr;
		h264->pOldYUV444Data[x] = nullptr;
	}
	winpr_aligned_free(h264->lumaData);
	h264->lumaData = nullptr;
	free(h264->spsData);
	h264->spsData = nullptr;
	h264->spsDataSize = 0;
}

BOOL h264_context_reset(H264_CONTEXT* h264, UINT32 width, UINT32 height)
{
	if (!h264)
		return FALSE;

	if (width > UINT16_MAX)
	{
		WLog_Print(h264->log, WLOG_ERROR, "h264::width %" PRIu32 " > %d, aborting", width,
		           UINT16_MAX);
		return FALSE;
	}
	if (height > UINT16_MAX)
	{
		WLog_Print(h264->log, WLOG_ERROR, "h264::height %" PRIu32 " > %d, aborting", height,
		           UINT16_MAX);
		return FALSE;
	}

	if (h264->subsystem && h264->subsystem->Uninit)
		h264->subsystem->Uninit(h264);

	h264_buffers_free(h264);
	h264->width = width;
	h264->frameWidth = width;
	h264->height = height;

	if (!h264_context_init(h264))
		return FALSE;

	return yuv_context_reset(h264->yuv, width, height);
}

H264_CONTEXT* h264_context_new(BOOL Compressor)
{
	return h264_context_new_ex(Compressor, FALSE, FALSE);
}

H264_CONTEXT* h264_context_new_ex(BOOL Compressor, BOOL hevc, BOOL hevc444)
{
	H264_CONTEXT* h264 = (H264_CONTEXT*)calloc(1, sizeof(H264_CONTEXT));
	if (!h264)
		return nullptr;

	h264->log = WLog_Get(TAG);

	if (!h264->log)
		goto fail;

	h264->hevc = hevc;
	h264->hevc444 = hevc444;
	h264->Compressor = Compressor;
	if (Compressor)
	{
		/* Default compressor settings, may be changed by caller */
		h264->BitRate = 1000000;
		h264->FrameRate = 30;
	}

	if (!h264_context_init(h264))
		goto fail;

	h264->yuv = yuv_context_new(Compressor, 0);
	if (!h264->yuv)
		goto fail;

	return h264;

fail:
	WINPR_PRAGMA_DIAG_PUSH
	WINPR_PRAGMA_DIAG_IGNORED_MISMATCHED_DEALLOC
	h264_context_free(h264);
	WINPR_PRAGMA_DIAG_POP
	return nullptr;
}

void h264_context_free(H264_CONTEXT* h264)
{
	if (!h264)
		return;

	if (h264->subsystem)
	{
		WINPR_ASSERT(h264->subsystem->Uninit);
		h264->subsystem->Uninit(h264);
	}

	h264_buffers_free(h264);

	yuv_context_free(h264->yuv);
	free(h264);
}

void free_h264_metablock(RDPGFX_H264_METABLOCK* meta)
{
	RDPGFX_H264_METABLOCK m = WINPR_C_ARRAY_INIT;
	if (!meta)
		return;
	free(meta->quantQualityVals);
	free(meta->regionRects);
	*meta = m;
}

BOOL h264_context_set_option(H264_CONTEXT* h264, H264_CONTEXT_OPTION option, UINT32 value)
{
	WINPR_ASSERT(h264);
	switch (option)
	{
		case H264_CONTEXT_OPTION_BITRATE:
			h264->BitRate = value;
			return TRUE;
		case H264_CONTEXT_OPTION_FRAMERATE:
			h264->FrameRate = value;
			return TRUE;
		case H264_CONTEXT_OPTION_RATECONTROL:
		{
			switch (value)
			{
				case H264_RATECONTROL_VBR:
					h264->RateControlMode = H264_RATECONTROL_VBR;
					return TRUE;
				case H264_RATECONTROL_CQP:
					h264->RateControlMode = H264_RATECONTROL_CQP;
					return TRUE;
				default:
					WLog_Print(h264->log, WLOG_WARN,
					           "Unknown H264_CONTEXT_OPTION_RATECONTROL value [0x%08" PRIx32 "]",
					           value);
					return FALSE;
			}
			return TRUE;
		}
		case H264_CONTEXT_OPTION_QP:
			h264->QP = value;
			return TRUE;
		case H264_CONTEXT_OPTION_USAGETYPE:
			h264->UsageType = value;
			return TRUE;
		case H264_CONTEXT_OPTION_HW_ACCEL:
#ifdef WITH_APPLE_VIDEOTOOLBOX
			/* VideoToolbox follows Apple's decoder-selection policy;
			 * ignore this option without reinitializing the decoder. */
			if (h264->subsystem == &g_Subsystem_VideoToolbox)
				return TRUE;
#endif
			if (h264->hwAccel == value)
				return TRUE;
			h264->hwAccel = (value);
			IFCALL(h264->subsystem->Uninit, h264);
			return IFCALLRESULT(TRUE, h264->subsystem->Init, h264);
		case H264_CONTEXT_OPTION_HEVC:
		{
			const BOOL hevc = value != 0;
			if (h264->hevc == hevc)
				return TRUE;
			/* the codec decides which subsystem can be used, select it again */
			if (h264->subsystem)
				IFCALL(h264->subsystem->Uninit, h264);
			h264->hevc = hevc;
			if (h264_context_init(h264))
				return TRUE;
			WLog_Print(h264->log, WLOG_WARN, "no H264 subsystem supports %s",
			           hevc ? "HEVC" : "H264");
			return FALSE;
		}
		case H264_CONTEXT_OPTION_HEVC444:
		{
			const BOOL hevc444 = value != 0;
			if (h264->hevc444 == hevc444)
				return TRUE;
			if (hevc444 && !h264->hevc)
			{
				WLog_Print(h264->log, WLOG_WARN, "HEVC 4:4:4 needs H264_CONTEXT_OPTION_HEVC");
				return FALSE;
			}
			if (h264->subsystem)
				IFCALL(h264->subsystem->Uninit, h264);
			h264->hevc444 = hevc444;
			if (h264_context_init(h264))
				return TRUE;
			WLog_Print(h264->log, WLOG_WARN, "no H264 subsystem supports HEVC %s",
			           hevc444 ? "4:4:4" : "4:2:0");
			return FALSE;
		}
		default:
			WLog_Print(h264->log, WLOG_WARN, "Unknown H264_CONTEXT_OPTION[0x%08" PRIx32 "]",
			           option);
			return FALSE;
	}
}

UINT32 h264_context_get_option(H264_CONTEXT* h264, H264_CONTEXT_OPTION option)
{
	WINPR_ASSERT(h264);
	switch (option)
	{
		case H264_CONTEXT_OPTION_BITRATE:
			return h264->BitRate;
		case H264_CONTEXT_OPTION_FRAMERATE:
			return h264->FrameRate;
		case H264_CONTEXT_OPTION_RATECONTROL:
			return h264->RateControlMode;
		case H264_CONTEXT_OPTION_QP:
			return h264->QP;
		case H264_CONTEXT_OPTION_USAGETYPE:
			return h264->UsageType;
		case H264_CONTEXT_OPTION_HW_ACCEL:
			return h264->hwAccel;
		case H264_CONTEXT_OPTION_HEVC:
			return h264->hevc ? 1 : 0;
		case H264_CONTEXT_OPTION_HEVC444:
			return h264->hevc444 ? 1 : 0;
		default:
			WLog_Print(h264->log, WLOG_WARN, "Unknown H264_CONTEXT_OPTION[0x%08" PRIx32 "]",
			           option);
			return 0;
	}
}

static BOOL codecSupportStatus[33][2];
static INIT_ONCE codecSupportStatusOnce = INIT_ONCE_STATIC_INIT;

static size_t codecFlagToIndex(FreeRDP_CodecFlags codec)
{
	for (size_t index = 0; index < 32; index++)
	{
		const size_t mask = 1ull << index;
		if (codec == mask)
			return index;
	}
	return ARRAYSIZE(codecSupportStatus) - 1;
}

static void setCodecSupportStatus(FreeRDP_CodecFlags codec, BOOL decoder, BOOL encoder)
{
	const size_t index = codecFlagToIndex(codec);
	codecSupportStatus[index][0] = decoder;
	codecSupportStatus[index][1] = encoder;
}

#if defined(WITH_GFX_AV1)
WINPR_ATTR_NODISCARD
static BOOL test_av1(BOOL Compressor, UINT32 flags)
{
	FREERDP_AV1_CONTEXT* av1 = freerdp_av1_context_new(Compressor);
	if (!av1)
		return FALSE;
	UINT32 profile = 0;
	if (flags == FREERDP_CODEC_AV1_I444)
		profile = 1;
	BOOL decoder = TRUE;
	if (Compressor)
		decoder = freerdp_av1_context_set_option(av1, FREERDP_AV1_CONTEXT_OPTION_PROFILE, profile);
	freerdp_av1_context_free(av1);
	return decoder;
}
#endif

#if defined(WITH_GFX_AV2)
WINPR_ATTR_NODISCARD
static BOOL test_av2(BOOL Compressor, UINT32 flags)
{
	FREERDP_AV2_CONTEXT* av2 = freerdp_av2_context_new(Compressor);
	if (!av2)
		return FALSE;
	UINT32 profile = 0;
	if (flags == FREERDP_CODEC_AV2_I444)
		profile = 1;
	BOOL decoder = TRUE;
	if (Compressor)
		decoder = freerdp_av2_context_set_option(av2, FREERDP_AV2_CONTEXT_OPTION_PROFILE, profile);
	freerdp_av2_context_free(av2);
	return decoder;
}
#endif

#if defined(WITH_GFX_AZURE)
WINPR_ATTR_NODISCARD
static BOOL test_hevc(BOOL Compressor, UINT32 flags)
{
	FREERDP_HEVC_CONTEXT* hevc = freerdp_hevc_context_new(Compressor);
	if (!hevc)
		return FALSE;

	UINT32 profile = 0;
	if (flags == FREERDP_CODEC_HEVC_I444)
		profile = 1;
	const BOOL decoder =
	    freerdp_hevc_context_set_option(hevc, FREERDP_HEVC_CONTEXT_OPTION_PROFILE, profile);
	freerdp_hevc_context_free(hevc);
	return decoder;
}
#endif

static BOOL CALLBACK codec_support_status_init(WINPR_ATTR_UNUSED PINIT_ONCE once,
                                               WINPR_ATTR_UNUSED PVOID param,
                                               WINPR_ATTR_UNUSED PVOID* context)
{
	setCodecSupportStatus(FREERDP_CODEC_INTERLEAVED, TRUE, TRUE);
	setCodecSupportStatus(FREERDP_CODEC_PLANAR, TRUE, TRUE);
	setCodecSupportStatus(FREERDP_CODEC_NSCODEC, TRUE, TRUE);
	setCodecSupportStatus(FREERDP_CODEC_REMOTEFX, TRUE, TRUE);
	setCodecSupportStatus(FREERDP_CODEC_CLEARCODEC, TRUE, TRUE);
	setCodecSupportStatus(FREERDP_CODEC_ALPHACODEC, TRUE, TRUE);
	setCodecSupportStatus(FREERDP_CODEC_PROGRESSIVE, TRUE, TRUE);

#if defined(WITH_GFX_H264)
	{
		H264_CONTEXT* h264 = h264_context_new(FALSE);
		const BOOL decoder = h264 != nullptr;
		h264_context_free(h264);

		H264_CONTEXT* h264enc = h264_context_new(TRUE);
		const BOOL encoder = h264enc != nullptr;
		h264_context_free(h264enc);

		setCodecSupportStatus(FREERDP_CODEC_AVC420, decoder, encoder);
		setCodecSupportStatus(FREERDP_CODEC_AVC444, decoder, encoder);
	}
#endif
#if defined(WITH_GFX_AV1)
	{
		setCodecSupportStatus(FREERDP_CODEC_AV1_I420, test_av1(FALSE, FREERDP_CODEC_AV1_I420),
		                      test_av1(TRUE, FREERDP_CODEC_AV1_I420));
		setCodecSupportStatus(FREERDP_CODEC_AV1_I444, test_av1(FALSE, FREERDP_CODEC_AV1_I444),
		                      test_av1(TRUE, FREERDP_CODEC_AV1_I444));
	}
#endif
#if defined(WITH_GFX_AV2)
	{
		setCodecSupportStatus(FREERDP_CODEC_AV2_I420, test_av2(FALSE, FREERDP_CODEC_AV2_I420),
		                      test_av2(TRUE, FREERDP_CODEC_AV2_I420));
		setCodecSupportStatus(FREERDP_CODEC_AV2_I444, test_av2(FALSE, FREERDP_CODEC_AV2_I444),
		                      test_av2(TRUE, FREERDP_CODEC_AV2_I444));
	}
#endif
#if defined(WITH_GFX_AZURE)
	{
		setCodecSupportStatus(FREERDP_CODEC_HEVC_I420, test_hevc(FALSE, FREERDP_CODEC_HEVC_I420),
		                      test_hevc(TRUE, FREERDP_CODEC_HEVC_I420));
		setCodecSupportStatus(FREERDP_CODEC_HEVC_I444, test_hevc(FALSE, FREERDP_CODEC_HEVC_I444),
		                      test_hevc(TRUE, FREERDP_CODEC_HEVC_I444));
	}
#endif

	return TRUE;
}

BOOL freerdp_codec_supported(WINPR_ATTR_UNUSED rdpContext* context, FreeRDP_CodecFlags codec,
                             BOOL encoder)
{
	if (!InitOnceExecuteOnce(&codecSupportStatusOnce, codec_support_status_init, nullptr, nullptr))
		return FALSE;
	size_t index = encoder ? 1 : 0;
	return codecSupportStatus[codecFlagToIndex(codec)][index];
}
