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

#include <stdio.h>
#include <string.h>
#include <wchar.h>

/* The backing implementation is subsystem-internal: compile it into the test. */
// NOLINTNEXTLINE(bugprone-suspicious-include)
#include "../Win/win_shadow_cliprdr_backing.c"

static BOOL write_payload(const WCHAR* dir)
{
	WCHAR path[MAX_PATH] = { 0 };
	if (_snwprintf_s(path, MAX_PATH, _TRUNCATE, L"%s\\payload.txt", dir) < 0)
		return FALSE;
	HANDLE file =
	    CreateFileW(path, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
	if (file == INVALID_HANDLE_VALUE)
		return FALSE;
	const char payload[] = "clip";
	DWORD written = 0;
	const BOOL ok = WriteFile(file, payload, sizeof(payload), &written, nullptr) &&
	                (written == sizeof(payload));
	CloseHandle(file);
	return ok;
}

static BOOL payload_path(const WinShadowClipBacking* backing, WCHAR* path, size_t capacity)
{
	return _snwprintf_s(path, capacity, _TRUNCATE, L"%s\\payload.txt", backing->dir) >= 0;
}

static BOOL expect_payload(const WCHAR* path, const char* what)
{
	HANDLE file = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
	                          OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
	if (file == INVALID_HANDLE_VALUE)
	{
		(void)fprintf(stderr, "%s: backing file is missing\n", what);
		return FALSE;
	}
	char data[5] = { 0 };
	DWORD readBytes = 0;
	const BOOL ok = ReadFile(file, data, sizeof(data), &readBytes, nullptr) &&
	                (readBytes == sizeof(data)) && (memcmp(data, "clip", 5) == 0);
	CloseHandle(file);
	if (!ok)
		(void)fprintf(stderr, "%s: backing file contents are broken\n", what);
	return ok;
}

static BOOL set_directory_age(const WCHAR* path, UINT64 seconds)
{
	FILETIME now = { 0 };
	GetSystemTimeAsFileTime(&now);
	UINT64 writeTime = ((UINT64)now.dwHighDateTime << 32) | now.dwLowDateTime;
	writeTime -= seconds * 10000000ull;
	FILETIME stamp = { 0 };
	stamp.dwLowDateTime = (DWORD)(writeTime & 0xffffffffu);
	stamp.dwHighDateTime = (DWORD)(writeTime >> 32);

	HANDLE dir = CreateFileW(path, FILE_WRITE_ATTRIBUTES,
	                         FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
	                         OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
	if (dir == INVALID_HANDLE_VALUE)
		return FALSE;
	const BOOL ok = SetFileTime(dir, nullptr, nullptr, &stamp);
	CloseHandle(dir);
	return ok;
}

static BOOL make_generation(WinShadowClipBacking* backing, UINT64 ageSeconds, WCHAR* payload,
                            size_t payloadCapacity, const char* what)
{
	if (!win_shadow_clip_backing_begin(backing) || !write_payload(backing->dir) ||
	    !win_shadow_clip_backing_finish(backing) || !set_directory_age(backing->dir, ageSeconds))
	{
		(void)fprintf(stderr, "%s: failed to create a backing generation\n", what);
		win_shadow_clip_backing_discard(backing);
		return FALSE;
	}
	win_shadow_clip_backing_commit(backing);
	return payload_path(backing, payload, payloadCapacity);
}

static BOOL expect_missing(const WCHAR* path, const char* what)
{
	if (GetFileAttributesW(path) == INVALID_FILE_ATTRIBUTES)
		return TRUE;
	(void)fprintf(stderr, "%s: %ls should have been removed\n", what, path);
	return FALSE;
}

static BOOL expect_exists(const WCHAR* path, const char* what)
{
	if (GetFileAttributesW(path) != INVALID_FILE_ATTRIBUTES)
		return TRUE;
	(void)fprintf(stderr, "%s: %ls should still exist\n", what, path);
	return FALSE;
}

static BOOL prepare_isolated_temp(WCHAR* testRoot, size_t capacity)
{
	WCHAR temp[MAX_PATH] = { 0 };
	const DWORD len = GetTempPathW(MAX_PATH, temp);
	if (!len || (len >= MAX_PATH - 64))
		return FALSE;
	if (_snwprintf_s(testRoot, capacity, _TRUNCATE, L"%sfreerdp-clip-backing-test-%lu", temp,
	                 GetCurrentProcessId()) < 0)
		return FALSE;
	win_shadow_clip_backing_remove_tree(testRoot);
	if (!CreateDirectoryW(testRoot, nullptr) && (GetLastError() != ERROR_ALREADY_EXISTS))
		return FALSE;
	if (!SetEnvironmentVariableW(L"TEMP", testRoot) || !SetEnvironmentVariableW(L"TMP", testRoot))
		return FALSE;

	/* The first backing operation reclaims old generations under the resolved
	 * temporary root. Prove that the process-local override is really in effect
	 * before touching it: otherwise this test could clean the caller's real
	 * clipboard backing directory. */
	WCHAR probe[MAX_PATH] = { 0 };
	if (!GetTempPathW(MAX_PATH, probe))
		return FALSE;
	size_t probeLen = wcslen(probe);
	while (probeLen && (probe[probeLen - 1] == L'\\'))
		probe[--probeLen] = L'\0';
	if (_wcsicmp(probe, testRoot) != 0)
	{
		(void)fprintf(stderr, "temporary directory override ineffective: %ls != %ls\n", probe,
		              testRoot);
		return FALSE;
	}
	return TRUE;
}

int TestShadowClipBacking(int argc, char* argv[])
{
	WINPR_UNUSED(argc);
	WINPR_UNUSED(argv);

	WCHAR testRoot[MAX_PATH] = { 0 };
	if (!prepare_isolated_temp(testRoot, MAX_PATH))
	{
		(void)fprintf(stderr, "failed to create an isolated temporary directory\n");
		return -1;
	}

	BOOL ok = TRUE;
	WCHAR payloadA[MAX_PATH] = { 0 };
	WCHAR payloadB[MAX_PATH] = { 0 };
	WinShadowClipBacking a = { 0 };
	WinShadowClipBacking b = { 0 };

	/* The regression shape: completing copy B must not delete the backing of
	 * copy A before the user had a chance to paste it. */
	ok &= make_generation(&a, 50, payloadA, MAX_PATH, "generation A");
	ok &= make_generation(&b, 40, payloadB, MAX_PATH, "generation B");
	ok &= expect_payload(payloadA, "A after publishing B");
	ok &= expect_payload(payloadB, "B after publishing B");

	/* An aborted pull removes only its own partial tree. */
	WinShadowClipBacking aborted = { 0 };
	WCHAR abortedDir[MAX_PATH] = { 0 };
	if (win_shadow_clip_backing_begin(&aborted) && write_payload(aborted.dir))
	{
		wcscpy_s(abortedDir, MAX_PATH, aborted.dir);
		win_shadow_clip_backing_discard(&aborted);
		ok &= expect_missing(abortedDir, "aborted pull");
		ok &= expect_payload(payloadA, "A after aborting another pull");
	}
	else
	{
		(void)fprintf(stderr, "failed to create the abort-test backing\n");
		ok = FALSE;
	}

	/* A live active-* tree is not reaped as a completed generation. */
	WinShadowClipBacking active = { 0 };
	WCHAR activeDir[MAX_PATH] = { 0 };
	if (win_shadow_clip_backing_begin(&active) && write_payload(active.dir))
	{
		wcscpy_s(activeDir, MAX_PATH, active.dir);
		WinShadowClipBacking churn = { 0 };
		WCHAR ignored[MAX_PATH] = { 0 };
		ok &= make_generation(&churn, 30, ignored, MAX_PATH, "cleanup trigger");
		ok &= expect_exists(activeDir, "active pull during cleanup");
		win_shadow_clip_backing_discard(&active);
	}
	else
	{
		(void)fprintf(stderr, "failed to create the active-pull backing\n");
		ok = FALSE;
	}

	/* Completed generations are bounded: with five generations and a retention
	 * count of four, the oldest one is evicted while the newer ones stay. */
	WinShadowClipBacking extra = { 0 };
	WCHAR ignored[MAX_PATH] = { 0 };
	ok &= make_generation(&extra, 20, ignored, MAX_PATH, "generation C");
	ok &= make_generation(&extra, 10, ignored, MAX_PATH, "generation D");
	ok &= expect_missing(payloadA, "oldest generation beyond the retention count");
	ok &= expect_payload(payloadB, "newer generation within the retention count");

	/* A fresh active-* tree survives cleanup, but one left behind for more
	 * than a day is partial temporary data and is reclaimed. */
	WinShadowClipBacking staleActive = { 0 };
	WCHAR staleActiveDir[MAX_PATH] = { 0 };
	if (win_shadow_clip_backing_begin(&staleActive) && write_payload(staleActive.dir) &&
	    set_directory_age(staleActive.dir, 2ull * 24ull * 60ull * 60ull))
	{
		wcscpy_s(staleActiveDir, MAX_PATH, staleActive.dir);
		WinShadowClipBacking trigger = { 0 };
		ok &= make_generation(&trigger, 5, ignored, MAX_PATH, "stale-active cleanup trigger");
		ok &= expect_missing(staleActiveDir, "stale active pull");
		win_shadow_clip_backing_discard(&staleActive);
	}
	else
	{
		(void)fprintf(stderr, "failed to create the stale active backing\n");
		ok = FALSE;
	}

	/* Numeric per-process staging directories were written by versions before
	 * the generation layout. Fresh ones may still be referenced by a clipboard
	 * HDROP across an upgrade, but expired ones are temporary data. */
	WCHAR legacyStage[MAX_PATH] = { 0 };
	if (_snwprintf_s(legacyStage, MAX_PATH, _TRUNCATE, L"%s\\freerdp-shadow-clip\\12345",
	                 testRoot) >= 0 &&
	    CreateDirectoryW(legacyStage, nullptr) && write_payload(legacyStage) &&
	    set_directory_age(legacyStage, 8ull * 24ull * 60ull * 60ull))
	{
		WinShadowClipBacking trigger = { 0 };
		ok &= make_generation(&trigger, 4, ignored, MAX_PATH, "legacy cleanup trigger");
		ok &= expect_missing(legacyStage, "expired legacy staging directory");
	}
	else
	{
		(void)fprintf(stderr, "failed to create the legacy staging directory\n");
		ok = FALSE;
	}

	/* The generation just accepted by the clipboard is protected even if its
	 * timestamp is anomalous. Once a newer generation replaces it, an expired
	 * complete generation is temporary data and is reclaimed even when the
	 * generation count alone would still retain it. */
	WinShadowClipBacking expired = { 0 };
	WCHAR expiredDir[MAX_PATH] = { 0 };
	if (win_shadow_clip_backing_begin(&expired) && write_payload(expired.dir) &&
	    win_shadow_clip_backing_finish(&expired) &&
	    set_directory_age(expired.dir, 8ull * 24ull * 60ull * 60ull))
	{
		wcscpy_s(expiredDir, MAX_PATH, expired.dir);
		win_shadow_clip_backing_commit(&expired);
		ok &= expect_exists(expiredDir, "newly committed generation despite timestamp");

		WinShadowClipBacking newer = { 0 };
		ok &= make_generation(&newer, 3, ignored, MAX_PATH, "expired-generation trigger");
		ok &= expect_missing(expiredDir, "expired generation after replacement");
	}
	else
	{
		(void)fprintf(stderr, "failed to create the expired backing\n");
		ok = FALSE;
	}

	win_shadow_clip_backing_remove_tree(testRoot);
	return ok ? 0 : -1;
}
