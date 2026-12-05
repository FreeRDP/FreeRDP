/**
 * FreeRDP: A Remote Desktop Protocol Implementation
 * TSG statement of health response parsing regression test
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

#include <winpr/crt.h>
#include <winpr/stream.h>
#include <winpr/wlog.h>

/* Include the source file directly because the NDR response parser is static. */
// NOLINTNEXTLINE(bugprone-suspicious-include)
#include "../gateway/tsg.c"

static BOOL test_sohr_payload_dump_in_bounds(wLog* log)
{
	/* Length 4 followed by exactly 4 payload bytes. The debug hex dump must read
	 * these bytes, not the bytes after the end of the packet. */
	BYTE packet[] = { 0x04, 0x00, 0x00, 0x00, 'S', 'O', 'H', 'R' };
	wStream sbuffer = WINPR_C_ARRAY_INIT;
	wStream* s = Stream_StaticInit(&sbuffer, packet, sizeof(packet));
	if (!s)
		return FALSE;

	if (!tsg_ndr_read_sohr(log, s, TRUE))
		return FALSE;

	return Stream_GetPosition(s) == sizeof(packet);
}

static BOOL test_sohr_truncated_payload_rejected(wLog* log)
{
	/* Length 5 but only 4 payload bytes. */
	BYTE packet[] = { 0x05, 0x00, 0x00, 0x00, 'S', 'O', 'H', 'R' };
	wStream sbuffer = WINPR_C_ARRAY_INIT;
	wStream* s = Stream_StaticInit(&sbuffer, packet, sizeof(packet));
	if (!s)
		return FALSE;

	return !tsg_ndr_read_sohr(log, s, TRUE);
}

int TestTsgSohr(WINPR_ATTR_UNUSED int argc, WINPR_ATTR_UNUSED char* argv[])
{
	wLog* log = WLog_Get("test.core.tsgsohr");
	WLog_SetLogLevel(log, WLOG_DEBUG);

	if (!test_sohr_payload_dump_in_bounds(log))
		return -1;
	if (!test_sohr_truncated_payload_rejected(log))
		return -1;
	return 0;
}
