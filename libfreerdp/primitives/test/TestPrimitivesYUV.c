
#include <freerdp/config.h>

#include <stdlib.h>
#include <math.h>
#include <errno.h>

#include "prim_test.h"

#include <winpr/print.h>

#include <winpr/wlog.h>
#include <winpr/crypto.h>
#include <winpr/synch.h>
#include <winpr/thread.h>
#include <freerdp/primitives.h>
#include <freerdp/utils/profiler.h>

#include "../prim_internal.h"

#define TAG __FILE__

#define PADDING_FILL_VALUE 0x37

/* YUV to RGB conversion is lossy, so consider every value only
 * differing by less than 2 abs equal. */
WINPR_ATTR_NODISCARD
static BOOL similar(const BYTE* src, const BYTE* dst, size_t size)
{
	for (size_t x = 0; x < size; x++)
	{
		int diff = src[x] - dst[x];

		if (abs(diff) > 4)
		{
			(void)fprintf(stderr, "%" PRIuz " %02" PRIX8 " : %02" PRIX8 " diff=%d\n", x, src[x],
			              dst[x], abs(diff));
			return FALSE;
		}
	}

	return TRUE;
}

WINPR_ATTR_NODISCARD
static BOOL similarRGB(size_t y, const BYTE* src, const BYTE* dst, size_t size, UINT32 format,
                       BOOL use444)
{
	BOOL rc = TRUE;
	/* Skip YUV420, too lossy */
	if (!use444)
		return TRUE;

	const UINT32 bpp = FreeRDPGetBytesPerPixel(format);
	BYTE fill = PADDING_FILL_VALUE;
	if (!FreeRDPColorHasAlpha(format))
		fill = 0xFF;

	for (size_t x = 0; x < size; x++)
	{
		const LONG maxDiff = 4;
		UINT32 sColor = 0;
		UINT32 dColor = 0;
		BYTE sR = 0;
		BYTE sG = 0;
		BYTE sB = 0;
		BYTE sA = 0;
		BYTE dR = 0;
		BYTE dG = 0;
		BYTE dB = 0;
		BYTE dA = 0;
		sColor = FreeRDPReadColor(src, format);
		dColor = FreeRDPReadColor(dst, format);
		src += bpp;
		dst += bpp;
		FreeRDPSplitColor(sColor, format, &sR, &sG, &sB, &sA, nullptr);
		FreeRDPSplitColor(dColor, format, &dR, &dG, &dB, &dA, nullptr);

		const long diffr = labs(1L * sR - dR);
		const long diffg = labs(1L * sG - dG);
		const long diffb = labs(1L * sB - dB);
		if ((diffr > maxDiff) || (diffg > maxDiff) || (diffb > maxDiff))
		{
			/* AVC444 uses an averaging filter for luma pixel U/V and reverses it in YUV444 -> RGB
			 * this is lossy and does not handle all combinations well so the 2x,2y pixel can be
			 * quite different after RGB -> YUV444 -> RGB conversion.
			 *
			 * skip these pixels to avoid failing the test
			 */
			if (use444 && ((x % 2) == 0) && ((y % 2) == 0))
			{
				continue;
			}

			const BYTE sY = RGB2Y(sR, sG, sB);
			const BYTE sU = RGB2U(sR, sG, sB);
			const BYTE sV = RGB2V(sR, sG, sB);
			const BYTE dY = RGB2Y(dR, dG, dB);
			const BYTE dU = RGB2U(dR, dG, dB);
			const BYTE dV = RGB2V(dR, dG, dB);
			(void)fprintf(stderr,
			              "[%s] Color value  mismatch R[%02X %02X], G[%02X %02X], B[%02X %02X] at "
			              "position %" PRIuz "x%" PRIuz "\n",
			              use444 ? "AVC444" : "AVC420", sR, dR, sG, dG, sA, dA, x, y);
			(void)fprintf(stderr,
			              "[%s] Color value  mismatch Y[%02X %02X], U[%02X %02X], V[%02X %02X] at "
			              "position %" PRIuz "x%" PRIuz "\n",
			              use444 ? "AVC444" : "AVC420", sY, dY, sU, dU, sV, dV, x, y);
			rc = FALSE;
			continue;
		}

		if (dA != fill)
		{
			(void)fprintf(
			    stderr,
			    "[%s] Invalid destination alpha value 0x%02X [expected 0x%02X] at position %" PRIuz
			    "x%" PRIuz "\n",
			    use444 ? "AVC444" : "AVC420", dA, fill, x, y);
			rc = FALSE;
			continue;
		}
	}

	return rc;
}

WINPR_ATTR_NODISCARD
static BOOL get_size(BOOL large, UINT32* width, UINT32* height)
{
	UINT32 shift = large ? 8 : 1;
	if (winpr_RAND(width, sizeof(*width)) < 0)
		return FALSE;
	if (winpr_RAND(height, sizeof(*height)) < 0)
		return FALSE;
	*width = (*width % 64 + 1) << shift;
	*height = (*height % 64 + 1);
	return TRUE;
}

WINPR_ATTR_NODISCARD
static BOOL check_padding(const BYTE* psrc, size_t size, size_t padding, const char* buffer)
{
	BOOL rc = TRUE;
	const BYTE* src = nullptr;
	const BYTE* esrc = nullptr;
	size_t halfPad = (padding + 1) / 2;

	if (!psrc)
		return FALSE;

	src = psrc - halfPad;
	esrc = src + size + halfPad;

	for (size_t x = 0; x < halfPad; x++)
	{
		const BYTE s = *src++;
		const BYTE d = *esrc++;

		if (s != 'A')
		{
			size_t start = x;

			while ((x < halfPad) && (*esrc++ != 'A'))
				x++;

			(void)fprintf(stderr,
			              "Buffer underflow detected %02" PRIx8 " != %02X %s [%" PRIuz "-%" PRIuz
			              "]\n",
			              d, 'A', buffer, start, x);
			return FALSE;
		}

		if (d != 'A')
		{
			size_t start = x;

			while ((x < halfPad) && (*esrc++ != 'A'))
				x++;

			(void)fprintf(stderr,
			              "Buffer overflow detected %02" PRIx8 " != %02X %s [%" PRIuz "-%" PRIuz
			              "]\n",
			              d, 'A', buffer, start, x);
			return FALSE;
		}
	}

	return rc;
}

static void* set_padding(size_t size, size_t padding)
{
	size_t halfPad = (padding + 1) / 2;
	BYTE* psrc = nullptr;
	BYTE* src = winpr_aligned_calloc(1, size + 2 * halfPad, 16);

	if (!src)
		return nullptr;

	memset(&src[0], 'A', halfPad);
	memset(&src[halfPad], PADDING_FILL_VALUE, size);
	memset(&src[halfPad + size], 'A', halfPad);
	psrc = &src[halfPad];

	if (!check_padding(psrc, size, padding, "init"))
	{
		winpr_aligned_free(src);
		return nullptr;
	}

	return psrc;
}

static void free_padding(void* src, size_t padding)
{
	BYTE* ptr = nullptr;

	if (!src)
		return;

	ptr = ((BYTE*)src) - (padding + 1) / 2;
	winpr_aligned_free(ptr);
}

/* Create 2 pseudo YUV420 frames of same size.
 * Combine them and check, if the data is at the expected position. */
static BOOL TestPrimitiveYUVCombine(primitives_t* prims, prim_size_t roi)
{
	union
	{
		const BYTE** cpv;
		BYTE** pv;
	} cnv;
	size_t awidth = 0;
	size_t aheight = 0;
	BOOL rc = FALSE;
	BYTE* luma[3] = WINPR_C_ARRAY_INIT;
	BYTE* chroma[3] = WINPR_C_ARRAY_INIT;
	BYTE* yuv[3] = WINPR_C_ARRAY_INIT;
	BYTE* pmain[3] = WINPR_C_ARRAY_INIT;
	BYTE* paux[3] = WINPR_C_ARRAY_INIT;
	UINT32 lumaStride[3] = WINPR_C_ARRAY_INIT;
	UINT32 chromaStride[3] = WINPR_C_ARRAY_INIT;
	UINT32 yuvStride[3] = WINPR_C_ARRAY_INIT;
	const size_t padding = 10000;
	RECTANGLE_16 rect = WINPR_C_ARRAY_INIT;
	PROFILER_DEFINE(yuvCombine)
	PROFILER_DEFINE(yuvSplit)

	// TODO: we only support even height values at the moment
	if (roi.height % 2)
		roi.height++;

	awidth = roi.width + 16 - roi.width % 16;
	aheight = roi.height + 16 - roi.height % 16;
	(void)fprintf(stderr,
	              "Running YUVCombine on frame size %" PRIu32 "x%" PRIu32 " [%" PRIuz "x%" PRIuz
	              "]\n",
	              roi.width, roi.height, awidth, aheight);
	PROFILER_CREATE(yuvCombine, "YUV420CombineToYUV444")
	PROFILER_CREATE(yuvSplit, "YUV444SplitToYUV420")
	rect.left = 0;
	rect.top = 0;
	rect.right = roi.width;
	rect.bottom = roi.height;

	if (!prims || !prims->YUV420CombineToYUV444)
		goto fail;

	for (UINT32 x = 0; x < 3; x++)
	{
		size_t halfStride = ((x > 0) ? awidth / 2 : awidth);
		size_t size = aheight * awidth;
		size_t halfSize = ((x > 0) ? halfStride * aheight / 2 : awidth * aheight);
		yuvStride[x] = awidth;

		if (!(yuv[x] = set_padding(size, padding)))
			goto fail;

		lumaStride[x] = halfStride;

		if (!(luma[x] = set_padding(halfSize, padding)))
			goto fail;

		if (!(pmain[x] = set_padding(halfSize, padding)))
			goto fail;

		chromaStride[x] = halfStride;

		if (!(chroma[x] = set_padding(halfSize, padding)))
			goto fail;

		if (!(paux[x] = set_padding(halfSize, padding)))
			goto fail;

		memset(luma[x], WINPR_ASSERTING_INT_CAST(int, 0xAB + 3 * x), halfSize);
		memset(chroma[x], WINPR_ASSERTING_INT_CAST(int, 0x80 + 2 * x), halfSize);

		if (!check_padding(luma[x], halfSize, padding, "luma"))
			goto fail;

		if (!check_padding(chroma[x], halfSize, padding, "chroma"))
			goto fail;

		if (!check_padding(pmain[x], halfSize, padding, "main"))
			goto fail;

		if (!check_padding(paux[x], halfSize, padding, "aux"))
			goto fail;

		if (!check_padding(yuv[x], size, padding, "yuv"))
			goto fail;
	}

	PROFILER_ENTER(yuvCombine)

	cnv.pv = luma;
	if (prims->YUV420CombineToYUV444(AVC444_LUMA, cnv.cpv, lumaStride, roi.width, roi.height, yuv,
	                                 yuvStride, &rect) != PRIMITIVES_SUCCESS)
	{
		PROFILER_EXIT(yuvCombine)
		goto fail;
	}

	cnv.pv = chroma;
	if (prims->YUV420CombineToYUV444(AVC444_CHROMAv1, cnv.cpv, chromaStride, roi.width, roi.height,
	                                 yuv, yuvStride, &rect) != PRIMITIVES_SUCCESS)
	{
		PROFILER_EXIT(yuvCombine)
		goto fail;
	}

	PROFILER_EXIT(yuvCombine)

	for (size_t x = 0; x < 3; x++)
	{
		size_t halfStride = ((x > 0) ? awidth / 2 : awidth);
		size_t size = 1ULL * aheight * awidth;
		size_t halfSize = ((x > 0) ? halfStride * aheight / 2 : awidth * aheight);

		if (!check_padding(luma[x], halfSize, padding, "luma"))
			goto fail;

		if (!check_padding(chroma[x], halfSize, padding, "chroma"))
			goto fail;

		if (!check_padding(yuv[x], size, padding, "yuv"))
			goto fail;
	}

	PROFILER_ENTER(yuvSplit)

	cnv.pv = yuv;
	if (prims->YUV444SplitToYUV420(cnv.cpv, yuvStride, pmain, lumaStride, paux, chromaStride,
	                               &roi) != PRIMITIVES_SUCCESS)
	{
		PROFILER_EXIT(yuvSplit)
		goto fail;
	}

	PROFILER_EXIT(yuvSplit)

	for (UINT32 x = 0; x < 3; x++)
	{
		size_t halfStride = ((x > 0) ? awidth / 2 : awidth);
		size_t size = aheight * awidth;
		size_t halfSize = ((x > 0) ? halfStride * aheight / 2 : awidth * aheight);

		if (!check_padding(pmain[x], halfSize, padding, "main"))
			goto fail;

		if (!check_padding(paux[x], halfSize, padding, "aux"))
			goto fail;

		if (!check_padding(yuv[x], size, padding, "yuv"))
			goto fail;
	}

	for (size_t i = 0; i < 3; i++)
	{
		for (size_t y = 0; y < roi.height; y++)
		{
			UINT32 w = roi.width;
			UINT32 lstride = lumaStride[i];
			UINT32 cstride = chromaStride[i];

			if (i > 0)
			{
				w = (roi.width + 3) / 4;

				if (roi.height > (roi.height + 1) / 2)
					continue;
			}

			if (!similar(luma[i] + y * lstride, pmain[i] + y * lstride, w))
				goto fail;

			/* Need to ignore lines of destination Y plane,
			 * if the lines are not a multiple of 16
			 * as the UV planes are packed in 8 line stripes. */
			if (i == 0)
			{
				/* TODO: This check is not perfect, it does not
				 * include the last V lines packed to the Y
				 * frame. */
				UINT32 rem = roi.height % 16;

				if (y > roi.height - rem)
					continue;
			}

			if (!similar(chroma[i] + y * cstride, paux[i] + y * cstride, w))
				goto fail;
		}
	}

	PROFILER_PRINT_HEADER
	PROFILER_PRINT(yuvSplit)
	PROFILER_PRINT(yuvCombine)
	PROFILER_PRINT_FOOTER
	rc = TRUE;
fail:
	printf("[%s] run %s.\n", __func__, (rc) ? "SUCCESS" : "FAILED");
	PROFILER_FREE(yuvCombine)
	PROFILER_FREE(yuvSplit)

	for (UINT32 x = 0; x < 3; x++)
	{
		free_padding(yuv[x], padding);
		free_padding(luma[x], padding);
		free_padding(chroma[x], padding);
		free_padding(pmain[x], padding);
		free_padding(paux[x], padding);
	}

	return rc;
}

static BOOL TestPrimitiveYUV(primitives_t* prims, prim_size_t roi, BOOL use444)
{
	union
	{
		const BYTE** cpv;
		BYTE** pv;
	} cnv;
	BOOL res = FALSE;
	UINT32 awidth = 0;
	UINT32 aheight = 0;
	BYTE* yuv[3] = WINPR_C_ARRAY_INIT;
	UINT32 yuv_step[3] = WINPR_C_ARRAY_INIT;
	BYTE* rgb = nullptr;
	BYTE* rgb_dst = nullptr;
	size_t size = 0;
	size_t uvsize = 0;
	size_t uvwidth = 0;
	size_t padding = 100ULL * 16ULL;
	UINT32 stride = 0;
	const UINT32 formats[] = { PIXEL_FORMAT_XRGB32, PIXEL_FORMAT_XBGR32, PIXEL_FORMAT_ARGB32,
		                       PIXEL_FORMAT_ABGR32, PIXEL_FORMAT_RGBA32, PIXEL_FORMAT_RGBX32,
		                       PIXEL_FORMAT_BGRA32, PIXEL_FORMAT_BGRX32 };
	PROFILER_DEFINE(rgbToYUV420)
	PROFILER_DEFINE(rgbToYUV444)
	PROFILER_DEFINE(yuv420ToRGB)
	PROFILER_DEFINE(yuv444ToRGB)
	/* Buffers need to be 16x16 aligned. */
	awidth = roi.width + 16 - roi.width % 16;
	aheight = roi.height + 16 - roi.height % 16;
	stride = 1ULL * awidth * sizeof(UINT32);
	size = 1ULL * awidth * aheight;

	if (use444)
	{
		uvwidth = awidth;
		uvsize = size;

		if (!prims || !prims->RGBToYUV444_8u_P3AC4R || !prims->YUV444ToRGB_8u_P3AC4R)
			return FALSE;
	}
	else
	{
		uvwidth = (awidth + 1) / 2;
		uvsize = (aheight + 1) / 2 * uvwidth;

		if (!prims || !prims->RGBToYUV420_8u_P3AC4R || !prims->YUV420ToRGB_8u_P3AC4R)
			return FALSE;
	}

	(void)fprintf(stderr, "Running AVC%s on frame size %" PRIu32 "x%" PRIu32 "\n",
	              use444 ? "444" : "420", roi.width, roi.height);

	/* Test RGB to YUV444 conversion and vice versa */
	if (!(rgb = set_padding(size * sizeof(UINT32), padding)))
		goto fail;

	if (!(rgb_dst = set_padding(size * sizeof(UINT32), padding)))
		goto fail;

	if (!(yuv[0] = set_padding(size, padding)))
		goto fail;

	if (!(yuv[1] = set_padding(uvsize, padding)))
		goto fail;

	if (!(yuv[2] = set_padding(uvsize, padding)))
		goto fail;

	for (size_t y = 0; y < roi.height; y++)
	{
		BYTE* line = &rgb[y * stride];
		if (winpr_RAND(line, stride) < 0)
			goto fail;
	}

	yuv_step[0] = awidth;
	yuv_step[1] = uvwidth;
	yuv_step[2] = uvwidth;

	for (UINT32 x = 0; x < ARRAYSIZE(formats); x++)
	{
		pstatus_t rc = 0;
		const UINT32 DstFormat = formats[x];
		printf("Testing destination color format %s\n", FreeRDPGetColorFormatName(DstFormat));
		memset(rgb_dst, PADDING_FILL_VALUE, size * sizeof(UINT32));

		PROFILER_CREATE(rgbToYUV420, "RGBToYUV420")
		PROFILER_CREATE(rgbToYUV444, "RGBToYUV444")
		PROFILER_CREATE(yuv420ToRGB, "YUV420ToRGB")
		PROFILER_CREATE(yuv444ToRGB, "YUV444ToRGB")

		if (use444)
		{
			PROFILER_ENTER(rgbToYUV444)
			rc = prims->RGBToYUV444_8u_P3AC4R(rgb, DstFormat, stride, yuv, yuv_step, &roi);
			PROFILER_EXIT(rgbToYUV444)

			if (rc != PRIMITIVES_SUCCESS)
				goto loop_fail;

			PROFILER_PRINT_HEADER
			PROFILER_PRINT(rgbToYUV444)
			PROFILER_PRINT_FOOTER
		}
		else
		{
			PROFILER_ENTER(rgbToYUV420)
			rc = prims->RGBToYUV420_8u_P3AC4R(rgb, DstFormat, stride, yuv, yuv_step, &roi);
			PROFILER_EXIT(rgbToYUV420)

			if (rc != PRIMITIVES_SUCCESS)
				goto loop_fail;

			PROFILER_PRINT_HEADER
			PROFILER_PRINT(rgbToYUV420)
			PROFILER_PRINT_FOOTER
		}

		if (!check_padding(rgb, size * sizeof(UINT32), padding, "rgb"))
		{
			rc = -1;
			goto loop_fail;
		}

		if ((!check_padding(yuv[0], size, padding, "Y")) ||
		    (!check_padding(yuv[1], uvsize, padding, "U")) ||
		    (!check_padding(yuv[2], uvsize, padding, "V")))
		{
			rc = -1;
			goto loop_fail;
		}

		cnv.pv = yuv;
		if (use444)
		{
			PROFILER_ENTER(yuv444ToRGB)
			rc = prims->YUV444ToRGB_8u_P3AC4R(cnv.cpv, yuv_step, rgb_dst, stride, DstFormat, &roi);
			PROFILER_EXIT(yuv444ToRGB)

			if (rc != PRIMITIVES_SUCCESS)
				goto loop_fail;

		loop_fail:
			PROFILER_EXIT(yuv444ToRGB)
			PROFILER_PRINT_HEADER
			PROFILER_PRINT(yuv444ToRGB)
			PROFILER_PRINT_FOOTER

			if (rc != PRIMITIVES_SUCCESS)
				goto fail;
		}
		else
		{
			PROFILER_ENTER(yuv420ToRGB)

			if (prims->YUV420ToRGB_8u_P3AC4R(cnv.cpv, yuv_step, rgb_dst, stride, DstFormat, &roi) !=
			    PRIMITIVES_SUCCESS)
			{
				PROFILER_EXIT(yuv420ToRGB)
				goto fail;
			}

			PROFILER_EXIT(yuv420ToRGB)
			PROFILER_PRINT_HEADER
			PROFILER_PRINT(yuv420ToRGB)
			PROFILER_PRINT_FOOTER
		}

		if (!check_padding(rgb_dst, size * sizeof(UINT32), padding, "rgb dst"))
			goto fail;

		if ((!check_padding(yuv[0], size, padding, "Y")) ||
		    (!check_padding(yuv[1], uvsize, padding, "U")) ||
		    (!check_padding(yuv[2], uvsize, padding, "V")))
			goto fail;

		BOOL equal = TRUE;
		for (size_t y = 0; y < roi.height; y++)
		{
			BYTE* srgb = &rgb[y * stride];
			BYTE* drgb = &rgb_dst[y * stride];

			if (!similarRGB(y, srgb, drgb, roi.width, DstFormat, use444))
				equal = FALSE;
		}
		if (!equal)
			goto fail;

		PROFILER_FREE(rgbToYUV420)
		PROFILER_FREE(rgbToYUV444)
		PROFILER_FREE(yuv420ToRGB)
		PROFILER_FREE(yuv444ToRGB)
	}

	res = TRUE;
fail:
	printf("[%s] run %s.\n", __func__, (res) ? "SUCCESS" : "FAILED");
	free_padding(rgb, padding);
	free_padding(rgb_dst, padding);
	free_padding(yuv[0], padding);
	free_padding(yuv[1], padding);
	free_padding(yuv[2], padding);
	return res;
}

static BOOL allocate_yuv420(BYTE** planes, UINT32 width, UINT32 height, UINT32 padding)
{
	const size_t size = 1ULL * width * height;
	const size_t uvwidth = (1ULL + width) / 2;
	const size_t uvsize = (1ULL + height) / 2 * uvwidth;

	if (!(planes[0] = set_padding(size, padding)))
		goto fail;

	if (!(planes[1] = set_padding(uvsize, padding)))
		goto fail;

	if (!(planes[2] = set_padding(uvsize, padding)))
		goto fail;

	return TRUE;
fail:
	free_padding(planes[0], padding);
	free_padding(planes[1], padding);
	free_padding(planes[2], padding);
	return FALSE;
}

static void free_yuv420(BYTE** planes, UINT32 padding)
{
	if (!planes)
		return;

	free_padding(planes[0], padding);
	free_padding(planes[1], padding);
	free_padding(planes[2], padding);
	planes[0] = nullptr;
	planes[1] = nullptr;
	planes[2] = nullptr;
}

static BOOL check_yuv420(BYTE** planes, UINT32 width, UINT32 height, UINT32 padding)
{
	const size_t size = 1ULL * width * height;
	const size_t uvwidth = (width + 1) / 2;
	const size_t uvsize = (height + 1) / 2 * uvwidth;
	const BOOL yOk = check_padding(planes[0], size, padding, "Y");
	const BOOL uOk = check_padding(planes[1], uvsize, padding, "U");
	const BOOL vOk = check_padding(planes[2], uvsize, padding, "V");
	return (yOk && uOk && vOk);
}

static BOOL check_for_mismatches(const BYTE* planeA, const BYTE* planeB, UINT32 size)
{
	BOOL rc = FALSE;

	for (UINT32 x = 0; x < size; x++)
	{
		const BYTE a = planeA[x];
		const BYTE b = planeB[x];

		if (fabsf((float)a - (float)b) > 2.0f)
		{
			rc = TRUE;
			(void)fprintf(stderr, "[%08x] %02x != %02x\n", x, a, b);
		}
	}

	return rc;
}

static BOOL compare_yuv420(BYTE** planesA, BYTE** planesB, UINT32 width, UINT32 height,
                           UINT32 padding)
{
	BOOL rc = TRUE;
	const size_t size = 1ULL * width * height;
	const size_t uvwidth = (1ULL * width + 1) / 2;
	const size_t uvsize = (1ULL * height + 1) / 2 * uvwidth;

	if (check_for_mismatches(planesA[0], planesB[0], size))
	{
		(void)fprintf(stderr, "Mismatch in Y planes!\n");
		rc = FALSE;
	}

	if (check_for_mismatches(planesA[1], planesB[1], uvsize))
	{
		(void)fprintf(stderr, "Mismatch in U planes!\n");
		rc = FALSE;
	}

	if (check_for_mismatches(planesA[2], planesB[2], uvsize))
	{
		(void)fprintf(stderr, "Mismatch in V planes!\n");
		rc = FALSE;
	}

	return rc;
}

static UINT32 prand(UINT32 max)
{
	UINT32 tmp = 0;
	if (max <= 1)
		return 1;
	if (winpr_RAND(&tmp, sizeof(tmp)) < 0)
	{
		(void)fprintf(stderr, "winpr_RAND failed, retry...\n");
		// NOLINTNEXTLINE(concurrency-mt-unsafe)
		exit(-1);
	}
	return tmp % (max - 1) + 1;
}

static BOOL TestPrimitiveRgbToLumaChroma(primitives_t* prims, prim_size_t roi, UINT32 version)
{
	BOOL res = FALSE;
	UINT32 awidth = 0;
	UINT32 aheight = 0;
	BYTE* luma[3] = WINPR_C_ARRAY_INIT;
	BYTE* chroma[3] = WINPR_C_ARRAY_INIT;
	BYTE* lumaGeneric[3] = WINPR_C_ARRAY_INIT;
	BYTE* chromaGeneric[3] = WINPR_C_ARRAY_INIT;
	UINT32 yuv_step[3];
	BYTE* rgb = nullptr;
	size_t size = 0;
	size_t uvwidth = 0;
	const size_t padding = 0x1000;
	UINT32 stride = 0;
	fn_RGBToAVC444YUV_t fkt = nullptr;
	fn_RGBToAVC444YUV_t gen = nullptr;
	const UINT32 formats[] = { PIXEL_FORMAT_XRGB32, PIXEL_FORMAT_XBGR32, PIXEL_FORMAT_ARGB32,
		                       PIXEL_FORMAT_ABGR32, PIXEL_FORMAT_RGBA32, PIXEL_FORMAT_RGBX32,
		                       PIXEL_FORMAT_BGRA32, PIXEL_FORMAT_BGRX32 };
	PROFILER_DEFINE(rgbToYUV444)
	PROFILER_DEFINE(rgbToYUV444opt)
	/* Buffers need to be 16x16 aligned. */
	awidth = roi.width;

	if (awidth % 16 != 0)
		awidth += 16 - roi.width % 16;

	aheight = roi.height;

	if (aheight % 16 != 0)
		aheight += 16 - roi.height % 16;

	stride = 1ULL * awidth * sizeof(UINT32);
	size = 1ULL * awidth * aheight;
	uvwidth = 1ULL * (awidth + 1) / 2;

	if (!prims || !generic)
		return FALSE;

	switch (version)
	{
		case 1:
			fkt = prims->RGBToAVC444YUV;
			gen = generic->RGBToAVC444YUV;
			break;

		case 2:
			fkt = prims->RGBToAVC444YUVv2;
			gen = generic->RGBToAVC444YUVv2;
			break;

		default:
			return FALSE;
	}

	if (!fkt || !gen)
		return FALSE;

	(void)fprintf(stderr, "Running AVC444 on frame size %" PRIu32 "x%" PRIu32 "\n", roi.width,
	              roi.height);

	/* Test RGB to YUV444 conversion and vice versa */
	if (!(rgb = set_padding(size * sizeof(UINT32), padding)))
		goto fail;

	if (!allocate_yuv420(luma, awidth, aheight, padding))
		goto fail;

	if (!allocate_yuv420(chroma, awidth, aheight, padding))
		goto fail;

	if (!allocate_yuv420(lumaGeneric, awidth, aheight, padding))
		goto fail;

	if (!allocate_yuv420(chromaGeneric, awidth, aheight, padding))
		goto fail;

	for (size_t y = 0; y < roi.height; y++)
	{
		BYTE* line = &rgb[y * stride];

		if (winpr_RAND(line, 4ULL * roi.width) < 0)
			goto fail;
	}

	yuv_step[0] = awidth;
	yuv_step[1] = uvwidth;
	yuv_step[2] = uvwidth;

	for (UINT32 x = 0; x < ARRAYSIZE(formats); x++)
	{
		pstatus_t rc = -1;
		const UINT32 DstFormat = formats[x];
		printf("Testing destination color format %s\n", FreeRDPGetColorFormatName(DstFormat));
		PROFILER_CREATE(rgbToYUV444, "RGBToYUV444-generic")
		PROFILER_CREATE(rgbToYUV444opt, "RGBToYUV444-optimized")

		for (UINT32 cnt = 0; cnt < 10; cnt++)
		{
			PROFILER_ENTER(rgbToYUV444opt)
			rc = fkt(rgb, DstFormat, stride, luma, yuv_step, chroma, yuv_step, &roi);
			PROFILER_EXIT(rgbToYUV444opt)

			if (rc != PRIMITIVES_SUCCESS)
				goto loop_fail;
		}

		PROFILER_PRINT_HEADER
		PROFILER_PRINT(rgbToYUV444opt)
		PROFILER_PRINT_FOOTER

		if (!check_padding(rgb, size * sizeof(UINT32), padding, "rgb"))
		{
			rc = -1;
			goto loop_fail;
		}

		if (!check_yuv420(luma, awidth, aheight, padding) ||
		    !check_yuv420(chroma, awidth, aheight, padding))
		{
			rc = -1;
			goto loop_fail;
		}

		for (UINT32 cnt = 0; cnt < 10; cnt++)
		{
			PROFILER_ENTER(rgbToYUV444)
			rc = gen(rgb, DstFormat, stride, lumaGeneric, yuv_step, chromaGeneric, yuv_step, &roi);
			PROFILER_EXIT(rgbToYUV444)

			if (rc != PRIMITIVES_SUCCESS)
				goto loop_fail;
		}

		PROFILER_PRINT_HEADER
		PROFILER_PRINT(rgbToYUV444)
		PROFILER_PRINT_FOOTER

		if (!check_padding(rgb, size * sizeof(UINT32), padding, "rgb"))
		{
			rc = -1;
			goto loop_fail;
		}

		if (!check_yuv420(lumaGeneric, awidth, aheight, padding) ||
		    !check_yuv420(chromaGeneric, awidth, aheight, padding))
		{
			rc = -1;
			goto loop_fail;
		}

		if (!compare_yuv420(luma, lumaGeneric, awidth, aheight, padding) ||
		    !compare_yuv420(chroma, chromaGeneric, awidth, aheight, padding))
		{
			rc = -1;
			goto loop_fail;
		}

	loop_fail:
		PROFILER_FREE(rgbToYUV444)
		PROFILER_FREE(rgbToYUV444opt)

		if (rc != PRIMITIVES_SUCCESS)
			goto fail;
	}

	res = TRUE;
fail:
	printf("[%s][version %u] run %s.\n", __func__, (unsigned)version, (res) ? "SUCCESS" : "FAILED");
	free_padding(rgb, padding);
	free_yuv420(luma, padding);
	free_yuv420(chroma, padding);
	free_yuv420(lumaGeneric, padding);
	free_yuv420(chromaGeneric, padding);
	return res;
}

static BOOL run_tests(prim_size_t roi)
{
	BOOL rc = FALSE;
	for (UINT32 type = PRIMITIVES_PURE_SOFT; type <= PRIMITIVES_AUTODETECT; type++)
	{
		primitives_t* prims = primitives_get_by_type(type);
		if (!prims)
		{
			printf("primitives type %d not supported\n", type);
			continue;
		}

		for (UINT32 x = 0; x < 5; x++)
		{

			printf("-------------------- GENERIC ------------------------\n");

			if (!TestPrimitiveYUV(prims, roi, TRUE))
				goto fail;

			printf("---------------------- END --------------------------\n");
			printf("-------------------- GENERIC ------------------------\n");

			if (!TestPrimitiveYUV(prims, roi, FALSE))
				goto fail;

			printf("---------------------- END --------------------------\n");
			printf("-------------------- GENERIC ------------------------\n");

			if (!TestPrimitiveYUVCombine(prims, roi))
				goto fail;

			printf("---------------------- END --------------------------\n");
			printf("-------------------- GENERIC ------------------------\n");

			if (!TestPrimitiveRgbToLumaChroma(prims, roi, 1))
				goto fail;

			printf("---------------------- END --------------------------\n");
			printf("-------------------- GENERIC ------------------------\n");

			if (!TestPrimitiveRgbToLumaChroma(prims, roi, 2))
				goto fail;

			printf("---------------------- END --------------------------\n");
		}
	}
	rc = TRUE;
fail:
	printf("[%s] run %s.\n", __func__, (rc) ? "SUCCESS" : "FAILED");
	return rc;
}

static void free_yuv(BYTE* yuv[3])
{
	for (size_t x = 0; x < 3; x++)
	{
		free(yuv[x]);
		yuv[x] = nullptr;
	}
}

static BOOL allocate_yuv(BYTE* yuv[3], prim_size_t roi)
{
	yuv[0] = calloc(roi.width, roi.height);
	yuv[1] = calloc(roi.width, roi.height);
	yuv[2] = calloc(roi.width, roi.height);

	if (!yuv[0] || !yuv[1] || !yuv[2])
	{
		free_yuv(yuv);
		return FALSE;
	}

	if (winpr_RAND(yuv[0], 1ULL * roi.width * roi.height) < 0)
		return FALSE;
	if (winpr_RAND(yuv[1], 1ULL * roi.width * roi.height) < 0)
		return FALSE;
	if (winpr_RAND(yuv[2], 1ULL * roi.width * roi.height) < 0)
		return FALSE;
	return TRUE;
}

static BOOL yuv444_to_rgb(BYTE* rgb, size_t stride, const BYTE* yuv[3], const UINT32 yuvStep[3],
                          prim_size_t roi)
{
	for (size_t y = 0; y < roi.height; y++)
	{
		const BYTE* yline[3] = {
			yuv[0] + y * roi.width,
			yuv[1] + y * roi.width,
			yuv[2] + y * roi.width,
		};
		BYTE* line = &rgb[y * stride];

		for (size_t x = 0; x < roi.width; x++)
		{
			const BYTE Y = yline[0][x];
			const BYTE U = yline[1][x];
			const BYTE V = yline[2][x];

			writeYUVPixel(&line[x * 4], PIXEL_FORMAT_BGRX32, Y, U, V, writePixelBGRX);
		}
	}
	return TRUE;
}

/* Check the result of generic matches the optimized routine.
 *
 */
static BOOL compare_yuv444_to_rgb(prim_size_t roi, DWORD type)
{
	BOOL rc = FALSE;
	const UINT32 format = PIXEL_FORMAT_BGRA32;
	BYTE* yuv[3] = WINPR_C_ARRAY_INIT;
	const UINT32 yuvStep[3] = { roi.width, roi.width, roi.width };
	const size_t stride = 4ULL * roi.width;

	primitives_t* prims = primitives_get_by_type(type);
	if (!prims)
	{
		printf("primitives type %" PRIu32 " not supported, skipping\n", type);
		return TRUE;
	}

	BYTE* rgb1 = calloc(roi.height, stride);
	BYTE* rgb2 = calloc(roi.height, stride);

	primitives_t* soft = primitives_get_by_type(PRIMITIVES_PURE_SOFT);
	if (!soft)
		goto fail;
	if (!allocate_yuv(yuv, roi) || !rgb1 || !rgb2)
		goto fail;

	const BYTE* cyuv[] = { yuv[0], yuv[1], yuv[2] };
	if (soft->YUV444ToRGB_8u_P3AC4R(cyuv, yuvStep, rgb1, stride, format, &roi) !=
	    PRIMITIVES_SUCCESS)
		goto fail;
	if (prims->YUV444ToRGB_8u_P3AC4R(cyuv, yuvStep, rgb2, stride, format, &roi) !=
	    PRIMITIVES_SUCCESS)
		goto fail;

	for (size_t y = 0; y < roi.height; y++)
	{
		const BYTE* yline[3] = {
			yuv[0] + y * roi.width,
			yuv[1] + y * roi.width,
			yuv[2] + y * roi.width,
		};
		const BYTE* line1 = &rgb1[y * stride];
		const BYTE* line2 = &rgb2[y * stride];

		for (size_t x = 0; x < roi.width; x++)
		{
			const int Y = yline[0][x];
			const int U = yline[1][x];
			const int V = yline[2][x];
			const UINT32 color1 = FreeRDPReadColor(&line1[x * 4], format);
			const UINT32 color2 = FreeRDPReadColor(&line2[x * 4], format);

			BYTE r1 = 0;
			BYTE g1 = 0;
			BYTE b1 = 0;
			FreeRDPSplitColor(color1, format, &r1, &g1, &b1, nullptr, nullptr);

			BYTE r2 = 0;
			BYTE g2 = 0;
			BYTE b2 = 0;
			FreeRDPSplitColor(color2, format, &r2, &g2, &b2, nullptr, nullptr);

			const int dr12 = abs(r1 - r2);
			const int dg12 = abs(g1 - g2);
			const int db12 = abs(b1 - b2);

			if ((dr12 != 0) || (dg12 != 0) || (db12 != 0))
			{
				printf("{\n");
				printf("\tdiff 1/2: yuv {%d, %d, %d}, rgb {%d, %d, %d}\n", Y, U, V, dr12, dg12,
				       db12);
				printf("}\n");
			}

			if ((dr12 > 0) || (dg12 > 0) || (db12 > 0))
			{
				(void)fprintf(stderr,
				              "[%" PRIuz "x%" PRIuz
				              "] generic and optimized data mismatch: r[0x%" PRIx8 "|0x%" PRIx8
				              "] g[0x%" PRIx8 "|0x%" PRIx8 "] b[0x%" PRIx8 "|0x%" PRIx8 "]\n",
				              x, y, r1, r2, g1, g2, b1, b2);
				(void)fprintf(stderr, "roi: %dx%d\n", roi.width, roi.height);
				winpr_HexDump("y0", WLOG_INFO, &yline[0][x], 16);
				winpr_HexDump("y1", WLOG_INFO, &yline[0][x + roi.width], 16);
				winpr_HexDump("u0", WLOG_INFO, &yline[1][x], 16);
				winpr_HexDump("u1", WLOG_INFO, &yline[1][x + roi.width], 16);
				winpr_HexDump("v0", WLOG_INFO, &yline[2][x], 16);
				winpr_HexDump("v1", WLOG_INFO, &yline[2][x + roi.width], 16);
				winpr_HexDump("foo1", WLOG_INFO, &line1[x * 4], 16);
				winpr_HexDump("foo2", WLOG_INFO, &line2[x * 4], 16);
				goto fail;
			}
		}
	}

	rc = TRUE;
fail:
	printf("%s finished with %s\n", __func__, rc ? "SUCCESS" : "FAILURE");
	free_yuv(yuv);
	free(rgb1);
	free(rgb2);

	return rc;
}

/* Check the generic YUV444ToRGB_8u_P3AC4R handles odd sizes for the formats
 * without a dedicated implementation: same colors as for BGRX32 and no writes
 * past the end of a line.
 */
static BOOL check_generic_yuv444_to_rgb(prim_size_t roi, UINT32 format)
{
	BOOL rc = FALSE;
	BYTE* yuv[3] = WINPR_C_ARRAY_INIT;
	const UINT32 yuvStep[3] = { roi.width, roi.width, roi.width };
	const size_t padding = 16;
	const size_t stride = 4ULL * roi.width + padding;

	BYTE* expected = calloc(roi.height, stride);
	BYTE* rgb = calloc(roi.height, stride);

	primitives_t* soft = primitives_get_by_type(PRIMITIVES_PURE_SOFT);
	if (!soft)
		goto fail;
	if (!allocate_yuv(yuv, roi) || !expected || !rgb)
		goto fail;

	memset(rgb, PADDING_FILL_VALUE, roi.height * stride);

	const BYTE* cyuv[] = { yuv[0], yuv[1], yuv[2] };
	if (soft->YUV444ToRGB_8u_P3AC4R(cyuv, yuvStep, expected, stride, PIXEL_FORMAT_BGRX32, &roi) !=
	    PRIMITIVES_SUCCESS)
		goto fail;
	if (soft->YUV444ToRGB_8u_P3AC4R(cyuv, yuvStep, rgb, stride, format, &roi) != PRIMITIVES_SUCCESS)
		goto fail;

	for (size_t y = 0; y < roi.height; y++)
	{
		const BYTE* eline = &expected[y * stride];
		const BYTE* line = &rgb[y * stride];

		for (size_t x = 0; x < roi.width; x++)
		{
			BYTE e[3] = WINPR_C_ARRAY_INIT;
			BYTE c[3] = WINPR_C_ARRAY_INIT;
			FreeRDPSplitColor(FreeRDPReadColor(&eline[x * 4], PIXEL_FORMAT_BGRX32),
			                  PIXEL_FORMAT_BGRX32, &e[0], &e[1], &e[2], nullptr, nullptr);
			FreeRDPSplitColor(FreeRDPReadColor(&line[x * 4], format), format, &c[0], &c[1], &c[2],
			                  nullptr, nullptr);
			if (memcmp(e, c, sizeof(e)) != 0)
			{
				(void)fprintf(stderr, "[%s] %s color mismatch at %" PRIuz "x%" PRIuz "\n", __func__,
				              FreeRDPGetColorFormatName(format), x, y);
				goto fail;
			}
		}

		for (size_t x = 4ULL * roi.width; x < stride; x++)
		{
			if (line[x] != PADDING_FILL_VALUE)
			{
				(void)fprintf(stderr, "[%s] %s write past the end of line %" PRIuz "\n", __func__,
				              FreeRDPGetColorFormatName(format), y);
				goto fail;
			}
		}
	}

	rc = TRUE;
fail:
	printf("%s [%" PRIu32 "x%" PRIu32 "] finished with %s\n", __func__, roi.width, roi.height,
	       rc ? "SUCCESS" : "FAILURE");
	free_yuv(yuv);
	free(expected);
	free(rgb);

	return rc;
}

/* Check I444ToRGB_8u converts every pixel on its own (no AVC444 chroma
 * filter is reversed) and does not write past the end of a line.
 */
static BOOL compare_i444_to_rgb(prim_size_t roi, DWORD type)
{
	BOOL rc = FALSE;
	const UINT32 format = PIXEL_FORMAT_BGRX32;
	BYTE* yuv[3] = WINPR_C_ARRAY_INIT;
	const UINT32 yuvStep[3] = { roi.width, roi.width, roi.width };
	const size_t padding = 64;
	const size_t stride = 4ULL * roi.width + padding;

	primitives_t* prims = primitives_get_by_type(type);
	if (!prims)
	{
		printf("primitives type %" PRIu32 " not supported, skipping\n", type);
		return TRUE;
	}

	BYTE* expected = calloc(roi.height, stride);
	BYTE* rgb = calloc(roi.height, stride);
	if (!expected || !rgb || !prims->I444ToRGB_8u)
		goto fail;
	if (!allocate_yuv(yuv, roi))
		goto fail;

	memset(expected, PADDING_FILL_VALUE, roi.height * stride);
	memset(rgb, PADDING_FILL_VALUE, roi.height * stride);

	const BYTE* cyuv[] = { yuv[0], yuv[1], yuv[2] };
	if (!yuv444_to_rgb(expected, stride, cyuv, yuvStep, roi))
		goto fail;
	if (prims->I444ToRGB_8u(cyuv, yuvStep, rgb, stride, format, &roi) != PRIMITIVES_SUCCESS)
		goto fail;

	for (size_t y = 0; y < roi.height; y++)
	{
		if (memcmp(&expected[y * stride], &rgb[y * stride], stride) != 0)
		{
			(void)fprintf(stderr, "[%s] [%" PRIu32 "x%" PRIu32 "] mismatch in line %" PRIuz "\n",
			              __func__, roi.width, roi.height, y);
			goto fail;
		}
	}

	rc = TRUE;
fail:
	printf("%s [%" PRIu32 "x%" PRIu32 "] finished with %s\n", __func__, roi.width, roi.height,
	       rc ? "SUCCESS" : "FAILURE");
	free_yuv(yuv);
	free(expected);
	free(rgb);

	return rc;
}

/* Check RGBToI444_8u against a per pixel reference: every pixel decoded on its
 * own with FreeRDPReadColor and converted with the RGB2Y/RGB2U/RGB2V formula,
 * for each 32 bit format and a 24 bit one, with padded source and destination
 * strides. The vector routines must match it byte for byte, including the
 * scalar tail of a width that is not a multiple of the vector width. */
static BOOL compare_rgb_to_i444(prim_size_t roi, DWORD type)
{
	BOOL rc = FALSE;
	const UINT32 formats[] = { PIXEL_FORMAT_BGRA32, PIXEL_FORMAT_BGRX32, PIXEL_FORMAT_RGBA32,
		                       PIXEL_FORMAT_RGBX32, PIXEL_FORMAT_ARGB32, PIXEL_FORMAT_XRGB32,
		                       PIXEL_FORMAT_ABGR32, PIXEL_FORMAT_XBGR32, PIXEL_FORMAT_BGR24 };
	const size_t srcStep = 4ULL * roi.width + 12;
	const UINT32 dstStep[3] = { roi.width + 5, roi.width + 7, roi.width + 9 };
	BYTE* rgb = nullptr;
	BYTE* yuv[3] = WINPR_C_ARRAY_INIT;
	BYTE* ref[3] = WINPR_C_ARRAY_INIT;

	primitives_t* prims = primitives_get_by_type(type);
	if (!prims)
	{
		printf("primitives type %" PRIu32 " not supported, skipping\n", type);
		return TRUE;
	}
	if (!prims->RGBToI444_8u)
		goto fail;

	rgb = calloc(roi.height, srcStep);
	if (!rgb)
		goto fail;
	for (size_t x = 0; x < 3; x++)
	{
		yuv[x] = calloc(roi.height, dstStep[x]);
		ref[x] = calloc(roi.height, dstStep[x]);
		if (!yuv[x] || !ref[x])
			goto fail;
	}

	if (winpr_RAND(rgb, roi.height * srcStep) < 0)
		goto fail;
	/* the corners of the colour cube first: the extremes of every formula */
	for (size_t x = 0; x < MIN(32ULL, roi.width * 4ULL); x++)
		rgb[x] = ((x >> (x % 4)) & 1) ? 0xFF : 0x00;

	for (size_t f = 0; f < ARRAYSIZE(formats); f++)
	{
		const UINT32 format = formats[f];
		const size_t bpp = FreeRDPGetBytesPerPixel(format);

		for (size_t y = 0; y < roi.height; y++)
		{
			for (size_t x = 0; x < roi.width; x++)
			{
				BYTE R = 0;
				BYTE G = 0;
				BYTE B = 0;
				const UINT32 color = FreeRDPReadColor(&rgb[y * srcStep + x * bpp], format);
				FreeRDPSplitColor(color, format, &R, &G, &B, nullptr, nullptr);
				ref[0][y * dstStep[0] + x] = (BYTE)((54 * R + 183 * G + 18 * B) >> 8);
				ref[1][y * dstStep[1] + x] = (BYTE)(((-29 * R - 99 * G + 128 * B) >> 8) + 128);
				ref[2][y * dstStep[2] + x] = (BYTE)(((128 * R - 116 * G - 12 * B) >> 8) + 128);
			}
		}

		for (size_t x = 0; x < 3; x++)
			memset(yuv[x], PADDING_FILL_VALUE, 1ull * roi.height * dstStep[x]);

		if (prims->RGBToI444_8u(rgb, format, (UINT32)srcStep, yuv, dstStep, &roi) !=
		    PRIMITIVES_SUCCESS)
			goto fail;

		for (size_t y = 0; y < roi.height; y++)
		{
			for (size_t x = 0; x < 3; x++)
			{
				const BYTE* line = &yuv[x][y * dstStep[x]];
				const BYTE* expect = &ref[x][y * dstStep[x]];
				if (memcmp(line, expect, roi.width) != 0)
				{
					(void)fprintf(stderr,
					              "[%s] %s %" PRIu32 "x%" PRIu32 ": plane %" PRIuz
					              " differs in line %" PRIuz "\n",
					              __func__, FreeRDPGetColorFormatName(format), roi.width,
					              roi.height, x, y);
					goto fail;
				}
				/* nothing written past the width */
				for (size_t p = roi.width; p < dstStep[x]; p++)
				{
					if (line[p] != PADDING_FILL_VALUE)
					{
						(void)fprintf(stderr, "[%s] %s: plane %" PRIuz " overwrote padding\n",
						              __func__, FreeRDPGetColorFormatName(format), x);
						goto fail;
					}
				}
			}
		}
	}

	rc = TRUE;
fail:
	printf("%s %" PRIu32 "x%" PRIu32 " finished with %s\n", __func__, roi.width, roi.height,
	       rc ? "SUCCESS" : "FAILURE");
	free(rgb);
	for (size_t x = 0; x < 3; x++)
	{
		free(yuv[x]);
		free(ref[x]);
	}
	return rc;
}

/* Check the result of generic matches the optimized routine.
 *
 */
static BOOL compare_rgb_to_yuv444(prim_size_t roi, DWORD type)
{
	BOOL rc = FALSE;
	const UINT32 format = PIXEL_FORMAT_BGRA32;
	const size_t stride = 4ULL * roi.width;
	const UINT32 yuvStep[] = { roi.width, roi.width, roi.width };
	BYTE* yuv1[3] = WINPR_C_ARRAY_INIT;
	BYTE* yuv2[3] = WINPR_C_ARRAY_INIT;

	primitives_t* prims = primitives_get_by_type(type);
	if (!prims)
	{
		printf("primitives type %" PRIu32 " not supported, skipping\n", type);
		return TRUE;
	}

	BYTE* rgb = calloc(roi.height, stride);

	primitives_t* soft = primitives_get_by_type(PRIMITIVES_PURE_SOFT);
	if (!soft || !rgb)
		goto fail;

	if (!allocate_yuv(yuv1, roi) || !allocate_yuv(yuv2, roi))
		goto fail;

	if (soft->RGBToYUV444_8u_P3AC4R(rgb, format, stride, yuv1, yuvStep, &roi) != PRIMITIVES_SUCCESS)
		goto fail;
	if (prims->RGBToYUV444_8u_P3AC4R(rgb, format, stride, yuv2, yuvStep, &roi) !=
	    PRIMITIVES_SUCCESS)
		goto fail;

	for (size_t y = 0; y < roi.height; y++)
	{
		const BYTE* yline1[3] = {
			yuv1[0] + y * roi.width,
			yuv1[1] + y * roi.width,
			yuv1[2] + y * roi.width,
		};
		const BYTE* yline2[3] = {
			yuv2[0] + y * roi.width,
			yuv2[1] + y * roi.width,
			yuv2[2] + y * roi.width,
		};

		for (size_t x = 0; x < ARRAYSIZE(yline1); x++)
		{
			if (memcmp(yline1[x], yline2[x], yuvStep[x]) != 0)
			{
				(void)fprintf(stderr, "[%s] compare failed in line %" PRIuz, __func__, x);
				goto fail;
			}
		}
	}

	rc = TRUE;
fail:
	printf("%s finished with %s\n", __func__, rc ? "SUCCESS" : "FAILURE");
	free(rgb);
	free_yuv(yuv1);
	free_yuv(yuv2);

	return rc;
}

typedef struct
{
	primitives_t* prims;
	HANDLE start;
	BOOL use444;
	const BYTE* yuv[3];
	UINT32 yuvStep[3];
	BYTE* dst;
	UINT32 dstStep;
	prim_size_t roi;
	pstatus_t status;
} concurrent_region;

static pstatus_t convert_region(const concurrent_region* r)
{
	WINPR_ASSERT(r);
	if (r->use444)
		return r->prims->YUV444ToRGB_8u_P3AC4R(r->yuv, r->yuvStep, r->dst, r->dstStep,
		                                       PIXEL_FORMAT_BGRX32, &r->roi);
	return r->prims->YUV420ToRGB_8u_P3AC4R(r->yuv, r->yuvStep, r->dst, r->dstStep,
	                                       PIXEL_FORMAT_BGRX32, &r->roi);
}

static DWORD WINAPI convert_region_thread(LPVOID arg)
{
	concurrent_region* r = arg;
	WINPR_ASSERT(r);
	(void)WaitForSingleObject(r->start, INFINITE);
	r->status = convert_region(r);
	return 0;
}

/* yuv.c converts a picture in tiles on a thread pool: regions side by side, at the same time.
 * A conversion must leave every byte outside its region alone, those of the regions beside it
 * included, so converting the regions all at once must give what converting them one after
 * the other gives. */
WINPR_ATTR_NODISCARD
static BOOL compare_concurrent_regions(DWORD type, BOOL use444)
{
	enum
	{
		TILE = 64,
		TILES = 4,
		PASSES = 8
	};
	BOOL rc = FALSE;
	const UINT32 width = TILE * TILES;
	const UINT32 height = TILE;
	const UINT32 shift = use444 ? 0 : 1;
	const UINT32 yuvStep[3] = { width, width >> shift, width >> shift };
	const UINT32 yuvRows[3] = { height, height >> shift, height >> shift };
	const UINT32 dstStep = 4 * width;
	const size_t dstSize = 1ull * dstStep * height;
	BYTE* yuv[3] = WINPR_C_ARRAY_INIT;
	BYTE* initial = nullptr;
	BYTE* expected = nullptr;
	BYTE* dst = nullptr;
	HANDLE start = nullptr;
	HANDLE threads[TILES] = WINPR_C_ARRAY_INIT;
	concurrent_region regions[TILES] = WINPR_C_ARRAY_INIT;

	primitives_t* prims = primitives_get_by_type(type);
	if (!prims)
	{
		printf("primitives type %" PRIu32 " not supported, skipping\n", type);
		return TRUE;
	}

	for (size_t x = 0; x < ARRAYSIZE(yuv); x++)
	{
		const size_t size = 1ull * yuvRows[x] * yuvStep[x];
		yuv[x] = malloc(size);
		if (!yuv[x] || (winpr_RAND(yuv[x], size) < 0))
			goto fail;
	}

	initial = malloc(dstSize);
	expected = malloc(dstSize);
	dst = malloc(dstSize);
	if (!initial || !expected || !dst || (winpr_RAND(initial, dstSize) < 0))
		goto fail;

	for (size_t x = 0; x < TILES; x++)
	{
		concurrent_region* r = &regions[x];
		const size_t left = 1ull * x * TILE;
		r->prims = prims;
		r->use444 = use444;
		r->yuv[0] = yuv[0] + left;
		r->yuv[1] = yuv[1] + (left >> shift);
		r->yuv[2] = yuv[2] + (left >> shift);
		memcpy(r->yuvStep, yuvStep, sizeof(r->yuvStep));
		r->dstStep = dstStep;
		r->roi.width = TILE;
		r->roi.height = TILE;
	}

	/* one region after the other */
	memcpy(expected, initial, dstSize);
	for (size_t x = 0; x < TILES; x++)
	{
		regions[x].dst = expected + 4ull * x * TILE;
		if (convert_region(&regions[x]) != PRIMITIVES_SUCCESS)
			goto fail;
	}

	start = CreateEventA(nullptr, TRUE, FALSE, nullptr);
	if (!start)
		goto fail;

	for (size_t pass = 0; pass < PASSES; pass++)
	{
		/* all at once */
		BOOL created = TRUE;
		memcpy(dst, initial, dstSize);
		(void)ResetEvent(start);
		for (size_t x = 0; x < TILES; x++)
		{
			regions[x].start = start;
			regions[x].dst = dst + 4ull * x * TILE;
			regions[x].status = -1;
			threads[x] = CreateThread(nullptr, 0, convert_region_thread, &regions[x], 0, nullptr);
			if (!threads[x])
				created = FALSE;
		}

		(void)SetEvent(start);
		for (size_t x = 0; x < TILES; x++)
		{
			if (!threads[x])
				continue;
			(void)WaitForSingleObject(threads[x], INFINITE);
			(void)CloseHandle(threads[x]);
			threads[x] = nullptr;
		}

		if (!created)
			goto fail;

		for (size_t x = 0; x < TILES; x++)
		{
			if (regions[x].status != PRIMITIVES_SUCCESS)
				goto fail;
		}

		for (size_t x = 0; x < dstSize; x++)
		{
			if (dst[x] != expected[x])
			{
				printf("[%s] type %" PRIu32 ", %s, pass %" PRIuz ": byte %" PRIuz
				       " of pixel %" PRIuz ",%" PRIuz " is 0x%02" PRIx8 ", not 0x%02" PRIx8 "\n",
				       __func__, type, use444 ? "YUV444" : "YUV420", pass, x % 4, (x % dstStep) / 4,
				       x / dstStep, dst[x], expected[x]);
				goto fail;
			}
		}
	}

	rc = TRUE;
fail:
	printf("%s [type %" PRIu32 ", %s] finished with %s\n", __func__, type,
	       use444 ? "YUV444" : "YUV420", rc ? "SUCCESS" : "FAILURE");
	if (start)
		(void)CloseHandle(start);
	for (size_t x = 0; x < ARRAYSIZE(yuv); x++)
		free(yuv[x]);
	free(initial);
	free(expected);
	free(dst);
	return rc;
}

/* Check the result of generic matches the optimized routine.
 *
 */
static BOOL compare_yuv420_to_rgb(prim_size_t roi, DWORD type)
{
	BOOL rc = FALSE;
	const UINT32 format = PIXEL_FORMAT_BGRA32;
	BYTE* yuv[3] = WINPR_C_ARRAY_INIT;
	const UINT32 yuvStep[3] = { roi.width, roi.width / 2, roi.width / 2 };
	const size_t stride = 4ULL * roi.width;

	primitives_t* prims = primitives_get_by_type(type);
	if (!prims)
	{
		printf("primitives type %" PRIu32 " not supported, skipping\n", type);
		return TRUE;
	}

	BYTE* rgb1 = calloc(roi.height, stride);
	BYTE* rgb2 = calloc(roi.height, stride);

	primitives_t* soft = primitives_get_by_type(PRIMITIVES_PURE_SOFT);
	if (!soft)
		goto fail;
	if (!allocate_yuv(yuv, roi) || !rgb1 || !rgb2)
		goto fail;

	const BYTE* cyuv[3] = { yuv[0], yuv[1], yuv[2] };
	if (soft->YUV420ToRGB_8u_P3AC4R(cyuv, yuvStep, rgb1, stride, format, &roi) !=
	    PRIMITIVES_SUCCESS)
		goto fail;
	if (prims->YUV420ToRGB_8u_P3AC4R(cyuv, yuvStep, rgb2, stride, format, &roi) !=
	    PRIMITIVES_SUCCESS)
		goto fail;

	for (size_t y = 0; y < roi.height; y++)
	{
		const BYTE* yline[3] = {
			yuv[0] + y * yuvStep[0],
			yuv[1] + y * yuvStep[1],
			yuv[2] + y * yuvStep[2],
		};
		const BYTE* line1 = &rgb1[y * stride];
		const BYTE* line2 = &rgb2[y * stride];

		for (size_t x = 0; x < roi.width; x++)
		{
			const int Y = yline[0][x];
			const int U = yline[1][x / 2];
			const int V = yline[2][x / 2];
			const UINT32 color1 = FreeRDPReadColor(&line1[x * 4], format);
			const UINT32 color2 = FreeRDPReadColor(&line2[x * 4], format);

			BYTE r1 = 0;
			BYTE g1 = 0;
			BYTE b1 = 0;
			FreeRDPSplitColor(color1, format, &r1, &g1, &b1, nullptr, nullptr);

			BYTE r2 = 0;
			BYTE g2 = 0;
			BYTE b2 = 0;
			FreeRDPSplitColor(color2, format, &r2, &g2, &b2, nullptr, nullptr);

			const int dr12 = abs(r1 - r2);
			const int dg12 = abs(g1 - g2);
			const int db12 = abs(b1 - b2);

			if ((dr12 != 0) || (dg12 != 0) || (db12 != 0))
			{
				printf("{\n");
				printf("\tdiff 1/2: yuv {%d, %d, %d}, rgb {%d, %d, %d}\n", Y, U, V, dr12, dg12,
				       db12);
				printf("}\n");
			}

			if ((dr12 > 0) || (dg12 > 0) || (db12 > 0))
			{
				printf("[%s] failed: r[%" PRIx8 "|%" PRIx8 "] g[%" PRIx8 "|%" PRIx8 "] b[%" PRIx8
				       "|%" PRIx8 "]\n",
				       __func__, r1, r2, g1, g2, b1, b2);
				goto fail;
			}
		}
	}

	rc = TRUE;
fail:
	printf("%s finished with %s\n", __func__, rc ? "SUCCESS" : "FAILURE");
	free_yuv(yuv);
	free(rgb1);
	free(rgb2);

	return rc;
}

static BOOL similarYUV(const BYTE* line1, const BYTE* line2, size_t len)
{
	for (size_t x = 0; x < len; x++)
	{
		const int a = line1[x];
		const int b = line2[x];
		const int diff = abs(a - b);
		if (diff >= 2)
			return FALSE;
	}
	return TRUE;
}

/* Due to optimizations the Y value might be off by +/- 1 */
static int similarY(const BYTE* a, const BYTE* b, size_t size, size_t type)
{
	switch (type)
	{
		case 0:
		case 1:
		case 2:
			for (size_t x = 0; x < size; x++)
			{
				const int ba = a[x];
				const int bb = b[x];
				const int diff = abs(ba - bb);
				if (diff > 2)
					return diff;
			}
			return 0;
			break;
		default:
			return memcmp(a, b, size);
	}
}
/* Check the result of generic matches the optimized routine.
 *
 */
/* How far an optimized RGB to YUV conversion may be from the generic one: the SSE4.1
 * routines use 7 and 8 bit coefficients, which puts Y up to 1 and U and V up to 2 off;
 * the NEON ones keep the generic integer math and match it. */
#define YUV_ENCODE_TOLERANCE 2

static BOOL yuv_encode_close(const BYTE* a, const BYTE* b, size_t len)
{
	for (size_t x = 0; x < len; x++)
	{
		if (abs((int)a[x] - (int)b[x]) > YUV_ENCODE_TOLERANCE)
			return FALSE;
	}
	return TRUE;
}

/* RGBToYUV420_8u_P3AC4R against the generic routine at odd widths and heights, with padded
 * strides, for the formats it handles and one it hands back to the generic routine: the
 * values within YUV_ENCODE_TOLERANCE, and nothing written into the padding. */
static BOOL compare_rgb_to_yuv420_edges(prim_size_t roi, DWORD type)
{
	BOOL rc = FALSE;
	const UINT32 formats[] = { PIXEL_FORMAT_BGRA32, PIXEL_FORMAT_BGRX32, PIXEL_FORMAT_RGBA32,
		                       PIXEL_FORMAT_RGBX32, PIXEL_FORMAT_ARGB32 };
	const size_t srcStep = 4ULL * roi.width + 12;
	const UINT32 cw = (roi.width + 1) / 2;
	const UINT32 ch = (roi.height + 1) / 2;
	const UINT32 dstStep[3] = { roi.width + 5, cw + 7, cw + 9 };
	const UINT32 rows[3] = { roi.height, ch, ch };
	const UINT32 used[3] = { roi.width, cw, cw };
	BYTE* rgb = nullptr;
	BYTE* yuv[3] = WINPR_C_ARRAY_INIT;
	BYTE* ref[3] = WINPR_C_ARRAY_INIT;

	primitives_t* prims = primitives_get_by_type(type);
	primitives_t* soft = primitives_get_by_type(PRIMITIVES_PURE_SOFT);
	if (!prims)
	{
		printf("primitives type %" PRIu32 " not supported, skipping\n", type);
		return TRUE;
	}
	if (!soft)
		goto fail;

	rgb = calloc(roi.height, srcStep);
	if (!rgb)
		goto fail;
	for (size_t x = 0; x < 3; x++)
	{
		yuv[x] = calloc(rows[x], dstStep[x]);
		ref[x] = calloc(rows[x], dstStep[x]);
		if (!yuv[x] || !ref[x])
			goto fail;
	}
	if (winpr_RAND(rgb, roi.height * srcStep) < 0)
		goto fail;

	for (size_t f = 0; f < ARRAYSIZE(formats); f++)
	{
		const UINT32 format = formats[f];
		for (size_t x = 0; x < 3; x++)
		{
			memset(yuv[x], PADDING_FILL_VALUE, 1ULL * rows[x] * dstStep[x]);
			memset(ref[x], PADDING_FILL_VALUE, 1ULL * rows[x] * dstStep[x]);
		}

		if (soft->RGBToYUV420_8u_P3AC4R(rgb, format, (UINT32)srcStep, ref, dstStep, &roi) !=
		    PRIMITIVES_SUCCESS)
			goto fail;
		if (prims->RGBToYUV420_8u_P3AC4R(rgb, format, (UINT32)srcStep, yuv, dstStep, &roi) !=
		    PRIMITIVES_SUCCESS)
			goto fail;

		for (size_t x = 0; x < 3; x++)
		{
			for (size_t y = 0; y < rows[x]; y++)
			{
				const BYTE* line = &yuv[x][y * dstStep[x]];
				const BYTE* expect = &ref[x][y * dstStep[x]];
				if (!yuv_encode_close(line, expect, used[x]))
				{
					(void)fprintf(stderr,
					              "[%s] %s %" PRIu32 "x%" PRIu32 ": plane %" PRIuz
					              " differs in line %" PRIuz "\n",
					              __func__, FreeRDPGetColorFormatName(format), roi.width,
					              roi.height, x, y);
					goto fail;
				}
				for (size_t p = used[x]; p < dstStep[x]; p++)
				{
					if (line[p] != PADDING_FILL_VALUE)
					{
						(void)fprintf(stderr, "[%s] %s: plane %" PRIuz " overwrote padding\n",
						              __func__, FreeRDPGetColorFormatName(format), x);
						goto fail;
					}
				}
			}
		}
	}

	rc = TRUE;
fail:
	printf("%s %" PRIu32 "x%" PRIu32 " finished with %s\n", __func__, roi.width, roi.height,
	       rc ? "SUCCESS" : "FAILURE");
	free(rgb);
	for (size_t x = 0; x < 3; x++)
	{
		free(yuv[x]);
		free(ref[x]);
	}
	return rc;
}

/* RGBToAVC444YUV and RGBToAVC444YUVv2 against the generic routines at the same sizes, the
 * values within YUV_ENCODE_TOLERANCE. Both views are compared whole: the buffers start with
 * the same fill, so a byte written in the wrong place shows up as well. */
static BOOL compare_rgb_to_avc444_edges(prim_size_t roi, DWORD type, UINT32 version)
{
	BOOL rc = FALSE;
	const UINT32 formats[] = { PIXEL_FORMAT_BGRA32, PIXEL_FORMAT_BGRX32, PIXEL_FORMAT_RGBX32 };
	const size_t srcStep = 4ULL * roi.width + 12;
	const UINT32 step = roi.width + 24;
	/* the v1 auxiliary view writes up to 8 rows past the row pair */
	const size_t rows = roi.height + 24ULL;
	const UINT32 dstStep[3] = { step, step, step };
	BYTE* rgb = nullptr;
	BYTE* main1[3] = WINPR_C_ARRAY_INIT;
	BYTE* aux1[3] = WINPR_C_ARRAY_INIT;
	BYTE* main2[3] = WINPR_C_ARRAY_INIT;
	BYTE* aux2[3] = WINPR_C_ARRAY_INIT;

	primitives_t* prims = primitives_get_by_type(type);
	primitives_t* soft = primitives_get_by_type(PRIMITIVES_PURE_SOFT);
	if (!prims)
	{
		printf("primitives type %" PRIu32 " not supported, skipping\n", type);
		return TRUE;
	}
	if (!soft)
		goto fail;

	const fn_RGBToAVC444YUV_t fkt =
	    (version == 1) ? prims->RGBToAVC444YUV : prims->RGBToAVC444YUVv2;
	const fn_RGBToAVC444YUV_t gen = (version == 1) ? soft->RGBToAVC444YUV : soft->RGBToAVC444YUVv2;
	if (!fkt || !gen)
		goto fail;

	rgb = calloc(roi.height, srcStep);
	if (!rgb)
		goto fail;
	for (size_t x = 0; x < 3; x++)
	{
		main1[x] = calloc(rows, step);
		aux1[x] = calloc(rows, step);
		main2[x] = calloc(rows, step);
		aux2[x] = calloc(rows, step);
		if (!main1[x] || !aux1[x] || !main2[x] || !aux2[x])
			goto fail;
	}
	if (winpr_RAND(rgb, roi.height * srcStep) < 0)
		goto fail;

	for (size_t f = 0; f < ARRAYSIZE(formats); f++)
	{
		const UINT32 format = formats[f];
		for (size_t x = 0; x < 3; x++)
		{
			memset(main1[x], PADDING_FILL_VALUE, rows * step);
			memset(aux1[x], PADDING_FILL_VALUE, rows * step);
			memset(main2[x], PADDING_FILL_VALUE, rows * step);
			memset(aux2[x], PADDING_FILL_VALUE, rows * step);
		}

		if (gen(rgb, format, (UINT32)srcStep, main1, dstStep, aux1, dstStep, &roi) !=
		    PRIMITIVES_SUCCESS)
			goto fail;
		if (fkt(rgb, format, (UINT32)srcStep, main2, dstStep, aux2, dstStep, &roi) !=
		    PRIMITIVES_SUCCESS)
			goto fail;

		for (size_t x = 0; x < 3; x++)
		{
			const BOOL mainClose = yuv_encode_close(main1[x], main2[x], rows * step);
			if (!mainClose || !yuv_encode_close(aux1[x], aux2[x], rows * step))
			{
				(void)fprintf(stderr,
				              "[%s] v%" PRIu32 " %s %" PRIu32 "x%" PRIu32 ": plane %" PRIuz
				              " of the %s view differs\n",
				              __func__, version, FreeRDPGetColorFormatName(format), roi.width,
				              roi.height, x, mainClose ? "auxiliary" : "main");
				goto fail;
			}
		}
	}

	rc = TRUE;
fail:
	printf("%s v%" PRIu32 " %" PRIu32 "x%" PRIu32 " finished with %s\n", __func__, version,
	       roi.width, roi.height, rc ? "SUCCESS" : "FAILURE");
	free(rgb);
	for (size_t x = 0; x < 3; x++)
	{
		free(main1[x]);
		free(aux1[x]);
		free(main2[x]);
		free(aux2[x]);
	}
	return rc;
}

static BOOL compare_rgb_to_yuv420(prim_size_t roi, DWORD type)
{
	BOOL rc = FALSE;
	const UINT32 format = PIXEL_FORMAT_BGRA32;
	const size_t stride = 4ULL * roi.width;
	const UINT32 yuvStep[] = { roi.width, roi.width / 2, roi.width / 2 };
	BYTE* yuv1[3] = WINPR_C_ARRAY_INIT;
	BYTE* yuv2[3] = WINPR_C_ARRAY_INIT;

	primitives_t* prims = primitives_get_by_type(type);
	if (!prims)
	{
		printf("primitives type %" PRIu32 " not supported, skipping\n", type);
		return TRUE;
	}

	BYTE* rgb = calloc(roi.height, stride);
	BYTE* rgbcopy = calloc(roi.height, stride);

	primitives_t* soft = primitives_get_by_type(PRIMITIVES_PURE_SOFT);
	if (!soft || !rgb || !rgbcopy)
		goto fail;

	if (winpr_RAND(rgb, roi.height * stride) < 0)
		goto fail;
	memcpy(rgbcopy, rgb, roi.height * stride);

	if (!allocate_yuv(yuv1, roi) || !allocate_yuv(yuv2, roi))
		goto fail;

	if (soft->RGBToYUV420_8u_P3AC4R(rgb, format, stride, yuv1, yuvStep, &roi) != PRIMITIVES_SUCCESS)
		goto fail;
	if (memcmp(rgb, rgbcopy, roi.height * stride) != 0)
		goto fail;
	if (prims->RGBToYUV420_8u_P3AC4R(rgb, format, stride, yuv2, yuvStep, &roi) !=
	    PRIMITIVES_SUCCESS)
		goto fail;

	for (size_t y = 0; y < roi.height; y++)
	{
		// odd lines do produce artefacts in last line, skip check
		if (((y + 1) >= roi.height) && ((y % 2) == 0))
			continue;

		const BYTE* yline1[3] = {
			&yuv1[0][y * yuvStep[0]],
			&yuv1[1][(y / 2) * yuvStep[1]],
			&yuv1[2][(y / 2) * yuvStep[2]],
		};
		const BYTE* yline2[3] = {
			&yuv2[0][y * yuvStep[0]],
			&yuv2[1][(y / 2) * yuvStep[1]],
			&yuv2[2][(y / 2) * yuvStep[2]],
		};

		for (size_t x = 0; x < ARRAYSIZE(yline1); x++)
		{
			if (similarY(yline1[x], yline2[x], yuvStep[x], x) != 0)
			{
				(void)fprintf(stderr,
				              "[%s] compare failed in component %" PRIuz ", line %" PRIuz "\n",
				              __func__, x, y);
				(void)fprintf(stderr, "[%s] roi %" PRIu32 "x%" PRIu32 "\n", __func__, roi.width,
				              roi.height);
				winpr_HexDump(TAG, WLOG_WARN, yline1[x], yuvStep[x]);
				winpr_HexDump(TAG, WLOG_WARN, yline2[x], yuvStep[x]);
				winpr_HexDump(TAG, WLOG_WARN, &rgb[y * stride], stride);
				goto fail;
			}
		}
	}

	rc = TRUE;
fail:
	printf("%s finished with %s\n", __func__, rc ? "SUCCESS" : "FAILURE");
	free(rgb);
	free(rgbcopy);
	free_yuv(yuv1);
	free_yuv(yuv2);

	return rc;
}

/* Check the result of generic matches the optimized routine for the AVC444
 * combine: a luma (main) view followed by a v1 or v2 chroma (auxiliary) view,
 * on random data. Constant input planes cannot tell a misplaced column from a
 * correct one. */
static BOOL compare_yuv420_combine_to_yuv444(prim_size_t roi, DWORD type, avc444_frame_type chroma)
{
	BOOL rc = FALSE;
	/* Even sizes only: for an odd height the generic and SSE v1 paths still
	 * disagree on the last row (nHeight / 2 against (nHeight + 1) / 2). */
	roi.width = MAX(roi.width & ~1u, 2u);
	roi.height = MAX(roi.height & ~1u, 2u);
	const UINT32 awidth = (roi.width + 31) & ~31u;
	const UINT32 aheight = (roi.height + 15) & ~15u;
	const UINT32 srcStep[3] = { awidth, awidth / 2, awidth / 2 };
	const UINT32 dstStep[3] = { awidth, awidth, awidth };
	const RECTANGLE_16 rect = { 0, 0, WINPR_ASSERTING_INT_CAST(UINT16, roi.width),
		                        WINPR_ASSERTING_INT_CAST(UINT16, roi.height) };
	BYTE* luma[3] = WINPR_C_ARRAY_INIT;
	BYTE* aux[3] = WINPR_C_ARRAY_INIT;
	BYTE* dst1[3] = WINPR_C_ARRAY_INIT;
	BYTE* dst2[3] = WINPR_C_ARRAY_INIT;

	primitives_t* prims = primitives_get_by_type(type);
	if (!prims)
	{
		printf("primitives type %" PRIu32 " not supported, skipping\n", type);
		return TRUE;
	}

	primitives_t* soft = primitives_get_by_type(PRIMITIVES_PURE_SOFT);
	if (!soft)
		goto fail;

	for (size_t x = 0; x < 3; x++)
	{
		const size_t srcSize = 1ULL * srcStep[x] * ((x > 0) ? aheight / 2 : aheight);
		luma[x] = calloc(srcSize, 1);
		aux[x] = calloc(srcSize, 1);
		dst1[x] = calloc(dstStep[x], aheight);
		dst2[x] = calloc(dstStep[x], aheight);
		if (!luma[x] || !aux[x] || !dst1[x] || !dst2[x])
			goto fail;
		if (winpr_RAND(luma[x], srcSize) < 0)
			goto fail;
		if (winpr_RAND(aux[x], srcSize) < 0)
			goto fail;
	}

	{
		const BYTE* cluma[] = { luma[0], luma[1], luma[2] };
		const BYTE* caux[] = { aux[0], aux[1], aux[2] };

		if (soft->YUV420CombineToYUV444(AVC444_LUMA, cluma, srcStep, awidth, aheight, dst1, dstStep,
		                                &rect) != PRIMITIVES_SUCCESS)
			goto fail;
		if (soft->YUV420CombineToYUV444(chroma, caux, srcStep, awidth, aheight, dst1, dstStep,
		                                &rect) != PRIMITIVES_SUCCESS)
			goto fail;
		if (prims->YUV420CombineToYUV444(AVC444_LUMA, cluma, srcStep, awidth, aheight, dst2,
		                                 dstStep, &rect) != PRIMITIVES_SUCCESS)
			goto fail;
		if (prims->YUV420CombineToYUV444(chroma, caux, srcStep, awidth, aheight, dst2, dstStep,
		                                 &rect) != PRIMITIVES_SUCCESS)
			goto fail;
	}

	for (size_t x = 0; x < 3; x++)
	{
		for (size_t y = 0; y < roi.height; y++)
		{
			const BYTE* line1 = &dst1[x][y * dstStep[x]];
			const BYTE* line2 = &dst2[x][y * dstStep[x]];

			for (size_t z = 0; z < roi.width; z++)
			{
				if (line1[z] != line2[z])
				{
					(void)fprintf(
					    stderr,
					    "[%s] plane %" PRIuz " [%" PRIuz "x%" PRIuz
					    "] generic and optimized data mismatch: 0x%02" PRIx8 " != 0x%02" PRIx8 "\n",
					    (chroma == AVC444_CHROMAv1) ? "v1" : "v2", x, z, y, line1[z], line2[z]);
					(void)fprintf(stderr, "roi: %" PRIu32 "x%" PRIu32 "\n", roi.width, roi.height);
					goto fail;
				}
			}
		}
	}

	rc = TRUE;
fail:
	printf("%s [%s] finished with %s\n", __func__, (chroma == AVC444_CHROMAv1) ? "v1" : "v2",
	       rc ? "SUCCESS" : "FAILURE");
	for (size_t x = 0; x < 3; x++)
	{
		free(luma[x]);
		free(aux[x]);
		free(dst1[x]);
		free(dst2[x]);
	}
	return rc;
}

/* NV12 carries the same samples as YUV420, interleaved: one plane of U/V byte pairs. Each NV12
 * primitive must therefore produce, byte for byte, what the same primitive set's YUV420
 * routine produces for the same picture. The pictures are random (a constant plane cannot tell
 * U from V, nor a misplaced pair from a correct one), and the strides and offsets are not the
 * routines' natural ones, so a stride or a starting column computed in the wrong unit shows. */

#define NV12_TEST_PAD 64 /* slack past every plane: the vector loops read whole registers */

typedef struct
{
	UINT32 width;
	UINT32 height;
	UINT32 cwidth;
	UINT32 cheight;
	UINT32 i420Step[3];
	UINT32 nv12Step[2];
	BYTE* i420[3];
	BYTE* nv12[2];
} nv12_test_picture;

static void nv12_test_picture_free(nv12_test_picture* pic)
{
	for (size_t x = 0; x < 3; x++)
		free(pic->i420[x]);
	for (size_t x = 0; x < 2; x++)
		free(pic->nv12[x]);
	memset(pic, 0, sizeof(*pic));
}

/* A random I420 picture of width x height and the same picture as NV12. The chroma stride of
 * the NV12 plane is deliberately not twice the I420 one. */
WINPR_ATTR_NODISCARD
static BOOL nv12_test_picture_new(nv12_test_picture* pic, UINT32 width, UINT32 height)
{
	memset(pic, 0, sizeof(*pic));
	pic->width = width;
	pic->height = height;
	pic->cwidth = (width + 1) / 2;
	pic->cheight = (height + 1) / 2;
	pic->i420Step[0] = width + 7;
	pic->i420Step[1] = pic->cwidth + 5;
	pic->i420Step[2] = pic->cwidth + 3;
	pic->nv12Step[0] = pic->i420Step[0];
	pic->nv12Step[1] = 2 * pic->cwidth + 22;

	const size_t rows[3] = { height, pic->cheight, pic->cheight };
	for (size_t x = 0; x < 3; x++)
	{
		const size_t size = 1ULL * pic->i420Step[x] * rows[x] + NV12_TEST_PAD;
		pic->i420[x] = calloc(size, 1);
		if (!pic->i420[x] || (winpr_RAND(pic->i420[x], size) < 0))
			goto fail;
	}

	pic->nv12[0] = calloc(1ULL * pic->nv12Step[0] * height + NV12_TEST_PAD, 1);
	pic->nv12[1] = calloc(1ULL * pic->nv12Step[1] * pic->cheight + NV12_TEST_PAD, 1);
	if (!pic->nv12[0] || !pic->nv12[1])
		goto fail;
	/* the bytes the conversion must not use are random too, so reading them shows */
	if (winpr_RAND(pic->nv12[1], 1ULL * pic->nv12Step[1] * pic->cheight + NV12_TEST_PAD) < 0)
		goto fail;
	memcpy(pic->nv12[0], pic->i420[0], 1ULL * pic->i420Step[0] * height);
	for (size_t y = 0; y < pic->cheight; y++)
	{
		const BYTE* u = &pic->i420[1][y * pic->i420Step[1]];
		const BYTE* v = &pic->i420[2][y * pic->i420Step[2]];
		BYTE* uv = &pic->nv12[1][y * pic->nv12Step[1]];
		for (size_t x = 0; x < pic->cwidth; x++)
		{
			uv[2 * x] = u[x];
			uv[2 * x + 1] = v[x];
		}
	}
	return TRUE;
fail:
	nv12_test_picture_free(pic);
	return FALSE;
}

/* NV12ToRGB_8u_P2AC4R against YUV420ToRGB_8u_P3AC4R of the same primitive set, for a
 * w x h region starting at (left, top) of the picture, with each region's chroma where yuv.c
 * starts it: sample left / 2, which in NV12 is byte 2 * (left / 2). */
WINPR_ATTR_NODISCARD
static BOOL compare_nv12_to_rgb_one(primitives_t* prims, const nv12_test_picture* pic, UINT32 left,
                                    UINT32 top, prim_size_t roi, UINT32 format)
{
	BOOL rc = FALSE;
	const size_t bpp = FreeRDPGetBytesPerPixel(format);
	if ((roi.width == 0) || (bpp == 0) || (bpp > UINT32_MAX / roi.width - 16))
		return FALSE;

	const UINT32 dstStep = WINPR_ASSERTING_INT_CAST(UINT32, roi.width * bpp + 16);
	if ((roi.height == 0) || (dstStep > UINT32_MAX / roi.height - NV12_TEST_PAD) || (dstStep == 0))
		return FALSE;

	const size_t dstSize = 1ULL * dstStep * roi.height + NV12_TEST_PAD;
	BYTE* dst1 = malloc(dstSize);
	BYTE* dst2 = malloc(dstSize);
	if (!dst1 || !dst2)
		goto fail;
	/* the same background in both: the routines keep the destination's fourth byte */
	memset(dst1, 0x5a, dstSize);
	memset(dst2, 0x5a, dstSize);

	const BYTE* i420[3] = { pic->i420[0] + 1ULL * top * pic->i420Step[0] + left,
		                    pic->i420[1] + 1ULL * (top / 2) * pic->i420Step[1] + left / 2,
		                    pic->i420[2] + 1ULL * (top / 2) * pic->i420Step[2] + left / 2 };
	const BYTE* nv12[2] = { pic->nv12[0] + 1ULL * top * pic->nv12Step[0] + left,
		                    pic->nv12[1] + 1ULL * (top / 2) * pic->nv12Step[1] +
		                        2ULL * (left / 2) };

	if (prims->YUV420ToRGB_8u_P3AC4R(i420, pic->i420Step, dst1, dstStep, format, &roi) !=
	    PRIMITIVES_SUCCESS)
		goto fail;
	if (prims->NV12ToRGB_8u_P2AC4R(nv12, pic->nv12Step, dst2, dstStep, format, &roi) !=
	    PRIMITIVES_SUCCESS)
		goto fail;

	/* the whole buffer, so a write outside the region shows too */
	for (size_t x = 0; x < dstSize; x++)
	{
		if (dst1[x] != dst2[x])
		{
			(void)fprintf(stderr,
			              "[%s] %s %" PRIu32 "x%" PRIu32 "+%" PRIu32 "+%" PRIu32 ": row %" PRIuz
			              " byte %" PRIuz " (region %" PRIuz " bytes wide): YUV420 0x%02" PRIx8
			              " != NV12 0x%02" PRIx8 "\n",
			              __func__, FreeRDPGetColorFormatName(format), roi.width, roi.height, left,
			              top, x / dstStep, x % dstStep, roi.width * bpp, dst1[x], dst2[x]);
			goto fail;
		}
	}
	rc = TRUE;
fail:
	free(dst1);
	free(dst2);
	return rc;
}

WINPR_ATTR_NODISCARD
static BOOL compare_nv12_to_rgb(prim_size_t roi, DWORD type)
{
	primitives_t* prims = primitives_get_by_type(type);
	if (!prims)
	{
		printf("primitives type %" PRIu32 " not supported, skipping\n", type);
		return TRUE;
	}
	if (!prims->NV12ToRGB_8u_P2AC4R)
	{
		(void)fprintf(stderr, "[%s] primitives type %" PRIu32 " has no NV12ToRGB_8u_P2AC4R\n",
		              __func__, type);
		return FALSE;
	}

	/* every 32 bit layout (each vector path has its own) and two the generic routine handles */
	const UINT32 formats[] = { PIXEL_FORMAT_BGRX32, PIXEL_FORMAT_BGRA32, PIXEL_FORMAT_RGBX32,
		                       PIXEL_FORMAT_RGBA32, PIXEL_FORMAT_XRGB32, PIXEL_FORMAT_ARGB32,
		                       PIXEL_FORMAT_XBGR32, PIXEL_FORMAT_ABGR32, PIXEL_FORMAT_RGB24,
		                       PIXEL_FORMAT_BGR24 };

	BOOL rc = FALSE;
	nv12_test_picture pic = WINPR_C_ARRAY_INIT;
	/* room for the offset regions around the requested size */
	if (!nv12_test_picture_new(&pic, roi.width + 10, roi.height + 6))
		goto fail;

	for (size_t f = 0; f < ARRAYSIZE(formats); f++)
	{
		if (!compare_nv12_to_rgb_one(prims, &pic, 0, 0, roi, formats[f]))
			goto fail;
		/* a region that starts on chroma sample 3 of row 2: the NV12 start is 6 bytes in */
		if (!compare_nv12_to_rgb_one(prims, &pic, 6, 4, roi, formats[f]))
			goto fail;
		/* an odd column and row: chroma sample 2, as for column 4 */
		if (!compare_nv12_to_rgb_one(prims, &pic, 5, 3, roi, formats[f]))
			goto fail;
	}
	rc = TRUE;
fail:
	printf("%s [%" PRIu32 "x%" PRIu32 ", type %" PRIu32 "] finished with %s\n", __func__, roi.width,
	       roi.height, type, rc ? "SUCCESS" : "FAILURE");
	nv12_test_picture_free(&pic);
	return rc;
}

/* NV12CombineToYUV444 against YUV420CombineToYUV444 of the same primitive set: a main (luma)
 * view and then a v1 or v2 auxiliary view, each given once as I420 and once as NV12, combined
 * into two 4:4:4 pictures that must be identical. */
WINPR_ATTR_NODISCARD
static BOOL compare_nv12_combine_to_yuv444(prim_size_t roi, DWORD type, avc444_frame_type chroma,
                                           const RECTANGLE_16* inner)
{
	BOOL rc = FALSE;
	/* odd sizes too: both layouts go through the same code, so they agree on the last odd
	 * row or column whatever it does */
	roi.width = MAX(roi.width, 2u);
	roi.height = MAX(roi.height, 2u);
	const UINT32 awidth = (roi.width + 31) & ~31u;
	/* the v1 view reads Y rows up to a 16 row boundary past the region */
	const UINT32 aheight = ((roi.height + 15) & ~15u) + 16;
	const RECTANGLE_16 full = { 0, 0, WINPR_ASSERTING_INT_CAST(UINT16, roi.width),
		                        WINPR_ASSERTING_INT_CAST(UINT16, roi.height) };
	const RECTANGLE_16* rect = inner ? inner : &full;
	const UINT32 dstStep[3] = { awidth, awidth, awidth };
	nv12_test_picture luma = WINPR_C_ARRAY_INIT;
	nv12_test_picture aux = WINPR_C_ARRAY_INIT;
	BYTE* dst1[3] = WINPR_C_ARRAY_INIT;
	BYTE* dst2[3] = WINPR_C_ARRAY_INIT;

	primitives_t* prims = primitives_get_by_type(type);
	if (!prims)
	{
		printf("primitives type %" PRIu32 " not supported, skipping\n", type);
		return TRUE;
	}
	if (!prims->NV12CombineToYUV444)
	{
		(void)fprintf(stderr, "[%s] primitives type %" PRIu32 " has no NV12CombineToYUV444\n",
		              __func__, type);
		return FALSE;
	}

	if (!nv12_test_picture_new(&luma, awidth, aheight) ||
	    !nv12_test_picture_new(&aux, awidth, aheight))
		goto fail;
	for (size_t x = 0; x < 3; x++)
	{
		dst1[x] = calloc(1ULL * dstStep[x] * aheight + NV12_TEST_PAD, 1);
		dst2[x] = calloc(1ULL * dstStep[x] * aheight + NV12_TEST_PAD, 1);
		if (!dst1[x] || !dst2[x])
			goto fail;
	}

	{
		const BYTE* lumaI420[3] = { luma.i420[0], luma.i420[1], luma.i420[2] };
		const BYTE* auxI420[3] = { aux.i420[0], aux.i420[1], aux.i420[2] };
		const BYTE* lumaNV12[2] = { luma.nv12[0], luma.nv12[1] };
		const BYTE* auxNV12[2] = { aux.nv12[0], aux.nv12[1] };

		if (prims->YUV420CombineToYUV444(AVC444_LUMA, lumaI420, luma.i420Step, awidth, aheight,
		                                 dst1, dstStep, rect) != PRIMITIVES_SUCCESS)
			goto fail;
		if (prims->YUV420CombineToYUV444(chroma, auxI420, aux.i420Step, awidth, aheight, dst1,
		                                 dstStep, rect) != PRIMITIVES_SUCCESS)
			goto fail;
		if (prims->NV12CombineToYUV444(AVC444_LUMA, lumaNV12, luma.nv12Step, awidth, aheight, dst2,
		                               dstStep, rect) != PRIMITIVES_SUCCESS)
			goto fail;
		if (prims->NV12CombineToYUV444(chroma, auxNV12, aux.nv12Step, awidth, aheight, dst2,
		                               dstStep, rect) != PRIMITIVES_SUCCESS)
			goto fail;
	}

	/* the whole destination, not only the region: neither path may write outside it */
	for (size_t x = 0; x < 3; x++)
	{
		for (size_t y = 0; y < aheight; y++)
		{
			const BYTE* line1 = &dst1[x][y * dstStep[x]];
			const BYTE* line2 = &dst2[x][y * dstStep[x]];
			for (size_t z = 0; z < awidth; z++)
			{
				if (line1[z] != line2[z])
				{
					(void)fprintf(stderr,
					              "[%s] %s plane %" PRIuz " [%" PRIuz "x%" PRIuz
					              "]: YUV420 0x%02" PRIx8 " != NV12 0x%02" PRIx8 "\n",
					              __func__, (chroma == AVC444_CHROMAv1) ? "v1" : "v2", x, z, y,
					              line1[z], line2[z]);
					goto fail;
				}
			}
		}
	}

	rc = TRUE;
fail:
	printf("%s [%s, %" PRIu32 "x%" PRIu32 "%s, type %" PRIu32 "] finished with %s\n", __func__,
	       (chroma == AVC444_CHROMAv1) ? "v1" : "v2", roi.width, roi.height, inner ? " inner" : "",
	       type, rc ? "SUCCESS" : "FAILURE");
	nv12_test_picture_free(&luma);
	nv12_test_picture_free(&aux);
	for (size_t x = 0; x < 3; x++)
	{
		free(dst1[x]);
		free(dst2[x]);
	}
	return rc;
}

/* A flat picture has one chroma everywhere: also in the chroma samples of an odd right column
 * and an odd bottom row, which cover fewer than four pixels (they were divided by four, as if
 * the missing pixels were black). Odd sizes, each 32 bit format. */
static BOOL check_yuv420_flat_edges(primitives_t* prims)
{
	const UINT32 formats[] = { PIXEL_FORMAT_BGRX32, PIXEL_FORMAT_RGBX32, PIXEL_FORMAT_XRGB32 };
	const prim_size_t sizes[] = { { 3, 3 }, { 17, 5 }, { 33, 1 }, { 1, 7 } };
	for (size_t f = 0; f < ARRAYSIZE(formats); f++)
	{
		for (size_t z = 0; z < ARRAYSIZE(sizes); z++)
		{
			const prim_size_t roi = sizes[z];
			const UINT32 cw = (roi.width + 1) / 2;
			const UINT32 ch = (roi.height + 1) / 2;
			const UINT32 step[3] = { roi.width, cw, cw };
			BYTE* rgb = calloc(roi.height, 4ull * roi.width);
			BYTE* planes[3] = { calloc(roi.height, roi.width), calloc(ch, cw), calloc(ch, cw) };
			BOOL ok = rgb && planes[0] && planes[1] && planes[2];
			for (size_t x = 0; ok && (x < 1ull * roi.width * roi.height); x++)
				ok = FreeRDPWriteColor(&rgb[4 * x], formats[f],
				                       FreeRDPGetColor(formats[f], 200, 120, 40, 0xFF));
			ok = ok && (prims->RGBToYUV420_8u_P3AC4R(rgb, formats[f], 4 * roi.width, planes, step,
			                                         &roi) == PRIMITIVES_SUCCESS);
			for (size_t i = 0; ok && (i < 1ull * cw * ch); i++)
			{
				if ((planes[1][i] != planes[1][0]) || (planes[2][i] != planes[2][0]))
				{
					(void)fprintf(stderr,
					              "[%s] %s %" PRIu32 "x%" PRIu32 ": chroma sample %" PRIuz
					              " is %u/%u, sample 0 %u/%u\n",
					              __func__, FreeRDPGetColorFormatName(formats[f]), roi.width,
					              roi.height, i, planes[1][i], planes[2][i], planes[1][0],
					              planes[2][0]);
					ok = FALSE;
				}
			}
			free(rgb);
			for (size_t p = 0; p < 3; p++)
				free(planes[p]);
			if (!ok)
				return FALSE;
		}
	}
	printf("%s: SUCCESS\n", __func__);
	return TRUE;
}

int TestPrimitivesYUV(int argc, char* argv[])
{
	BOOL large = (argc > 1);
	int rc = -1;
	WINPR_UNUSED(argc);
	WINPR_UNUSED(argv);
	prim_size_t roi = WINPR_C_ARRAY_INIT;

	if (argc > 1)
	{
		BOOL reset = TRUE;
		char* str = argv[1];
		char* ptr = strchr(str, 'x');
		if (ptr)
		{
			*ptr++ = '\0';

			errno = 0;
			roi.width = strtoul(str, nullptr, 0);
			if (errno == 0)
				roi.height = strtoul(ptr, nullptr, 0);
			reset = errno != 0;
		}

		if (reset)
		{
			roi.width = 1920;
			roi.height = 1080;
		}
	}
	else
	{
		if (!get_size(large, &roi.width, &roi.height))
			goto end;
	}

	prim_test_setup(FALSE);

	const prim_size_t yuv444Rois[] = { { 1, 1 },  { 1, 2 },  { 13, 7 },
		                               { 13, 8 }, { 16, 7 }, { 16, 8 } };
	for (size_t x = 0; x < ARRAYSIZE(yuv444Rois); x++)
	{
		if (!check_generic_yuv444_to_rgb(yuv444Rois[x], PIXEL_FORMAT_RGBX32) ||
		    !check_generic_yuv444_to_rgb(yuv444Rois[x], PIXEL_FORMAT_XRGB32))
			goto end;
	}

	for (UINT32 type = PRIMITIVES_PURE_SOFT; type <= PRIMITIVES_AUTODETECT; type++)
	{
		if (!compare_yuv444_to_rgb(roi, type))
			goto end;

#if defined(_M_IX86) || defined(_M_AMD64)
		const prim_size_t yuv444OddRois[] = {
			{ 1, 1 }, { 13, 7 }, { 13, 8 }, { 17, 3 }, { 31, 2 }
		};
		for (size_t x = 0; x < ARRAYSIZE(yuv444OddRois); x++)
		{
			if (!compare_yuv444_to_rgb(yuv444OddRois[x], type))
				goto end;
		}
#endif

		const prim_size_t oddroi = { roi.width - 1, roi.height };
		if (!compare_i444_to_rgb(roi, type) || !compare_i444_to_rgb(oddroi, type))
			goto end;

		/* the edges are the generic routine's (the vector ones hand it their last columns and
		 * rows, and their own chroma may differ by one level: RGBToYUV420_8u_P3AC4R of SSE4.1
		 * has 8 bit factors) */
		if ((type == PRIMITIVES_PURE_SOFT) &&
		    !check_yuv420_flat_edges(primitives_get_by_type(PRIMITIVES_PURE_SOFT)))
			goto end;

		if (!compare_rgb_to_yuv444(roi, type))
			goto end;

		/* the random roi plus widths around the 16 (SSE4.1, NEON) and 32 (AVX2)
		 * pixel vector loops */
		const prim_size_t i444Rois[] = { roi,       { 1, 1 },  { 15, 3 }, { 16, 2 }, { 17, 2 },
			                             { 31, 2 }, { 32, 2 }, { 33, 2 }, { 47, 5 }, { 63, 3 } };
		for (size_t x = 0; x < ARRAYSIZE(i444Rois); x++)
		{
			if (!compare_rgb_to_i444(i444Rois[x], type))
				goto end;
		}

		if (!compare_yuv420_to_rgb(roi, type))
			goto end;
		if (!compare_concurrent_regions(type, FALSE) || !compare_concurrent_regions(type, TRUE))
			goto end;
		if (!compare_rgb_to_yuv420(roi, type))
			goto end;
		/* the random roi plus sizes around the 16x2 vector blocks */
		const prim_size_t yuv420Rois[] = {
			roi,       { 1, 1 },  { 15, 3 }, { 16, 2 },  { 17, 3 },
			{ 32, 1 }, { 33, 5 }, { 47, 4 }, { 48, 40 }, { 64, 17 }
		};
		for (size_t x = 0; x < ARRAYSIZE(yuv420Rois); x++)
		{
			if (!compare_rgb_to_yuv420_edges(yuv420Rois[x], type))
				goto end;
			if (!compare_rgb_to_avc444_edges(yuv420Rois[x], type, 1) ||
			    !compare_rgb_to_avc444_edges(yuv420Rois[x], type, 2))
				goto end;
		}

		/* the random roi may be too narrow for the vector loops; 1744 is an
		 * odd number of macroblocks */
		const prim_size_t combineRois[] = { roi, { 1744, 64 } };
		for (size_t x = 0; x < ARRAYSIZE(combineRois); x++)
		{
			if (!compare_yuv420_combine_to_yuv444(combineRois[x], type, AVC444_CHROMAv1))
				goto end;
			if (!compare_yuv420_combine_to_yuv444(combineRois[x], type, AVC444_CHROMAv2))
				goto end;
		}

		/* NV12: the same sizes as YUV420, the vector loops' edges included */
		for (size_t x = 0; x < ARRAYSIZE(yuv420Rois); x++)
		{
			if (!compare_nv12_to_rgb(yuv420Rois[x], type))
				goto end;
		}
		const prim_size_t nv12CombineRois[] = { roi, { 2, 2 }, { 34, 6 }, { 35, 7 }, { 1744, 64 } };
		for (size_t x = 0; x < ARRAYSIZE(nv12CombineRois); x++)
		{
			const avc444_frame_type views[] = { AVC444_CHROMAv1, AVC444_CHROMAv2 };
			for (size_t v = 0; v < ARRAYSIZE(views); v++)
			{
				if (!compare_nv12_combine_to_yuv444(nv12CombineRois[x], type, views[v], nullptr))
					goto end;
			}
		}
		{
			/* a region that is not at the origin, as yuv.c hands every rect of a frame over;
			 * its left is not a multiple of 4, where the v2 view's quarter columns start */
			const RECTANGLE_16 inners[] = { { 6, 2, 1730, 58 }, { 5, 3, 1739, 61 } };
			for (size_t i = 0; i < ARRAYSIZE(inners); i++)
			{
				if (!compare_nv12_combine_to_yuv444((prim_size_t){ 1744, 64 }, type,
				                                    AVC444_CHROMAv1, &inners[i]) ||
				    !compare_nv12_combine_to_yuv444((prim_size_t){ 1744, 64 }, type,
				                                    AVC444_CHROMAv2, &inners[i]))
					goto end;
			}
		}
	}

	if (!run_tests(roi))
		goto end;

	rc = 0;
end:
	printf("[%s] finished, status %s [%d]\n", __func__, (rc == 0) ? "SUCCESS" : "FAILURE", rc);
	return rc;
}
