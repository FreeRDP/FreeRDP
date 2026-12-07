/*
 * FreeRDP: A Remote Desktop Protocol Implementation
 * libFuzzer harness for the progressive codec decoder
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

#include <freerdp/settings.h>
#include <freerdp/codec/color.h>
#include <freerdp/codec/progressive.h>

/* A mid sized surface: large enough that fuzzed tile coordinates regularly
 * fall inside the valid copy area, small enough to keep the per-input cost
 * low. */
#define FUZZ_PROGRESSIVE_WIDTH 1024u
#define FUZZ_PROGRESSIVE_HEIGHT 768u
#define FUZZ_PROGRESSIVE_STRIDE (FUZZ_PROGRESSIVE_WIDTH * 4u)

int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size)
{
	static PROGRESSIVE_CONTEXT* progressive = nullptr;
	static BYTE* dst = nullptr;

	if (!progressive)
	{
		(void)WLog_SetLogLevel(WLog_GetRoot(), WLOG_OFF);

		/* Threads are disabled: the tile decode routines are identical in
		 * both paths and the synchronous path keeps every input deterministic
		 * and reproducible from a single input file. */
		progressive = progressive_context_new_ex(FALSE, THREADING_FLAGS_DISABLE_THREADS);
		if (!progressive)
			abort();

		dst = calloc((size_t)FUZZ_PROGRESSIVE_STRIDE, FUZZ_PROGRESSIVE_HEIGHT);
		if (!dst)
			abort();
	}

	if ((size == 0) || (size > UINT32_MAX))
		return 0;

	/* Recreate the surface context for every input: tile state is cached per
	 * surface across frames, and a pristine surface keeps every crash
	 * reproducible from the input file alone. */
	(void)progressive_delete_surface_context(progressive, 0);
	if (progressive_create_surface_context(progressive, 0, FUZZ_PROGRESSIVE_WIDTH,
	                                       FUZZ_PROGRESSIVE_HEIGHT) < 0)
		return 0;

	(void)progressive_decompress(progressive, (const BYTE*)data, (UINT32)size, dst,
	                             PIXEL_FORMAT_XRGB32, FUZZ_PROGRESSIVE_STRIDE, 0, 0, nullptr, 0, 0);

	return 0;
}
