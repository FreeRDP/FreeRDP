/**
 * FreeRDP: A Remote Desktop Protocol Implementation
 * NSCodec Tests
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

#include <stdio.h>
#include <string.h>

#include <winpr/crt.h>
#include <winpr/wtypes.h>

#include <freerdp/codec/nsc.h>

#include "../nsc_types.h"

static UINT32 nsc_test_hash32(UINT32 value)
{
	value ^= value >> 16;
	value *= 0x7feb352du;
	value ^= value >> 15;
	value *= 0x846ca68bu;
	value ^= value >> 16;
	return value;
}

static void nsc_test_reference_decode(const NSC_CONTEXT* context, BYTE* bmpdata)
{
	const UINT16 rw = ROUND_UP_TO(context->width, 8);
	const BYTE shift = WINPR_ASSERTING_INT_CAST(BYTE, context->ColorLossLevel - 1);

	for (size_t y = 0; y < context->height; y++)
	{
		const BYTE* yplane = nullptr;
		const BYTE* coplane = nullptr;
		const BYTE* cgplane = nullptr;
		const BYTE* aplane = context->priv->PlaneBuffers[3] + y * context->width;

		if (context->ChromaSubsamplingLevel)
		{
			yplane = context->priv->PlaneBuffers[0] + y * rw;
			coplane = context->priv->PlaneBuffers[1] + (y >> 1) * (rw >> 1);
			cgplane = context->priv->PlaneBuffers[2] + (y >> 1) * (rw >> 1);
		}
		else
		{
			yplane = context->priv->PlaneBuffers[0] + y * context->width;
			coplane = context->priv->PlaneBuffers[1] + y * context->width;
			cgplane = context->priv->PlaneBuffers[2] + y * context->width;
		}

		for (UINT32 x = 0; x < context->width; x++)
		{
			const INT16 y_val = (INT16)*yplane;
			const INT16 co_val = (INT16)(INT8)(((INT16)*coplane) << shift);
			const INT16 cg_val = (INT16)(INT8)(((INT16)*cgplane) << shift);
			const INT16 r_val = WINPR_ASSERTING_INT_CAST(int16_t, y_val + co_val - cg_val);
			const INT16 g_val = WINPR_ASSERTING_INT_CAST(int16_t, y_val + cg_val);
			const INT16 b_val = WINPR_ASSERTING_INT_CAST(int16_t, y_val - co_val - cg_val);

			*bmpdata++ = MINMAX(b_val, 0, 0xFF);
			*bmpdata++ = MINMAX(g_val, 0, 0xFF);
			*bmpdata++ = MINMAX(r_val, 0, 0xFF);
			*bmpdata++ = *aplane;
			yplane++;
			coplane += (context->ChromaSubsamplingLevel ? x % 2 : 1);
			cgplane += (context->ChromaSubsamplingLevel ? x % 2 : 1);
			aplane++;
		}
	}
}

static size_t nsc_test_plane_size(UINT32 width, UINT32 height)
{
	const UINT32 rw = ROUND_UP_TO(width, 8);
	const UINT32 rh = ROUND_UP_TO(height, 2);
	return 1ull * rw * rh;
}

static BOOL nsc_test_allocate_planes(NSC_CONTEXT* context, UINT32 width, UINT32 height)
{
	const size_t planeSize = nsc_test_plane_size(width, height);
	const size_t bitmapSize = 4ull * width * height;

	context->BitmapData = (BYTE*)winpr_aligned_malloc(bitmapSize + 16, 32);
	if (!context->BitmapData)
		return FALSE;
	context->BitmapDataLength = bitmapSize;

	for (size_t i = 0; i < 4; i++)
	{
		context->priv->PlaneBuffers[i] = (BYTE*)winpr_aligned_malloc(planeSize, 32);
		if (!context->priv->PlaneBuffers[i])
			return FALSE;
		memset(context->priv->PlaneBuffers[i], 0, planeSize);
	}
	context->priv->PlaneBuffersLength = WINPR_ASSERTING_INT_CAST(UINT32, planeSize);
	return TRUE;
}

static void nsc_test_fill_planes(NSC_CONTEXT* context, UINT32 width, UINT32 height, UINT32 seed)
{
	const UINT32 rw = ROUND_UP_TO(width, 8);
	const BOOL subsampled = context->ChromaSubsamplingLevel != 0;
	const size_t ystride = subsampled ? rw : width;
	const size_t cstride = subsampled ? rw >> 1 : width;
	const size_t cheight = subsampled ? ROUND_UP_TO(height, 2) >> 1 : height;

	for (size_t y = 0; y < height; y++)
	{
		for (size_t x = 0; x < ystride; x++)
		{
			const UINT32 value = nsc_test_hash32((UINT32)(x + y * ystride + seed));
			context->priv->PlaneBuffers[0][y * ystride + x] = (BYTE)value;
		}

		for (size_t x = 0; x < width; x++)
			context->priv->PlaneBuffers[3][y * width + x] = (BYTE)(0x80u + x * 5u + y * 3u + seed);
	}

	for (size_t y = 0; y < cheight; y++)
	{
		for (size_t x = 0; x < cstride; x++)
		{
			const size_t so = x * 19ull + y * 131ull + seed * 17ull;
			const size_t sg = x * 29ull + y * 113ull + seed * 31ull;
			const UINT32 co = nsc_test_hash32(WINPR_ASSERTING_INT_CAST(UINT32, so));
			const UINT32 cg = nsc_test_hash32(WINPR_ASSERTING_INT_CAST(UINT32, sg));
			context->priv->PlaneBuffers[1][y * cstride + x] = (BYTE)co;
			context->priv->PlaneBuffers[2][y * cstride + x] = (BYTE)cg;
		}
	}
}

static BOOL nsc_test_decode_case(UINT32 width, UINT32 height, UINT32 colorLoss, UINT32 subsampled,
                                 UINT32 seed)
{
	BOOL rc = FALSE;
	BYTE* reference = nullptr;
	NSC_CONTEXT* context = nsc_context_new();

	if (!context)
		return FALSE;

	if (!nsc_context_reset(context, width, height))
		goto fail;
	if (!nsc_context_set_parameters(context, NSC_COLOR_LOSS_LEVEL, colorLoss))
		goto fail;
	if (!nsc_context_set_parameters(context, NSC_ALLOW_SUBSAMPLING, subsampled))
		goto fail;
	if (!nsc_test_allocate_planes(context, width, height))
		goto fail;

	reference = (BYTE*)malloc(4ull * width * height);
	if (!reference)
		goto fail;

	nsc_test_fill_planes(context, width, height, seed);
	memset(context->BitmapData, 0xA5, 4ull * width * height);
	memset(reference, 0x5A, 4ull * width * height);

	if (!context->decode(context))
		goto fail;

	nsc_test_reference_decode(context, reference);
	if (memcmp(context->BitmapData, reference, 4ull * width * height) != 0)
	{
		(void)fprintf(stderr,
		              "%s: mismatch width=%" PRIu32 " height=%" PRIu32 " colorLoss=%" PRIu32
		              " subsampled=%" PRIu32 "\n",
		              __func__, width, height, colorLoss, subsampled);
		goto fail;
	}

	rc = TRUE;
fail:
	free(reference);
	nsc_context_free(context);
	return rc;
}

static BOOL TestNSCodecDecodePlanes(void)
{
	static const UINT32 widths[] = { 1, 2, 3, 7, 8, 9, 15, 16, 17, 31, 32, 33, 64, 65, 257 };
	static const UINT32 heights[] = { 1, 2, 3, 5 };

	(void)printf("---------------------- start %s ----------------------\n", __func__);

	for (UINT32 subsampled = 0; subsampled <= 1; subsampled++)
	{
		for (UINT32 colorLoss = 1; colorLoss <= 7; colorLoss++)
		{
			for (size_t wi = 0; wi < ARRAYSIZE(widths); wi++)
			{
				for (size_t hi = 0; hi < ARRAYSIZE(heights); hi++)
				{
					const UINT32 seed = subsampled * 1000u + colorLoss * 100u +
					                    WINPR_ASSERTING_INT_CAST(UINT32, wi * 7u + hi);
					if (!nsc_test_decode_case(widths[wi], heights[hi], colorLoss, subsampled, seed))
					{
						(void)printf("%s: FAILED\n", __func__);
						return FALSE;
					}
				}
			}
		}
	}

	(void)printf("%s: SUCCESS\n", __func__);
	(void)printf("----------------------   end %s ----------------------\n", __func__);
	return TRUE;
}

int TestFreeRDPCodecNSCodec(int argc, char* argv[])
{
	WINPR_UNUSED(argc);
	WINPR_UNUSED(argv);

	if (!TestNSCodecDecodePlanes())
		return -1;

	return 0;
}
