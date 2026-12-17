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

#include "win_shadow_cliprdr_backing.h"

#include <stdio.h>
#include <stdlib.h>
#include <wchar.h>

/* Backing directories for files pulled through cliprdr. A CF_HDROP contains
 * only path names, so the files behind it must outlive the transfer state
 * machine that created them. Each pull therefore materializes into its own
 * generation directory instead of a single staging directory wiped by the
 * next pull.
 *
 * There is no completion notification for an Explorer paste started from a
 * CF_HDROP. The best bounded approximation is to retain the newest complete
 * generations: the clipboard can only reference the newest one, while recent
 * older generations remain available for a paste already in progress. */
#define WIN_SHADOW_CLIP_BACKING_KEEP_GENERATIONS 4u

/* Complete generations older than seven days are stale temporary data even
 * if fewer than KEEP generations exist. Incomplete pulls left by a crashed
 * process are reclaimed after one day. Both intervals are FILETIME ticks. */
static const UINT64 WIN_SHADOW_CLIP_BACKING_RETAIN_COMPLETE =
    7ull * 24ull * 60ull * 60ull * 10000000ull;
static const UINT64 WIN_SHADOW_CLIP_BACKING_RETAIN_PARTIAL =
    1ull * 24ull * 60ull * 60ull * 10000000ull;

static void win_shadow_clip_backing_rm_tree(const WCHAR* dir)
{
	WCHAR pat[MAX_PATH] = { 0 };
	_snwprintf_s(pat, MAX_PATH, _TRUNCATE, L"%s\\*", dir);
	WIN32_FIND_DATAW fd = { 0 };
	HANDLE h = FindFirstFileW(pat, &fd);
	if (h == INVALID_HANDLE_VALUE)
		return;
	do
	{
		if (!wcscmp(fd.cFileName, L".") || !wcscmp(fd.cFileName, L".."))
			continue;
		WCHAR full[MAX_PATH] = { 0 };
		_snwprintf_s(full, MAX_PATH, _TRUNCATE, L"%s\\%s", dir, fd.cFileName);
		if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
		{
			/* Do not recurse through a junction or symlink: RemoveDirectory on
			 * the reparse point itself removes only the link. */
			if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT))
				win_shadow_clip_backing_rm_tree(full);
			RemoveDirectoryW(full);
		}
		else
		{
			DeleteFileW(full);
		}
	} while (FindNextFileW(h, &fd));
	FindClose(h);
}

static UINT64 win_shadow_clip_backing_filetime(const FILETIME* ft)
{
	return ((UINT64)ft->dwHighDateTime << 32) | ft->dwLowDateTime;
}

static UINT64 win_shadow_clip_backing_now(void)
{
	FILETIME now = { 0 };
	GetSystemTimeAsFileTime(&now);
	return win_shadow_clip_backing_filetime(&now);
}

static BOOL win_shadow_clip_backing_older_than(UINT64 writeTime, UINT64 now, UINT64 interval)
{
	return (now > writeTime) && ((now - writeTime) > interval);
}

typedef struct
{
	WCHAR name[MAX_PATH];
	UINT64 writeTime;
} WinShadowClipBackingEntry;

static int win_shadow_clip_backing_compare_newest(const void* lhs, const void* rhs)
{
	const WinShadowClipBackingEntry* a = (const WinShadowClipBackingEntry*)lhs;
	const WinShadowClipBackingEntry* b = (const WinShadowClipBackingEntry*)rhs;
	if (a->writeTime < b->writeTime)
		return 1;
	if (a->writeTime > b->writeTime)
		return -1;
	return 0;
}

static void win_shadow_clip_backing_remove_tree(const WCHAR* dir)
{
	win_shadow_clip_backing_rm_tree(dir);
	RemoveDirectoryW(dir);
}

static BOOL win_shadow_clip_backing_push_entry(WinShadowClipBackingEntry** entries, size_t* count,
                                               size_t* capacity, const WIN32_FIND_DATAW* fd)
{
	if (*count >= *capacity)
	{
		const size_t newCapacity = *capacity ? *capacity * 2 : 16;
		WinShadowClipBackingEntry* newEntries =
		    (WinShadowClipBackingEntry*)realloc(*entries, newCapacity * sizeof(**entries));
		if (!newEntries)
			return FALSE;
		*entries = newEntries;
		*capacity = newCapacity;
	}

	WinShadowClipBackingEntry* entry = &(*entries)[(*count)++];
	wcscpy_s(entry->name, MAX_PATH, fd->cFileName);
	entry->writeTime = win_shadow_clip_backing_filetime(&fd->ftLastWriteTime);
	return TRUE;
}

static BOOL win_shadow_clip_backing_is_decimal_name(const WCHAR* name)
{
	if (!name || !name[0])
		return FALSE;
	for (const WCHAR* cur = name; *cur; cur++)
	{
		if ((*cur < L'0') || (*cur > L'9'))
			return FALSE;
	}
	return TRUE;
}

/* backing_lock must be held. If protectedName names a complete generation, it
 * is the backing referenced by the clipboard and occupies one retention slot
 * regardless of timestamp ordering or expiry. */
static void win_shadow_clip_backing_cleanup_locked(const WCHAR* backingRoot,
                                                   const WCHAR* protectedName)
{
	WCHAR pat[MAX_PATH] = { 0 };
	if (_snwprintf_s(pat, MAX_PATH, _TRUNCATE, L"%s\\*", backingRoot) < 0)
		return;

	WinShadowClipBackingEntry* generations = nullptr;
	size_t count = 0;
	size_t capacity = 0;
	BOOL hasProtected = FALSE;
	const UINT64 now = win_shadow_clip_backing_now();

	WIN32_FIND_DATAW fd = { 0 };
	HANDLE h = FindFirstFileW(pat, &fd);
	if (h == INVALID_HANDLE_VALUE)
		return;
	do
	{
		if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) || !wcscmp(fd.cFileName, L".") ||
		    !wcscmp(fd.cFileName, L".."))
			continue;

		/* Pre-fix versions staged directly in numeric per-process directories.
		 * They are no longer written, but a clipboard HDROP from just before an
		 * upgrade can still reference a fresh one. Reclaim them only after the
		 * same complete-generation retention interval. */
		if (win_shadow_clip_backing_is_decimal_name(fd.cFileName))
		{
			if (win_shadow_clip_backing_older_than(
			        win_shadow_clip_backing_filetime(&fd.ftLastWriteTime), now,
			        WIN_SHADOW_CLIP_BACKING_RETAIN_COMPLETE))
			{
				WCHAR full[MAX_PATH] = { 0 };
				if (_snwprintf_s(full, MAX_PATH, _TRUNCATE, L"%s\\%s", backingRoot, fd.cFileName) >=
				    0)
					win_shadow_clip_backing_remove_tree(full);
			}
			continue;
		}

		if (!wcsncmp(fd.cFileName, L"active-", 7))
		{
			/* A live pull owns this directory. If the process died the name
			 * remains behind, so eventually reclaim it as a partial tree. */
			if (win_shadow_clip_backing_older_than(
			        win_shadow_clip_backing_filetime(&fd.ftLastWriteTime), now,
			        WIN_SHADOW_CLIP_BACKING_RETAIN_PARTIAL))
			{
				WCHAR full[MAX_PATH] = { 0 };
				if (_snwprintf_s(full, MAX_PATH, _TRUNCATE, L"%s\\%s", backingRoot, fd.cFileName) >=
				    0)
					win_shadow_clip_backing_remove_tree(full);
			}
			continue;
		}

		if (wcsncmp(fd.cFileName, L"gen-", 4) != 0)
			continue;
		if (protectedName && !_wcsicmp(fd.cFileName, protectedName))
			hasProtected = TRUE;
		if (!win_shadow_clip_backing_push_entry(&generations, &count, &capacity, &fd))
			break;
	} while (FindNextFileW(h, &fd));
	FindClose(h);

	if (!generations)
		return;

	qsort(generations, count, sizeof(*generations), win_shadow_clip_backing_compare_newest);

	/* The current clipboard backing reserves one slot. This also protects it
	 * from timestamp-resolution ties between generations created in rapid
	 * succession and from clock or timestamp anomalies. */
	size_t ordinaryKeep = WIN_SHADOW_CLIP_BACKING_KEEP_GENERATIONS;
	if (hasProtected && ordinaryKeep)
		ordinaryKeep--;

	size_t kept = 0;
	for (size_t x = 0; x < count; x++)
	{
		if (protectedName && !_wcsicmp(generations[x].name, protectedName))
			continue;

		const BOOL expired = win_shadow_clip_backing_older_than(
		    generations[x].writeTime, now, WIN_SHADOW_CLIP_BACKING_RETAIN_COMPLETE);
		if (!expired && (kept < ordinaryKeep))
		{
			kept++;
			continue;
		}

		WCHAR full[MAX_PATH] = { 0 };
		if (_snwprintf_s(full, MAX_PATH, _TRUNCATE, L"%s\\%s", backingRoot, generations[x].name) >=
		    0)
			win_shadow_clip_backing_remove_tree(full);
	}
	free(generations);
}

static INIT_ONCE winShadowClipBackingOnce = INIT_ONCE_STATIC_INIT;
static CRITICAL_SECTION winShadowClipBackingLock;
static WCHAR winShadowClipBackingRoot[MAX_PATH];
static BOOL winShadowClipBackingReady;
static volatile LONG winShadowClipBackingSequence;

static BOOL win_shadow_clip_backing_create_directory(const WCHAR* path)
{
	if (CreateDirectoryW(path, nullptr))
		return TRUE;
	if (GetLastError() != ERROR_ALREADY_EXISTS)
		return FALSE;
	const DWORD attributes = GetFileAttributesW(path);
	return (attributes != INVALID_FILE_ATTRIBUTES) && (attributes & FILE_ATTRIBUTE_DIRECTORY);
}

static BOOL win_shadow_clip_backing_resolve_root(void)
{
	WCHAR temp[MAX_PATH] = { 0 };
	const DWORD len = GetTempPathW(MAX_PATH, temp);
	if (!len || (len >= MAX_PATH - 64))
		return FALSE;

	WCHAR parent[MAX_PATH] = { 0 };
	if (_snwprintf_s(parent, MAX_PATH, _TRUNCATE, L"%sfreerdp-shadow-clip", temp) < 0)
		return FALSE;
	if (!win_shadow_clip_backing_create_directory(parent))
		return FALSE;

	/* Keep generations directly in the existing freerdp-shadow-clip root. The
	 * active/gen prefixes distinguish them from the pre-fix numeric per-process
	 * staging directories, and avoiding another path component leaves more of
	 * the fixed MAX_PATH budget for the copied files themselves. */
	if (wcscpy_s(winShadowClipBackingRoot, MAX_PATH, parent) != 0)
		return FALSE;
	return TRUE;
}

static BOOL CALLBACK win_shadow_clip_backing_init_once(PINIT_ONCE once, PVOID parameter,
                                                       PVOID* context)
{
	WINPR_UNUSED(once);
	WINPR_UNUSED(parameter);
	WINPR_UNUSED(context);

	InitializeCriticalSection(&winShadowClipBackingLock);
	winShadowClipBackingReady = win_shadow_clip_backing_resolve_root();
	if (winShadowClipBackingReady)
	{
		EnterCriticalSection(&winShadowClipBackingLock);
		win_shadow_clip_backing_cleanup_locked(winShadowClipBackingRoot, nullptr);
		LeaveCriticalSection(&winShadowClipBackingLock);
	}
	return TRUE;
}

BOOL win_shadow_clip_backing_ensure(void)
{
	if (!InitOnceExecuteOnce(&winShadowClipBackingOnce, win_shadow_clip_backing_init_once, nullptr,
	                         nullptr))
		return FALSE;
	return winShadowClipBackingReady;
}

/* Start a pull in a fresh active-* directory. The active prefix keeps an
 * incomplete tree out of the completed-generation cleanup, including across
 * a process restart. */
BOOL win_shadow_clip_backing_begin(WinShadowClipBacking* backing)
{
	if (!backing)
		return FALSE;
	backing->dir[0] = L'\0';
	backing->owned = FALSE;

	if (!win_shadow_clip_backing_ensure())
		return FALSE;

	for (UINT32 attempt = 0; attempt < 32; attempt++)
	{
		FILETIME stamp = { 0 };
		GetSystemTimeAsFileTime(&stamp);
		const LONG sequence = InterlockedIncrement(&winShadowClipBackingSequence);
		WCHAR leaf[96] = { 0 };
		if (_snwprintf_s(leaf, sizeof(leaf) / sizeof(leaf[0]), _TRUNCATE,
		                 L"active-%lu-%08lx%08lx-%ld", GetCurrentProcessId(), stamp.dwHighDateTime,
		                 stamp.dwLowDateTime, sequence) < 0)
			return FALSE;
		if (_snwprintf_s(backing->dir, MAX_PATH, _TRUNCATE, L"%s\\%s", winShadowClipBackingRoot,
		                 leaf) < 0)
			return FALSE;
		if (CreateDirectoryW(backing->dir, nullptr))
		{
			backing->owned = TRUE;
			return TRUE;
		}
		if (GetLastError() != ERROR_ALREADY_EXISTS)
			return FALSE;
	}
	return FALSE;
}

/* Retention is measured from completion, not from the potentially much
 * earlier creation of the active tree. Renaming a directory does not reliably
 * update its last-write time on every filesystem, so stamp it explicitly. */
static void win_shadow_clip_backing_touch(const WCHAR* dir)
{
	HANDLE handle = CreateFileW(dir, FILE_WRITE_ATTRIBUTES,
	                            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
	                            OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
	if (handle == INVALID_HANDLE_VALUE)
		return;
	FILETIME now = { 0 };
	GetSystemTimeAsFileTime(&now);
	SetFileTime(handle, nullptr, nullptr, &now);
	CloseHandle(handle);
}

/* The pull is complete. Atomically rename its private active directory to a
 * completed generation before exposing its paths in CF_HDROP. */
BOOL win_shadow_clip_backing_finish(WinShadowClipBacking* backing)
{
	if (!backing || !backing->owned || !backing->dir[0])
		return FALSE;

	const WCHAR* leaf = wcsrchr(backing->dir, L'\\');
	if (!leaf || (wcsncmp(leaf + 1, L"active-", 7) != 0))
		return FALSE;

	WCHAR finished[MAX_PATH] = { 0 };
	if (_snwprintf_s(finished, MAX_PATH, _TRUNCATE, L"%s\\gen-%s", winShadowClipBackingRoot,
	                 leaf + 1 + 7) < 0)
		return FALSE;
	if (!MoveFileW(backing->dir, finished))
		return FALSE;
	wcscpy_s(backing->dir, MAX_PATH, finished);
	win_shadow_clip_backing_touch(backing->dir);
	return TRUE;
}

/* The completed generation is referenced by the clipboard now. Release the
 * pull ownership so abort/shutdown paths keep it, then reclaim old trees. */
void win_shadow_clip_backing_commit(WinShadowClipBacking* backing)
{
	if (!backing)
		return;
	backing->owned = FALSE;
	if (!win_shadow_clip_backing_ensure())
		return;

	const WCHAR* protectedName = nullptr;
	if (backing->dir[0])
	{
		const WCHAR* leaf = wcsrchr(backing->dir, L'\\');
		if (leaf && leaf[1])
			protectedName = leaf + 1;
	}

	EnterCriticalSection(&winShadowClipBackingLock);
	win_shadow_clip_backing_cleanup_locked(winShadowClipBackingRoot, protectedName);
	LeaveCriticalSection(&winShadowClipBackingLock);
}

/* Abort an unfinished pull, or clean up a finished one the clipboard never
 * accepted. Does nothing after commit released ownership. */
void win_shadow_clip_backing_discard(WinShadowClipBacking* backing)
{
	if (!backing || !backing->owned || !backing->dir[0])
		return;
	backing->owned = FALSE;
	win_shadow_clip_backing_remove_tree(backing->dir);
	backing->dir[0] = L'\0';
}
