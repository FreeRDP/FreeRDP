#include <winpr/crt.h>
#include <winpr/print.h>
#include <winpr/platform.h>

#include <freerdp/codec/clear.h>

/* Mirrors the internal CLEAR_BAND_MAX_HEIGHT used by clear_compress()'s band encoder
 * (libfreerdp/codec/clear.c), so tests can size images to span multiple bands. */
#define CLEAR_TEST_BAND_HEIGHT 52

WINPR_PRAGMA_DIAG_PUSH
WINPR_PRAGMA_DIAG_IGNORED_UNUSED_CONST_VAR
/* [MS-RDPEGFX] 4.1.1.1 Example 1 */
static const BYTE PREPARE_CLEAR_EXAMPLE_1[] = "\x03\xc3\x11\x00";
static const BYTE TEST_CLEAR_EXAMPLE_1[] = "\x03\xc3\x11\x00";
WINPR_PRAGMA_DIAG_POP

/* [MS-RDPEGFX] 4.1.1.1 Example 2 */
static const BYTE TEST_CLEAR_EXAMPLE_2[] =
    "\x00\x0d\x00\x00\x00\x00\x00\x00\x00\x00\x82\x00\x00\x00\x00\x00"
    "\x00\x00\x4e\x00\x11\x00\x75\x00\x00\x00\x02\x0e\xff\xff\xff\x00"
    "\x00\x00\xdb\xff\xff\x00\x3a\x90\xff\xb6\x66\x66\xb6\xff\xb6\x66"
    "\x00\x90\xdb\xff\x00\x00\x3a\xdb\x90\x3a\x3a\x90\xdb\x66\x00\x00"
    "\xff\xff\xb6\x64\x64\x64\x11\x04\x11\x4c\x11\x4c\x11\x4c\x11\x4c"
    "\x11\x4c\x00\x47\x13\x00\x01\x01\x04\x00\x01\x00\x00\x47\x16\x00"
    "\x11\x02\x00\x47\x29\x00\x11\x01\x00\x49\x0a\x00\x01\x00\x04\x00"
    "\x01\x00\x00\x4a\x0a\x00\x09\x00\x01\x00\x00\x47\x05\x00\x01\x01"
    "\x1c\x00\x01\x00\x11\x4c\x11\x4c\x11\x4c\x00\x47\x0d\x4d\x00\x4d";

/* [MS-RDPEGFX] 4.1.1.1 Example 3 */
static const BYTE TEST_CLEAR_EXAMPLE_3[] =
    "\x00\xdf\x0e\x00\x00\x00\x8b\x00\x00\x00\x00\x00\x00\x00\xfe\xfe"
    "\xfe\xff\x80\x05\xff\xff\xff\x40\xfe\xfe\xfe\x40\x00\x00\x3f\x00"
    "\x03\x00\x0b\x00\xfe\xfe\xfe\xc5\xd0\xc6\xd0\xc7\xd0\x68\xd4\x69"
    "\xd4\x6a\xd4\x6b\xd4\x6c\xd4\x6d\xd4\x1a\xd4\x1a\xd4\xa6\xd0\x6e"
    "\xd4\x6f\xd4\x70\xd4\x71\xd4\x72\xd4\x73\xd4\x74\xd4\x21\xd4\x22"
    "\xd4\x23\xd4\x24\xd4\x25\xd4\xd9\xd0\xda\xd0\xdb\xd0\xc5\xd0\xc5"
    "\xd0\xdc\xd0\xc2\xd0\x21\xd4\x22\xd4\x23\xd4\x24\xd4\x25\xd4\xc9"
    "\xd0\xca\xd0\x5a\xd4\x2b\xd1\x28\xd1\x2c\xd1\x75\xd4\x27\xd4\x28"
    "\xd4\x29\xd4\x2a\xd4\x1a\xd4\x1a\xd4\x1a\xd4\xb7\xd0\xb8\xd0\xb9"
    "\xd0\xba\xd0\xbb\xd0\xbc\xd0\xbd\xd0\xbe\xd0\xbf\xd0\xc0\xd0\xc1"
    "\xd0\xc2\xd0\xc3\xd0\xc4\xd0";

/* [MS-RDPEGFX] 4.1.1.1 Example 4 */
static const BYTE TEST_CLEAR_EXAMPLE_4[] =
    "\x01\x0b\x78\x00\x00\x00\x00\x00\x46\x00\x00\x00\x00\x00\x00\x00"
    "\x00\x00\x06\x00\x00\x00\x0e\x00\x00\x00\x00\x00\x0f\xff\xff\xff"
    "\xff\xff\xff\xff\xff\xff\xb6\xff\xff\xff\xff\xff\xff\xff\xff\xff"
    "\xb6\x66\xff\xff\xff\xff\xff\xff\xff\xb6\x66\xdb\x90\x3a\xff\xff"
    "\xb6\xff\xff\xff\xff\xff\xff\xff\xff\xff\x46\x91\x47\x91\x48\x91"
    "\x49\x91\x4a\x91\x1b\x91";

static BOOL test_ClearDecompressExample(UINT32 nr, UINT32 width, UINT32 height,
                                        const BYTE* pSrcData, const UINT32 SrcSize)
{
	BOOL rc = FALSE;
	int status = 0;
	BYTE* pDstData = calloc(4ULL * width, height);
	CLEAR_CONTEXT* clear = clear_context_new(FALSE);

	if (!clear || !pDstData)
		goto fail;

	status = clear_decompress(clear, pSrcData, SrcSize, width, height, pDstData,
	                          PIXEL_FORMAT_XRGB32, 0, 0, 0, width, height, nullptr);
	(void)printf("clear_decompress example %" PRIu32 " status: %d\n", nr, status);
	(void)fflush(stdout);
	rc = (status == 0);
fail:
	clear_context_free(clear);
	free(pDstData);
	return rc;
}

/* subcodecByteCount of a CLEARCODEC_BITMAP_STREAM */
static UINT32 test_clear_subcodec_size(const BYTE* pCompressed, UINT32 compressedSize)
{
	if (compressedSize < 14)
		return 0;
	return (UINT32)pCompressed[10] | ((UINT32)pCompressed[11] << 8) |
	       ((UINT32)pCompressed[12] << 16) | ((UINT32)pCompressed[13] << 24);
}

/* Compare two BGRX32 images; NSCodec is lossy, so a tolerance per channel is allowed */
static BOOL test_clear_compare(const BYTE* pSrc, const BYTE* pDst, UINT32 width, UINT32 height,
                               UINT32 tolerance)
{
	for (size_t i = 0; i < 4ull * width * height; i++)
	{
		if ((i % 4) == 3)
			continue;
		const int diff = (int)pSrc[i] - (int)pDst[i];
		if ((UINT32)abs(diff) > tolerance)
		{
			(void)fprintf(stderr,
			              "pixel %" PRIuz " channel %" PRIuz ": %" PRIu8 " != %" PRIu8
			              " (tolerance %" PRIu32 ")\n",
			              i / 4, i % 4, pSrc[i], pDst[i], tolerance);
			return FALSE;
		}
	}
	return TRUE;
}

#define CLEAR_TEST_NSC_TOLERANCE 8

static BOOL test_ClearCompressDecompressRoundtrip(UINT32 width, UINT32 height)
{
	BOOL rc = FALSE;
	BYTE* pDstData = nullptr;
	BYTE* pCompressed = nullptr;
	UINT32 compressedSize = 0;
	const UINT32 DstFormat = PIXEL_FORMAT_BGRX32;
	const UINT32 srcStep = width * FreeRDPGetBytesPerPixel(DstFormat);
	BYTE* pSrcData = calloc(1ULL * srcStep, height);
	CLEAR_CONTEXT* clearEnc = clear_context_new(TRUE);
	CLEAR_CONTEXT* clearDec = clear_context_new(FALSE);

	pDstData = calloc(1ULL * srcStep, height);
	if (!pSrcData || !pDstData || !clearEnc || !clearDec)
		goto fail;

	/* Mix of flat runs (compresses well) and a varying pattern (forces many short runs). */
	for (UINT32 y = 0; y < height; y++)
	{
		BYTE* pLine = &pSrcData[1ULL * y * srcStep];
		for (UINT32 x = 0; x < width; x++)
		{
			BYTE r = 0;
			BYTE g = 0;
			BYTE b = 0;

			if (x < width / 2)
			{
				r = 0x10;
				g = 0x80;
				b = 0xF0;
			}
			else
			{
				r = WINPR_ASSERTING_INT_CAST(BYTE, (x * 7 + y * 13) & 0xFF);
				g = WINPR_ASSERTING_INT_CAST(BYTE, (x * 3 + y * 5) & 0xFF);
				b = WINPR_ASSERTING_INT_CAST(BYTE, (x + y) & 0xFF);
			}

			const UINT32 color = FreeRDPGetColor(DstFormat, r, g, b, 0xFF);
			FreeRDPWriteColor(&pLine[1ULL * x * FreeRDPGetBytesPerPixel(DstFormat)], DstFormat,
			                  color);
		}
	}

	if (!clear_compress(clearEnc, pSrcData, DstFormat, srcStep, width, height, &pCompressed,
	                    &compressedSize))
	{
		(void)fprintf(stderr, "clear_compress failed for %" PRIu32 "x%" PRIu32 "\n", width, height);
		goto fail;
	}

	if (clear_decompress(clearDec, pCompressed, compressedSize, width, height, pDstData, DstFormat,
	                     srcStep, 0, 0, width, height, nullptr) != 0)
	{
		(void)fprintf(stderr, "clear_decompress failed for %" PRIu32 "x%" PRIu32 "\n", width,
		              height);
		goto fail;
	}

	{
		const UINT32 tolerance = (test_clear_subcodec_size(pCompressed, compressedSize) > 0)
		                             ? CLEAR_TEST_NSC_TOLERANCE
		                             : 0;
		if (!test_clear_compare(pSrcData, pDstData, width, height, tolerance))
		{
			(void)fprintf(stderr, "clear roundtrip mismatch for %" PRIu32 "x%" PRIu32 "\n", width,
			              height);
			goto fail;
		}
	}

	rc = TRUE;
fail:
	clear_context_free(clearEnc);
	clear_context_free(clearDec);
	free(pSrcData);
	free(pDstData);
	return rc;
}

/* Content that varies unpredictably along each row (defeats row-major residual RLE) but is
 * constant down every column (every band's V-Bar for a given x is byte-identical), across
 * enough rows for several 52-row bands. This exercises clear_compress_bands_data()'s
 * VBAR_CACHE_HIT/SHORT_VBAR_CACHE_MISS path and should compress far better than residual-only
 * encoding of the same image would. */
static BOOL test_ClearCompressBandsRoundtrip(void)
{
	BOOL rc = FALSE;
	const UINT32 width = 37;
	const UINT32 height = 3 * CLEAR_TEST_BAND_HEIGHT + 5;
	BYTE* pDstData = nullptr;
	BYTE* pCompressed = nullptr;
	UINT32 compressedSize = 0;
	const UINT32 DstFormat = PIXEL_FORMAT_BGRX32;
	const UINT32 srcStep = width * FreeRDPGetBytesPerPixel(DstFormat);
	BYTE* pSrcData = calloc(1ULL * srcStep, height);
	CLEAR_CONTEXT* clearEnc = clear_context_new(TRUE);
	CLEAR_CONTEXT* clearDec = clear_context_new(FALSE);

	pDstData = calloc(1ULL * srcStep, height);
	if (!pSrcData || !pDstData || !clearEnc || !clearDec)
		goto fail;

	for (UINT32 y = 0; y < height; y++)
	{
		BYTE* pLine = &pSrcData[1ULL * y * srcStep];
		for (UINT32 x = 0; x < width; x++)
		{
			const BYTE r = WINPR_ASSERTING_INT_CAST(BYTE, (x * 97 + x * x * 13) & 0xFF);
			const BYTE g = WINPR_ASSERTING_INT_CAST(BYTE, (x * 53 + x * x * 7) & 0xFF);
			const BYTE b = WINPR_ASSERTING_INT_CAST(BYTE, (x * 31) & 0xFF);
			const UINT32 color = FreeRDPGetColor(DstFormat, r, g, b, 0xFF);
			FreeRDPWriteColor(&pLine[1ULL * x * FreeRDPGetBytesPerPixel(DstFormat)], DstFormat,
			                  color);
		}
	}

	if (!clear_compress(clearEnc, pSrcData, DstFormat, srcStep, width, height, &pCompressed,
	                    &compressedSize))
	{
		(void)fprintf(stderr, "clear_compress (bands) failed for %" PRIu32 "x%" PRIu32 "\n", width,
		              height);
		goto fail;
	}

	if (clear_decompress(clearDec, pCompressed, compressedSize, width, height, pDstData, DstFormat,
	                     srcStep, 0, 0, width, height, nullptr) != 0)
	{
		(void)fprintf(stderr, "clear_decompress (bands) failed for %" PRIu32 "x%" PRIu32 "\n",
		              width, height);
		goto fail;
	}

	if (test_clear_subcodec_size(pCompressed, compressedSize) != 0)
	{
		(void)fprintf(stderr, "clear bands: unexpected subcodec layer\n");
		goto fail;
	}

	if (memcmp(pSrcData, pDstData, 1ULL * srcStep * height) != 0)
	{
		(void)fprintf(stderr, "clear bands roundtrip mismatch for %" PRIu32 "x%" PRIu32 "\n", width,
		              height);
		goto fail;
	}

	/* Column content repeats identically in every band, so from the second band onward every
	 * column should be a 2-byte VBAR_CACHE_HIT: only the first (52-row) and last (5-row, a
	 * different height so it can't match the cache) bands pay the full raw per-column cost. A
	 * residual-only encoding of this per-row-varying content would cost close to the raw BGRX32
	 * size (4 bytes/pixel); confirm the V-Bar cache brought the total well under half of that. */
	if (compressedSize >= (1ULL * srcStep * height) / 2)
	{
		(void)fprintf(stderr,
		              "clear bands compressedSize %" PRIu32 " did not benefit from caching (raw "
		              "size %" PRIu32 "x%" PRIu32 " * 4)\n",
		              compressedSize, width, height);
		goto fail;
	}

	rc = TRUE;
fail:
	clear_context_free(clearEnc);
	clear_context_free(clearDec);
	free(pSrcData);
	free(pDstData);
	return rc;
}

/* A smooth gradient where nearly every pixel has its own color: encoded with a single NSCodec
 * subcodec. The width is not a multiple of 8 and the source buffer has no padding. */
static BOOL test_ClearCompressNSCodecRoundtrip(UINT32 SrcFormat, UINT32 width, UINT32 height)
{
	BOOL rc = FALSE;
	BYTE* pCompressed = nullptr;
	UINT32 compressedSize = 0;
	const UINT32 bpp = FreeRDPGetBytesPerPixel(SrcFormat);
	const UINT32 srcStep = width * bpp;
	const UINT32 dstStep = width * 4;
	BYTE* pSrcData = calloc(1ULL * srcStep, height);
	BYTE* pRefData = calloc(1ULL * dstStep, height);
	BYTE* pDstData = calloc(1ULL * dstStep, height);
	CLEAR_CONTEXT* clearEnc = clear_context_new(TRUE);
	CLEAR_CONTEXT* clearDec = clear_context_new(FALSE);

	if (!pSrcData || !pRefData || !pDstData || !clearEnc || !clearDec)
		goto fail;

	for (UINT32 y = 0; y < height; y++)
	{
		for (UINT32 x = 0; x < width; x++)
		{
			const BYTE r = WINPR_ASSERTING_INT_CAST(BYTE, (x * 2) & 0xFF);
			const BYTE g = WINPR_ASSERTING_INT_CAST(BYTE, (y * 2) & 0xFF);
			const BYTE b = WINPR_ASSERTING_INT_CAST(BYTE, ((x + y) / 2) & 0xFF);
			FreeRDPWriteColor(&pSrcData[1ULL * y * srcStep + 1ULL * x * bpp], SrcFormat,
			                  FreeRDPGetColor(SrcFormat, r, g, b, 0x80));
			FreeRDPWriteColor(&pRefData[1ULL * y * dstStep + 4ULL * x], PIXEL_FORMAT_BGRX32,
			                  FreeRDPGetColor(PIXEL_FORMAT_BGRX32, r, g, b, 0xFF));
		}
	}

	if (!clear_compress(clearEnc, pSrcData, SrcFormat, srcStep, width, height, &pCompressed,
	                    &compressedSize))
	{
		(void)fprintf(stderr, "clear_compress (nscodec) failed for %" PRIu32 "x%" PRIu32 "\n",
		              width, height);
		goto fail;
	}

	if (test_clear_subcodec_size(pCompressed, compressedSize) == 0)
	{
		(void)fprintf(stderr, "clear (nscodec): no subcodec layer for %" PRIu32 "x%" PRIu32 "\n",
		              width, height);
		goto fail;
	}

	if (clear_decompress(clearDec, pCompressed, compressedSize, width, height, pDstData,
	                     PIXEL_FORMAT_BGRX32, dstStep, 0, 0, width, height, nullptr) != 0)
	{
		(void)fprintf(stderr, "clear_decompress (nscodec) failed for %" PRIu32 "x%" PRIu32 "\n",
		              width, height);
		goto fail;
	}

	if (!test_clear_compare(pRefData, pDstData, width, height, CLEAR_TEST_NSC_TOLERANCE))
	{
		(void)fprintf(stderr, "clear nscodec roundtrip mismatch for %" PRIu32 "x%" PRIu32 "\n",
		              width, height);
		goto fail;
	}

	rc = TRUE;
fail:
	clear_context_free(clearEnc);
	clear_context_free(clearDec);
	free(pSrcData);
	free(pRefData);
	free(pDstData);
	return rc;
}

static BOOL test_ClearGlyphCacheReuse(void)
{
	/* 1. Store a 12x12 glyph (144 pixels) into slot 5. */
	static const BYTE storeLarge[20] = {
		0x01, 0x00, 0x05, 0x00, /* GLYPH_INDEX, seq=0, glyphIndex=5 */
		0x04, 0x00, 0x00, 0x00, /* residualByteCount = 4 */
		0x00, 0x00, 0x00, 0x00, /* bandsByteCount = 0 */
		0x00, 0x00, 0x00, 0x00, /* subcodecByteCount = 0 */
		0x11, 0x22, 0x33, 144   /* BGR=(0x11,0x22,0x33), run=144 */
	};
	/* 2. Reuse slot 5 with a smaller 4x4 glyph (16 pixels). */
	static const BYTE storeSmall[20] = {
		0x01, 0x01, 0x05, 0x00, /* GLYPH_INDEX, seq=1, glyphIndex=5 */
		0x04, 0x00, 0x00, 0x00, /* residualByteCount = 4 */
		0x00, 0x00, 0x00, 0x00, /* bandsByteCount = 0 */
		0x00, 0x00, 0x00, 0x00, /* subcodecByteCount = 0 */
		0x44, 0x55, 0x66, 16    /* BGR=(0x44,0x55,0x66), run=16 */
	};
	static const BYTE hitOversized[4] = { 0x03, 0x02, 0x05, 0x00 };
	static const BYTE hitSmall[4] = { 0x03, 0x03, 0x05, 0x00 };
	/* 3. A failed GLYPH_INDEX decode on slot 5 must invalidate the slot. */
	static const BYTE storeTruncated[20] = {
		0x01, 0x04, 0x05, 0x00, /* GLYPH_INDEX, seq=4, glyphIndex=5 */
		0xFF, 0x00, 0x00, 0x00, /* residualByteCount = 255 (truncated) */
		0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x77, 0x88, 0x99, 16
	};
	static const BYTE hitAfterFail[4] = { 0x03, 0x05, 0x05, 0x00 };
	/* 4. Storing a glyph clipped at the right edge must keep nWidth row stride aligned. */
	static const BYTE storeClipped[32] = {
		0x01, 0x06, 0x06, 0x00, /* GLYPH_INDEX, seq=6, glyphIndex=6 */
		0x10, 0x00, 0x00, 0x00, /* residualByteCount = 16 (4 rows x 4 bytes) */
		0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x20, 0x21, 0x22, 8, /* row 0 (8 px) */
		0x40, 0x41, 0x42, 8,                                                 /* row 1 (8 px) */
		0x60, 0x61, 0x62, 8,                                                 /* row 2 (8 px) */
		0x80, 0x81, 0x82, 8                                                  /* row 3 (8 px) */
	};
	static const BYTE hitClipped[4] = { 0x03, 0x07, 0x06, 0x00 };

	BOOL rc = FALSE;
	const UINT32 fmt = PIXEL_FORMAT_BGRX32;
	const UINT32 dstW = 16;
	const UINT32 dstH = 16;
	const UINT32 dstStep = dstW * 4;
	BYTE* pDst = calloc(1ULL * dstStep, dstH);
	CLEAR_CONTEXT* clear = clear_context_new(FALSE);

	if (!pDst || !clear)
		goto fail;

	if (clear_decompress(clear, storeLarge, sizeof(storeLarge), 12, 12, pDst, fmt, dstStep, 0, 0,
	                     dstW, dstH, nullptr) != 0)
		goto fail;

	if (clear_decompress(clear, storeSmall, sizeof(storeSmall), 4, 4, pDst, fmt, dstStep, 0, 0,
	                     dstW, dstH, nullptr) != 0)
		goto fail;

	/* An oversized GLYPH_HIT (12x12) must fail instead of reading stale pixels from the prior
	 * entry. */
	if (clear_decompress(clear, hitOversized, sizeof(hitOversized), 12, 12, pDst, fmt, dstStep, 0,
	                     0, dstW, dstH, nullptr) == 0)
	{
		(void)fprintf(stderr, "clear glyph cache accepted oversized hit after smaller reuse\n");
		goto fail;
	}

	/* A matching 4x4 GLYPH_HIT must still succeed and reproduce the smaller glyph. */
	memset(pDst, 0, 1ULL * dstStep * dstH);
	if (clear_decompress(clear, hitSmall, sizeof(hitSmall), 4, 4, pDst, fmt, dstStep, 0, 0, dstW,
	                     dstH, nullptr) != 0)
		goto fail;
	if ((pDst[0] != 0x44) || (pDst[1] != 0x55) || (pDst[2] != 0x66))
		goto fail;

	if (clear_decompress(clear, storeTruncated, sizeof(storeTruncated), 4, 4, pDst, fmt, dstStep, 0,
	                     0, dstW, dstH, nullptr) == 0)
		goto fail;

	if (clear_decompress(clear, hitAfterFail, sizeof(hitAfterFail), 4, 4, pDst, fmt, dstStep, 0, 0,
	                     dstW, dstH, nullptr) == 0)
	{
		(void)fprintf(stderr, "clear glyph cache accepted hit after failed replacement\n");
		goto fail;
	}

	/* Surface width = 8, nXDst = 4 -> stored width truncated to w = 4 < nWidth = 8. */
	if (clear_decompress(clear, storeClipped, sizeof(storeClipped), 8, 4, pDst, fmt, 8 * 4, 4, 0, 8,
	                     4, nullptr) != 0)
		goto fail;

	memset(pDst, 0xAA, 1ULL * dstStep * dstH);
	if (clear_decompress(clear, hitClipped, sizeof(hitClipped), 8, 4, pDst, fmt, 8 * 4, 0, 0, 8, 4,
	                     nullptr) != 0)
		goto fail;
	for (UINT32 y = 0; y < 4; y++)
	{
		const BYTE* row = &pDst[1ULL * y * 8 * 4];
		const BYTE expB = WINPR_ASSERTING_INT_CAST(BYTE, 0x20 + y * 0x20);
		if ((row[0] != expB) || (row[1] != expB + 1) || (row[2] != expB + 2))
		{
			(void)fprintf(stderr, "clear clipped glyph row %" PRIu32 " misaligned\n", y);
			goto fail;
		}
		const size_t tail = (size_t)4 * 4;
		if ((row[tail] != 0) || (row[tail + 1] != 0) || (row[tail + 2] != 0))
		{
			(void)fprintf(stderr, "clear clipped glyph row %" PRIu32 " tail not zeroed\n", y);
			goto fail;
		}
	}

	rc = TRUE;
fail:
	clear_context_free(clear);
	free(pDst);
	return rc;
}

int TestFreeRDPCodecClear(int argc, char* argv[])
{
	WINPR_UNUSED(argc);
	WINPR_UNUSED(argv);

	/* Example 1 needs a filled glyph cache
	if (!test_ClearDecompressExample(1, 8, 9, TEST_CLEAR_EXAMPLE_1,
	                                 sizeof(TEST_CLEAR_EXAMPLE_1)))
	    return -1;
	*/
	if (!test_ClearDecompressExample(2, 78, 17, TEST_CLEAR_EXAMPLE_2, sizeof(TEST_CLEAR_EXAMPLE_2)))
		return -1;

	if (!test_ClearDecompressExample(3, 64, 24, TEST_CLEAR_EXAMPLE_3, sizeof(TEST_CLEAR_EXAMPLE_3)))
		return -1;

	if (!test_ClearDecompressExample(4, 7, 15, TEST_CLEAR_EXAMPLE_4, sizeof(TEST_CLEAR_EXAMPLE_4)))
		return -1;

	if (!test_ClearCompressDecompressRoundtrip(64, 48))
		return -1;

	if (!test_ClearCompressDecompressRoundtrip(1, 1))
		return -1;

	if (!test_ClearCompressDecompressRoundtrip(3, 200))
		return -1;

	if (!test_ClearCompressBandsRoundtrip())
		return -1;

	if (!test_ClearCompressNSCodecRoundtrip(PIXEL_FORMAT_BGRX32, 61, 37))
		return -1;

	if (!test_ClearCompressNSCodecRoundtrip(PIXEL_FORMAT_ARGB32, 100, 70))
		return -1;

	if (!test_ClearCompressNSCodecRoundtrip(PIXEL_FORMAT_RGB24, 13, 9))
		return -1;

	if (!test_ClearGlyphCacheReuse())
		return -1;

	return 0;
}
