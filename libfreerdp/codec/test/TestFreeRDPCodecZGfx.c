#include <winpr/crt.h>
#include <winpr/endian.h>
#include <winpr/print.h>
#include <winpr/bitstream.h>

#include <freerdp/freerdp.h>
#include <freerdp/codec/zgfx.h>
#include <freerdp/log.h>

#define BLOCKSIZE 1024ull

/* Sample from [MS-RDPEGFX] */
static const BYTE TEST_FOX_DATA[] = "The quick brown "
                                    "fox jumps over t"
                                    "he lazy dog";

static const BYTE TEST_FOX_DATA_SINGLE[] =
    "\xE0\x04\x54\x68\x65\x20\x71\x75\x69\x63\x6B\x20\x62\x72\x6F\x77"
    "\x6E\x20\x66\x6F\x78\x20\x6A\x75\x6D\x70\x73\x20\x6F\x76\x65\x72"
    "\x20\x74\x68\x65\x20\x6C\x61\x7A\x79\x20\x64\x6F\x67";

static const BYTE TEST_FOX_DATA_MULTIPART[] =
    "\xE1\x03\x00\x2B\x00\x00\x00\x11\x00\x00\x00\x04\x54\x68\x65\x20"
    "\x71\x75\x69\x63\x6B\x20\x62\x72\x6F\x77\x6E\x20\x0E\x00\x00\x00"
    "\x04\x66\x6F\x78\x20\x6A\x75\x6D\x70\x73\x20\x6F\x76\x65\x10\x00"
    "\x00\x00\x24\x39\x08\x0E\x91\xF8\xD8\x61\x3D\x1E\x44\x06\x43\x79"
    "\x9C\x02";

WINPR_ATTR_NODISCARD
static int test_ZGfxCompressFox(void)
{
	int rc = -1;
	int status = 0;
	UINT32 Flags = 0;
	const BYTE* pSrcData = nullptr;
	UINT32 SrcSize = 0;
	UINT32 DstSize = 0;
	BYTE* pDstData = nullptr;
	ZGFX_CONTEXT* zgfx = nullptr;
	UINT32 expectedSize = 0;
	zgfx = zgfx_context_new(TRUE);

	if (!zgfx)
		return -1;

	SrcSize = sizeof(TEST_FOX_DATA) - 1;
	pSrcData = (const BYTE*)TEST_FOX_DATA;
	Flags = 0;
	expectedSize = sizeof(TEST_FOX_DATA_SINGLE) - 1;
	status = zgfx_compress(zgfx, pSrcData, SrcSize, &pDstData, &DstSize, &Flags);

	if (status < 0)
		goto fail;

	printf("flags: 0x%08" PRIX32 " size: %" PRIu32 "\n", Flags, DstSize);

	if (DstSize != expectedSize)
	{
		printf("test_ZGfxCompressFox: output size mismatch: Actual: %" PRIu32 ", Expected: %" PRIu32
		       "\n",
		       DstSize, expectedSize);
		goto fail;
	}

	if (memcmp(pDstData, TEST_FOX_DATA_SINGLE, DstSize) != 0)
	{
		printf("test_ZGfxCompressFox: output mismatch\n");
		printf("Actual\n");
		BitDump(__func__, WLOG_INFO, pDstData, DstSize * 8, 0);
		printf("Expected\n");
		BitDump(__func__, WLOG_INFO, TEST_FOX_DATA_SINGLE, DstSize * 8, 0);
		goto fail;
	}

	rc = 0;
fail:
	free(pDstData);
	zgfx_context_free(zgfx);
	return rc;
}

WINPR_ATTR_NODISCARD
static int test_ZGfxDecompressFoxSingle(void)
{
	int rc = -1;
	int status = 0;
	UINT32 Flags = 0;
	const BYTE* pSrcData = nullptr;
	UINT32 SrcSize = 0;
	UINT32 DstSize = 0;
	BYTE* pDstData = nullptr;
	UINT32 expectedSize = 0;
	ZGFX_CONTEXT* zgfx = zgfx_context_new(FALSE);

	if (!zgfx)
		return -1;

	SrcSize = sizeof(TEST_FOX_DATA_SINGLE) - 1;
	pSrcData = (const BYTE*)TEST_FOX_DATA_SINGLE;
	Flags = 0;
	expectedSize = sizeof(TEST_FOX_DATA) - 1;
	status = zgfx_decompress(zgfx, pSrcData, SrcSize, &pDstData, &DstSize, Flags);

	if (status < 0)
		goto fail;

	printf("flags: 0x%08" PRIX32 " size: %" PRIu32 "\n", Flags, DstSize);

	if (DstSize != expectedSize)
	{
		printf("test_ZGfxDecompressFoxSingle: output size mismatch: Actual: %" PRIu32
		       ", Expected: %" PRIu32 "\n",
		       DstSize, expectedSize);
		goto fail;
	}

	if (memcmp(pDstData, TEST_FOX_DATA, DstSize) != 0)
	{
		printf("test_ZGfxDecompressFoxSingle: output mismatch\n");
		printf("Actual\n");
		BitDump(__func__, WLOG_INFO, pDstData, DstSize * 8, 0);
		printf("Expected\n");
		BitDump(__func__, WLOG_INFO, TEST_FOX_DATA, DstSize * 8, 0);
		goto fail;
	}

	rc = 0;
fail:
	free(pDstData);
	zgfx_context_free(zgfx);
	return rc;
}

WINPR_ATTR_NODISCARD
static int test_ZGfxDecompressFoxMultipart(void)
{
	int rc = -1;
	int status = 0;
	UINT32 Flags = 0;
	const BYTE* pSrcData = nullptr;
	UINT32 SrcSize = 0;
	UINT32 DstSize = 0;
	BYTE* pDstData = nullptr;
	UINT32 expectedSize = 0;
	ZGFX_CONTEXT* zgfx = zgfx_context_new(FALSE);

	if (!zgfx)
		return -1;

	SrcSize = sizeof(TEST_FOX_DATA_MULTIPART) - 1;
	pSrcData = (const BYTE*)TEST_FOX_DATA_MULTIPART;
	Flags = 0;
	expectedSize = sizeof(TEST_FOX_DATA) - 1;
	status = zgfx_decompress(zgfx, pSrcData, SrcSize, &pDstData, &DstSize, Flags);

	if (status < 0)
		goto fail;

	printf("flags: 0x%08" PRIX32 " size: %" PRIu32 "\n", Flags, DstSize);

	if (DstSize != expectedSize)
	{
		printf("test_ZGfxDecompressFoxSingle: output size mismatch: Actual: %" PRIu32
		       ", Expected: %" PRIu32 "\n",
		       DstSize, expectedSize);
		goto fail;
	}

	if (memcmp(pDstData, TEST_FOX_DATA, DstSize) != 0)
	{
		printf("test_ZGfxDecompressFoxSingle: output mismatch\n");
		printf("Actual\n");
		BitDump(__func__, WLOG_INFO, pDstData, DstSize * 8, 0);
		printf("Expected\n");
		BitDump(__func__, WLOG_INFO, TEST_FOX_DATA, DstSize * 8, 0);
		goto fail;
	}

	rc = 0;
fail:
	free(pDstData);
	zgfx_context_free(zgfx);
	return rc;
}

WINPR_ATTR_NODISCARD
static int test_ZGfxCompressConsistent(void)
{
	int rc = -1;
	int status = 0;

	UINT32 Flags = 0;
	const BYTE* pSrcData = nullptr;
	UINT32 SrcSize = 0;
	UINT32 DstSize = 0;
	BYTE* pDstData = nullptr;
	UINT32 DstSize2 = 0;
	BYTE* pDstData2 = nullptr;
	UINT32 expectedSize = 0;
	BYTE BigBuffer[65536];
	memset(BigBuffer, 0xaa, sizeof(BigBuffer));
	memcpy(BigBuffer, TEST_FOX_DATA, sizeof(TEST_FOX_DATA) - 1);
	ZGFX_CONTEXT* compressor = zgfx_context_new(TRUE);
	ZGFX_CONTEXT* decompressor = zgfx_context_new(FALSE);

	if (!compressor || !decompressor)
		goto fail;

	/* Compress */
	expectedSize = SrcSize = sizeof(BigBuffer);
	pSrcData = (const BYTE*)BigBuffer;
	Flags = 0;
	status = zgfx_compress(compressor, pSrcData, SrcSize, &pDstData2, &DstSize2, &Flags);

	if (status < 0)
		goto fail;

	printf("Compress: flags: 0x%08" PRIX32 " size: %" PRIu32 "\n", Flags, DstSize2);
	/* Decompress */
	status = zgfx_decompress(decompressor, pDstData2, DstSize2, &pDstData, &DstSize, Flags);

	if (status < 0)
		goto fail;

	printf("Decompress: flags: 0x%08" PRIX32 " size: %" PRIu32 "\n", Flags, DstSize);

	if (DstSize != expectedSize)
	{
		printf("test_ZGfxDecompressFoxSingle: output size mismatch: Actual: %" PRIu32
		       ", Expected: %" PRIu32 "\n",
		       DstSize, expectedSize);
		goto fail;
	}

	if (memcmp(pDstData, BigBuffer, DstSize) != 0)
	{
		printf("test_ZGfxDecompressFoxSingle: output mismatch\n");
		printf("Actual\n");
		BitDump(__func__, WLOG_INFO, pDstData, 64 * 8, 0);
		printf("...\n");
		BitDump(__func__, WLOG_INFO, pDstData + DstSize - 64, 64 * 8, 0);
		printf("Expected\n");
		BitDump(__func__, WLOG_INFO, BigBuffer, 64 * 8, 0);
		printf("...\n");
		BitDump(__func__, WLOG_INFO, BigBuffer + DstSize - 64, 64 * 8, 0);
		printf("Middle Result\n");
		BitDump(__func__, WLOG_INFO, pDstData2, 64 * 8, 0);
		printf("...\n");
		BitDump(__func__, WLOG_INFO, pDstData2 + DstSize2 - 64, 64 * 8, 0);
		goto fail;
	}

	rc = 0;
fail:
	free(pDstData);
	free(pDstData2);
	zgfx_context_free(compressor);
	zgfx_context_free(decompressor);
	return rc;
}

WINPR_ATTR_NODISCARD
static int test_ZGfxCompressSpecExample(void)
{
	int rc = -1;
	UINT32 flags = 0;
	UINT32 dstSize = 0;
	BYTE* dstData = nullptr;
	BYTE input[60] = WINPR_C_ARRAY_INIT;
	/* [MS-RDPEGFX] section 4.2.1.3: "ABC" repeated 20 times. */
	static const BYTE expected[] = { 0xE0, 0x24, 0x20, 0x90, 0x88, 0x71, 0x1F, 0xB2, 0x01 };
	ZGFX_CONTEXT* compressor = zgfx_context_new(TRUE);

	if (!compressor)
		return -1;

	for (size_t i = 0; i < sizeof(input); i++)
		input[i] = (BYTE)('A' + (i % 3));

	if (zgfx_compress(compressor, input, sizeof(input), &dstData, &dstSize, &flags) < 0)
		goto fail;

	if ((dstSize != sizeof(expected)) || (memcmp(dstData, expected, sizeof(expected)) != 0))
	{
		printf("test_ZGfxCompressSpecExample: output mismatch\n");
		printf("Actual\n");
		BitDump(__func__, WLOG_INFO, dstData, dstSize * 8, 0);
		printf("Expected\n");
		BitDump(__func__, WLOG_INFO, expected, sizeof(expected) * 8, 0);
		goto fail;
	}

	rc = 0;
fail:
	free(dstData);
	zgfx_context_free(compressor);
	return rc;
}

WINPR_ATTR_NODISCARD
static int test_ZGfxCompressSpecExample1(void)
{
	int rc = -1;
	UINT32 flags = 0;
	UINT32 dstSize = 0;
	BYTE* dstData = nullptr;
	/* [MS-RDPEGFX] section 4.2.1.1: compact literals followed by an
	 * overlapping distance-one match. */
	static const BYTE input[] = { 0x01, 0x02, 0xFF, 0x65, 0x65, 0x65, 0x65, 0x65 };
	static const BYTE expected[] = { 0xE0, 0x24, 0xCE, 0x9B, 0x19, 0x62, 0x18, 0x00 };
	ZGFX_CONTEXT* compressor = zgfx_context_new(TRUE);

	if (!compressor)
		return -1;

	if (zgfx_compress(compressor, input, sizeof(input), &dstData, &dstSize, &flags) < 0)
		goto fail;

	if ((dstSize != sizeof(expected)) || (memcmp(dstData, expected, sizeof(expected)) != 0))
	{
		printf("test_ZGfxCompressSpecExample1: output mismatch\n");
		BitDump(__func__, WLOG_INFO, dstData, dstSize * 8, 0);
		goto fail;
	}

	rc = 0;
fail:
	free(dstData);
	zgfx_context_free(compressor);
	return rc;
}

WINPR_ATTR_NODISCARD
static int zgfx_test_roundtrip(const BYTE* input, UINT32 size, const char* label)
{
	int rc = -1;
	UINT32 flags = 0;
	UINT32 compressedSize = 0;
	UINT32 outputSize = 0;
	BYTE* compressed = nullptr;
	BYTE* output = nullptr;
	ZGFX_CONTEXT* compressor = zgfx_context_new(TRUE);
	ZGFX_CONTEXT* decompressor = zgfx_context_new(FALSE);

	if (!compressor || !decompressor)
		goto fail;

	if (zgfx_compress(compressor, input, size, &compressed, &compressedSize, &flags) < 0)
		goto fail;

	if (zgfx_decompress(decompressor, compressed, compressedSize, &output, &outputSize, flags) < 0)
		goto fail;

	if ((outputSize != size) || ((size != 0) && (memcmp(output, input, size) != 0)))
	{
		UINT32 mismatch = 0;
		while ((mismatch < MIN(outputSize, size)) && (output[mismatch] == input[mismatch]))
			mismatch++;
		printf("%s: roundtrip mismatch size %" PRIu32 "/%" PRIu32 " first difference %" PRIu32 "\n",
		       label, outputSize, size, mismatch);
		goto fail;
	}

	rc = 0;
fail:
	free(output);
	free(compressed);
	zgfx_context_free(decompressor);
	zgfx_context_free(compressor);
	return rc;
}

WINPR_ATTR_NODISCARD
static UINT32 zgfx_test_random(UINT32* state)
{
	*state = *state * 1664525u + 1013904223u;
	return *state;
}

#define ZGFX_TEST_SEGMENT_OUTPUT 65535u
#define ZGFX_TEST_DECOMPRESSED_LIMIT (64ull * 1024ull * 1024ull)

WINPR_ATTR_NODISCARD
static BYTE* zgfx_test_multipart_packet(const BYTE* segment, UINT32 segmentSize,
                                        UINT16 segmentCount, UINT32 uncompressedSize,
                                        UINT32* packetSize)
{
	const size_t size = 7ull + segmentCount * (4ull + segmentSize);
	size_t pos = 7;
	BYTE* packet = nullptr;

	if ((size > UINT32_MAX) || !packetSize)
		return nullptr;

	packet = (BYTE*)malloc(size);
	if (!packet)
		return nullptr;

	packet[0] = ZGFX_SEGMENTED_MULTIPART;
	winpr_Data_Write_UINT16(&packet[1], segmentCount);
	winpr_Data_Write_UINT32(&packet[3], uncompressedSize);

	for (UINT16 part = 0; part < segmentCount; part++)
	{
		winpr_Data_Write_UINT32(&packet[pos], segmentSize);
		pos += 4;
		CopyMemory(&packet[pos], segment, segmentSize);
		pos += segmentSize;
	}

	if (pos != size)
	{
		free(packet);
		return nullptr;
	}

	*packetSize = (UINT32)size;
	return packet;
}

WINPR_ATTR_NODISCARD
static BOOL zgfx_test_is_zero_fill(const BYTE* data, UINT32 size)
{
	for (UINT32 x = 0; x < size; x++)
	{
		if (data[x] != 0)
			return FALSE;
	}
	return TRUE;
}

WINPR_ATTR_NODISCARD
static int test_ZGfxDecompressedSizeLimit(void)
{
	int rc = -1;
	UINT32 flags = 0;
	UINT32 compressedSize = 0;
	UINT32 smallPacketSize = 0;
	UINT32 overPacketSize = 0;
	UINT32 outputSize = 0;
	BYTE* zeroSegment = nullptr;
	BYTE* compressed = nullptr;
	BYTE* smallPacket = nullptr;
	BYTE* overPacket = nullptr;
	BYTE* output = nullptr;
	ZGFX_CONTEXT* compressor = zgfx_context_new(TRUE);
	ZGFX_CONTEXT* decompressor = zgfx_context_new(FALSE);

	if (!compressor || !decompressor)
		goto fail;

	zeroSegment = (BYTE*)calloc(ZGFX_TEST_SEGMENT_OUTPUT, 1);
	if (!zeroSegment)
		goto fail;

	if (zgfx_compress(compressor, zeroSegment, ZGFX_TEST_SEGMENT_OUTPUT, &compressed,
	                  &compressedSize, &flags) < 0)
		goto fail;

	if ((compressedSize < 2) || (compressed[0] != ZGFX_SEGMENTED_SINGLE))
		goto fail;

	const BYTE* segment = &compressed[1];
	const UINT32 segmentSize = compressedSize - 1;
	const UINT16 smallSegments = 2;
	const UINT32 smallSize = smallSegments * ZGFX_TEST_SEGMENT_OUTPUT;

	smallPacket = zgfx_test_multipart_packet(segment, segmentSize, smallSegments, smallSize,
	                                         &smallPacketSize);
	if (!smallPacket)
		goto fail;

	if (zgfx_decompress(decompressor, smallPacket, smallPacketSize, &output, &outputSize, flags) <
	    0)
		goto fail;

	if ((outputSize != smallSize) || !zgfx_test_is_zero_fill(output, outputSize))
		goto fail;

	free(output);
	output = nullptr;
	outputSize = 0;

	const UINT16 overSegments =
	    (UINT16)(ZGFX_TEST_DECOMPRESSED_LIMIT / ZGFX_TEST_SEGMENT_OUTPUT + 1u);
	const UINT32 overSize = (UINT32)(overSegments * 1ull * ZGFX_TEST_SEGMENT_OUTPUT);

	overPacket =
	    zgfx_test_multipart_packet(segment, segmentSize, overSegments, overSize, &overPacketSize);
	if (!overPacket)
		goto fail;

	if (zgfx_decompress(decompressor, overPacket, overPacketSize, &output, &outputSize, flags) >= 0)
	{
		printf("test_ZGfxDecompressedSizeLimit: accepted %" PRIu32 " decompressed bytes\n",
		       overSize);
		goto fail;
	}

	rc = 0;
fail:
	free(output);
	free(overPacket);
	free(smallPacket);
	free(compressed);
	free(zeroSegment);
	zgfx_context_free(decompressor);
	zgfx_context_free(compressor);
	return rc;
}

WINPR_ATTR_NODISCARD
static int test_ZGfxRoundtripPatterns(void)
{
	int rc = -1;
	const size_t sizes[] = { 0, 1, 2, 3, 17, 255, 4096, 65535, 65536, 150000 };
	BYTE* data = (BYTE*)malloc(150000);
	UINT32 state = 0x12345678;

	if (!data)
		return -1;

	for (size_t test = 0; test < ARRAYSIZE(sizes); test++)
	{
		const size_t size = sizes[test];

		for (size_t i = 0; i < size; i++)
			data[i] = (zgfx_test_random(&state) >> 24) & 0xff;

		if (zgfx_test_roundtrip(data, (UINT32)size, "random") < 0)
			goto fail;
	}

	memset(data, 0, 150000);
	if (zgfx_test_roundtrip(data, 150000, "zeros") < 0)
		goto fail;

	for (size_t i = 0; i < 150000; i++)
	{
		if ((i % 997) < 16)
			data[i] = (zgfx_test_random(&state) >> 24) & 0xff;
		else
			data[i] = ('A' + (i % 23)) & 0xff;
	}

	if (zgfx_test_roundtrip(data, 150000, "mixed") < 0)
		goto fail;

	/* Force byte-aligned unencoded runs, including the 32767-byte count
	 * boundary, inside an otherwise compressible stream. */
	for (size_t i = 0; i < 40000; i++)
		data[i] = (zgfx_test_random(&state) >> 24) & 0xff;
	memset(&data[40000], 'Z', 30000);
	if (zgfx_test_roundtrip(data, 70000, "unencoded-runs") < 0)
		goto fail;

	rc = 0;
fail:
	free(data);
	return rc;
}

WINPR_ATTR_NODISCARD
static int test_ZGfxCrossSegmentHistory(void)
{
	int rc = -1;
	UINT32 flags = 0;
	UINT32 compressedSize1 = 0;
	UINT32 compressedSize2 = 0;
	UINT32 outputSize = 0;
	BYTE* compressed1 = nullptr;
	BYTE* compressed2 = nullptr;
	BYTE* output = nullptr;
	BYTE input[4096] = WINPR_C_ARRAY_INIT;
	UINT32 state = 0xC0FFEE;
	ZGFX_CONTEXT* compressor = zgfx_context_new(TRUE);
	ZGFX_CONTEXT* decompressor = zgfx_context_new(FALSE);

	if (!compressor || !decompressor)
		goto fail;

	for (size_t i = 0; i < sizeof(input); i++)
		input[i] = (BYTE)(zgfx_test_random(&state) >> 24);

	if (zgfx_compress(compressor, input, sizeof(input), &compressed1, &compressedSize1, &flags) < 0)
		goto fail;
	if (zgfx_decompress(decompressor, compressed1, compressedSize1, &output, &outputSize, flags) <
	    0)
		goto fail;
	free(output);
	output = nullptr;

	/* The second packet is byte-identical to the first one. It must be
	 * representable almost entirely through back-references to the shared
	 * 2.5 MB channel history. */
	if (zgfx_compress(compressor, input, sizeof(input), &compressed2, &compressedSize2, &flags) < 0)
		goto fail;
	if (zgfx_decompress(decompressor, compressed2, compressedSize2, &output, &outputSize, flags) <
	    0)
		goto fail;

	if ((outputSize != sizeof(input)) || (memcmp(output, input, sizeof(input)) != 0))
		goto fail;

	if (compressedSize2 > 128)
	{
		printf("test_ZGfxCrossSegmentHistory: repeated packet too large: %" PRIu32 "\n",
		       compressedSize2);
		goto fail;
	}

	rc = 0;
fail:
	free(output);
	free(compressed2);
	free(compressed1);
	zgfx_context_free(decompressor);
	zgfx_context_free(compressor);
	return rc;
}

static void zgfx_test_fill_block(BYTE* block, size_t len, UINT32 state)
{
	for (size_t x = 0; x < len; x++)
		block[x] = (zgfx_test_random(&state) >> 24) & 0xff;
}
WINPR_ATTR_NODISCARD
static int test_ZGfxHistoryWindowWrap(void)
{
	int rc = -1;
	UINT32 flags = 0;
	BYTE blocks[16][BLOCKSIZE] = WINPR_C_ARRAY_INIT;
	BYTE segment[60000] = WINPR_C_ARRAY_INIT;
	BYTE* compressed = nullptr;
	BYTE* output = nullptr;
	UINT32 state = 0xBADC0FFE;
	size_t total = 0;
	UINT32 round = 0;
	ZGFX_CONTEXT* compressor = zgfx_context_new(TRUE);
	ZGFX_CONTEXT* decompressor = zgfx_context_new(FALSE);

	if (!compressor || !decompressor)
		goto fail;

	for (size_t i = 0; i < ARRAYSIZE(blocks); i++)
		zgfx_test_fill_block(blocks[i], BLOCKSIZE, state);

	/* Push more than the 2.5 MB history window through both sides. The
	 * pseudo-random block order creates back-references across segment and
	 * ring-buffer wrap boundaries. */
	while (total < 2600000)
	{
		UINT32 compressedSize = 0;
		UINT32 outputSize = 0;
		size_t used = 0;

		for (size_t part = 0; part < 14ull; part++)
		{
			const size_t block = (round * 7ull + part * 5ull) % 16ull;
			memcpy(&segment[used], blocks[block], BLOCKSIZE);
			used += BLOCKSIZE;
			segment[used++] = (BYTE)(zgfx_test_random(&state) >> 24);
		}

		if (zgfx_compress(compressor, segment, (UINT32)used, &compressed, &compressedSize, &flags) <
		    0)
			goto fail;
		if (zgfx_decompress(decompressor, compressed, compressedSize, &output, &outputSize, flags) <
		    0)
			goto fail;

		if ((outputSize != used) || (memcmp(output, segment, used) != 0))
		{
			printf("test_ZGfxHistoryWindowWrap: roundtrip mismatch after %" PRIuz " bytes\n",
			       total);
			goto fail;
		}

		free(compressed);
		free(output);
		compressed = nullptr;
		output = nullptr;
		total += used;
		round++;
	}

	rc = 0;
fail:
	free(output);
	free(compressed);
	zgfx_context_free(decompressor);
	zgfx_context_free(compressor);
	return rc;
}

int TestFreeRDPCodecZGfx(int argc, char* argv[])
{
	WINPR_UNUSED(argc);
	WINPR_UNUSED(argv);

	if (test_ZGfxCompressFox() < 0)
		return -1;

	if (test_ZGfxDecompressFoxSingle() < 0)
		return -1;

	if (test_ZGfxDecompressFoxMultipart() < 0)
		return -1;

	if (test_ZGfxCompressConsistent() < 0)
		return -1;

	if (test_ZGfxCompressSpecExample() < 0)
		return -1;

	if (test_ZGfxCompressSpecExample1() < 0)
		return -1;

	if (test_ZGfxDecompressedSizeLimit() < 0)
		return -1;

	if (test_ZGfxRoundtripPatterns() < 0)
		return -1;

	if (test_ZGfxCrossSegmentHistory() < 0)
		return -1;

	if (test_ZGfxHistoryWindowWrap() < 0)
		return -1;

	return 0;
}
