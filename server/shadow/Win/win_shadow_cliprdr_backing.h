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

#ifndef FREERDP_SERVER_SHADOW_WIN_CLIPRDR_BACKING_H
#define FREERDP_SERVER_SHADOW_WIN_CLIPRDR_BACKING_H

#include <winpr/platform.h>

#include <windows.h>

typedef struct
{
	WCHAR dir[MAX_PATH]; /* active-* while pulling, gen-* after finish */
	BOOL owned;          /* delete dir unless ownership was released by commit */
} WinShadowClipBacking;

/* Resolve the shared backing root and reclaim stale temporary data left by
 * earlier process instances. */
WINPR_ATTR_NODISCARD
BOOL win_shadow_clip_backing_ensure(void);

/* Start a pull in a fresh active-* directory. */
WINPR_ATTR_NODISCARD
BOOL win_shadow_clip_backing_begin(WinShadowClipBacking* backing);

/* Mark a complete pull as a finished generation. */
WINPR_ATTR_NODISCARD
BOOL win_shadow_clip_backing_finish(WinShadowClipBacking* backing);

/* Release ownership after the clipboard accepted the generation. */
void win_shadow_clip_backing_commit(WinShadowClipBacking* backing);

/* Remove an unfinished pull, or one the clipboard never accepted. */
void win_shadow_clip_backing_discard(WinShadowClipBacking* backing);

#endif /* FREERDP_SERVER_SHADOW_WIN_CLIPRDR_BACKING_H */
