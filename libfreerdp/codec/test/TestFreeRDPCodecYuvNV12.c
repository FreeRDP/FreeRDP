#include <string.h>
#include <stdlib.h>

#include <winpr/crt.h>
#include <winpr/crypto.h>

#include <freerdp/freerdp.h>
#include <freerdp/codec/color.h>
#include <freerdp/codec/yuv.h>
#include <freerdp/primitives.h>

/* yuv420_context_decode_nv12 and yuv444_context_decode_nv12 against yuv420_context_decode and
 * yuv444_context_decode, for the same decoded pictures given once as I420 and once as NV12.
 *
 * The NV12 calls start each region's chroma at its own byte offset (2 * (left / 2) into the
 * interleaved plane), tile the regions over worker threads and, for AVC444, combine through
 * NV12CombineToYUV444: everything after the decoder hands its picture over. They must produce
 * exactly what the I420 calls produce, region by region, with and without worker threads, and
 * write nothing the I420 calls do not write: the whole destination is compared, not only the
 * regions. The regions start at odd and even columns and rows, on and off the tile grid. */

#define TEST_TAG "TestFreeRDPCodecYuvNV12"
#define TEST_WIDTH 320u
#define TEST_HEIGHT 200u
/* the planes as yuv_ensure_buffer pads them */
#define TEST_STRIDE (TEST_WIDTH + 32u - TEST_WIDTH % 16u)
#define TEST_PHEIGHT (TEST_HEIGHT + 32u - TEST_HEIGHT % 16u)
/* the 4:4:4 planes as avc444_ensure_buffer sizes them */
#define TEST_444_HEIGHT (TEST_HEIGHT + (16u - TEST_HEIGHT % 16u) % 16u + 16u)
#define TEST_RGB_STEP (TEST_WIDTH * 4u)

typedef struct
{
	BYTE* i420[3];
	UINT32 i420Step[3];
	BYTE* nv12[2];
	UINT32 nv12Step[2];
} picture;

static void picture_free(picture* p)
{
	for (size_t x = 0; x < 3; x++)
		winpr_aligned_free(p->i420[x]);
	for (size_t x = 0; x < 2; x++)
		winpr_aligned_free(p->nv12[x]);
}

/* random I420 planes and the same samples as NV12, in the layouts h264.c gives decoders */
static BOOL picture_new(picture* p)
{
	memset(p, 0, sizeof(*p));
	p->i420Step[0] = TEST_STRIDE;
	p->i420Step[1] = (TEST_STRIDE + 1) / 2;
	p->i420Step[2] = (TEST_STRIDE + 1) / 2;
	p->nv12Step[0] = TEST_STRIDE;
	p->nv12Step[1] = TEST_STRIDE;

	for (size_t x = 0; x < 3; x++)
	{
		const size_t size = 1ull * p->i420Step[x] * TEST_PHEIGHT;
		p->i420[x] = winpr_aligned_malloc(size, 16);
		if (!p->i420[x] || (winpr_RAND_pseudo(p->i420[x], size) < 0))
			return FALSE;
	}
	for (size_t x = 0; x < 2; x++)
	{
		p->nv12[x] = winpr_aligned_calloc(1ull * p->nv12Step[x], TEST_PHEIGHT, 16);
		if (!p->nv12[x])
			return FALSE;
	}
	memcpy(p->nv12[0], p->i420[0], 1ull * TEST_STRIDE * TEST_PHEIGHT);
	for (size_t y = 0; y < TEST_PHEIGHT / 2; y++)
	{
		for (size_t x = 0; x < p->i420Step[1]; x++)
		{
			p->nv12[1][y * p->nv12Step[1] + 2 * x] = p->i420[1][y * p->i420Step[1] + x];
			p->nv12[1][y * p->nv12Step[1] + 2 * x + 1] = p->i420[2][y * p->i420Step[2] + x];
		}
	}
	return TRUE;
}

static BOOL same(const char* what, const BYTE* a, const BYTE* b, size_t size, size_t step)
{
	for (size_t x = 0; x < size; x++)
	{
		if (a[x] != b[x])
		{
			(void)fprintf(stderr,
			              "[%s] %s differs at row %" PRIuz " byte %" PRIuz ": I420 0x%02" PRIx8
			              ", NV12 0x%02" PRIx8 "\n",
			              TEST_TAG, what, x / step, x % step, a[x], b[x]);
			return FALSE;
		}
	}
	return TRUE;
}

static BOOL test_avc420(YUV_CONTEXT* yuv, const picture* pic, const RECTANGLE_16* rects,
                        UINT32 nrects)
{
	BOOL rc = FALSE;
	const size_t size = 1ull * TEST_WIDTH * 4u * TEST_HEIGHT;
	BYTE* dst1 = malloc(size);
	BYTE* dst2 = malloc(size);
	if (!dst1 || !dst2)
		goto fail;
	memset(dst1, 0x5a, size);
	memset(dst2, 0x5a, size);

	{
		const BYTE* i420[3] = { pic->i420[0], pic->i420[1], pic->i420[2] };
		const BYTE* nv12[2] = { pic->nv12[0], pic->nv12[1] };
		if (!yuv420_context_decode(yuv, i420, pic->i420Step, TEST_HEIGHT, PIXEL_FORMAT_BGRX32, dst1,
		                           TEST_RGB_STEP, rects, nrects))
			goto fail;
		if (!yuv420_context_decode_nv12(yuv, nv12, pic->nv12Step, TEST_HEIGHT, PIXEL_FORMAT_BGRX32,
		                                dst2, TEST_RGB_STEP, rects, nrects))
			goto fail;
	}
	rc = same("AVC420 RGB", dst1, dst2, size, (size_t)TEST_RGB_STEP);
fail:
	free(dst1);
	free(dst2);
	return rc;
}

/* a main (luma) view, then an auxiliary view of the given type, as avc444_decompress runs them */
static BOOL test_avc444(YUV_CONTEXT* yuv, avc444_frame_type chroma, const picture* main,
                        const picture* aux, const RECTANGLE_16* rects, UINT32 nrects)
{
	BOOL rc = FALSE;
	const size_t rgbSize = 1ull * TEST_WIDTH * 4u * TEST_HEIGHT;
	const size_t size444 = 1ull * TEST_STRIDE * TEST_444_HEIGHT;
	const UINT32 step444[3] = { TEST_STRIDE, TEST_STRIDE, TEST_STRIDE };
	BYTE* dst1 = malloc(rgbSize);
	BYTE* dst2 = malloc(rgbSize);
	BYTE* p1[3] = WINPR_C_ARRAY_INIT;
	BYTE* p2[3] = WINPR_C_ARRAY_INIT;
	if (!dst1 || !dst2)
		goto fail;
	memset(dst1, 0x5a, rgbSize);
	memset(dst2, 0x5a, rgbSize);
	for (size_t x = 0; x < 3; x++)
	{
		p1[x] = winpr_aligned_calloc(size444, 1, 16);
		p2[x] = winpr_aligned_calloc(size444, 1, 16);
		if (!p1[x] || !p2[x])
			goto fail;
	}

	{
		const BYTE* mainI420[3] = { main->i420[0], main->i420[1], main->i420[2] };
		const BYTE* auxI420[3] = { aux->i420[0], aux->i420[1], aux->i420[2] };
		const BYTE* mainNV12[2] = { main->nv12[0], main->nv12[1] };
		const BYTE* auxNV12[2] = { aux->nv12[0], aux->nv12[1] };

		if (!yuv444_context_decode(yuv, AVC444_LUMA, mainI420, main->i420Step, TEST_HEIGHT, p1,
		                           step444, PIXEL_FORMAT_BGRX32, dst1, TEST_RGB_STEP, rects,
		                           nrects) ||
		    !yuv444_context_decode(yuv, (BYTE)chroma, auxI420, aux->i420Step, TEST_HEIGHT, p1,
		                           step444, PIXEL_FORMAT_BGRX32, dst1, TEST_RGB_STEP, rects,
		                           nrects))
			goto fail;
		if (!yuv444_context_decode_nv12(yuv, AVC444_LUMA, mainNV12, main->nv12Step, TEST_HEIGHT, p2,
		                                step444, PIXEL_FORMAT_BGRX32, dst2, TEST_RGB_STEP, rects,
		                                nrects) ||
		    !yuv444_context_decode_nv12(yuv, (BYTE)chroma, auxNV12, aux->nv12Step, TEST_HEIGHT, p2,
		                                step444, PIXEL_FORMAT_BGRX32, dst2, TEST_RGB_STEP, rects,
		                                nrects))
			goto fail;
	}

	rc = same("AVC444 RGB", dst1, dst2, rgbSize, (size_t)TEST_RGB_STEP);
	for (size_t x = 0; rc && (x < 3); x++)
		rc = same("AVC444 4:4:4 plane", p1[x], p2[x], size444, TEST_STRIDE);
fail:
	free(dst1);
	free(dst2);
	for (size_t x = 0; x < 3; x++)
	{
		winpr_aligned_free(p1[x]);
		winpr_aligned_free(p2[x]);
	}
	return rc;
}

int TestFreeRDPCodecYuvNV12(WINPR_ATTR_UNUSED int argc, WINPR_ATTR_UNUSED char* argv[])
{
	int rc = -1;
	picture mainPic = WINPR_C_ARRAY_INIT;
	picture aux = WINPR_C_ARRAY_INIT;
	YUV_CONTEXT* contexts[2] = { yuv_context_new(FALSE, 0),
		                         yuv_context_new(FALSE, THREADING_FLAGS_DISABLE_THREADS) };
	const char* names[2] = { "threaded", "single" };

	/* one full frame; regions at odd and even columns and rows, across tile boundaries; a
	 * 1x1 region at an odd position; regions touching the right and bottom edges */
	const RECTANGLE_16 full[] = { { 0, 0, TEST_WIDTH, TEST_HEIGHT } };
	const RECTANGLE_16 mixed[] = { { 1, 1, 63, 41 }, { 64, 3, 190, 77 }, { 191, 40, 320, 199 } };
	const RECTANGLE_16 edges[] = { { 5, 7, 6, 8 }, { 300, 190, 320, 200 }, { 6, 100, 9, 103 } };
	const struct
	{
		const RECTANGLE_16* rects;
		UINT32 n;
		const char* name;
	} sets[] = { { full, ARRAYSIZE(full), "full" },
		         { mixed, ARRAYSIZE(mixed), "mixed" },
		         { edges, ARRAYSIZE(edges), "edges" } };

	if (!contexts[0] || !contexts[1] || !picture_new(&mainPic) || !picture_new(&aux))
		goto fail;

	for (size_t c = 0; c < ARRAYSIZE(contexts); c++)
	{
		if (!yuv_context_reset(contexts[c], TEST_WIDTH, TEST_HEIGHT))
			goto fail;

		for (size_t s = 0; s < ARRAYSIZE(sets); s++)
		{
			if (!test_avc420(contexts[c], &mainPic, sets[s].rects, sets[s].n))
			{
				(void)fprintf(stderr, "[%s] AVC420, %s, %s regions\n", TEST_TAG, names[c],
				              sets[s].name);
				goto fail;
			}
			const avc444_frame_type views[] = { AVC444_CHROMAv1, AVC444_CHROMAv2 };
			for (size_t v = 0; v < ARRAYSIZE(views); v++)
			{
				if (!test_avc444(contexts[c], views[v], &mainPic, &aux, sets[s].rects, sets[s].n))
				{
					(void)fprintf(stderr, "[%s] AVC444 v%" PRIuz ", %s, %s regions\n", TEST_TAG,
					              v + 1, names[c], sets[s].name);
					goto fail;
				}
			}
		}
	}

	rc = 0;
fail:
	(void)fprintf(stderr, "[%s] %s\n", TEST_TAG, rc ? "FAILURE" : "SUCCESS");
	yuv_context_free(contexts[0]);
	yuv_context_free(contexts[1]);
	picture_free(&mainPic);
	picture_free(&aux);
	return rc;
}
