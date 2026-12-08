/**
 * FreeRDP: A Remote Desktop Protocol Implementation
 * ZGFX (RDP8) Bulk Data Compression
 *
 * Copyright 2014 Marc-Andre Moreau <marcandre.moreau@gmail.com>
 * Copyright 2017 Armin Novak <armin.novak@thincast.com>
 * Copyright 2017 Thincast Technologies GmbH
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

#include <freerdp/config.h>

#include <winpr/assert.h>
#include <winpr/cast.h>
#include <winpr/crt.h>
#include <winpr/print.h>
#include <winpr/bitstream.h>

#include <freerdp/log.h>
#include <freerdp/codec/zgfx.h>

#define TAG FREERDP_TAG("codec")

/* Multipart streams may declare up to 4 GiB of output. Bound the memory a
 * single decompression operation may allocate before reassembly starts. */
#define ZGFX_DECOMPRESSED_SIZE_LIMIT (64ull * 1024ull * 1024ull)

/**
 * RDP8 Compressor Limits:
 *
 * Maximum number of uncompressed bytes in a single segment: 65535
 * Maximum match distance / minimum history size: 2500000 bytes.
 * Maximum number of segments: 65535
 * Maximum expansion of a segment (when compressed size exceeds uncompressed): 1000 bytes
 * Minimum match length: 3 bytes
 */

typedef struct
{
	UINT32 prefixLength;
	UINT32 prefixCode;
	UINT32 valueBits;
	UINT32 tokenType;
	UINT32 valueBase;
} ZGFX_TOKEN;

struct S_ZGFX_CONTEXT
{
	BOOL Compressor;

	const BYTE* pbInputCurrent;
	const BYTE* pbInputEnd;

	UINT32 bits;
	UINT32 cBitsRemaining;
	UINT32 BitsCurrent;
	UINT32 cBitsCurrent;

	BYTE OutputBuffer[65536];
	UINT32 OutputCount;

	BYTE HistoryBuffer[2500000];
	UINT32 HistoryIndex;
	UINT32 HistoryBufferSize;
	UINT32 HistoryFilled;
	UINT64 HistoryPosition;

	UINT64* MatchTable;
	UINT8* MatchTableCursor;
	UINT8 LiteralTokenLength[256];
	UINT16 LiteralTokenCode[256];
};

static const ZGFX_TOKEN ZGFX_TOKEN_TABLE[] = {
	// len code vbits type  vbase
	{ 1, 0, 8, 0, 0 },           // 0
	{ 5, 17, 5, 1, 0 },          // 10001
	{ 5, 18, 7, 1, 32 },         // 10010
	{ 5, 19, 9, 1, 160 },        // 10011
	{ 5, 20, 10, 1, 672 },       // 10100
	{ 5, 21, 12, 1, 1696 },      // 10101
	{ 5, 24, 0, 0, 0x00 },       // 11000
	{ 5, 25, 0, 0, 0x01 },       // 11001
	{ 6, 44, 14, 1, 5792 },      // 101100
	{ 6, 45, 15, 1, 22176 },     // 101101
	{ 6, 52, 0, 0, 0x02 },       // 110100
	{ 6, 53, 0, 0, 0x03 },       // 110101
	{ 6, 54, 0, 0, 0xFF },       // 110110
	{ 7, 92, 18, 1, 54944 },     // 1011100
	{ 7, 93, 20, 1, 317088 },    // 1011101
	{ 7, 110, 0, 0, 0x04 },      // 1101110
	{ 7, 111, 0, 0, 0x05 },      // 1101111
	{ 7, 112, 0, 0, 0x06 },      // 1110000
	{ 7, 113, 0, 0, 0x07 },      // 1110001
	{ 7, 114, 0, 0, 0x08 },      // 1110010
	{ 7, 115, 0, 0, 0x09 },      // 1110011
	{ 7, 116, 0, 0, 0x0A },      // 1110100
	{ 7, 117, 0, 0, 0x0B },      // 1110101
	{ 7, 118, 0, 0, 0x3A },      // 1110110
	{ 7, 119, 0, 0, 0x3B },      // 1110111
	{ 7, 120, 0, 0, 0x3C },      // 1111000
	{ 7, 121, 0, 0, 0x3D },      // 1111001
	{ 7, 122, 0, 0, 0x3E },      // 1111010
	{ 7, 123, 0, 0, 0x3F },      // 1111011
	{ 7, 124, 0, 0, 0x40 },      // 1111100
	{ 7, 125, 0, 0, 0x80 },      // 1111101
	{ 8, 188, 20, 1, 1365664 },  // 10111100
	{ 8, 189, 21, 1, 2414240 },  // 10111101
	{ 8, 252, 0, 0, 0x0C },      // 11111100
	{ 8, 253, 0, 0, 0x38 },      // 11111101
	{ 8, 254, 0, 0, 0x39 },      // 11111110
	{ 8, 255, 0, 0, 0x66 },      // 11111111
	{ 9, 380, 22, 1, 4511392 },  // 101111100
	{ 9, 381, 23, 1, 8705696 },  // 101111101
	{ 9, 382, 24, 1, 17094304 }, // 101111110
	WINPR_C_ARRAY_INIT
};

static inline BOOL zgfx_GetBits(ZGFX_CONTEXT* WINPR_RESTRICT zgfx, UINT32 nbits)
{
	if (!zgfx)
		return FALSE;

	while (zgfx->cBitsCurrent < nbits)
	{
		zgfx->BitsCurrent <<= 8;

		if (zgfx->pbInputCurrent < zgfx->pbInputEnd)
			zgfx->BitsCurrent += *(zgfx->pbInputCurrent)++;

		zgfx->cBitsCurrent += 8;
	}

	zgfx->cBitsRemaining -= nbits;
	zgfx->cBitsCurrent -= nbits;
	zgfx->bits = zgfx->BitsCurrent >> zgfx->cBitsCurrent;
	zgfx->BitsCurrent &= ((1u << zgfx->cBitsCurrent) - 1);
	return TRUE;
}

static inline void zgfx_history_buffer_filled(ZGFX_CONTEXT* WINPR_RESTRICT zgfx, size_t count)
{
	if (count >= zgfx->HistoryBufferSize - zgfx->HistoryFilled)
		zgfx->HistoryFilled = zgfx->HistoryBufferSize;
	else
		zgfx->HistoryFilled += (UINT32)count;
}

static inline void zgfx_history_buffer_ring_write(ZGFX_CONTEXT* WINPR_RESTRICT zgfx,
                                                  const BYTE* WINPR_RESTRICT src, size_t count)
{
	const size_t totalCount = count;

	if (count <= 0)
		return;

	zgfx_history_buffer_filled(zgfx, count);
	zgfx->HistoryPosition += totalCount;

	if (count > zgfx->HistoryBufferSize)
	{
		const size_t residue = count - zgfx->HistoryBufferSize;
		count = zgfx->HistoryBufferSize;
		src += residue;
		zgfx->HistoryIndex = (zgfx->HistoryIndex + residue) % zgfx->HistoryBufferSize;
	}

	if (zgfx->HistoryIndex + count <= zgfx->HistoryBufferSize)
	{
		CopyMemory(&(zgfx->HistoryBuffer[zgfx->HistoryIndex]), src, count);

		zgfx->HistoryIndex += WINPR_ASSERTING_INT_CAST(uint32_t, count);
		if (zgfx->HistoryIndex == zgfx->HistoryBufferSize)
			zgfx->HistoryIndex = 0;
	}
	else
	{
		const UINT32 front = zgfx->HistoryBufferSize - zgfx->HistoryIndex;
		CopyMemory(&(zgfx->HistoryBuffer[zgfx->HistoryIndex]), src, front);
		CopyMemory(zgfx->HistoryBuffer, &src[front], count - front);
		zgfx->HistoryIndex = (UINT32)(count - front);
	}
}

static inline void zgfx_history_buffer_ring_read(ZGFX_CONTEXT* WINPR_RESTRICT zgfx, int offset,
                                                 BYTE* WINPR_RESTRICT dst, UINT32 count)
{
	UINT32 front = 0;
	UINT32 index = 0;
	INT32 bytes = 0;
	UINT32 valid = 0;
	INT32 bytesLeft = 0;
	BYTE* dptr = dst;
	BYTE* origDst = dst;

	if ((count <= 0) || (count > INT32_MAX))
		return;

	bytesLeft = (INT32)count;
	index = (zgfx->HistoryIndex + zgfx->HistoryBufferSize -
	         WINPR_ASSERTING_INT_CAST(uint32_t, offset)) %
	        zgfx->HistoryBufferSize;
	bytes = MIN(bytesLeft, offset);

	if ((index + WINPR_ASSERTING_INT_CAST(uint32_t, bytes)) <= zgfx->HistoryBufferSize)
	{
		CopyMemory(dptr, &(zgfx->HistoryBuffer[index]), WINPR_ASSERTING_INT_CAST(size_t, bytes));
	}
	else
	{
		front = zgfx->HistoryBufferSize - index;
		CopyMemory(dptr, &(zgfx->HistoryBuffer[index]), front);
		CopyMemory(&dptr[front], zgfx->HistoryBuffer,
		           WINPR_ASSERTING_INT_CAST(uint32_t, bytes) - front);
	}

	if ((bytesLeft -= bytes) == 0)
		return;

	dptr += bytes;
	valid = WINPR_ASSERTING_INT_CAST(uint32_t, bytes);

	do
	{
		bytes = WINPR_ASSERTING_INT_CAST(int32_t, valid);

		if (bytes > bytesLeft)
			bytes = bytesLeft;

		CopyMemory(dptr, origDst, WINPR_ASSERTING_INT_CAST(size_t, bytes));
		dptr += bytes;
		valid <<= 1;
	} while ((bytesLeft -= bytes) > 0);
}

static inline BOOL zgfx_decompress_segment(ZGFX_CONTEXT* WINPR_RESTRICT zgfx,
                                           wStream* WINPR_RESTRICT stream, size_t segmentSize)
{
	BYTE c = 0;
	BYTE flags = 0;
	UINT32 extra = 0;
	int opIndex = 0;
	UINT32 haveBits = 0;
	UINT32 inPrefix = 0;
	UINT32 count = 0;
	UINT32 distance = 0;
	BYTE* pbSegment = nullptr;

	WINPR_ASSERT(zgfx);
	WINPR_ASSERT(stream);

	if (segmentSize < 2)
		return FALSE;

	const size_t cbSegment = segmentSize - 1;

	if (!Stream_CheckAndLogRequiredLength(TAG, stream, segmentSize) || (segmentSize > UINT32_MAX))
		return FALSE;

	Stream_Read_UINT8(stream, flags); /* header (1 byte) */
	zgfx->OutputCount = 0;
	pbSegment = Stream_Pointer(stream);
	if (!Stream_SafeSeek(stream, cbSegment))
		return FALSE;

	if (!(flags & PACKET_COMPRESSED))
	{
		zgfx_history_buffer_ring_write(zgfx, pbSegment, cbSegment);

		if (cbSegment > sizeof(zgfx->OutputBuffer))
			return FALSE;

		CopyMemory(zgfx->OutputBuffer, pbSegment, cbSegment);
		zgfx->OutputCount = (UINT32)cbSegment;
		return TRUE;
	}

	zgfx->pbInputCurrent = pbSegment;
	zgfx->pbInputEnd = &pbSegment[cbSegment - 1];
	/* NumberOfBitsToDecode = ((NumberOfBytesToDecode - 1) * 8) - ValueOfLastByte */
	const size_t bits = 8u * (cbSegment - 1u);
	if (bits > UINT32_MAX)
		return FALSE;
	if (bits < *zgfx->pbInputEnd)
		return FALSE;

	zgfx->cBitsRemaining = (UINT32)(bits - *zgfx->pbInputEnd);
	zgfx->cBitsCurrent = 0;
	zgfx->BitsCurrent = 0;

	while (zgfx->cBitsRemaining)
	{
		haveBits = 0;
		inPrefix = 0;

		for (opIndex = 0; ZGFX_TOKEN_TABLE[opIndex].prefixLength != 0; opIndex++)
		{
			while (haveBits < ZGFX_TOKEN_TABLE[opIndex].prefixLength)
			{
				zgfx_GetBits(zgfx, 1);
				inPrefix = (inPrefix << 1) + zgfx->bits;
				haveBits++;
			}

			if (inPrefix == ZGFX_TOKEN_TABLE[opIndex].prefixCode)
			{
				if (ZGFX_TOKEN_TABLE[opIndex].tokenType == 0)
				{
					/* Literal */
					zgfx_GetBits(zgfx, ZGFX_TOKEN_TABLE[opIndex].valueBits);
					c = (BYTE)(ZGFX_TOKEN_TABLE[opIndex].valueBase + zgfx->bits);
					zgfx->HistoryBuffer[zgfx->HistoryIndex] = c;
					zgfx_history_buffer_filled(zgfx, 1);

					if (++zgfx->HistoryIndex == zgfx->HistoryBufferSize)
						zgfx->HistoryIndex = 0;

					if (zgfx->OutputCount >= sizeof(zgfx->OutputBuffer))
						return FALSE;

					zgfx->OutputBuffer[zgfx->OutputCount++] = c;
				}
				else
				{
					zgfx_GetBits(zgfx, ZGFX_TOKEN_TABLE[opIndex].valueBits);
					distance = ZGFX_TOKEN_TABLE[opIndex].valueBase + zgfx->bits;

					if (distance != 0)
					{
						/* Match */
						zgfx_GetBits(zgfx, 1);

						if (zgfx->bits == 0)
						{
							count = 3;
						}
						else
						{
							count = 4;
							extra = 2;
							zgfx_GetBits(zgfx, 1);

							while (zgfx->bits == 1)
							{
								count *= 2;
								extra++;
								zgfx_GetBits(zgfx, 1);
							}

							zgfx_GetBits(zgfx, extra);
							count += zgfx->bits;
						}

						if (count > sizeof(zgfx->OutputBuffer) - zgfx->OutputCount)
							return FALSE;

						if (distance > zgfx->HistoryFilled)
						{
							WLog_ERR(TAG,
							         "match distance %" PRIu32 " beyond the %" PRIu32
							         " bytes of history",
							         distance, zgfx->HistoryFilled);
							return FALSE;
						}

						zgfx_history_buffer_ring_read(zgfx, WINPR_ASSERTING_INT_CAST(int, distance),
						                              &(zgfx->OutputBuffer[zgfx->OutputCount]),
						                              count);
						zgfx_history_buffer_ring_write(
						    zgfx, &(zgfx->OutputBuffer[zgfx->OutputCount]), count);
						zgfx->OutputCount += count;
					}
					else
					{
						/* Unencoded */
						zgfx_GetBits(zgfx, 15);
						count = zgfx->bits;
						zgfx->cBitsRemaining -= zgfx->cBitsCurrent;
						zgfx->cBitsCurrent = 0;
						zgfx->BitsCurrent = 0;

						if (count > sizeof(zgfx->OutputBuffer) - zgfx->OutputCount)
							return FALSE;
						else if (count > zgfx->cBitsRemaining / 8)
							return FALSE;
						else if (zgfx->pbInputCurrent + count > zgfx->pbInputEnd)
							return FALSE;

						CopyMemory(&(zgfx->OutputBuffer[zgfx->OutputCount]), zgfx->pbInputCurrent,
						           count);
						zgfx_history_buffer_ring_write(zgfx, zgfx->pbInputCurrent, count);
						zgfx->pbInputCurrent += count;
						zgfx->cBitsRemaining -= (8 * count);
						zgfx->OutputCount += count;
					}
				}

				break;
			}
		}
	}

	return TRUE;
}

static inline BOOL zgfx_append(ZGFX_CONTEXT* WINPR_RESTRICT zgfx,
                               BYTE** WINPR_RESTRICT ppConcatenated, size_t uncompressedSize,
                               size_t* WINPR_RESTRICT pUsed)
{
	WINPR_ASSERT(zgfx);
	WINPR_ASSERT(ppConcatenated);
	WINPR_ASSERT(pUsed);

	const size_t used = *pUsed;
	if (zgfx->OutputCount > UINT32_MAX - used)
		return FALSE;

	if (used + zgfx->OutputCount > uncompressedSize)
		return FALSE;

	BYTE* tmp = realloc(*ppConcatenated, used + zgfx->OutputCount + 64ull);
	if (!tmp)
		return FALSE;
	*ppConcatenated = tmp;
	CopyMemory(&tmp[used], zgfx->OutputBuffer, zgfx->OutputCount);
	*pUsed = used + zgfx->OutputCount;
	return TRUE;
}

int zgfx_decompress(ZGFX_CONTEXT* WINPR_RESTRICT zgfx, const BYTE* WINPR_RESTRICT pSrcData,
                    UINT32 SrcSize, BYTE** WINPR_RESTRICT ppDstData,
                    UINT32* WINPR_RESTRICT pDstSize, WINPR_ATTR_UNUSED UINT32 flags)
{
	int status = -1;
	BYTE descriptor = 0;
	wStream sbuffer = WINPR_C_ARRAY_INIT;
	size_t used = 0;
	BYTE* pConcatenated = nullptr;
	wStream* stream = Stream_StaticConstInit(&sbuffer, pSrcData, SrcSize);

	WINPR_ASSERT(zgfx);
	WINPR_ASSERT(stream);
	WINPR_ASSERT(ppDstData);
	WINPR_ASSERT(pDstSize);

	*ppDstData = nullptr;
	*pDstSize = 0;

	if (!Stream_CheckAndLogRequiredLength(TAG, stream, 1))
		goto fail;

	Stream_Read_UINT8(stream, descriptor); /* descriptor (1 byte) */

	if (descriptor == ZGFX_SEGMENTED_SINGLE)
	{
		if (!zgfx_decompress_segment(zgfx, stream, Stream_GetRemainingLength(stream)))
			goto fail;

		if (zgfx->OutputCount > 0)
		{
			if (!zgfx_append(zgfx, &pConcatenated, zgfx->OutputCount, &used))
				goto fail;
			if (used != zgfx->OutputCount)
				goto fail;
			*ppDstData = pConcatenated;
			*pDstSize = zgfx->OutputCount;
		}
	}
	else if (descriptor == ZGFX_SEGMENTED_MULTIPART)
	{
		UINT32 segmentSize = 0;
		UINT16 segmentNumber = 0;
		UINT16 segmentCount = 0;
		UINT32 uncompressedSize = 0;

		if (!Stream_CheckAndLogRequiredLength(TAG, stream, 6))
			goto fail;

		Stream_Read_UINT16(stream, segmentCount);     /* segmentCount (2 bytes) */
		Stream_Read_UINT32(stream, uncompressedSize); /* uncompressedSize (4 bytes) */

		if (uncompressedSize > ZGFX_DECOMPRESSED_SIZE_LIMIT)
		{
			WLog_ERR(TAG, "multipart uncompressed size %" PRIu32 " exceeds the 64 MiB limit",
			         uncompressedSize);
			goto fail;
		}

		for (segmentNumber = 0; segmentNumber < segmentCount; segmentNumber++)
		{
			if (!Stream_CheckAndLogRequiredLength(TAG, stream, sizeof(UINT32)))
				goto fail;

			Stream_Read_UINT32(stream, segmentSize); /* segmentSize (4 bytes) */

			if (!zgfx_decompress_segment(zgfx, stream, segmentSize))
				goto fail;

			if (!zgfx_append(zgfx, &pConcatenated, uncompressedSize, &used))
				goto fail;
		}

		if (used != uncompressedSize)
			goto fail;

		*ppDstData = pConcatenated;
		*pDstSize = uncompressedSize;
	}
	else
	{
		goto fail;
	}

	status = 1;
fail:
	if (status < 0)
		free(pConcatenated);
	return status;
}

#define ZGFX_MIN_MATCH_LENGTH 3u
#define ZGFX_MAX_MATCH_LENGTH 65535u
#define ZGFX_MATCH_HASH_BITS 15u
#define ZGFX_MATCH_TABLE_SIZE (1ull << ZGFX_MATCH_HASH_BITS)
#define ZGFX_MATCH_TABLE_DEPTH 4ull
#define ZGFX_MATCH_TABLE_SLOTS (ZGFX_MATCH_TABLE_SIZE * ZGFX_MATCH_TABLE_DEPTH)

typedef struct
{
	BYTE* data;
	size_t capacity;
	size_t size;
	UINT64 bitBuffer;
	UINT32 bitCount;
	BOOL error;
} ZGFX_BIT_WRITER;

static inline void zgfx_bit_writer_init(ZGFX_BIT_WRITER* WINPR_RESTRICT writer,
                                        BYTE* WINPR_RESTRICT data, size_t capacity)
{
	writer->data = data;
	writer->capacity = capacity;
	writer->size = 0;
	writer->bitBuffer = 0;
	writer->bitCount = 0;
	writer->error = FALSE;
}

static inline void zgfx_bit_writer_write(ZGFX_BIT_WRITER* WINPR_RESTRICT writer, UINT32 value,
                                         UINT32 nbits)
{
	UINT32 mask = 0;

	if (writer->error || (nbits == 0))
		return;

	if (nbits >= 32)
		mask = UINT32_MAX;
	else
		mask = (1u << nbits) - 1u;

	writer->bitBuffer = (writer->bitBuffer << nbits) | (value & mask);
	writer->bitCount += nbits;

	while (writer->bitCount >= 8)
	{
		const UINT32 shift = writer->bitCount - 8;

		if (writer->size >= writer->capacity)
		{
			writer->error = TRUE;
			return;
		}

		writer->data[writer->size++] = (BYTE)((writer->bitBuffer >> shift) & 0xFF);
		writer->bitCount -= 8;
		writer->bitBuffer &= (writer->bitCount != 0) ? ((1ull << writer->bitCount) - 1ull) : 0ull;
	}
}

static inline UINT32 zgfx_bit_writer_align(ZGFX_BIT_WRITER* WINPR_RESTRICT writer)
{
	const UINT32 padding = (8 - writer->bitCount) & 7;
	if (padding != 0)
		zgfx_bit_writer_write(writer, 0, padding);
	return padding;
}

static inline BOOL zgfx_bit_writer_write_bytes(ZGFX_BIT_WRITER* WINPR_RESTRICT writer,
                                               const BYTE* WINPR_RESTRICT data, UINT32 count)
{
	if ((writer->bitCount != 0) || (count > writer->capacity - writer->size))
	{
		writer->error = TRUE;
		return FALSE;
	}

	CopyMemory(&writer->data[writer->size], data, count);
	writer->size += count;
	return TRUE;
}

static inline BOOL zgfx_bit_writer_finish(ZGFX_BIT_WRITER* WINPR_RESTRICT writer,
                                          UINT32* WINPR_RESTRICT pSize)
{
	const UINT32 unusedBits = (writer->bitCount != 0) ? (8 - writer->bitCount) : 0;

	if (writer->error)
		return FALSE;

	if (writer->bitCount != 0)
	{
		if (writer->size >= writer->capacity)
		{
			writer->error = TRUE;
			return FALSE;
		}

		writer->data[writer->size++] = (BYTE)((writer->bitBuffer << unusedBits) & 0xFF);
		writer->bitBuffer = 0;
		writer->bitCount = 0;
	}

	if (writer->size >= writer->capacity)
	{
		writer->error = TRUE;
		return FALSE;
	}

	/* The last byte of a compressed segment is the count of unused bits in
	 * the preceding byte. The five reserved high bits are zero. */
	writer->data[writer->size++] = (BYTE)unusedBits;
	*pSize = WINPR_ASSERTING_INT_CAST(uint32_t, writer->size);
	return TRUE;
}

static inline UINT32 zgfx_floor_log2(UINT32 value)
{
	UINT32 result = 0;

	while (value >>= 1)
		result++;

	return result;
}

static inline UINT32 zgfx_match_length_cost(UINT32 length)
{
	if (length == 3)
		return 1;

	return 2 * zgfx_floor_log2(length);
}

static inline void zgfx_encode_match_length(ZGFX_BIT_WRITER* WINPR_RESTRICT writer, UINT32 length)
{
	if (length == 3)
	{
		zgfx_bit_writer_write(writer, 0, 1);
		return;
	}

	const UINT32 bits = zgfx_floor_log2(length);

	/* bits - 1 one-bits followed by a zero-bit, then a bits-wide value. */
	for (UINT32 i = 1; i < bits; i++)
		zgfx_bit_writer_write(writer, 1, 1);
	zgfx_bit_writer_write(writer, 0, 1);
	zgfx_bit_writer_write(writer, length - (1u << bits), bits);
}

static inline UINT32 zgfx_literal_cost(const ZGFX_CONTEXT* WINPR_RESTRICT zgfx, BYTE value)
{
	return zgfx->LiteralTokenLength[value];
}

static inline const ZGFX_TOKEN* zgfx_find_match_token(UINT32 distance)
{
	for (size_t i = 0; ZGFX_TOKEN_TABLE[i].prefixLength != 0; i++)
	{
		const ZGFX_TOKEN* token = &ZGFX_TOKEN_TABLE[i];
		const UINT64 maximum = (UINT64)token->valueBase + (1ull << token->valueBits) - 1ull;

		if ((token->tokenType == 1) && (distance >= token->valueBase) && (distance <= maximum))
			return token;
	}

	return nullptr;
}

static inline UINT32 zgfx_match_cost(UINT32 distance, UINT32 length)
{
	const ZGFX_TOKEN* token = zgfx_find_match_token(distance);

	if (!token)
		return UINT32_MAX;

	return token->prefixLength + token->valueBits + zgfx_match_length_cost(length);
}

static inline void zgfx_encode_literal(ZGFX_BIT_WRITER* WINPR_RESTRICT writer,
                                       const ZGFX_CONTEXT* WINPR_RESTRICT zgfx, BYTE value)
{
	const UINT32 length = zgfx->LiteralTokenLength[value];

	if (length < 9)
	{
		zgfx_bit_writer_write(writer, zgfx->LiteralTokenCode[value], length);
		return;
	}

	/* Generic literal: a zero bit followed by the literal byte. */
	zgfx_bit_writer_write(writer, ZGFX_TOKEN_TABLE[0].prefixCode, ZGFX_TOKEN_TABLE[0].prefixLength);
	zgfx_bit_writer_write(writer, value, 8);
}

static inline BOOL zgfx_encode_match(ZGFX_BIT_WRITER* WINPR_RESTRICT writer, UINT32 distance,
                                     UINT32 length)
{
	const ZGFX_TOKEN* token = zgfx_find_match_token(distance);

	if (!token || (distance < token->valueBase))
		return FALSE;

	zgfx_bit_writer_write(writer, token->prefixCode, token->prefixLength);
	zgfx_bit_writer_write(writer, distance - token->valueBase, token->valueBits);
	zgfx_encode_match_length(writer, length);
	return !writer->error;
}

static inline UINT32 zgfx_hash3(const BYTE* WINPR_RESTRICT value)
{
	UINT32 hash = ((UINT32)value[0] << 16) ^ ((UINT32)value[1] << 8) ^ value[2];
	hash *= 2654435761u;
	return hash >> (32 - ZGFX_MATCH_HASH_BITS);
}

static BOOL zgfx_match_table_ensure(ZGFX_CONTEXT* WINPR_RESTRICT zgfx)
{
	if (!zgfx->Compressor)
		return FALSE;

	if (!zgfx->MatchTable)
	{
		zgfx->MatchTable = (UINT64*)calloc(ZGFX_MATCH_TABLE_SLOTS, sizeof(UINT64));
		if (!zgfx->MatchTable)
			return FALSE;
	}

	if (!zgfx->MatchTableCursor)
	{
		zgfx->MatchTableCursor = (UINT8*)calloc(ZGFX_MATCH_TABLE_SIZE, sizeof(UINT8));
		if (!zgfx->MatchTableCursor)
			return FALSE;
	}

	return TRUE;
}

static void zgfx_match_insert(ZGFX_CONTEXT* WINPR_RESTRICT zgfx, UINT64 position,
                              const BYTE* WINPR_RESTRICT key)
{
	const UINT32 hash = zgfx_hash3(key);
	const size_t first = (size_t)hash * ZGFX_MATCH_TABLE_DEPTH;
	const UINT64 encoded = position + 1u;

	/* Positions are inserted in monotonically increasing order. Empty lanes are
	 * filled in order, and once all lanes are populated replacing the oldest
	 * entry is therefore exactly a round-robin sequence. Track that sequence
	 * instead of scanning all lanes on every inserted byte. */
	size_t selected = zgfx->MatchTableCursor[hash];
	zgfx->MatchTableCursor[hash] = (UINT8)((selected + 1) % ZGFX_MATCH_TABLE_DEPTH);

	/* Store the absolute position plus one so that zero can denote an empty
	 * slot. Keeping the full position avoids aliasing after long-lived sessions
	 * have compressed more than 4 GB. */
	zgfx->MatchTable[first + selected] = encoded;
}

static inline BYTE zgfx_compressor_byte_at(ZGFX_CONTEXT* WINPR_RESTRICT zgfx,
                                           const BYTE* WINPR_RESTRICT pSrcData, UINT64 base,
                                           UINT64 position)
{
	if (position >= base)
		return pSrcData[position - base];

	const UINT32 back = WINPR_ASSERTING_INT_CAST(uint32_t, base - position);
	const UINT32 index =
	    (zgfx->HistoryIndex + zgfx->HistoryBufferSize - back) % zgfx->HistoryBufferSize;
	return zgfx->HistoryBuffer[index];
}

static inline UINT32 zgfx_common_prefix_length(const BYTE* WINPR_RESTRICT a,
                                               const BYTE* WINPR_RESTRICT b, UINT32 maximumLength)
{
	size_t length = 0;

	while (length + sizeof(UINT64) <= maximumLength)
	{
		UINT64 av = 0;
		UINT64 bv = 0;
		CopyMemory(&av, &a[length], sizeof(av));
		CopyMemory(&bv, &b[length], sizeof(bv));
		if (av != bv)
			break;
		length += sizeof(UINT64);
	}

	while ((length < maximumLength) && (a[length] == b[length]))
		length++;

	return WINPR_ASSERTING_INT_CAST(UINT32, length);
}

static BOOL zgfx_find_match(ZGFX_CONTEXT* WINPR_RESTRICT zgfx, const BYTE* WINPR_RESTRICT pSrcData,
                            UINT32 SrcSize, UINT32 position, UINT64 base,
                            UINT32* WINPR_RESTRICT pDistance, UINT32* WINPR_RESTRICT pLength)
{
	UINT32 bestLength = 0;
	UINT32 bestDistance = 0;

	if ((position + ZGFX_MIN_MATCH_LENGTH > SrcSize) || !zgfx->MatchTable)
		return FALSE;

	const UINT64 current = base + position;
	const UINT32 hash = zgfx_hash3(&pSrcData[position]);
	const size_t first = (size_t)hash * ZGFX_MATCH_TABLE_DEPTH;
	UINT64 oldest = (base >= zgfx->HistoryFilled) ? (base - zgfx->HistoryFilled) : 0;

	if (current > zgfx->HistoryBufferSize)
	{
		const UINT64 windowStart = current - zgfx->HistoryBufferSize;
		if (windowStart > oldest)
			oldest = windowStart;
	}

	for (size_t i = 0; i < ZGFX_MATCH_TABLE_DEPTH; i++)
	{
		const UINT64 stored = zgfx->MatchTable[first + i];

		if ((stored == 0) || (stored - 1u >= current))
			continue;

		const UINT64 distance64 = current - (stored - 1u);
		if (distance64 > zgfx->HistoryBufferSize)
			continue;

		const UINT32 distance32 = WINPR_ASSERTING_INT_CAST(uint32_t, distance64);
		const UINT64 candidate = current - distance32;
		if (candidate < oldest)
			continue;

		const UINT32 maximumLength =
		    MIN(SrcSize - position, WINPR_ASSERTING_INT_CAST(uint32_t, ZGFX_MAX_MATCH_LENGTH));
		UINT32 length = 0;

		if (candidate >= base)
		{
			length = zgfx_common_prefix_length(&pSrcData[candidate - base], &pSrcData[position],
			                                   maximumLength);
		}
		else
		{
			while ((length < maximumLength) &&
			       (zgfx_compressor_byte_at(zgfx, pSrcData, base, candidate + length) ==
			        pSrcData[position + length]))
			{
				length++;
			}
		}

		if ((length >= ZGFX_MIN_MATCH_LENGTH) && (length > bestLength))
		{
			bestLength = length;
			bestDistance = distance32;
			if (bestLength == maximumLength)
				break;
		}
	}

	if (bestLength == 0)
		return FALSE;

	*pDistance = bestDistance;
	*pLength = bestLength;
	return TRUE;
}

static BOOL zgfx_match_is_worthwhile(const ZGFX_CONTEXT* WINPR_RESTRICT zgfx, UINT32 distance,
                                     UINT32 length, const BYTE* WINPR_RESTRICT pSrcData,
                                     UINT32 position)
{
	const UINT32 matchCost = zgfx_match_cost(distance, length);
	UINT32 literalCost = 0;

	if (matchCost == UINT32_MAX)
		return FALSE;

	for (UINT32 i = 0; i < length; i++)
	{
		literalCost += zgfx_literal_cost(zgfx, pSrcData[position + i]);
		if (literalCost > matchCost)
			return TRUE;
	}

	return FALSE;
}

static BOOL zgfx_flush_literal_run(ZGFX_BIT_WRITER* WINPR_RESTRICT writer,
                                   const ZGFX_CONTEXT* WINPR_RESTRICT zgfx,
                                   const BYTE* WINPR_RESTRICT pSrcData, UINT32 position,
                                   UINT32 length)
{
	UINT32 offset = 0;

	while (offset < length)
	{
		const UINT32 count = MIN(length - offset, 32767u);
		UINT32 literalCost = 0;

		for (UINT32 i = 0; i < count; i++)
			literalCost += zgfx_literal_cost(zgfx, pSrcData[position + offset + i]);

		/* A distance token with value zero introduces a byte-aligned unencoded
		 * byte run: 10001 00000, a 15-bit count, zero padding to the next byte
		 * boundary, then the literal bytes themselves. Use it only when the
		 * run representation is smaller than Huffman-encoding the literals. */
		const UINT32 controlCost = 5 + 5 + 15;
		const UINT32 padding = (8 - ((writer->bitCount + controlCost) & 7)) & 7;
		const UINT32 unencodedCost = controlCost + padding + 8 * count;

		if (unencodedCost < literalCost)
		{
			zgfx_bit_writer_write(writer, 17, 5); /* distance prefix 10001 */
			zgfx_bit_writer_write(writer, 0, 5);  /* distance value zero */
			zgfx_bit_writer_write(writer, count, 15);
			zgfx_bit_writer_align(writer);
			if (!zgfx_bit_writer_write_bytes(writer, &pSrcData[position + offset], count))
				return FALSE;
		}
		else
		{
			for (UINT32 i = 0; i < count; i++)
			{
				zgfx_encode_literal(writer, zgfx, pSrcData[position + offset + i]);
				if (writer->error)
					return FALSE;
			}
		}

		offset += count;
	}

	return !writer->error;
}

static inline UINT32 zgfx_literal_run_stride(UINT32 literalRun)
{
	/* High entropy data rarely yields matches. Keep probing it, but at a
	 * reduced rate after a substantial literal run. This bounds the worst-case
	 * cost of already-compressed payloads without affecting the bitstream
	 * format; skipped positions are simply encoded as literals. */
	if (literalRun < 256)
		return 1;
	if (literalRun < 1024)
		return 4;
	return 64;
}

static BOOL zgfx_compress_encode_segment(ZGFX_CONTEXT* WINPR_RESTRICT zgfx,
                                         const BYTE* WINPR_RESTRICT pSrcData, UINT32 SrcSize,
                                         BYTE** WINPR_RESTRICT ppCompressed,
                                         UINT32* WINPR_RESTRICT pCompressedSize)
{
	ZGFX_BIT_WRITER writer = WINPR_C_ARRAY_INIT;
	const UINT64 base = zgfx->HistoryPosition;
	const size_t capacity = (size_t)SrcSize + SrcSize / 8 + 16;
	BYTE* compressed = nullptr;
	size_t indexed = 0;
	UINT32 position = 0;
	UINT32 literalRun = 0;
	UINT32 literalStart = 0;
	UINT32 literalLength = 0;

	*ppCompressed = nullptr;
	*pCompressedSize = 0;

	if (!zgfx_match_table_ensure(zgfx))
		return FALSE;

	compressed = (BYTE*)malloc(capacity);
	if (!compressed)
		return FALSE;

	zgfx_bit_writer_init(&writer, compressed, capacity);

	while (position < SrcSize)
	{
		UINT32 distance = 0;
		UINT32 length = 0;
		const UINT32 stride = zgfx_literal_run_stride(literalRun);
		const BOOL probe = (position & (stride - 1)) == 0;

		while (indexed < position)
		{
			if (((indexed & (stride - 1)) == 0) && (indexed + ZGFX_MIN_MATCH_LENGTH <= SrcSize))
				zgfx_match_insert(zgfx, base + indexed, &pSrcData[indexed]);
			indexed++;
		}

		if (probe && zgfx_find_match(zgfx, pSrcData, SrcSize, position, base, &distance, &length) &&
		    zgfx_match_is_worthwhile(zgfx, distance, length, pSrcData, position))
		{
			if (!zgfx_flush_literal_run(&writer, zgfx, pSrcData, literalStart, literalLength))
				goto fail;
			literalLength = 0;

			if (!zgfx_encode_match(&writer, distance, length))
				goto fail;
			position += length;
			literalRun = 0;
		}
		else
		{
			if (literalLength == 0)
				literalStart = position;
			literalLength++;
			position++;
			literalRun++;
		}
	}

	if (!zgfx_flush_literal_run(&writer, zgfx, pSrcData, literalStart, literalLength))
		goto fail;

	/* Keep positions near the end of this segment available to later segments. */
	while (indexed + ZGFX_MIN_MATCH_LENGTH <= SrcSize)
	{
		zgfx_match_insert(zgfx, base + indexed, &pSrcData[indexed]);
		indexed++;
	}

	if (!zgfx_bit_writer_finish(&writer, pCompressedSize))
		goto fail;

	*ppCompressed = compressed;
	return TRUE;

fail:
	free(compressed);
	return FALSE;
}

static BOOL zgfx_compress_segment(ZGFX_CONTEXT* WINPR_RESTRICT zgfx, wStream* WINPR_RESTRICT s,
                                  const BYTE* WINPR_RESTRICT pSrcData, UINT32 SrcSize,
                                  UINT32* WINPR_RESTRICT pFlags)
{
	BYTE* compressed = nullptr;
	UINT32 compressedSize = 0;
	BOOL useCompressed = FALSE;
	UINT32 flags = ZGFX_PACKET_COMPR_TYPE_RDP8;

	if (zgfx_compress_encode_segment(zgfx, pSrcData, SrcSize, &compressed, &compressedSize))
		useCompressed = (compressedSize < SrcSize);

	/* An empty input cannot be represented by a zero-length uncompressed
	 * payload: the compressed representation carries just the bit-count byte. */
	if ((SrcSize == 0) && compressed)
		useCompressed = TRUE;

	if (!useCompressed)
		free(compressed);
	else
		flags |= PACKET_COMPRESSED;

	if (!Stream_EnsureRemainingCapacity(s, (useCompressed ? compressedSize : SrcSize) + 1ull))
	{
		WLog_ERR(TAG, "Stream_EnsureRemainingCapacity failed!");
		if (useCompressed)
			free(compressed);
		return FALSE;
	}

	(*pFlags) |= flags;
	Stream_Write_UINT8(s, WINPR_ASSERTING_INT_CAST(uint8_t, flags)); /* header (1 byte) */

	if (useCompressed)
	{
		Stream_Write(s, compressed, compressedSize);
		free(compressed);
	}
	else
	{
		Stream_Write(s, pSrcData, SrcSize);
	}

	/* Every byte visible to the receiver is part of the compression history,
	 * regardless of whether this segment was sent compressed or raw. */
	zgfx_history_buffer_ring_write(zgfx, pSrcData, SrcSize);
	return TRUE;
}

int zgfx_compress_to_stream(ZGFX_CONTEXT* WINPR_RESTRICT zgfx, wStream* WINPR_RESTRICT sDst,
                            const BYTE* WINPR_RESTRICT pUncompressed, UINT32 uncompressedSize,
                            UINT32* WINPR_RESTRICT pFlags)
{
	int fragment = 0;
	UINT16 maxLength = 0;
	UINT32 totalLength = 0;
	size_t posSegmentCount = 0;
	const BYTE* pSrcData = nullptr;
	int status = 0;
	maxLength = ZGFX_SEGMENTED_MAXSIZE;
	totalLength = uncompressedSize;
	pSrcData = pUncompressed;

	for (; (totalLength > 0) || (fragment == 0); fragment++)
	{
		size_t posDstSize = 0;
		size_t posDataStart = 0;

		const UINT32 SrcSize = (totalLength > maxLength) ? maxLength : totalLength;
		posDstSize = 0;
		totalLength -= SrcSize;

		/* Ensure we have enough space for headers */
		if (!Stream_EnsureRemainingCapacity(sDst, 12))
		{
			WLog_ERR(TAG, "Stream_EnsureRemainingCapacity failed!");
			return -1;
		}

		if (fragment == 0)
		{
			/* First fragment */
			/* descriptor (1 byte) */
			Stream_Write_UINT8(sDst, (totalLength == 0) ? ZGFX_SEGMENTED_SINGLE
			                                            : ZGFX_SEGMENTED_MULTIPART);

			if (totalLength > 0)
			{
				posSegmentCount = Stream_GetPosition(sDst); /* segmentCount (2 bytes) */
				Stream_Seek(sDst, 2);
				Stream_Write_UINT32(sDst, uncompressedSize); /* uncompressedSize (4 bytes) */
			}
		}

		if (fragment > 0 || totalLength > 0)
		{
			/* Multipart */
			posDstSize = Stream_GetPosition(sDst); /* size (4 bytes) */
			Stream_Seek(sDst, 4);
		}

		posDataStart = Stream_GetPosition(sDst);

		if (!zgfx_compress_segment(zgfx, sDst, pSrcData, SrcSize, pFlags))
			return -1;

		if (posDstSize)
		{
			/* Fill segment data size */
			const size_t DstSize = Stream_GetPosition(sDst) - posDataStart;
			if (DstSize > UINT32_MAX)
				return -1;
			if (!Stream_SetPosition(sDst, posDstSize))
				return -1;
			Stream_Write_UINT32(sDst, (UINT32)DstSize);
			if (!Stream_SetPosition(sDst, posDataStart + DstSize))
				return -1;
		}

		pSrcData += SrcSize;
	}

	Stream_SealLength(sDst);

	/* fill back segmentCount */
	if (posSegmentCount)
	{
		if (!Stream_SetPosition(sDst, posSegmentCount))
			return -1;
		Stream_Write_UINT16(sDst, WINPR_ASSERTING_INT_CAST(uint16_t, fragment));
		if (!Stream_SetPosition(sDst, Stream_Length(sDst)))
			return -1;
	}

	return status;
}

int zgfx_compress(ZGFX_CONTEXT* WINPR_RESTRICT zgfx, const BYTE* WINPR_RESTRICT pSrcData,
                  UINT32 SrcSize, BYTE** WINPR_RESTRICT ppDstData, UINT32* WINPR_RESTRICT pDstSize,
                  UINT32* WINPR_RESTRICT pFlags)
{
	int status = 0;
	/* Stream_New rejects a zero sized allocation, but an empty input is valid. */
	wStream* s = Stream_New(nullptr, (SrcSize > 0) ? SrcSize : 1);
	if (!s)
		return -1;
	status = zgfx_compress_to_stream(zgfx, s, pSrcData, SrcSize, pFlags);
	const size_t pos = Stream_GetPosition(s);
	if (pos > UINT32_MAX)
		status = -1;
	else
	{
		(*ppDstData) = Stream_Buffer(s);
		(*pDstSize) = (UINT32)pos;
	}
	Stream_Free(s, FALSE);
	return status;
}

void zgfx_context_reset(ZGFX_CONTEXT* WINPR_RESTRICT zgfx, WINPR_ATTR_UNUSED BOOL flush)
{
	zgfx->HistoryIndex = 0;
	zgfx->HistoryFilled = 0;
	zgfx->HistoryPosition = 0;

	if (zgfx->MatchTable)
		ZeroMemory(zgfx->MatchTable, ZGFX_MATCH_TABLE_SLOTS * sizeof(UINT64));
	if (zgfx->MatchTableCursor)
		ZeroMemory(zgfx->MatchTableCursor, ZGFX_MATCH_TABLE_SIZE * sizeof(UINT8));
}

ZGFX_CONTEXT* zgfx_context_new(BOOL Compressor)
{
	ZGFX_CONTEXT* zgfx = nullptr;
	zgfx = (ZGFX_CONTEXT*)calloc(1, sizeof(ZGFX_CONTEXT));

	if (zgfx)
	{
		zgfx->Compressor = Compressor;
		zgfx->HistoryBufferSize = sizeof(zgfx->HistoryBuffer);

		for (size_t i = 0; i < 256; i++)
		{
			/* Generic literal encoding costs one prefix bit plus eight value bits. */
			zgfx->LiteralTokenLength[i] = 9;
			zgfx->LiteralTokenCode[i] = 0;
		}

		for (size_t i = 0; ZGFX_TOKEN_TABLE[i].prefixLength != 0; i++)
		{
			const ZGFX_TOKEN* token = &ZGFX_TOKEN_TABLE[i];
			if ((token->tokenType == 0) && (token->valueBits == 0))
			{
				zgfx->LiteralTokenLength[token->valueBase] =
				    WINPR_ASSERTING_INT_CAST(uint8_t, token->prefixLength);
				zgfx->LiteralTokenCode[token->valueBase] =
				    WINPR_ASSERTING_INT_CAST(uint16_t, token->prefixCode);
			}
		}

		zgfx_context_reset(zgfx, FALSE);
	}

	return zgfx;
}

void zgfx_context_free(ZGFX_CONTEXT* zgfx)
{
	if (zgfx)
	{
		free(zgfx->MatchTable);
		free(zgfx->MatchTableCursor);
	}
	free(zgfx);
}
