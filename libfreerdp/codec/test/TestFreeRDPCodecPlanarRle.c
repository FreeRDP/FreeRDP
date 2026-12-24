#include <winpr/crt.h>
#include <winpr/wlog.h>
#include <freerdp/codec/planar.h>
#include <freerdp/codec/color.h>
#include <freerdp/log.h>

#if defined(BUILD_TESTING_INTERNAL)
#include "../planar_decode.h"
#include "../sse/planar_sse2.h"
#include "../neon/planar_neon.h"
#endif

/* Random streams for the planar decoder, and their pixels worked out byte by byte. Whatever the
 * lengths of the segments, the width of the plane and the end of the stream, the decoder must read
 * the same pixels. It must refuse a broken stream before it writes anything. */

#define MAX_WIDTH 80
#define MAX_HEIGHT 6
#define MAX_PIXELS ((size_t)MAX_WIDTH * MAX_HEIGHT)
#define MAX_STREAM (1 + 8 * (MAX_PIXELS + 1))
#define UNTOUCHED_BYTE 0xCD
#define NO_ROW UINT32_MAX

/* The planes of a bitmap in the order a stream has them: alpha, red or luma, green or orange
 * chroma, blue or green chroma */
typedef struct
{
	BYTE pixels[4][MAX_PIXELS + 1];
	BYTE stream[MAX_STREAM];
	size_t size;
} TEST_BITMAP;

static UINT32 next_random(UINT32* state, UINT32 limit)
{
	*state = *state * 1664525u + 1013904223u;
	return (*state >> 8) % limit;
}

static BOOL next_random_bool(UINT32* state)
{
	return next_random(state, 2) != 0;
}

/* Appends a plane of random segments to the stream. The last segment of broken_row, if there is
 * such a row, is one pixel too long. */
static void add_rle_plane(TEST_BITMAP* bitmap, size_t plane, UINT32* state, UINT32 width,
                          UINT32 height, UINT32 broken_row)
{
	for (UINT32 y = 0; y < height; y++)
	{
		BYTE* line = &bitmap->pixels[plane][1ull * y * width];
		const UINT32 end = (y == broken_row) ? width + 1 : width;
		BYTE value = 0;

		for (UINT32 x = 0; x < end;)
		{
			const UINT32 left = end - x;
			UINT32 raw = next_random(state, 16);
			UINT32 run = next_random(state, 48);

			if (run >= 16)
				raw = 0;
			raw = MIN(raw, left);
			run = MIN(run, left - raw);
			if ((run == 1) || (run == 2))
				run = 0; /* those two stand for a long run */
			if ((y == broken_row) && (x + raw + run == width))
				continue; /* nor may a segment end where the row should */

			if (run >= 32)
				bitmap->stream[bitmap->size++] = (BYTE)(((run - 32) << 4) | 2);
			else if (run >= 16)
				bitmap->stream[bitmap->size++] = (BYTE)(((run - 16) << 4) | 1);
			else
				bitmap->stream[bitmap->size++] = (BYTE)((raw << 4) | run);

			for (UINT32 i = 0; i < raw + run; i++, x++)
			{
				if (i < raw)
				{
					const BYTE byte = (BYTE)next_random(state, 256);
					bitmap->stream[bitmap->size++] = byte;
					if (y == 0)
						value = byte;
					else if (byte & 1)
						value = (BYTE)(-(byte >> 1) - 1);
					else
						value = byte >> 1;
				}
				line[x] = (y == 0) ? value : (BYTE)(line[(INT64)x - width] + value);
			}
		}
	}
}

static void add_raw_plane(TEST_BITMAP* bitmap, size_t plane, UINT32* state, UINT32 width,
                          UINT32 height)
{
	for (UINT32 i = 0; i < width * height; i++)
	{
		const BYTE byte = (BYTE)next_random(state, 256);
		bitmap->pixels[plane][i] = byte;
		bitmap->stream[bitmap->size++] = byte;
	}
}

static BOOL decode(BITMAP_PLANAR_CONTEXT* planar, const BYTE* stream, size_t size, UINT32 width,
                   UINT32 height, UINT32 format, BOOL flip, BYTE* output)
{
	/* A copy of the exact size, for a sanitizer to see a read past the end */
	BYTE* exact = malloc(size);
	if (!exact)
		return FALSE;
	memcpy(exact, stream, size);
	memset(output, UNTOUCHED_BYTE, 4ull * MAX_PIXELS);
	const BOOL rc =
	    freerdp_bitmap_decompress_planar(planar, exact, (UINT32)size, width, height, output, format,
	                                     width * 4, 0, 0, width, height, flip);
	free(exact);
	return rc;
}

static BOOL is_refused(BITMAP_PLANAR_CONTEXT* planar, const BYTE* stream, size_t size, UINT32 width,
                       UINT32 height, UINT32 format)
{
	static BYTE output[4 * MAX_PIXELS];

	if (decode(planar, stream, size, width, height, format, FALSE, output))
		return FALSE;
	for (size_t i = 0; i < sizeof(output); i++)
	{
		if (output[i] != UNTOUCHED_BYTE)
			return FALSE;
	}
	return TRUE;
}

static BOOL test_rgb(BITMAP_PLANAR_CONTEXT* planar, UINT32* state)
{
	static TEST_BITMAP bitmap;
	static BYTE output[4 * MAX_PIXELS];

	const UINT32 width = 1 + next_random(state, MAX_WIDTH);
	const UINT32 height = 1 + next_random(state, MAX_HEIGHT);
	const BOOL rle = next_random(state, 4) != 0;
	const BOOL alpha = next_random_bool(state);
	const BOOL bgr = next_random_bool(state);
	const BOOL flip = next_random_bool(state);
	const UINT32 format = next_random_bool(state) ? PIXEL_FORMAT_BGRA32 : PIXEL_FORMAT_BGRX32;

	/* Red and blue are swapped in a bitmap with an alpha plane, but not if it is RLE encoded */
	const BOOL swapped = bgr && alpha && !rle;
	const size_t order[4] = { 3, swapped ? 0 : 2, 1, swapped ? 2 : 0 };

	bitmap.size = 0;
	bitmap.stream[bitmap.size++] =
	    (BYTE)((rle ? PLANAR_FORMAT_HEADER_RLE : 0) | (alpha ? 0 : PLANAR_FORMAT_HEADER_NA));
	for (size_t i = alpha ? 0 : 1; i < 4; i++)
	{
		if (rle)
			add_rle_plane(&bitmap, i, state, width, height, NO_ROW);
		else
			add_raw_plane(&bitmap, i, state, width, height);
	}
	if (!alpha || (format == PIXEL_FORMAT_BGRX32))
		memset(bitmap.pixels[0], 0xFF, sizeof(bitmap.pixels[0]));

	freerdp_planar_switch_bgr(planar, bgr);
	if (!decode(planar, bitmap.stream, bitmap.size, width, height, format, flip, output))
	{
		(void)fprintf(stderr, "a valid %" PRIu32 "x%" PRIu32 " stream was refused\n", width,
		              height);
		return FALSE;
	}

	/* The byte that isn't used, of a pixel that is swapped, has no value to rely on */
	for (size_t i = (swapped && (format == PIXEL_FORMAT_BGRX32)) ? 1 : 0; i < 4; i++)
	{
		for (UINT32 y = 0; y < height; y++)
		{
			const BYTE* line = &output[4ull * width * (flip ? height - 1 - y : y)];
			for (UINT32 x = 0; x < width; x++)
			{
				if (line[4ull * x + order[i]] != bitmap.pixels[i][1ull * y * width + x])
				{
					(void)fprintf(stderr,
					              "%" PRIu32 "x%" PRIu32 ": plane %" PRIuz " differs at %" PRIu32
					              ",%" PRIu32 "\n",
					              width, height, i, x, y);
					return FALSE;
				}
			}
		}
	}

	const size_t cut = 1 + next_random(state, (UINT32)bitmap.size - 1);
	if (!is_refused(planar, bitmap.stream, cut, width, height, format))
	{
		(void)fprintf(stderr, "a stream cut to %" PRIuz " of %" PRIuz " bytes was decoded\n", cut,
		              bitmap.size);
		return FALSE;
	}
	return TRUE;
}

/* A segment past the end of its row, in any row of any plane */
static BOOL test_too_wide(BITMAP_PLANAR_CONTEXT* planar, UINT32* state)
{
	static TEST_BITMAP bitmap;

	const UINT32 width = 1 + next_random(state, MAX_WIDTH);
	const UINT32 height = 1 + next_random(state, MAX_HEIGHT);
	const UINT32 row = next_random(state, height);
	const size_t broken = next_random(state, 4);

	bitmap.size = 0;
	bitmap.stream[bitmap.size++] = PLANAR_FORMAT_HEADER_RLE;
	for (size_t i = 0; i < 4; i++)
		add_rle_plane(&bitmap, i, state, width, height, (i == broken) ? row : NO_ROW);

	if (!is_refused(planar, bitmap.stream, bitmap.size, width, height, PIXEL_FORMAT_BGRA32))
	{
		(void)fprintf(stderr,
		              "%" PRIu32 "x%" PRIu32 ": plane %" PRIuz " was decoded with a row %" PRIu32
		              " that is too wide\n",
		              width, height, broken, row);
		return FALSE;
	}
	return TRUE;
}

/* Chroma planes of half the size must decode to the same picture as raw ones in which each of their
 * bytes is there for all of its pixels, two by two. */
static BOOL test_subsampling(BITMAP_PLANAR_CONTEXT* planar, UINT32* state)
{
	static TEST_BITMAP half;
	static BYTE full[MAX_STREAM];
	static BYTE outputs[2][4 * MAX_PIXELS];

	const UINT32 width = 1 + next_random(state, MAX_WIDTH);
	const UINT32 height = 1 + next_random(state, MAX_HEIGHT);
	const UINT32 halfWidth = (width + 1) / 2;
	const UINT32 halfHeight = (height + 1) / 2;
	const BOOL rle = next_random_bool(state);
	const BOOL flip = next_random_bool(state);
	const BYTE header = PLANAR_FORMAT_HEADER_NA | 1;
	size_t size = 0;

	half.size = 0;
	half.stream[half.size++] =
	    (BYTE)(header | PLANAR_FORMAT_HEADER_CS | (rle ? PLANAR_FORMAT_HEADER_RLE : 0));
	full[size++] = header;
	for (size_t i = 1; i < 4; i++)
	{
		const BOOL chroma = i > 1;
		const UINT32 planeWidth = chroma ? halfWidth : width;
		const UINT32 planeHeight = chroma ? halfHeight : height;

		if (rle)
			add_rle_plane(&half, i, state, planeWidth, planeHeight, NO_ROW);
		else
			add_raw_plane(&half, i, state, planeWidth, planeHeight);

		for (UINT32 y = 0; y < height; y++)
		{
			const BYTE* line = &half.pixels[i][1ull * (chroma ? y / 2 : y) * planeWidth];
			for (UINT32 x = 0; x < width; x++)
				full[size++] = line[chroma ? x / 2 : x];
		}
	}

	if (!decode(planar, half.stream, half.size, width, height, PIXEL_FORMAT_BGRX32, flip,
	            outputs[0]) ||
	    !decode(planar, full, size, width, height, PIXEL_FORMAT_BGRX32, flip, outputs[1]) ||
	    (memcmp(outputs[0], outputs[1], sizeof(outputs[0])) != 0))
	{
		(void)fprintf(stderr, "%" PRIu32 "x%" PRIu32 ": subsampled chroma differs\n", width,
		              height);
		return FALSE;
	}
	return TRUE;
}

/* Nothing but the longest runs there are: no stream for as many pixels is shorter */
static BOOL test_shortest(BITMAP_PLANAR_CONTEXT* planar)
{
	static BYTE output[4 * MAX_PIXELS];
	const UINT32 width = 47;
	BYTE stream[1 + 4 * MAX_HEIGHT] = WINPR_C_ARRAY_INIT;

	stream[0] = PLANAR_FORMAT_HEADER_RLE;
	memset(&stream[1], 0xF2, sizeof(stream) - 1);
	if (!decode(planar, stream, sizeof(stream), width, MAX_HEIGHT, PIXEL_FORMAT_BGRA32, FALSE,
	            output))
	{
		(void)fprintf(stderr, "a stream of runs was refused\n");
		return FALSE;
	}
	for (size_t i = 0; i < 4ull * width * MAX_HEIGHT; i++)
	{
		if (output[i] != 0)
		{
			(void)fprintf(stderr, "a stream of runs differs at %" PRIuz "\n", i);
			return FALSE;
		}
	}
	return TRUE;
}

#if defined(BUILD_TESTING_INTERNAL)
/* The functions for the CPU of this machine must do the same as those in plain C */
static BOOL test_functions(UINT32* state)
{
	static BYTE planes[4][MAX_PIXELS];
	static BYTE outputs[2][4 * MAX_PIXELS];

	const PLANAR_DECODE_FUNCTIONS scalar = { planar_delta_decode_scalar, planar_interleave_scalar };
	PLANAR_DECODE_FUNCTIONS simd = scalar;
	planar_init_sse2(&simd);
	planar_init_neon(&simd);

	const UINT32 width = 1 + next_random(state, MAX_WIDTH);
	const UINT32 height = 1 + next_random(state, MAX_HEIGHT);
	for (size_t i = 0; i < 4; i++)
	{
		for (size_t x = 0; x < MAX_PIXELS; x++)
			planes[i][x] = (BYTE)next_random(state, 256);
	}

	memcpy(outputs[0], planes[0], MAX_PIXELS);
	memcpy(outputs[1], planes[0], MAX_PIXELS);
	scalar.deltaDecode(outputs[0], width, height);
	simd.deltaDecode(outputs[1], width, height);
	if (memcmp(outputs[0], outputs[1], MAX_PIXELS) != 0)
	{
		(void)fprintf(stderr, "%" PRIu32 "x%" PRIu32 ": the deltas differ\n", width, height);
		return FALSE;
	}

	const BYTE* sources[4] = { planes[0], planes[1], planes[2],
		                       next_random_bool(state) ? planes[3] : nullptr };
	const BOOL flip = next_random_bool(state);
	const ptrdiff_t step = (ptrdiff_t)(4ull * width);
	const size_t first = flip ? 4ull * width * (height - 1) : 0;
	memset(outputs, UNTOUCHED_BYTE, sizeof(outputs));
	scalar.interleave(&outputs[0][first], flip ? -step : step, sources, width, height);
	simd.interleave(&outputs[1][first], flip ? -step : step, sources, width, height);
	if (memcmp(outputs[0], outputs[1], sizeof(outputs[0])) != 0)
	{
		(void)fprintf(stderr, "%" PRIu32 "x%" PRIu32 ": the pixels differ\n", width, height);
		return FALSE;
	}
	return TRUE;
}
#endif

int TestFreeRDPCodecPlanarRle(int argc, char* argv[])
{
	WINPR_UNUSED(argc);
	WINPR_UNUSED(argv);

	int rc = -1;
	UINT32 state = 1;
	BITMAP_PLANAR_CONTEXT* planar = freerdp_bitmap_planar_context_new(0, MAX_WIDTH, MAX_HEIGHT);
	if (!planar)
		return -1;

	/* Not a line for each of the thousands of streams that are refused */
	if (!WLog_SetLogLevel(WLog_Get(FREERDP_TAG("codec")), WLOG_OFF))
		goto fail;

	if (!test_shortest(planar))
		goto fail;

	for (size_t i = 0; i < 5000; i++)
	{
		if (!test_rgb(planar, &state) || !test_too_wide(planar, &state) ||
		    !test_subsampling(planar, &state))
			goto fail;
#if defined(BUILD_TESTING_INTERNAL)
		if (!test_functions(&state))
			goto fail;
#endif
	}
	rc = 0;

fail:
	freerdp_bitmap_planar_context_free(planar);
	return rc;
}
