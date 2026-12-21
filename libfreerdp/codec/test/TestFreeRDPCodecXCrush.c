#include <winpr/crt.h>
#include <winpr/print.h>
#include <winpr/endian.h>

#include <freerdp/codec/bulk.h>

#include "../xcrush.h"

static const BYTE TEST_BELLS_DATA[] = "for.whom.the.bell.tolls,.the.bell.tolls.for.thee!";

static const BYTE TEST_BELLS_DATA_XCRUSH[] =
    "\x66\x6f\x72\x2e\x77\x68\x6f\x6d\x2e\x74\x68\x65\x2e\x62"
    "\x65\x6c\x6c\x2e\x74\x6f\x6c\x6c\x73\x2c\x2e\x74\x68\x65\x2e\x62"
    "\x65\x6c\x6c\x2e\x74\x6f\x6c\x6c\x73\x2e\x66\x6f\x72\x2e\x74\x68"
    "\x65\x65\x21";

static const BYTE TEST_ISLAND_DATA[] = "No man is an island entire of itself; every man "
                                       "is a piece of the continent, a part of the main; "
                                       "if a clod be washed away by the sea, Europe "
                                       "is the less, as well as if a promontory were, as"
                                       "well as any manner of thy friends or of thine "
                                       "own were; any man's death diminishes me, "
                                       "because I am involved in mankind. "
                                       "And therefore never send to know for whom "
                                       "the bell tolls; it tolls for thee.";

static const BYTE TEST_ISLAND_DATA_XCRUSH[] =
    "\x12\x61\x4e\x6f\x20\x6d\x61\x6e\x20\x69\x73\x20\xf8\xd2\xd8\xc2"
    "\xdc\xc8\x40\xca\xdc\xe8\xd2\xe4\xca\x40\xde\xcc\x40\xd2\xe8\xe6"
    "\xca\xd8\xcc\x76\x40\xca\xec\xca\xe4\xf3\xfa\x71\x20\x70\x69\x65"
    "\x63\xfc\x12\xe8\xd0\xca\x40\xc6\xdf\xfb\xcd\xdf\xd0\x58\x40\xc2"
    "\x40\xe0\xc2\xe4\xe9\xfe\x63\xec\xc3\x6b\x0b\x4b\x71\xd9\x03\x4b"
    "\x37\xd7\x31\xb6\x37\xb2\x10\x31\x32\x90\x3b\xb0\xb9\xb4\x32\xb2"
    "\x10\x30\xbb\xb0\xbc\x90\x31\x3c\x90\x7e\x68\x73\x65\x61\x2c\x20"
    "\x45\x75\x72\x6f\x70\x65\xf2\x34\x7d\x38\x6c\x65\x73\x73\xf0\x69"
    "\xcc\x81\xdd\x95\xb1\xb0\x81\x85\xcf\xc0\x94\xe0\xe4\xde\xdb\xe2"
    "\xb3\x7f\x92\x4e\xec\xae\x4c\xbf\x86\x3f\x06\x0c\x2d\xde\x5d\x96"
    "\xe6\x57\x2f\x1e\x53\xc9\x03\x33\x93\x4b\x2b\x73\x23\x99\x03\x7f"
    "\xd2\xb6\x96\xef\x38\x1d\xdb\xbc\x24\x72\x65\x3b\xf5\x5b\xf8\x49"
    "\x3b\x99\x03\x23\x2b\x0b\xa3\x41\x03\x23\x4b\x6b\x4b\x73\x4f\x96"
    "\xce\x64\x0d\xbe\x19\x31\x32\xb1\xb0\xba\xb9\xb2\x90\x24\x90\x30"
    "\xb6\x90\x34\xb7\x3b\x37\xb6\x3b\x79\xd4\xd2\xdd\xec\x18\x6b\x69"
    "\x6e\x64\x2e\x20\x41\xf7\x33\xcd\x47\x26\x56\x66\xff\x74\x9b\xbd"
    "\xbf\x04\x0e\x7e\x31\x10\x3a\x37\x90\x35\xb7\x37\xbb\x90\x7d\x81"
    "\x03\xbb\x43\x7b\x6f\xa8\xe5\x8b\xd0\xf0\xe8\xde\xd8\xd8\xe7\xec"
    "\xf3\xa7\xe4\x7c\xa7\xe2\x9f\x01\x99\x4b\x80";

static void test_dump(const char* fkt, const void* generated, size_t generated_size,
                      const void* expected, size_t expected_size)
{
	printf("[%s] output size mismatch: Actual: %" PRIuz ", Expected: %" PRIuz "\n", fkt,
	       generated_size, expected_size);
	printf("[%s] Actual\n", fkt);
	winpr_HexDump(fkt, WLOG_INFO, generated, generated_size);
	printf("[%s] Expected\n", fkt);
	winpr_HexDump(fkt, WLOG_INFO, expected, expected_size);
}

static BOOL test_compare(const char* fkt, const void* generated, size_t generated_size,
                         const void* expected, size_t expected_size)
{
	if (generated_size != expected_size)
	{
		test_dump(fkt, generated, generated_size, expected, expected_size);
		return FALSE;
	}

	if (memcmp(generated, expected, generated_size) != 0)
	{
		test_dump(fkt, generated, generated_size, expected, expected_size);
		return FALSE;
	}

	return TRUE;
}

static BOOL test_run(const char* fkt, const void* src, UINT32 src_size, const void* expected,
                     size_t expected_size)
{
	BOOL rc = FALSE;
	int status = -1;
	UINT32 Flags = 0;
	const BYTE* pDstData = nullptr;
	BYTE OutputBuffer[65536] = WINPR_C_ARRAY_INIT;
	UINT32 DstSize = sizeof(OutputBuffer);
	XCRUSH_CONTEXT* xcrush = xcrush_context_new(TRUE);
	if (!xcrush)
		return -1;
	status = xcrush_compress(xcrush, src, src_size, OutputBuffer, &pDstData, &DstSize, &Flags);
	printf("[%s] status: %d Flags: 0x%08" PRIX32 " DstSize: %" PRIu32 "\n", fkt, status, Flags,
	       DstSize);

	rc = test_compare(fkt, pDstData, DstSize, expected, expected_size);

	xcrush_context_free(xcrush);
	return rc;
}

struct test_argument
{
	const char* name;
	const void* src;
	UINT32 src_size;
	const void* expected;
	size_t expected_size;
};

static const struct test_argument tests[] = {
	{ "XCrushCompressIsland", TEST_ISLAND_DATA, sizeof(TEST_ISLAND_DATA) - 1,
	  TEST_ISLAND_DATA_XCRUSH, sizeof(TEST_ISLAND_DATA_XCRUSH) - 1 },
	{ "XCrushCompressBells", TEST_BELLS_DATA, sizeof(TEST_BELLS_DATA) - 1, TEST_BELLS_DATA_XCRUSH,
	  sizeof(TEST_BELLS_DATA_XCRUSH) - 1 }
};

/* Must match xcrush->HistoryBufferSize in xcrush.c */
#define XCRUSH_TEST_HISTORY_SIZE 2000000u

/* Wrap an L1 payload in the 2 byte xcrush header (L2 not compressed) and decompress it. */
static int xcrush_test_decompress(XCRUSH_CONTEXT* xcrush, BYTE l1Flags, const BYTE* payload,
                                  size_t payloadSize, const BYTE** ppDst, UINT32* pDstSize)
{
	int status = -1;
	BYTE* buffer = calloc(payloadSize + 2, sizeof(BYTE));
	if (!buffer)
		return -1;

	buffer[0] = l1Flags;
	buffer[1] = 0; /* Level2ComprFlags: no MPPC */
	if (payloadSize > 0)
		memcpy(&buffer[2], payload, payloadSize);

	status = xcrush_decompress(xcrush, buffer, (UINT32)(payloadSize + 2), ppDst, pDstSize, 0);
	free(buffer);
	return status;
}

/* Fill the history with 'size' uncompressed bytes starting at offset 0.
 * Byte i of the history is set to (BYTE)(i * 7 + 3). */
static BOOL xcrush_test_prefill(XCRUSH_CONTEXT* xcrush, size_t size, int* pStatus)
{
	const BYTE* pDst = nullptr;
	UINT32 DstSize = 0;
	BYTE* data = calloc(size, sizeof(BYTE));
	if (!data)
		return FALSE;

	for (size_t x = 0; x < size; x++)
		data[x] = (BYTE)(x * 7 + 3);

	*pStatus = xcrush_test_decompress(xcrush, L1_PACKET_AT_FRONT | L1_NO_COMPRESSION, data, size,
	                                  &pDst, &DstSize);
	BOOL rc = TRUE;
	if (*pStatus >= 0)
		rc = (DstSize == size) && (memcmp(pDst, data, size) == 0);
	free(data);
	return rc;
}

static BYTE xcrush_test_history_byte(size_t offset)
{
	return (BYTE)(offset * 7 + 3);
}

/* L1 compressed payload: one match, optionally preceded by literals. */
static size_t xcrush_test_build_match(BYTE* out, UINT16 matchLength, UINT16 matchOutputOffset,
                                      UINT32 matchHistoryOffset, const BYTE* literals,
                                      size_t literalCount)
{
	winpr_Data_Write_UINT16(&out[0], 1); /* MatchCount */
	winpr_Data_Write_UINT16(&out[2], matchLength);
	winpr_Data_Write_UINT16(&out[4], matchOutputOffset);
	winpr_Data_Write_UINT32(&out[6], matchHistoryOffset);
	if (literalCount > 0)
		memcpy(&out[10], literals, literalCount);
	return 10 + literalCount;
}

/* Uncompressed literals that end exactly at the end of the history buffer (-1012 path). */
static BOOL test_xcrush_literals_at_history_end(void)
{
	BOOL rc = FALSE;
	int status = -1;
	XCRUSH_CONTEXT* xcrush = xcrush_context_new(FALSE);
	if (!xcrush)
		return FALSE;

	if (!xcrush_test_prefill(xcrush, XCRUSH_TEST_HISTORY_SIZE, &status) || (status < 0))
	{
		printf("[%s] filling the whole history buffer failed: %d\n", __func__, status);
		goto fail;
	}

	/* One byte more than the history holds must still be rejected */
	(void)xcrush_test_prefill(xcrush, XCRUSH_TEST_HISTORY_SIZE + 1, &status);
	if (status >= 0)
	{
		printf("[%s] overflowing the history buffer by one byte was accepted\n", __func__);
		goto fail;
	}

	rc = TRUE;
fail:
	xcrush_context_free(xcrush);
	return rc;
}

/* A match whose last byte is the last byte of the history buffer (-1011 path, issue #14720). */
static BOOL test_xcrush_match_at_history_end(void)
{
	BOOL rc = FALSE;
	int status = -1;
	const UINT16 len = 16;
	BYTE payload[16] = WINPR_C_ARRAY_INIT;
	const BYTE* pDst = nullptr;
	UINT32 DstSize = 0;
	XCRUSH_CONTEXT* xcrush = xcrush_context_new(FALSE);
	if (!xcrush)
		return FALSE;

	if (!xcrush_test_prefill(xcrush, XCRUSH_TEST_HISTORY_SIZE - len, &status) || (status < 0))
		goto fail;

	/* Copy history[0..len) to history[SIZE-len..SIZE) */
	size_t size = xcrush_test_build_match(payload, len, 0, 0, nullptr, 0);
	status = xcrush_test_decompress(xcrush, L1_COMPRESSED, payload, size, &pDst, &DstSize);
	if ((status < 0) || (DstSize != len))
	{
		printf("[%s] match ending at history end rejected: %d\n", __func__, status);
		goto fail;
	}
	for (size_t x = 0; x < len; x++)
	{
		if (pDst[x] != xcrush_test_history_byte(x))
		{
			printf("[%s] match output mismatch at %" PRIuz "\n", __func__, x);
			goto fail;
		}
	}

	/* Same, but one byte longer: must be rejected */
	if (!xcrush_test_prefill(xcrush, XCRUSH_TEST_HISTORY_SIZE - len, &status) || (status < 0))
		goto fail;
	size = xcrush_test_build_match(payload, len + 1, 0, 0, nullptr, 0);
	status = xcrush_test_decompress(xcrush, L1_COMPRESSED, payload, size, &pDst, &DstSize);
	if (status >= 0)
	{
		printf("[%s] match overflowing the history by one byte was accepted\n", __func__);
		goto fail;
	}

	rc = TRUE;
fail:
	xcrush_context_free(xcrush);
	return rc;
}

/* After a wrap, a match may reference source bytes that end at the end of the history buffer. */
static BOOL test_xcrush_match_source_at_history_end(void)
{
	BOOL rc = FALSE;
	int status = -1;
	const UINT16 len = 16;
	const UINT32 src = XCRUSH_TEST_HISTORY_SIZE - len;
	BYTE payload[16] = WINPR_C_ARRAY_INIT;
	const BYTE* pDst = nullptr;
	UINT32 DstSize = 0;
	XCRUSH_CONTEXT* xcrush = xcrush_context_new(FALSE);
	if (!xcrush)
		return FALSE;

	if (!xcrush_test_prefill(xcrush, XCRUSH_TEST_HISTORY_SIZE, &status) || (status < 0))
	{
		printf("[%s] filling the whole history buffer failed: %d\n", __func__, status);
		goto fail;
	}

	/* Wrap to the front and copy the last 'len' bytes of the previous history */
	size_t size = xcrush_test_build_match(payload, len, 0, src, nullptr, 0);
	status = xcrush_test_decompress(xcrush, L1_PACKET_AT_FRONT | L1_COMPRESSED, payload, size,
	                                &pDst, &DstSize);
	if ((status < 0) || (DstSize != len))
	{
		printf("[%s] match with source ending at history end rejected: %d\n", __func__, status);
		goto fail;
	}
	for (size_t x = 0; x < len; x++)
	{
		if (pDst[x] != xcrush_test_history_byte(src + x))
		{
			printf("[%s] match output mismatch at %" PRIuz "\n", __func__, x);
			goto fail;
		}
	}

	/* Source range one byte past the end must be rejected */
	size = xcrush_test_build_match(payload, len, 0, src + 1, nullptr, 0);
	status = xcrush_test_decompress(xcrush, L1_PACKET_AT_FRONT | L1_COMPRESSED, payload, size,
	                                &pDst, &DstSize);
	if (status >= 0)
	{
		printf("[%s] match source past history end was accepted\n", __func__);
		goto fail;
	}

	rc = TRUE;
fail:
	xcrush_context_free(xcrush);
	return rc;
}

/* Literals preceding a match that end exactly at the end of the history (-1009 path). */
static BOOL test_xcrush_match_literals_at_history_end(void)
{
	BOOL rc = FALSE;
	int status = -1;
	const UINT16 lit = 8;
	const BYTE literals[9] = { 'A', 'B', 'C', 'D', 'E', 'F', 'G', 'H', 'I' };
	BYTE payload[32] = WINPR_C_ARRAY_INIT;
	const BYTE* pDst = nullptr;
	UINT32 DstSize = 0;
	XCRUSH_CONTEXT* xcrush = xcrush_context_new(FALSE);
	if (!xcrush)
		return FALSE;

	if (!xcrush_test_prefill(xcrush, XCRUSH_TEST_HISTORY_SIZE - lit, &status) || (status < 0))
		goto fail;

	/* 'lit' literals fill the history up to the end, followed by an empty match */
	size_t size = xcrush_test_build_match(payload, 0, lit, 0, literals, lit);
	status = xcrush_test_decompress(xcrush, L1_COMPRESSED, payload, size, &pDst, &DstSize);
	if ((status < 0) || (DstSize != lit) || (memcmp(pDst, literals, lit) != 0))
	{
		printf("[%s] literals ending at history end rejected: %d\n", __func__, status);
		goto fail;
	}

	/* One literal more than fits must be rejected */
	if (!xcrush_test_prefill(xcrush, XCRUSH_TEST_HISTORY_SIZE - lit, &status) || (status < 0))
		goto fail;
	size = xcrush_test_build_match(payload, 0, lit + 1, 0, literals, lit + 1);
	status = xcrush_test_decompress(xcrush, L1_COMPRESSED, payload, size, &pDst, &DstSize);
	if (status >= 0)
	{
		printf("[%s] literals overflowing the history by one byte were accepted\n", __func__);
		goto fail;
	}

	rc = TRUE;
fail:
	xcrush_context_free(xcrush);
	return rc;
}

int TestFreeRDPCodecXCrush(int argc, char* argv[])
{
	int rc = 0;

	WINPR_UNUSED(argc);
	WINPR_UNUSED(argv);

	for (size_t x = 0; x < ARRAYSIZE(tests); x++)
	{
		const struct test_argument* arg = &tests[x];

		if (!test_run(arg->name, arg->src, arg->src_size, arg->expected, arg->expected_size))
			rc = -1;
	}

	if (!test_xcrush_literals_at_history_end())
		rc = -1;
	if (!test_xcrush_match_at_history_end())
		rc = -1;
	if (!test_xcrush_match_source_at_history_end())
		rc = -1;
	if (!test_xcrush_match_literals_at_history_end())
		rc = -1;

	return rc;
}
