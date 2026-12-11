/**
 * FreeRDP: A Remote Desktop Protocol Implementation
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

#ifndef FREERDP_SERVER_SHADOW_WIN_CLIPRDR_RANGE_H
#define FREERDP_SERVER_SHADOW_WIN_CLIPRDR_RANGE_H

#include <winpr/wtypes.h>

/* Largest FILECONTENTS_RANGE reply the server builds for one request.
 * Matches WIN32_STREAM_CHUNK_MAX, the largest read the FreeRDP Windows
 * client stream issues (client/common/client_cliprdr_file_win32.c). */
#define WIN_SHADOW_CLIP_RANGE_MAX (16ull * 1024ull * 1024ull)

/* The length of a FILECONTENTS_RANGE reply for a file announced with
 * fileSize bytes. cbRequested comes from the peer, so the reply never
 * covers more than what is left of the file after offset, and never more
 * than WIN_SHADOW_CLIP_RANGE_MAX. 0 means there is nothing to read. */
WINPR_ATTR_NODISCARD
static inline UINT32 win_shadow_clip_range_length(UINT64 fileSize, UINT64 offset, UINT32 requested)
{
	if (offset >= fileSize)
		return 0;
	UINT64 len = fileSize - offset;
	if (len > requested)
		len = requested;
	if (len > WIN_SHADOW_CLIP_RANGE_MAX)
		len = WIN_SHADOW_CLIP_RANGE_MAX;
	return (UINT32)len;
}

#endif /* FREERDP_SERVER_SHADOW_WIN_CLIPRDR_RANGE_H */
