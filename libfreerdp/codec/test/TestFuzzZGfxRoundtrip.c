/*
 * FreeRDP: A Remote Desktop Protocol Implementation
 * libFuzzer harness for ZGFX compression/decompression round trips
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

#include <inttypes.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <winpr/wlog.h>

#include <freerdp/codec/zgfx.h>

#define FUZZ_ZGFX_BASE_MAX 8192u
#define FUZZ_ZGFX_TOTAL_MAX (65536u + 8192u + 31u)

static uint32_t fuzz_zgfx_next(uint32_t* state)
{
	*state = *state * 1664525u + 1013904223u;
	return *state;
}

static uint32_t fuzz_zgfx_seed(const uint8_t* data, size_t size)
{
	uint32_t seed = 2166136261u;

	for (size_t i = 0; i < size; i++)
		seed = (seed ^ data[i]) * 16777619u;

	return seed ? seed : 1u;
}

static void fuzz_zgfx_generate(uint8_t* output, size_t size, uint32_t mode, uint32_t seed,
                               const uint8_t* input, size_t inputSize)
{
	uint32_t state = seed;
	const size_t period = 1u + (seed % 67u);
	const size_t run = 1u + ((seed >> 8) % 509u);

	for (size_t i = 0; i < size; i++)
	{
		switch (mode)
		{
			case 0: /* Cyclic input: repetition at fuzzer-controlled phases. */
				output[i] = input[(i + (seed & 0xffu)) % inputSize];
				break;

			case 1: /* Short-period data with occasional disturbances. */
				output[i] = input[((i % period) + (seed >> 16)) % inputSize];
				if ((i % 251u) == 0)
					output[i] ^= (uint8_t)fuzz_zgfx_next(&state);
				break;

			case 2: /* Byte runs of controlled lengths. */
				output[i] = input[((i / run) + (seed >> 12)) % inputSize];
				break;

			default: /* High-entropy data, still fully determined by the input. */
				output[i] = (uint8_t)(fuzz_zgfx_next(&state) >> 24) ^ input[i % inputSize];
				break;
		}
	}
}

WINPR_NORETURN(static void fuzz_zgfx_fail(const char* what, size_t frame, size_t offset,
                                          size_t frameSize, size_t totalSize));

static void fuzz_zgfx_fail(const char* what, size_t frame, size_t offset, size_t frameSize,
                           size_t totalSize)
{
	(void)fprintf(stderr,
	              "zgfx roundtrip: %s, frame %zu, offset %zu, frame size %zu, total size %zu\n",
	              what, frame, offset, frameSize, totalSize);
	abort();
}

int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size)
{
	static BOOL loggingInitialized = FALSE;

	if (!loggingInitialized)
	{
		(void)WLog_SetLogLevel(WLog_GetRoot(), WLOG_OFF);
		loggingInitialized = TRUE;
	}

	if (size < 5)
		return 0;

	const uint8_t control = data[0];
	const size_t frames = 1u + (control & 0x03u);
	const uint32_t mode = (control >> 2) & 0x03u;
	size_t totalSize = 1u + (((size_t)data[1] | ((size_t)data[2] << 8)) % FUZZ_ZGFX_BASE_MAX);

	/* Occasionally cross the 65535-byte single-segment boundary without making
	 * large inputs so common that throughput collapses. */
	if ((control & 0x70u) == 0x40u)
		totalSize += 65536u + (data[3] & 0x1fu);
	if (totalSize > FUZZ_ZGFX_TOTAL_MAX)
		totalSize = FUZZ_ZGFX_TOTAL_MAX;

	const uint8_t* input = &data[4];
	const size_t inputSize = size - 4;
	const uint32_t seed = fuzz_zgfx_seed(data, size);
	uint8_t* source = malloc(totalSize);
	if (!source)
		return 0;

	fuzz_zgfx_generate(source, totalSize, mode, seed, input, inputSize);

	ZGFX_CONTEXT* compressor = zgfx_context_new(TRUE);
	ZGFX_CONTEXT* decompressor = zgfx_context_new(FALSE);
	if (!compressor || !decompressor)
		goto out;

	size_t offset = 0;
	for (size_t frame = 0; frame < frames; frame++)
	{
		const size_t remainingFrames = frames - frame;
		const size_t remaining = totalSize - offset;
		const size_t frameSize = (remaining + remainingFrames - 1u) / remainingFrames;
		uint32_t flags = 0;
		uint8_t* compressed = nullptr;
		uint32_t compressedSize = 0;
		uint8_t* output = nullptr;
		uint32_t outputSize = 0;

		if (zgfx_compress(compressor, &source[offset], (uint32_t)frameSize, &compressed,
		                  &compressedSize, &flags) < 0)
			fuzz_zgfx_fail("compression failed", frame, offset, frameSize, totalSize);

		if (zgfx_decompress(decompressor, compressed, compressedSize, &output, &outputSize, flags) <
		    0)
			fuzz_zgfx_fail("decompression failed", frame, offset, frameSize, totalSize);

		if ((outputSize != frameSize) ||
		    ((frameSize != 0) && (memcmp(output, &source[offset], frameSize) != 0)))
		{
			free(output);
			free(compressed);
			fuzz_zgfx_fail("decoded data differs", frame, offset, frameSize, totalSize);
		}

		free(output);
		free(compressed);
		offset += frameSize;
	}

out:
	zgfx_context_free(decompressor);
	zgfx_context_free(compressor);
	free(source);
	return 0;
}
