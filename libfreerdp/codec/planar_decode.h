/**
 * FreeRDP: A Remote Desktop Protocol Implementation
 * RDP6 Planar Codec: decoding of whole planes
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

#ifndef FREERDP_LIB_CODEC_PLANAR_DECODE_H
#define FREERDP_LIB_CODEC_PLANAR_DECODE_H

#include <stddef.h>

#include <winpr/crt.h>
#include <winpr/platform.h>
#include <winpr/wtypes.h>

#include "planar_delta.h"

/* What a context decodes planes with, chosen when it is created: the plain C functions below, or
 * others for the instructions that the CPU has */
typedef struct
{
	/* Turn the deltas of a plane into values, in place. The first scanline has values already, the
	 * others hold the difference to the one above. */
	void (*deltaDecode)(BYTE* plane, size_t width, size_t height);

	/* Write 4 bytes per pixel, one from each plane. Without the fourth plane that byte is 0xFF.
	 * The step from one scanline to the next is negative for a bitmap that is bottom up. */
	void (*interleave)(BYTE* WINPR_RESTRICT dst, ptrdiff_t step, const BYTE* const planes[4],
	                   size_t width, size_t height);
} PLANAR_DECODE_FUNCTIONS;

/* The deltas of one scanline from x on */
static inline void planar_delta_decode_row_scalar(BYTE* WINPR_RESTRICT row,
                                                  const BYTE* WINPR_RESTRICT above, size_t x,
                                                  size_t width)
{
	for (; x < width; x++)
		row[x] = freerdp_bitmap_planar_delta_decode_value(row[x], above[x]);
}

/* The same as freerdp_bitmap_planar_delta_decode_value, for eight bytes in one register. The
 * highest bit of each is added on its own, not to carry into the next byte. */
static inline UINT64 planar_delta_decode_value8(UINT64 delta, UINT64 previous)
{
	const UINT64 high = 0x8080808080808080ull;
	const UINT64 odd = delta & 0x0101010101010101ull;
	const UINT64 value = ((delta >> 1) & ~high) ^ ((odd << 8) - odd);
	return ((value & ~high) + (previous & ~high)) ^ ((value ^ previous) & high);
}

static inline void planar_delta_decode_scalar(BYTE* plane, size_t width, size_t height)
{
	for (size_t y = 1; y < height; y++)
	{
		const BYTE* WINPR_RESTRICT above = &plane[(y - 1) * width];
		BYTE* WINPR_RESTRICT row = &plane[y * width];
		size_t x = 0;

		for (; width - x >= sizeof(UINT64); x += sizeof(UINT64))
		{
			UINT64 value = 0;
			UINT64 previous = 0;
			memcpy(&value, &row[x], sizeof(value));
			memcpy(&previous, &above[x], sizeof(previous));
			value = planar_delta_decode_value8(value, previous);
			memcpy(&row[x], &value, sizeof(value));
		}

		planar_delta_decode_row_scalar(row, above, x, width);
	}
}

/* Four bytes in the order they have in memory. Written as one value, which compilers turn into
 * vectors where they don't for four bytes with a constant among them. */
static inline UINT32 planar_opaque_pixel(BYTE first, BYTE second, BYTE third)
{
#if defined(__BIG_ENDIAN__) || (defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__)
	return ((UINT32)first << 24) | ((UINT32)second << 16) | ((UINT32)third << 8) | 0xFF;
#else
	return first | ((UINT32)second << 8) | ((UINT32)third << 16) | 0xFF000000u;
#endif
}

/* The pixels of one scanline from x on */
static inline void planar_interleave_row_scalar(BYTE* WINPR_RESTRICT dst,
                                                const BYTE* const planes[4], size_t offset,
                                                size_t x, size_t width)
{
	const BYTE* WINPR_RESTRICT first = &planes[0][offset];
	const BYTE* WINPR_RESTRICT second = &planes[1][offset];
	const BYTE* WINPR_RESTRICT third = &planes[2][offset];
	const BYTE* WINPR_RESTRICT fourth = planes[3] ? &planes[3][offset] : nullptr;

	if (fourth)
	{
		for (; x < width; x++)
		{
			dst[4 * x + 0] = first[x];
			dst[4 * x + 1] = second[x];
			dst[4 * x + 2] = third[x];
			dst[4 * x + 3] = fourth[x];
		}
	}
	else
	{
		for (; x < width; x++)
		{
			const UINT32 pixel = planar_opaque_pixel(first[x], second[x], third[x]);
			memcpy(&dst[4 * x], &pixel, sizeof(pixel));
		}
	}
}

static inline void planar_interleave_scalar(BYTE* WINPR_RESTRICT dst, ptrdiff_t step,
                                            const BYTE* const planes[4], size_t width,
                                            size_t height)
{
	for (size_t y = 0; y < height; y++)
	{
		planar_interleave_row_scalar(dst, planes, y * width, 0, width);
		dst += step;
	}
}

#endif /* FREERDP_LIB_CODEC_PLANAR_DECODE_H */
