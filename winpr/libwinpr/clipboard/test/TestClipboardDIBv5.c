/**
 * WinPR: Windows Portable Runtime
 * Clipboard Functions: CF_DIBV5 synthesizer round trips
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

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <winpr/config.h>
#include <winpr/clipboard.h>
#include <winpr/user.h>

/* Odd width so that 1, 4, 8, 16 and 24 bpp rows all need padding. */
#define TW 5u
#define TH 3u

static const char mime_bmp[] = "image/bmp";
#if defined(WINPR_UTILS_IMAGE_PNG)
static const char mime_png[] = "image/png";
#endif
#if defined(WINPR_UTILS_IMAGE_JPEG)
static const char mime_jpeg[] = "image/jpeg";
#endif

typedef struct
{
	BYTE rgba[TW * TH * 4]; /* top-down, non-premultiplied */
} test_pixels;

typedef struct
{
	const char* name;
	UINT16 bpp;
	BOOL topDown;
	BOOL alpha;    /* 32 bpp with a real alpha channel */
	BOOL rgb565;   /* 16 bpp BI_BITFIELDS 5-6-5 instead of BI_RGB 5-5-5 */
	int tolerance; /* per channel */
} bmp_case;

static void put16(BYTE* p, UINT16 v)
{
	p[0] = (BYTE)(v & 0xFF);
	p[1] = (BYTE)(v >> 8);
}

static void put32(BYTE* p, UINT32 v)
{
	for (size_t x = 0; x < 4; x++)
		p[x] = (BYTE)((v >> (8 * x)) & 0xFF);
}

static UINT32 get32(const BYTE* p)
{
	return (UINT32)p[0] | ((UINT32)p[1] << 8) | ((UINT32)p[2] << 16) | ((UINT32)p[3] << 24);
}

static UINT16 get16(const BYTE* p)
{
	return (UINT16)(p[0] | (p[1] << 8));
}

/* 16 colours whose channels survive 5 bit quantisation exactly */
static void palette_color(size_t index, BYTE* rgba)
{
	static const BYTE values[] = { 0x00, 0x42, 0x84, 0xFF };
	rgba[0] = values[index & 3];
	rgba[1] = values[(index >> 2) & 3];
	rgba[2] = values[(3 - (index & 3)) & 3];
	rgba[3] = 0xFF;
}

static size_t pixel_index(const bmp_case* tc, size_t x, size_t y)
{
	const size_t colors = (tc->bpp == 1) ? 2 : 16;
	return (x + y * TW + y) % colors;
}

static void expected_pixels(const bmp_case* tc, test_pixels* px)
{
	for (size_t y = 0; y < TH; y++)
	{
		for (size_t x = 0; x < TW; x++)
		{
			BYTE* d = &px->rgba[(y * TW + x) * 4];
			palette_color(pixel_index(tc, x, y), d);
			if (tc->alpha)
				d[3] = (BYTE)(0x40 + 0x10 * (x + y * TW));
		}
	}
}

/* Build a .bmp file (with BITMAPFILEHEADER) for the given case */
static BYTE* make_bmp(const bmp_case* tc, const test_pixels* px, size_t* plen)
{
	const size_t colors = (tc->bpp <= 8) ? (1u << tc->bpp) : 0;
	const size_t masks = (tc->bpp == 16 && tc->rgb565) ? 12 : 0;
	const size_t stride = (((size_t)TW * tc->bpp + 31) / 32) * 4;
	const size_t offset = 14 + 40 + masks + colors * 4;
	const size_t len = offset + stride * TH;
	BYTE* buf = calloc(len, 1);
	if (!buf)
		return nullptr;

	buf[0] = 'B';
	buf[1] = 'M';
	put32(&buf[2], (UINT32)len);
	put32(&buf[10], (UINT32)offset);
	BYTE* bi = &buf[14];
	put32(&bi[0], 40);
	put32(&bi[4], TW);
	put32(&bi[8], tc->topDown ? (UINT32)(-(INT32)TH) : TH);
	put16(&bi[12], 1);
	put16(&bi[14], tc->bpp);
	put32(&bi[16], masks ? 3 /* BI_BITFIELDS */ : 0 /* BI_RGB */);
	put32(&bi[20], (UINT32)(stride * TH));
	put32(&bi[32], (UINT32)colors);
	if (masks)
	{
		put32(&buf[54], 0xF800);
		put32(&buf[58], 0x07E0);
		put32(&buf[62], 0x001F);
	}
	for (size_t i = 0; i < colors; i++)
	{
		BYTE c[4] = WINPR_C_ARRAY_INIT;
		palette_color(i, c);
		BYTE* e = &buf[14 + 40 + masks + i * 4];
		e[0] = c[2];
		e[1] = c[1];
		e[2] = c[0];
	}

	for (size_t y = 0; y < TH; y++)
	{
		const size_t row = tc->topDown ? y : TH - 1 - y;
		BYTE* line = &buf[offset + row * stride];
		for (size_t x = 0; x < TW; x++)
		{
			const BYTE* p = &px->rgba[(y * TW + x) * 4];
			const size_t idx = pixel_index(tc, x, y);
			switch (tc->bpp)
			{
				case 1:
					line[x / 8] |= (BYTE)(idx << (7 - (x % 8)));
					break;
				case 4:
					line[x / 2] |= (BYTE)(idx << ((x % 2) ? 0 : 4));
					break;
				case 8:
					line[x] = (BYTE)idx;
					break;
				case 16:
					if (tc->rgb565)
						put16(&line[x * 2],
						      (UINT16)(((p[0] >> 3) << 11) | ((p[1] >> 2) << 5) | (p[2] >> 3)));
					else
						put16(&line[x * 2],
						      (UINT16)(((p[0] >> 3) << 10) | ((p[1] >> 3) << 5) | (p[2] >> 3)));
					break;
				case 24:
					line[x * 3 + 0] = p[2];
					line[x * 3 + 1] = p[1];
					line[x * 3 + 2] = p[0];
					break;
				case 32:
					line[x * 4 + 0] = p[2];
					line[x * 4 + 1] = p[1];
					line[x * 4 + 2] = p[0];
					line[x * 4 + 3] = tc->alpha ? p[3] : 0;
					break;
				default:
					free(buf);
					return nullptr;
			}
		}
	}

	*plen = len;
	return buf;
}

/* Read a packed DIB with 24 or 32 bpp, BI_RGB or BI_BITFIELDS (standard masks) */
static BOOL read_dib(const BYTE* data, size_t len, UINT32 minHeader, test_pixels* px)
{
	if (len < 40)
		return FALSE;
	const UINT32 hs = get32(data);
	if (hs < minHeader || hs > len)
		return FALSE;
	const INT32 w = (INT32)get32(&data[4]);
	const INT32 h = (INT32)get32(&data[8]);
	const UINT16 bpp = get16(&data[14]);
	const UINT32 comp = get32(&data[16]);
	if (w != (INT32)TW || (h != (INT32)TH && h != -(INT32)TH))
	{
		(void)fprintf(stderr, "  unexpected size %" PRId32 "x%" PRId32 "\n", w, h);
		return FALSE;
	}
	if ((bpp != 24 && bpp != 32) || (comp != 0 && comp != 3))
	{
		(void)fprintf(stderr, "  unexpected bpp %" PRIu16 " compression %" PRIu32 "\n", bpp, comp);
		return FALSE;
	}

	size_t offset = hs;
	if (comp == 3 && hs == 40)
		offset += 12;
	if (comp == 3)
	{
		if (get32(&data[40]) != 0x00FF0000 || get32(&data[44]) != 0x0000FF00 ||
		    get32(&data[48]) != 0x000000FF)
			return FALSE;
	}
	const size_t stride = (((size_t)TW * bpp + 31) / 32) * 4;
	if (offset + stride * TH > len)
		return FALSE;

	for (size_t y = 0; y < TH; y++)
	{
		const size_t row = (h < 0) ? y : TH - 1 - y;
		const BYTE* line = &data[offset + row * stride];
		for (size_t x = 0; x < TW; x++)
		{
			BYTE* d = &px->rgba[(y * TW + x) * 4];
			const BYTE* s = &line[x * (bpp / 8)];
			d[0] = s[2];
			d[1] = s[1];
			d[2] = s[0];
			d[3] = (bpp == 32) ? s[3] : 0xFF;
		}
	}
	return TRUE;
}

static BOOL compare(const char* what, const test_pixels* expected, const test_pixels* actual,
                    int tolerance, BOOL checkAlpha)
{
	for (size_t i = 0; i < 4ull * TW * TH; i++)
	{
		if ((i % 4 == 3) && !checkAlpha)
			continue;
		const int diff = abs((int)expected->rgba[i] - (int)actual->rgba[i]);
		if (diff > tolerance)
		{
			(void)fprintf(stderr,
			              "  %s: pixel %" PRIuz " channel %" PRIuz ": expected 0x%02" PRIx8
			              " got 0x%02" PRIx8 "\n",
			              what, i / 4, i % 4, expected->rgba[i], actual->rgba[i]);
			return FALSE;
		}
	}
	return TRUE;
}

static BYTE* get_as(wClipboard* clipboard, UINT32 srcFormat, const void* data, size_t len,
                    UINT32 dstFormat, UINT32* pSize)
{
	*pSize = 0;
	if (!ClipboardSetData(clipboard, srcFormat, data, (UINT32)len))
		return nullptr;
	return ClipboardGetData(clipboard, dstFormat, pSize);
}

/* Check a CF_DIBV5 buffer: BITMAPV5HEADER, uncompressed, expected pixels */
static BOOL check_dibv5(const char* what, const BYTE* dib, UINT32 size, const test_pixels* expected,
                        int tolerance, BOOL checkAlpha)
{
	test_pixels actual = WINPR_C_ARRAY_INIT;
	if (!dib || !read_dib(dib, size, 124, &actual))
	{
		(void)fprintf(stderr, "  %s: not a readable CF_DIBV5\n", what);
		return FALSE;
	}
	return compare(what, expected, &actual, tolerance, checkAlpha);
}

static BOOL run_case(wClipboard* clipboard, const bmp_case* tc)
{
	BOOL rc = FALSE;
	const UINT32 fmtBmp = ClipboardRegisterFormat(clipboard, mime_bmp);
	test_pixels expected = WINPR_C_ARRAY_INIT;
	size_t bmpLen = 0;
	UINT32 dibv5Len = 0;
	UINT32 len = 0;
	BYTE* dibv5 = nullptr;
	BYTE* tmp = nullptr;
	BYTE* tmp2 = nullptr;

	expected_pixels(tc, &expected);
	BYTE* bmp = make_bmp(tc, &expected, &bmpLen);
	if (!bmp)
		goto fail;

	/* image/bmp -> CF_DIBV5 */
	dibv5 = get_as(clipboard, fmtBmp, bmp, bmpLen, CF_DIBV5, &dibv5Len);
	if (!check_dibv5("image/bmp -> CF_DIBV5", dibv5, dibv5Len, &expected, tc->tolerance, tc->alpha))
		goto fail;

	/* CF_DIB -> CF_DIBV5 */
	tmp = get_as(clipboard, CF_DIB, &bmp[14], bmpLen - 14, CF_DIBV5, &len);
	if (!check_dibv5("CF_DIB -> CF_DIBV5", tmp, len, &expected, tc->tolerance, tc->alpha))
		goto fail;
	free(tmp);
	tmp = nullptr;

	/* CF_DIBV5 -> CF_DIB: must be a packed DIB with a 40 byte header, no file header */
	tmp = get_as(clipboard, CF_DIBV5, dibv5, dibv5Len, CF_DIB, &len);
	{
		test_pixels actual = WINPR_C_ARRAY_INIT;
		if (!tmp || (get32(tmp) != 40) || !read_dib(tmp, len, 40, &actual) ||
		    !compare("CF_DIBV5 -> CF_DIB", &expected, &actual, tc->tolerance, tc->alpha))
		{
			(void)fprintf(stderr, "  CF_DIBV5 -> CF_DIB failed\n");
			goto fail;
		}
	}
	free(tmp);
	tmp = nullptr;

	/* CF_DIBV5 -> image/bmp -> CF_DIBV5 */
	tmp = get_as(clipboard, CF_DIBV5, dibv5, dibv5Len, fmtBmp, &len);
	if (!tmp || len < 2 || tmp[0] != 'B' || tmp[1] != 'M')
	{
		(void)fprintf(stderr, "  CF_DIBV5 -> image/bmp failed\n");
		goto fail;
	}
	tmp2 = get_as(clipboard, fmtBmp, tmp, len, CF_DIBV5, &len);
	if (!check_dibv5("CF_DIBV5 -> image/bmp -> CF_DIBV5", tmp2, len, &expected, tc->tolerance,
	                 tc->alpha))
		goto fail;
	free(tmp);
	free(tmp2);
	tmp = tmp2 = nullptr;

#if defined(WINPR_UTILS_IMAGE_PNG)
	{
		/* CF_DIBV5 -> image/png -> CF_DIBV5 (lossless) */
		const UINT32 fmtPng = ClipboardRegisterFormat(clipboard, mime_png);
		tmp = get_as(clipboard, CF_DIBV5, dibv5, dibv5Len, fmtPng, &len);
		if (!tmp || len < 8 || memcmp(tmp, "\x89PNG", 4) != 0)
		{
			(void)fprintf(stderr, "  CF_DIBV5 -> image/png failed\n");
			goto fail;
		}
		tmp2 = get_as(clipboard, fmtPng, tmp, len, CF_DIBV5, &len);
		if (!check_dibv5("CF_DIBV5 -> image/png -> CF_DIBV5", tmp2, len, &expected, tc->tolerance,
		                 tc->alpha))
			goto fail;
		free(tmp);
		free(tmp2);
		tmp = tmp2 = nullptr;
	}
#endif

#if defined(WINPR_UTILS_IMAGE_JPEG)
	if (!tc->alpha)
	{
		/* CF_DIBV5 -> image/jpeg -> CF_DIBV5 (lossy, so only roughly) */
		const UINT32 fmtJpeg = ClipboardRegisterFormat(clipboard, mime_jpeg);
		tmp = get_as(clipboard, CF_DIBV5, dibv5, dibv5Len, fmtJpeg, &len);
		if (!tmp || len < 3 || tmp[0] != 0xFF || tmp[1] != 0xD8)
		{
			(void)fprintf(stderr, "  CF_DIBV5 -> image/jpeg failed\n");
			goto fail;
		}
		tmp2 = get_as(clipboard, fmtJpeg, tmp, len, CF_DIBV5, &len);
		if (!check_dibv5("CF_DIBV5 -> image/jpeg -> CF_DIBV5", tmp2, len, &expected, 0xA0, FALSE))
			goto fail;
		free(tmp);
		free(tmp2);
		tmp = tmp2 = nullptr;
	}
#endif

	rc = TRUE;
fail:
	(void)fprintf(stderr, "%s: %s\n", tc->name, rc ? "ok" : "FAILED");
	free(tmp);
	free(tmp2);
	free(dibv5);
	free(bmp);
	return rc;
}

int TestClipboardDIBv5(int argc, char* argv[])
{
	WINPR_UNUSED(argc);
	WINPR_UNUSED(argv);

	static const bmp_case cases[] = {
		{ "1 bpp palette", 1, FALSE, FALSE, FALSE, 0 },
		{ "4 bpp palette", 4, FALSE, FALSE, FALSE, 0 },
		{ "8 bpp palette", 8, FALSE, FALSE, FALSE, 0 },
		{ "8 bpp palette top-down", 8, TRUE, FALSE, FALSE, 0 },
		{ "16 bpp 555", 16, FALSE, FALSE, FALSE, 7 },
		{ "16 bpp 565 bitfields", 16, FALSE, FALSE, TRUE, 7 },
		{ "24 bpp", 24, FALSE, FALSE, FALSE, 0 },
		{ "24 bpp top-down", 24, TRUE, FALSE, FALSE, 0 },
		{ "32 bpp no alpha", 32, FALSE, FALSE, FALSE, 0 },
		{ "32 bpp alpha", 32, FALSE, TRUE, FALSE, 0 },
	};

	int failures = 0;
	wClipboard* clipboard = ClipboardCreate();
	if (!clipboard)
		return -1;

	for (size_t x = 0; x < ARRAYSIZE(cases); x++)
	{
		if (!run_case(clipboard, &cases[x]))
			failures++;
	}

	ClipboardDestroy(clipboard);
	return failures ? -1 : 0;
}
