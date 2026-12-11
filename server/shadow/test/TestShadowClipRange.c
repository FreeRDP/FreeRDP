#include <stdio.h>

#include <winpr/wtypes.h>

#include "../Win/win_shadow_cliprdr_range.h"

#define MIB (1024u * 1024u)
#define MIB64 (1024ull * 1024ull)
#define GIB (1024ull * 1024ull * 1024ull)

static BOOL expect_len(UINT64 fileSize, UINT64 offset, UINT32 requested, UINT32 expected,
                       const char* what)
{
	const UINT32 got = win_shadow_clip_range_length(fileSize, offset, requested);
	if (got != expected)
	{
		(void)fprintf(stderr,
		              "%s: size %" PRIu64 " offset %" PRIu64 " requested %" PRIu32 " gives %" PRIu32
		              ", expected %" PRIu32 "\n",
		              what, fileSize, offset, requested, got, expected);
		return FALSE;
	}
	return TRUE;
}

int TestShadowClipRange(int argc, char* argv[])
{
	WINPR_UNUSED(argc);
	WINPR_UNUSED(argv);

	BOOL ok = TRUE;

	/* A peer asking for 4 GiB of a 5 byte file gets the 5 bytes. */
	ok &= expect_len(5, 0, UINT32_MAX, 5, "oversized request, small file");
	ok &= expect_len(5, 3, UINT32_MAX, 2, "oversized request, tail of small file");

	/* Ordinary requests inside the file are served as asked. */
	ok &= expect_len(5, 0, 5, 5, "exact request");
	ok &= expect_len(5, 1, 2, 2, "request inside the file");
	ok &= expect_len(100000, 65536, 65536, 100000 - 65536, "short last chunk");

	/* Nothing is read at or past the end of the file, or from an empty file. */
	ok &= expect_len(5, 5, 1, 0, "offset at end of file");
	ok &= expect_len(5, 6, 1, 0, "offset past end of file");
	ok &= expect_len(5, UINT64_MAX, UINT32_MAX, 0, "offset far past end of file");
	ok &= expect_len(0, 0, UINT32_MAX, 0, "empty file");
	ok &= expect_len(5, 0, 0, 0, "zero byte request");

	/* Large reads inside a large file are served in full, as a 16 MiB
	 * stream read from client_cliprdr_file_win32.c expects. */
	ok &= expect_len(10 * GIB, 0, 16 * MIB, 16 * MIB, "large file, 16 MiB request");
	ok &= expect_len(32 * MIB64, 4 * MIB64, 16 * MIB, 16 * MIB, "16 MiB request after 4 MiB");
	ok &= expect_len(20 * MIB64, 16 * MIB64, 16 * MIB, 4 * MIB, "16 MiB request, short tail");
	ok &= expect_len(10 * GIB, 5 * GIB, 65536, 65536, "large file, offset above 4 GiB");

	/* Oversized requests for a large file are capped at 16 MiB per reply. */
	ok &= expect_len(10 * GIB, 0, UINT32_MAX, 16 * MIB, "large file, maximum request");
	ok &= expect_len(10 * GIB, 0, 16 * MIB + 1, 16 * MIB, "large file, just over the cap");
	ok &= expect_len(10 * GIB, 5 * GIB, UINT32_MAX, 16 * MIB,
	                 "large file, maximum request above 4 GiB");
	ok &= expect_len(10 * GIB, 10 * GIB - 100, UINT32_MAX, 100,
	                 "large file, maximum request at the tail");

	return ok ? 0 : -1;
}
