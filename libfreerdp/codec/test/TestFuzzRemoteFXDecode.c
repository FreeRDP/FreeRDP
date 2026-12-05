/*
 * FreeRDP: A Remote Desktop Protocol Implementation
 * libFuzzer harness for the RemoteFX decoder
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
#include <freerdp/codec/rfx.h>

/* A mid sized surface: large enough that fuzzed tile coordinates regularly
 * fall inside the valid copy area, small enough to keep the per-input cost
 * low. */
#define FUZZ_RFX_WIDTH 1024u
#define FUZZ_RFX_HEIGHT 768u
#define FUZZ_RFX_STRIDE (FUZZ_RFX_WIDTH * 4u)

int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size)
{
	static RFX_CONTEXT* rfx = nullptr;
	static BYTE* dst = nullptr;

	if (!rfx)
	{
		(void)WLog_SetLogLevel(WLog_GetRoot(), WLOG_OFF);

		/* Threads are disabled: the tile decode routines are identical in
		 * both paths and the synchronous path keeps every input deterministic
		 * and reproducible from a single input file. */
		rfx = rfx_context_new_ex(FALSE, THREADING_FLAGS_DISABLE_THREADS);
		if (!rfx)
			abort();

		dst = calloc((size_t)FUZZ_RFX_STRIDE, FUZZ_RFX_HEIGHT);
		if (!dst)
			abort();
	}

	if ((size == 0) || (size > UINT32_MAX))
		return 0;

	/* Reset the decoder state machine so that every input is decoded from a
	 * pristine state and crashes reproduce from the input file alone. */
	if (!rfx_context_reset(rfx, FUZZ_RFX_WIDTH, FUZZ_RFX_HEIGHT))
		return 0;

	REGION16 invalidRegion = WINPR_C_ARRAY_INIT;
	region16_init(&invalidRegion);
	(void)rfx_process_message(rfx, (const BYTE*)data, (UINT32)size, 0, 0, dst, PIXEL_FORMAT_XRGB32,
	                          FUZZ_RFX_STRIDE, FUZZ_RFX_HEIGHT, &invalidRegion);
	region16_uninit(&invalidRegion);

	return 0;
}
