#include <string.h>
#include <stdlib.h>

#include <winpr/crt.h>
#include <winpr/crypto.h>
#include <winpr/wlog.h>

#include <freerdp/freerdp.h>
#include <freerdp/settings.h>
#include <freerdp/primitives.h>
#include <freerdp/codec/color.h>
#include <freerdp/codec/yuv.h>

/* The threaded YUV encoder splits every region into slices of a fixed number of rows that are
 * converted by different workers. Every slice has to convert its own rows only and the last slice
 * (which can be shorter or longer than a full slice) has to reach the bottom of the region.
 *
 * Convert the same random image with and without worker threads and require identical output.
 */

#define TEST_TAG "TestFreeRDPCodecYuv"
#define TEST_WIDTH 320u
#define TEST_HEIGHT 200u
#define TEST_PLANES 6u

/* The H264 layer pads the planes (32 more columns and rows, see yuv_ensure_buffer) so that the
 * SIMD code can write whole vectors at the edges. Do the same here. */
#define TEST_STRIDE (TEST_WIDTH + 32u - TEST_WIDTH % 16u)
#define TEST_PHEIGHT (TEST_HEIGHT + 32u - TEST_HEIGHT % 16u)
#define TEST_PLANE_SIZE (1ull * TEST_STRIDE * TEST_PHEIGHT)

typedef struct
{
	BYTE plane[TEST_PLANES][TEST_PLANE_SIZE];
} TestPlane_t;

static BOOL encode(YUV_CONTEXT* context, BYTE version, const BYTE* src, UINT32 srcStep,
                   TestPlane_t* planes, const RECTANGLE_16* rect)
{
	const UINT32 stride[3] = { TEST_STRIDE, (TEST_STRIDE + 1) / 2, (TEST_STRIDE + 1) / 2 };
	BYTE* luma[3] = { planes->plane[0], planes->plane[1], planes->plane[2] };
	BYTE* chroma[3] = { planes->plane[3], planes->plane[4], planes->plane[5] };

	if (version == 0)
		return yuv420_context_encode(context, src, srcStep, PIXEL_FORMAT_BGRX32, stride, luma, rect,
		                             1);
	return yuv444_context_encode(context, version, src, srcStep, PIXEL_FORMAT_BGRX32, stride, luma,
	                             chroma, rect, 1);
}

static BOOL compare_rect(YUV_CONTEXT* threaded, YUV_CONTEXT* single, BYTE version, const BYTE* src,
                         UINT32 srcStep, const RECTANGLE_16* rect)
{
	BOOL rc = FALSE;
	TestPlane_t* planesA = calloc(1, sizeof(TestPlane_t));
	TestPlane_t* planesB = calloc(1, sizeof(TestPlane_t));

	if (!planesA || !planesB)
		goto fail;
	if (!encode(threaded, version, src, srcStep, planesA, rect) ||
	    !encode(single, version, src, srcStep, planesB, rect))
		goto fail;

	for (size_t x = 0; x < TEST_PLANES; x++)
	{
		if (memcmp(planesA->plane[x], planesB->plane[x], TEST_PLANE_SIZE) != 0)
		{
			(void)fprintf(stderr,
			              "[%s] version %d: plane %" PRIuz " differs for rect [%" PRIu16 ",%" PRIu16
			              "-%" PRIu16 ",%" PRIu16 "]\n",
			              TEST_TAG, version, x, rect->left, rect->top, rect->right, rect->bottom);
			goto fail;
		}
	}
	rc = TRUE;
fail:
	free(planesA);
	free(planesB);
	return rc;
}

/* AVC444v2 converts a width that is not a multiple of 32 at the aligned width, so the planes
 * must hold that many columns: narrower ones are refused instead of overrun. */
static BOOL test_avc444v2_stride(YUV_CONTEXT* context, const BYTE* src, UINT32 srcStep)
{
	BOOL rc = FALSE;
	const UINT32 width = 200;
	const RECTANGLE_16 rect = { .left = 0, .top = 0, .right = (UINT16)width, .bottom = 16 };
	const UINT32 narrow[3] = { width, width / 2, width / 2 };
	const UINT32 aligned[3] = { 224, 112, 112 };
	TestPlane_t* planes = calloc(1, sizeof(TestPlane_t));
	BYTE* luma[3] = WINPR_C_ARRAY_INIT;
	BYTE* chroma[3] = WINPR_C_ARRAY_INIT;

	if (!planes || !yuv_context_reset(context, width, TEST_HEIGHT))
		goto fail;
	for (size_t x = 0; x < 3; x++)
	{
		luma[x] = planes->plane[x];
		chroma[x] = planes->plane[x + 3];
	}

	if (yuv444_context_encode(context, 2, src, srcStep, PIXEL_FORMAT_BGRX32, narrow, luma, chroma,
	                          &rect, 1))
	{
		(void)fprintf(stderr, "[%s] AVC444v2 accepted planes narrower than the aligned width\n",
		              TEST_TAG);
		goto fail;
	}
	if (!yuv444_context_encode(context, 2, src, srcStep, PIXEL_FORMAT_BGRX32, aligned, luma, chroma,
	                           &rect, 1))
	{
		(void)fprintf(stderr, "[%s] AVC444v2 refused planes of the aligned width\n", TEST_TAG);
		goto fail;
	}
	rc = TRUE;
fail:
	free(planes);
	return rc;
}

/* width 320 is a multiple of 32, 200 is not: AVC444v2 converts that from a padded copy */
static BOOL test_width(YUV_CONTEXT* threaded, YUV_CONTEXT* single, const BYTE* src, UINT32 srcStep,
                       UINT16 width)
{
	/* region tops have to be even, the chroma planes are subsampled */
	const UINT16 tops[] = { 0, 2, 16, 34 };
	const UINT16 heights[] = { 1, 2, 3, 7, 8, 9, 15, 16, 17, 23, 24, 25, 31, 32, 33, 40, 100, 198 };
	const UINT16 lefts[] = { 0, 16 };
	const UINT16 rights[] = { width, (UINT16)(width - 16) };
	size_t tested = 0;

	if (!yuv_context_reset(threaded, width, TEST_HEIGHT) ||
	    !yuv_context_reset(single, width, TEST_HEIGHT))
		return FALSE;

	/* 0 = YUV420, 1 and 2 = the two YUV444 variants used for AVC444 and AVC444v2 */
	for (BYTE version = 0; version < 3; version++)
	{
		for (size_t t = 0; t < ARRAYSIZE(tops); t++)
		{
			for (size_t h = 0; h < ARRAYSIZE(heights); h++)
			{
				for (size_t s = 0; s < ARRAYSIZE(lefts); s++)
				{
					RECTANGLE_16 rect = WINPR_C_ARRAY_INIT;
					rect.left = lefts[s];
					rect.right = rights[s];
					rect.top = tops[t];
					rect.bottom = (UINT16)(tops[t] + heights[h]);
					if (rect.bottom > TEST_HEIGHT)
						continue;

					if (!compare_rect(threaded, single, version, src, srcStep, &rect))
						return FALSE;
					tested++;
				}
			}
		}
	}

	/* make sure the loops above did not silently skip everything */
	if (tested < 150)
	{
		(void)fprintf(stderr, "[%s] only %" PRIuz " regions tested\n", TEST_TAG, tested);
		return FALSE;
	}
	return TRUE;
}

/* Decode with planes[0..2] as the YUV420 input (for AVC444 the main or the auxiliary frame): as
 * YUV420 when type is negative, else with that AVC444 pass. The AVC444 pass combines the input into
 * the 4:4:4 planes out444, which yuv444_context_decode writes (pYUVDstData is an output), and then
 * converts those to dst. */
static BOOL decode(YUV_CONTEXT* context, int type, const TestPlane_t* planes, TestPlane_t* out444,
                   BYTE* dst, const RECTANGLE_16* rects, UINT32 count)
{
	const BYTE* yuv[3] = { planes->plane[0], planes->plane[1], planes->plane[2] };
	const UINT32 stride[3] = { TEST_STRIDE, (TEST_STRIDE + 1) / 2, (TEST_STRIDE + 1) / 2 };
	BYTE* yuv444[3] = { out444->plane[0], out444->plane[1], out444->plane[2] };
	const UINT32 stride444[3] = { TEST_STRIDE, TEST_STRIDE, TEST_STRIDE };
	const UINT32 dstStep = TEST_STRIDE * 4u;

	if (type < 0)
		return yuv420_context_decode(context, yuv, stride, TEST_HEIGHT, PIXEL_FORMAT_BGRX32, dst,
		                             dstStep, rects, count);
	return yuv444_context_decode(context, WINPR_ASSERTING_INT_CAST(BYTE, type), yuv, stride,
	                             TEST_HEIGHT, yuv444, stride444, PIXEL_FORMAT_BGRX32, dst, dstStep,
	                             rects, count);
}

WINPR_ATTR_NODISCARD
static BOOL planesEqual(const TestPlane_t* planes, size_t count)
{
	if (count <= 1)
		return TRUE;

	for (size_t x = 0; x < TEST_PLANES; x++)
	{
		const BYTE* plane0 = planes[0].plane[x];
		for (size_t p = 1; p < count; p++)
		{
			const BYTE* plane1 = planes[p].plane[x];

			if (memcmp(plane0, plane1, TEST_PLANE_SIZE) != 0)
			{
				(void)fprintf(stderr, "[%s] input plane %" PRIuz " was changed\n", TEST_TAG, x);
				return FALSE;
			}
		}
	}
	return TRUE;
}

/* More rectangles than the worker threads convert in an update (1080), the first two of which
 * overlap: all of them are converted, in order, as without worker threads. The worker threads skip
 * a rectangle that overlaps a later one. */
static BOOL test_decode_many(void)
{
	BOOL rc = FALSE;
	const int types[] = { -1, AVC444_LUMA, AVC444_CHROMAv1, AVC444_CHROMAv2 };
	const size_t dstSize = 4ull * TEST_STRIDE * TEST_PHEIGHT;
	RECTANGLE_16 rects[2 + 1100] = { { 0, 0, 160, 100 }, { 80, 50, 240, 150 } };
	/* about 490 KiB each: on the heap, the stack of a test thread can be 1 MiB or less */
	TestPlane_t* planes = calloc(3, sizeof(TestPlane_t));
	TestPlane_t* out444 = calloc(2, sizeof(TestPlane_t));
	BYTE* dst[2] = { calloc(1, dstSize), calloc(1, dstSize) };
	YUV_CONTEXT* threaded = yuv_context_new(FALSE, 0);
	YUV_CONTEXT* single = yuv_context_new(FALSE, THREADING_FLAGS_DISABLE_THREADS);

	/* below the overlapping two, 4x2 rectangles side by side */
	for (UINT16 x = 0; x < 1100; x++)
	{
		const RECTANGLE_16 cell = { (UINT16)(4 * (x % 80)), (UINT16)(160 + 2 * (x / 80)),
			                        (UINT16)(4 * (x % 80) + 4), (UINT16)(162 + 2 * (x / 80)) };
		rects[2 + x] = cell;
	}
	if (!planes || !out444 || !dst[0] || !dst[1] || !threaded || !single)
		goto fail;
	if (!yuv_context_reset(threaded, TEST_WIDTH, TEST_HEIGHT) ||
	    !yuv_context_reset(single, TEST_WIDTH, TEST_HEIGHT))
		goto fail;
	for (size_t x = 0; x < TEST_PLANES; x++)
	{
		if (winpr_RAND_pseudo(planes[0].plane[x], TEST_PLANE_SIZE) < 0)
			goto fail;
		memcpy(planes[1].plane[x], planes[0].plane[x], TEST_PLANE_SIZE);
		memcpy(planes[2].plane[x], planes[0].plane[x], TEST_PLANE_SIZE);
	}

	rc = TRUE;
	for (size_t t = 0; t < ARRAYSIZE(types); t++)
	{
		if (!planesEqual(planes, 3))
		{
			rc = FALSE;
			continue;
		}

		if (!decode(threaded, types[t], &planes[0], &out444[0], dst[0], rects, ARRAYSIZE(rects)))
		{
			rc = FALSE;
			continue;
		}

		if (!planesEqual(planes, 3))
		{
			rc = FALSE;
			continue;
		}

		if (!decode(single, types[t], &planes[1], &out444[1], dst[1], rects, ARRAYSIZE(rects)))
		{
			(void)fprintf(stderr, "[%s] decode %d failed\n", TEST_TAG, types[t]);
			rc = FALSE;
			continue;
		}

		if (!planesEqual(planes, 3))
		{
			rc = FALSE;
			continue;
		}

		if (memcmp(&out444[0], &out444[1], sizeof(TestPlane_t)) != 0)
		{
			(void)fprintf(stderr, "[%s] decode %d: 4:4:4 planes differ with threads\n", TEST_TAG,
			              types[t]);
			rc = FALSE;
		}

		if (memcmp(dst[0], dst[1], dstSize) != 0)
		{
			(void)fprintf(stderr, "[%s] decode %d of %" PRIuz " rectangles differs with threads\n",
			              TEST_TAG, types[t], ARRAYSIZE(rects));
			rc = FALSE;

			for (size_t x = 0; x < dstSize; x++)
			{
				const BYTE a = dst[0][x];
				const BYTE b = dst[1][x];
				if (a != b)
				{
					(void)fprintf(stderr, "[%" PRIuz "]: 0x%02" PRIx8 " vs 0x%02" PRIx8 "\n", x, a,
					              b);
				}
			}
		}
	}

fail:
	yuv_context_free(threaded);
	yuv_context_free(single);
	free(planes);
	free(out444);
	free(dst[0]);
	free(dst[1]);
	return rc;
}

/* Decode rects of a random width x height frame with and without worker threads, as YUV420 and
 * through each AVC444 pass. The output and the 4:4:4 planes must be identical, and the input must
 * not change. */
static BOOL test_decode_frame(UINT32 width, UINT32 height, const RECTANGLE_16* rects, UINT32 count,
                              const char* what)
{
	BOOL rc = FALSE;
	const int types[] = { -1, AVC444_LUMA, AVC444_CHROMAv1, AVC444_CHROMAv2 };
	/* padded as the H264 layer pads them, see TEST_STRIDE */
	const UINT32 stride = width + 32u - width % 16u;
	const size_t size = 1ull * stride * (height + 32u - height % 16u);
	const UINT32 yuvStride[3] = { stride, (stride + 1) / 2, (stride + 1) / 2 };
	const UINT32 stride444[3] = { stride, stride, stride };
	const UINT32 dstStep = stride * 4u;
	/* a plane each: the input, a copy of it, and the 4:4:4 planes of each context */
	BYTE* planes = calloc(12, size);
	/* the output of each context */
	BYTE* dst = calloc(8, size);
	YUV_CONTEXT* contexts[2] = { yuv_context_new(FALSE, 0),
		                         yuv_context_new(FALSE, THREADING_FLAGS_DISABLE_THREADS) };

	if (!planes || !dst || !contexts[0] || !contexts[1])
		goto fail;
	if (winpr_RAND_pseudo(planes, 3 * size) < 0)
		goto fail;
	memcpy(&planes[3 * size], planes, 3 * size);
	for (size_t c = 0; c < ARRAYSIZE(contexts); c++)
	{
		if (!yuv_context_reset(contexts[c], width, height))
			goto fail;
	}

	for (size_t t = 0; t < ARRAYSIZE(types); t++)
	{
		for (size_t c = 0; c < ARRAYSIZE(contexts); c++)
		{
			const BYTE* yuv[3] = { planes, &planes[size], &planes[2 * size] };
			BYTE* yuv444[3] = { &planes[(6 + 3 * c) * size], &planes[(7 + 3 * c) * size],
				                &planes[(8 + 3 * c) * size] };
			BYTE* out = &dst[4 * c * size];
			BOOL ok = FALSE;

			if (types[t] < 0)
				ok = yuv420_context_decode(contexts[c], yuv, yuvStride, height, PIXEL_FORMAT_BGRX32,
				                           out, dstStep, rects, count);
			else
				ok = yuv444_context_decode(contexts[c], WINPR_ASSERTING_INT_CAST(BYTE, types[t]),
				                           yuv, yuvStride, height, yuv444, stride444,
				                           PIXEL_FORMAT_BGRX32, out, dstStep, rects, count);
			if (!ok)
			{
				(void)fprintf(stderr, "[%s] %s: decode %d failed\n", TEST_TAG, what, types[t]);
				goto fail;
			}
		}

		if (memcmp(planes, &planes[3 * size], 3 * size) != 0)
		{
			(void)fprintf(stderr, "[%s] %s: decode %d changed its input\n", TEST_TAG, what,
			              types[t]);
			goto fail;
		}
		if (memcmp(&planes[6 * size], &planes[9 * size], 3 * size) != 0)
		{
			(void)fprintf(stderr, "[%s] %s: decode %d: 4:4:4 planes differ with threads\n",
			              TEST_TAG, what, types[t]);
			goto fail;
		}
		if (memcmp(dst, &dst[4 * size], 4 * size) != 0)
		{
			(void)fprintf(stderr, "[%s] %s: decode %d differs with threads\n", TEST_TAG, what,
			              types[t]);
			goto fail;
		}
	}
	rc = TRUE;

fail:
	yuv_context_free(contexts[0]);
	yuv_context_free(contexts[1]);
	free(planes);
	free(dst);
	return rc;
}

/* Fewer rectangles than the worker threads convert in an update (1080): rows of 32x32 squares,
 * broken twice by a rectangle wider than a decoder tile (YUV_TILE_SIZE, 512 by default). The worker
 * threads convert and combine the squares in runs of 16, which cover 128x128 pixels, and in shorter
 * ones that end at a wider rectangle or at the last square. They convert a wider one tile by tile,
 * and combine it alone. */
static BOOL test_decode_runs(void)
{
	const RECTANGLE_16 wide[] = { { 0, 480, 704, 720 }, { 720, 480, 1280, 720 } };
	RECTANGLE_16 rects[590 + ARRAYSIZE(wide)] = WINPR_C_ARRAY_INIT;
	UINT32 count = 0;

	for (UINT16 x = 0; x < 590; x++)
	{
		const UINT16 left = (UINT16)(32 * (x % 40));
		const UINT16 top = (UINT16)(32 * (x / 40));
		const RECTANGLE_16 square = { left, top, (UINT16)(left + 32), (UINT16)(top + 32) };

		if (x == 300)
			rects[count++] = wide[0];
		if (x == 580)
			rects[count++] = wide[1];
		rects[count++] = square;
	}

	return test_decode_frame(1280, 720, rects, count, "runs of squares");
}

int TestFreeRDPCodecYuv(WINPR_ATTR_UNUSED int argc, WINPR_ATTR_UNUSED char* argv[])
{
	int rc = -1;
	const UINT32 srcStep = TEST_WIDTH * 4u;
	BYTE* src = calloc(TEST_HEIGHT, srcStep);
	YUV_CONTEXT* threaded = yuv_context_new(TRUE, 0);
	YUV_CONTEXT* single = yuv_context_new(TRUE, THREADING_FLAGS_DISABLE_THREADS);

	if (!src || !threaded || !single)
		goto fail;
	if (winpr_RAND_pseudo(src, 1ull * TEST_HEIGHT * srcStep) < 0)
		goto fail;
	if (!test_decode_many() || !test_decode_runs())
		goto fail;
	if (!test_width(threaded, single, src, srcStep, TEST_WIDTH) ||
	    !test_width(threaded, single, src, srcStep, 200))
		goto fail;
	if (!test_avc444v2_stride(single, src, srcStep))
		goto fail;
	rc = 0;
fail:
	yuv_context_free(threaded);
	yuv_context_free(single);
	free(src);
	return rc;
}
