/**
 * FreeRDP: A Remote Desktop Protocol Implementation
 * H.264 decoder NV12 to I420 fallback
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

#include <stdio.h>
#include <string.h>

#include <winpr/crt.h>
#include <winpr/crypto.h>

#include "../h264.h"

/* A NV12 source picture with padded rows */
typedef struct
{
	BYTE* data;
	size_t yStride;
	size_t cStride; /* of the U/V pair plane */
	BYTE* y;
	BYTE* uv;
} SOURCE;

static void source_free(SOURCE* src)
{
	free(src->data);
	memset(src, 0, sizeof(*src));
}

static BOOL source_new(SOURCE* src, UINT32 width, UINT32 height, size_t pad)
{
	const size_t cw = (width + 1ull) / 2ull;
	const size_t ch = (height + 1ull) / 2ull;
	src->yStride = width + pad;
	src->cStride = 2ull * cw + pad;
	const size_t ySize = src->yStride * height;
	const size_t size = ySize + src->cStride * ch;
	src->data = malloc(size);
	if (!src->data)
		return FALSE;
	if (winpr_RAND(src->data, size) < 0)
		return FALSE;
	src->y = src->data;
	src->uv = src->data + ySize;
	return TRUE;
}

/* Compares the I420 result with the source */
static BOOL check(const H264_I420_PICTURE* pic, const SOURCE* src, UINT32 width, UINT32 height)
{
	const size_t cw = (width + 1ull) / 2ull;
	const size_t ch = (height + 1ull) / 2ull;

	if ((pic->stride[0] < width) || (pic->stride[1] < cw) || (pic->stride[2] < cw))
		return FALSE;

	for (size_t y = 0; y < height; y++)
	{
		if (memcmp(&pic->plane[0][y * pic->stride[0]], &src->y[y * src->yStride], width) != 0)
		{
			(void)fprintf(stderr, "luma row %" PRIuz " differs (%" PRIu32 "x%" PRIu32 ")\n", y,
			              width, height);
			return FALSE;
		}
	}

	for (size_t y = 0; y < ch; y++)
	{
		for (size_t x = 0; x < cw; x++)
		{
			const BYTE u = src->uv[y * src->cStride + 2 * x];
			const BYTE v = src->uv[y * src->cStride + 2 * x + 1];
			if ((pic->plane[1][y * pic->stride[1] + x] != u) ||
			    (pic->plane[2][y * pic->stride[2] + x] != v))
			{
				(void)fprintf(stderr,
				              "chroma %" PRIuz ",%" PRIuz " differs (%" PRIu32 "x%" PRIu32 ")\n", x,
				              y, width, height);
				return FALSE;
			}
		}
	}
	return TRUE;
}

static BOOL test_nv12(H264_I420_PICTURE* pic, UINT32 width, UINT32 height, size_t pad)
{
	SOURCE src = WINPR_C_ARRAY_INIT;
	BOOL rc = FALSE;
	if (!source_new(&src, width, height, pad))
		goto fail;

	if (!h264_i420_picture_from_nv12(pic, src.y, (UINT32)src.yStride, src.uv, (UINT32)src.cStride,
	                                 width, height))
	{
		(void)fprintf(stderr, "NV12 %" PRIu32 "x%" PRIu32 " failed\n", width, height);
		goto fail;
	}
	rc = check(pic, &src, width, height);
fail:
	source_free(&src);
	return rc;
}

static BOOL test_invalid(H264_I420_PICTURE* pic)
{
	BYTE buffer[64 * 64] = WINPR_C_ARRAY_INIT;

	/* rows shorter than the picture */
	if (h264_i420_picture_from_nv12(pic, buffer, 15, buffer, 16, 16, 16))
		return FALSE;
	if (h264_i420_picture_from_nv12(pic, buffer, 16, buffer, 15, 16, 16))
		return FALSE;
	if (h264_i420_picture_from_nv12(pic, buffer, 17, buffer, 17, 17, 2))
		return FALSE;
	/* empty and oversized pictures */
	if (h264_i420_picture_from_nv12(pic, buffer, 16, buffer, 16, 0, 16))
		return FALSE;
	if (h264_i420_picture_from_nv12(pic, buffer, 16, buffer, 16, 16, 0))
		return FALSE;
	if (h264_i420_picture_from_nv12(pic, buffer, UINT32_MAX, buffer, UINT32_MAX, UINT16_MAX + 1, 1))
		return FALSE;
	/* missing planes */
	if (h264_i420_picture_from_nv12(pic, nullptr, 16, buffer, 16, 16, 16))
		return FALSE;
	if (h264_i420_picture_from_nv12(nullptr, buffer, 16, buffer, 16, 16, 16))
		return FALSE;
	return TRUE;
}

int TestFreeRDPCodecH264I420(int argc, char* argv[])
{
	WINPR_UNUSED(argc);
	WINPR_UNUSED(argv);

	static const UINT32 widths[] = { 1, 2, 3, 15, 16, 17, 31, 32, 33, 47, 64, 65, 333, 1920 };
	static const UINT32 heights[] = { 1, 2, 3, 15, 16, 17, 64, 1081 };
	static const size_t pads[] = { 0, 1, 64 };

	int rc = -1;
	H264_I420_PICTURE pic = WINPR_C_ARRAY_INIT;

	/* sizes go up and down: the picture keeps one allocation and must relayout the planes */
	for (size_t p = 0; p < ARRAYSIZE(pads); p++)
	{
		for (size_t w = 0; w < ARRAYSIZE(widths); w++)
		{
			for (size_t h = 0; h < ARRAYSIZE(heights); h++)
			{
				if (!test_nv12(&pic, widths[w], heights[h], pads[p]))
					goto fail;
			}
		}
	}

	if (!test_invalid(&pic))
	{
		(void)fprintf(stderr, "invalid input was accepted\n");
		goto fail;
	}

	rc = 0;
fail:
	h264_i420_picture_free(&pic);
	return rc;
}
