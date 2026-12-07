/*
 * FreeRDP: A Remote Desktop Protocol Implementation
 * libFuzzer harness for progressive codec encode/decode round trips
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

#include <freerdp/settings.h>
#include <freerdp/codec/color.h>
#include <freerdp/codec/progressive.h>

/* The progressive codec is lossy, so the decoded output cannot be bit
 * compared against the source. The value of this harness is different: the
 * fuzzer controls the raw input pixels, the encoder turns them into
 * bitstreams that are structurally valid deep into the format and the
 * decoder is then fed data that reaches parsing states random bit flips
 * practically never produce. Any crash or UB in either direction is a real
 * bug. */

#define FUZZ_PROG_RT_MAX_DIM 128u

static uint32_t fuzz_prog_seed(const uint8_t* data, size_t size)
{
	uint32_t seed = 2166136261u;

	for (size_t i = 0; i < size; i++)
		seed = (seed ^ data[i]) * 16777619u;

	return seed ? seed : 1u;
}

int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size)
{
	static PROGRESSIVE_CONTEXT* encoder = nullptr;
	static PROGRESSIVE_CONTEXT* decoder = nullptr;
	static BYTE* srcImage = nullptr;
	static BYTE* dstImage = nullptr;

	if (!encoder)
	{
		(void)WLog_SetLogLevel(WLog_GetRoot(), WLOG_OFF);
		encoder = progressive_context_new_ex(TRUE, THREADING_FLAGS_DISABLE_THREADS);
		decoder = progressive_context_new_ex(FALSE, THREADING_FLAGS_DISABLE_THREADS);
		srcImage = malloc((size_t)FUZZ_PROG_RT_MAX_DIM * FUZZ_PROG_RT_MAX_DIM * 4u);
		dstImage = calloc((size_t)FUZZ_PROG_RT_MAX_DIM * FUZZ_PROG_RT_MAX_DIM, 4u);
		if (!encoder || !decoder || !srcImage || !dstImage)
			abort();
	}

	if ((size < 3) || (size > UINT32_MAX))
		return 0;

	/* Dimensions in tiles of 64x64 pixels: 1 to 2 tiles per axis, controlled
	 * by the input so that multi tile geometry is covered. */
	const UINT32 width = 64u * (1u + (data[0] & 0x01u));
	const UINT32 height = 64u * (1u + (data[1] & 0x01u));
	const size_t npixels = (size_t)width * height;
	const uint32_t seed = fuzz_prog_seed(data, size);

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

	BYTE* compressed = nullptr;
	UINT32 compressedSize = 0;
	const int rc =
	    progressive_compress(encoder, srcImage, (UINT32)(npixels * 4u), PIXEL_FORMAT_XRGB32, width,
	                         height, width * 4u, nullptr, &compressed, &compressedSize);
	if (rc <= 0)
		return 0;

	/* Recreate the surface context for every input so that crashes reproduce
	 * from the input file alone. */
	(void)progressive_delete_surface_context(decoder, 0);
	if (progressive_create_surface_context(decoder, 0, width, height) < 0)
		return 0;

	(void)progressive_decompress(decoder, compressed, compressedSize, dstImage, PIXEL_FORMAT_XRGB32,
	                             width * 4u, 0, 0, nullptr, 0, 0);

	return 0;
}
