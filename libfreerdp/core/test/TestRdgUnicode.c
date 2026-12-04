/**
 * FreeRDP: A Remote Desktop Protocol Implementation
 * RD Gateway unicode string parsing regression test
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

#include <stdint.h>
#include <string.h>

#include <winpr/crt.h>
#include <winpr/stream.h>
#include <winpr/string.h>
#include <winpr/wlog.h>

#include "../gateway/rdg.h"

static wStream* make_stream_at_odd_address(const BYTE* data, size_t size, BYTE** backing)
{
	*backing = (BYTE*)calloc(size + 1, sizeof(BYTE));
	if (!*backing)
		return nullptr;

	BYTE* packet = *backing + 1;
	memcpy(packet, data, size);

	/* The stream object itself is static storage; the caller only uses it within
	 * the test scope and must not free it. */
	wStream* s = (wStream*)calloc(1, sizeof(wStream));
	if (!s)
	{
		free(*backing);
		*backing = nullptr;
		return nullptr;
	}
	return Stream_StaticInit(s, packet, size);
}

static BOOL test_unicode_string_unaligned(wLog* log)
{
	/* length 4, UTF-16LE "A" including terminator */
	const BYTE encoded[] = { 0x04, 0x00, 'A', 0x00, 0x00, 0x00 };
	BYTE* backing = nullptr;
	wStream* s = make_stream_at_odd_address(encoded, sizeof(encoded), &backing);
	if (!s)
		return FALSE;

	WCHAR* message = nullptr;
	UINT16 length = 0;
	BOOL rc = rdg_read_http_unicode_string(log, s, &message, &length);
	if (rc)
	{
		rc = (length == 4) && message && (((uintptr_t)message % sizeof(WCHAR)) == 0) &&
		     (message[0] == 'A') && (message[1] == 0);
		if (rc)
		{
			char* utf8 = ConvertWCharNToUtf8Alloc(message, length / sizeof(WCHAR), nullptr);
			rc = utf8 && (strcmp(utf8, "A") == 0);
			free(utf8);
		}
	}

	free(message);
	free(s);
	free(backing);
	return rc;
}

static BOOL test_unicode_string_odd_length_rejected(wLog* log)
{
	/* A UTF-16 string byte length can not be odd. */
	const BYTE encoded[] = { 0x03, 0x00, 'A', 0x00, 0x00 };
	BYTE* backing = nullptr;
	wStream* s = make_stream_at_odd_address(encoded, sizeof(encoded), &backing);
	if (!s)
		return FALSE;

	WCHAR* message = nullptr;
	UINT16 length = 0;
	const BOOL rc = rdg_read_http_unicode_string(log, s, &message, &length);
	free(message);
	free(s);
	free(backing);
	return !rc;
}

int TestRdgUnicode(WINPR_ATTR_UNUSED int argc, WINPR_ATTR_UNUSED char* argv[])
{
	wLog* log = WLog_Get("test.core.rdgunicode");
	if (!test_unicode_string_unaligned(log))
		return -1;
	if (!test_unicode_string_odd_length_rejected(log))
		return -1;
	return 0;
}
