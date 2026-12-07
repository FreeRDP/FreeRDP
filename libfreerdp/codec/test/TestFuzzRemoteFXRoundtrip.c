/*
 * FreeRDP: A Remote Desktop Protocol Implementation
 * libFuzzer harness for RemoteFX encode/decode round trips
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

#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>

#include <winpr/wlog.h>
#include <winpr/platform.h>
#include <winpr/stream.h>

#include <freerdp/settings.h>
#include <freerdp/codec/color.h>
#include <freerdp/codec/rfx.h>

/* RemoteFX is a lossy codec, so the decoded output cannot be bit compared
 * against the source. The value of this harness is different: the fuzzer
 * controls the raw input pixels, the encoder turns them into bitstreams that
 * are structurally valid deep into the format (correct headers, matching
 * quant and tile lengths) and the decoder is then fed data that reaches
 * parsing states random bit flips practically never produce. Any crash or
 * UB in either direction is a real bug. */

#define FUZZ_RFX_RT_MAX_DIM 128u

static uint32_t fuzz_rfx_seed(const uint8_t* data, size_t size)
{
	uint32_t seed = 2166136261u;

	for (size_t i = 0; i < size; i++)
		seed = (seed ^ data[i]) * 16777619u;

	return seed ? seed : 1u;
}

int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size)
{
	static RFX_CONTEXT* encoder = nullptr;
	static RFX_CONTEXT* decoder = nullptr;
	static BYTE* srcImage = nullptr;
	static BYTE* dstImage = nullptr;

	if (!encoder)
	{
		(void)WLog_SetLogLevel(WLog_GetRoot(), WLOG_OFF);
		encoder = rfx_context_new_ex(TRUE, THREADING_FLAGS_DISABLE_THREADS);
		decoder = rfx_context_new_ex(FALSE, THREADING_FLAGS_DISABLE_THREADS);
		srcImage = malloc((size_t)FUZZ_RFX_RT_MAX_DIM * FUZZ_RFX_RT_MAX_DIM * 4u);
		dstImage = calloc((size_t)FUZZ_RFX_RT_MAX_DIM * FUZZ_RFX_RT_MAX_DIM, 4u);
		if (!encoder || !decoder || !srcImage || !dstImage)
			abort();
	}

	if ((size < 3) || (size > UINT32_MAX))
		return 0;

	/* Dimensions in tiles of 64x64 pixels: 1 to 2 tiles per axis, controlled
	 * by the input so that multi tile and partial tile geometry is covered. */
	const UINT32 width = 64u * (1u + (data[0] & 0x01u));
	const UINT32 height = 64u * (1u + (data[1] & 0x01u));
	const size_t npixels = (size_t)width * height;
	const uint32_t seed = fuzz_rfx_seed(data, size);

	/* Generate the source image from the remaining input: repeating the input
	 * with a period makes the data compressible to varying degrees. */
	const uint8_t* input = &data[2];
	const size_t inputSize = size - 2;
	const size_t period = 1u + (seed % 97u);
	for (size_t i = 0; i < npixels; i++)
	{
		BYTE* px = &srcImage[i * 4u];
		const uint8_t v = input[(i + (seed & 0xffu)) % inputSize];
		const uint8_t w = input[((i % period) + (seed >> 16)) % inputSize];
		px[0] = v;
		px[1] = w;
		px[2] = (uint8_t)(v ^ w);
		px[3] = 0xffu;
	}

	rfx_context_set_pixel_format(encoder, PIXEL_FORMAT_XRGB32);
	rfx_context_set_pixel_format(decoder, PIXEL_FORMAT_XRGB32);
	if (!rfx_context_reset(encoder, width, height) || !rfx_context_reset(decoder, width, height))
		return 0;

	RFX_RECT rect = WINPR_C_ARRAY_INIT;
	rect.width = (UINT16)width;
	rect.height = (UINT16)height;

	wStream* s = Stream_New(nullptr, (size_t)width * height * 4u + 4096u);
	if (!s)
		return 0;
	if (!rfx_compose_message(encoder, s, &rect, 1, srcImage, width, height, width * 4u))
	{
		Stream_Free(s, TRUE);
		return 0;
	}

	REGION16 invalidRegion = WINPR_C_ARRAY_INIT;
	region16_init(&invalidRegion);
	(void)rfx_process_message(decoder, Stream_Buffer(s), (UINT32)Stream_GetPosition(s), 0, 0,
	                          dstImage, PIXEL_FORMAT_XRGB32, width * 4u, height, &invalidRegion);
	region16_uninit(&invalidRegion);
	Stream_Free(s, TRUE);

	return 0;
}
