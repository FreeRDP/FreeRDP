/*
 * FreeRDP: A Remote Desktop Protocol Implementation
 * libFuzzer harness for the ZGFX decompressor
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

#include <freerdp/codec/zgfx.h>

int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size)
{
	/* The context embeds a 2.5 MB history buffer. Allocating a fresh one for
	 * every input dominates the run time, so keep one and reset it. The
	 * decoder never reads history beyond HistoryFilled, which a reset clears,
	 * so every input is still decoded from a pristine state. */
	static ZGFX_CONTEXT* zgfx = nullptr;

	if (!zgfx)
	{
		(void)WLog_SetLogLevel(WLog_GetRoot(), WLOG_OFF);
		zgfx = zgfx_context_new(FALSE);
		if (!zgfx)
			abort();
	}

	if ((size == 0) || (size > UINT32_MAX))
		return 0;

	zgfx_context_reset(zgfx, FALSE);

	BYTE* output = nullptr;
	UINT32 outputSize = 0;
	(void)zgfx_decompress(zgfx, (const BYTE*)data, (UINT32)size, &output, &outputSize, 0);

	free(output);
	return 0;
}
