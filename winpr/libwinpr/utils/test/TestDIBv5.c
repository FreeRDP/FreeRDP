/* test_dibv5.c - self-tests for the CF_DIBV5 encoder/decoder */
#include "../dibv5.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <winpr/wtypes.h>
#include <winpr/assert.h>

static int failures = 0;
#define CHECK(cond)                                                               \
	do                                                                            \
	{                                                                             \
		if (!(cond))                                                              \
		{                                                                         \
			(void)fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
			failures++;                                                           \
		}                                                                         \
	} while (0)

static void put32(uint8_t* p, uint32_t v)
{
	p[0] = (uint8_t)v;
	p[1] = (uint8_t)(v >> 8);
	p[2] = (uint8_t)(v >> 16);
	p[3] = (uint8_t)(v >> 24);
}
static void put16(uint8_t* p, uint16_t v)
{
	p[0] = (uint8_t)v;
	p[1] = (uint8_t)(v >> 8);
}

/* Build a BITMAPINFOHEADER (40 bytes) at p */
static void info_hdr(uint8_t* p, int32_t w, int32_t h, uint16_t bpp, uint32_t comp, uint32_t clr)
{
	memset(p, 0, 40);
	put32(p, 40);
	put32(p + 4, (uint32_t)w);
	put32(p + 8, (uint32_t)h);
	put16(p + 12, 1);
	put16(p + 14, bpp);
	put32(p + 16, comp);
	put32(p + 32, clr);
}

WINPR_ATTR_MALLOC(free, 1)
static uint8_t* make_test_image(uint32_t w, uint32_t h, int with_alpha)
{
	uint8_t* p = calloc(4ull * w, h);
	for (size_t y = 0; y < h; y++)
		for (size_t x = 0; x < w; x++)
		{
			uint8_t* q = &p[(y * w + x) * 4ull];
			q[0] = (uint8_t)(x * 255 / (w - 1));
			q[1] = (uint8_t)(y * 255 / (h - 1));
			q[2] = (uint8_t)((x ^ y) * 37);
			q[3] = with_alpha ? (uint8_t)((x + y) * 255 / (w + h - 2)) : 255;
		}
	return p;
}

WINPR_ATTR_NODISCARD
static int px_eq(const dibv5_image* im, uint32_t x, uint32_t y, int r, int g, int b, int a)
{
	WINPR_ASSERT(im);
	const uint8_t* q = &im->pixels[((size_t)y * im->width + x) * 4ull];
	return q[0] == r && q[1] == g && q[2] == b && q[3] == a;
}

static void test_roundtrip(dibv5_encoding enc, int top_down, int alpha, int exact_alpha)
{
	const uint32_t W = 37;
	const uint32_t H = 23; /* odd sizes exercise row padding */
	uint8_t* src = make_test_image(W, H, alpha);
	uint8_t* buf = nullptr;
	size_t len = 0;
	size_t i = 0;
	dibv5_encode_options o;
	dibv5_image im;
	int rc = 0;
	static const uint8_t fake_icc[10] = { 'f', 'a', 'k', 'e', '-', 'p', 'r', 'o', 'f', '!' };

	dibv5_encode_options_init(&o);
	o.encoding = enc;
	o.top_down = top_down;
	o.icc_profile = fake_icc;
	o.icc_size = sizeof fake_icc;
	rc = dibv5_encode(src, W, H, 0, &o, &buf, &len);
	CHECK(rc == DIBV5_OK);
	if (rc)
	{
		free(src);
		return;
	}
	rc = dibv5_decode(buf, len, 0, &im);
	CHECK(rc == DIBV5_OK);
	if (!rc)
	{
		CHECK(im.width == W && im.height == H);
		CHECK(im.profile_size == sizeof fake_icc && !memcmp(im.profile, fake_icc, sizeof fake_icc));
		CHECK(im.cs_type == DIBV5_PROFILE_EMBEDDED);
		for (i = 0; i < 1ull * W * H; i++)
		{
			const uint8_t* a = src + i * 4;
			const uint8_t* b = im.pixels + i * 4;
			if (a[0] != b[0] || a[1] != b[1] || a[2] != b[2] ||
			    (exact_alpha ? a[3] != b[3] : b[3] != 255))
			{
				(void)fprintf(stderr, "  pixel %zu mismatch (enc %d)\n", i, enc);
				failures++;
				break;
			}
		}
		dibv5_image_free(&im);
	}
	dibv5_free(buf);
	free(src);
}

static void test_premultiplied(void)
{
	const uint32_t W = 16;
	const uint32_t H = 16;
	uint8_t* src = make_test_image(W, H, 1);
	uint8_t* buf = nullptr;
	size_t len = 0;
	int maxerr = 0;
	dibv5_encode_options o = WINPR_C_ARRAY_INIT;
	dibv5_image im = WINPR_C_ARRAY_INIT;
	dibv5_encode_options_init(&o);
	o.premultiply = 1;
	CHECK(dibv5_encode(src, W, H, 0, &o, &buf, &len) == DIBV5_OK);
	CHECK(dibv5_decode(buf, len, DIBV5_DECODE_UNPREMULTIPLY, &im) == DIBV5_OK);
	for (size_t i = 0; i < (size_t)W * H; i++)
	{
		int a = src[i * 4 + 3];
		if (a < 32)
			continue; /* precision lost at low alpha */
		for (size_t k = 0; k < 3; k++)
		{
			int d = abs(src[i * 4 + k] - im.pixels[i * 4 + k]);
			if (d > maxerr)
				maxerr = d;
		}
	}
	CHECK(maxerr <= 4);
	dibv5_image_free(&im);
	dibv5_free(buf);
	free(src);
}

static void test_extra_masks_quirk(void)
{
	uint8_t px[4 * 4] = { 1, 2, 3, 255, 4, 5, 6, 128, 7, 8, 9, 0, 10, 11, 12, 255 };
	uint8_t* buf = nullptr;
	size_t len = 0;
	dibv5_encode_options o = WINPR_C_ARRAY_INIT;
	dibv5_image im = WINPR_C_ARRAY_INIT;
	dibv5_encode_options_init(&o);
	o.extra_masks = 1;
	CHECK(dibv5_encode(px, 2, 2, 0, &o, &buf, &len) == DIBV5_OK);
	CHECK(len == 124ull + 12 + 16);
	CHECK(dibv5_decode(buf, len, 0, &im) == DIBV5_OK);
	CHECK(!memcmp(im.pixels, px, sizeof px));
	CHECK(im.has_alpha == 1);
	dibv5_image_free(&im);
	dibv5_free(buf);
}

static void test_pal8_and_bmpfile(void)
{
	/* 3x2, 8bpp, 2-colour palette, bottom-up. Row stride = 4. */
	uint8_t b[14 + 40 + 8 + 8] = WINPR_C_ARRAY_INIT;
	uint8_t* d = b + 14;
	dibv5_image im = WINPR_C_ARRAY_INIT;

	info_hdr(d, 3, 2, 8, DIBV5_BI_RGB, 2);
	d[40] = 0xFF;
	d[41] = 0;
	d[42] = 0; /* idx0 = blue (BGR) */
	d[44] = 0;
	d[45] = 0;
	d[46] = 0xFF; /* idx1 = red        */
	d[48] = 0;
	d[49] = 1;
	d[50] = 0; /* bottom row: B R B */
	d[52] = 1;
	d[53] = 1;
	d[54] = 1; /* top row:    R R R */
	/* as a packed DIB */
	CHECK(dibv5_decode(d, sizeof b - 14, 0, &im) == DIBV5_OK);
	CHECK(px_eq(&im, 0, 0, 255, 0, 0, 255) && px_eq(&im, 0, 1, 0, 0, 255, 255));
	CHECK(px_eq(&im, 1, 1, 255, 0, 0, 255));
	CHECK(im.has_alpha == 0);
	dibv5_image_free(&im);
	/* as a .bmp file */
	b[0] = 'B';
	b[1] = 'M';
	put32(b + 2, sizeof b);
	put32(b + 10, 14 + 40 + 8);
	CHECK(dibv5_decode(b, sizeof b, 0, &im) == DIBV5_OK);
	CHECK(px_eq(&im, 1, 1, 255, 0, 0, 255) && px_eq(&im, 2, 1, 0, 0, 255, 255));
	dibv5_image_free(&im);
}

static void test_core_1bpp(void)
{
	/* BITMAPCOREHEADER, 1bpp 8x1, palette of RGBTRIPLEs */
	uint8_t b[12 + 6 + 4] = WINPR_C_ARRAY_INIT;
	dibv5_image im = WINPR_C_ARRAY_INIT;

	put32(b, 12);
	put16(b + 4, 8);
	put16(b + 6, 1);
	put16(b + 8, 1);
	put16(b + 10, 1);
	b[12] = 0;
	b[13] = 0;
	b[14] = 0; /* 0 = black */
	b[15] = 255;
	b[16] = 255;
	b[17] = 255;  /* 1 = white */
	b[18] = 0xA5; /* 10100101 */
	CHECK(dibv5_decode(b, sizeof b, 0, &im) == DIBV5_OK);
	CHECK(px_eq(&im, 0, 0, 255, 255, 255, 255) && px_eq(&im, 1, 0, 0, 0, 0, 255));
	CHECK(px_eq(&im, 7, 0, 255, 255, 255, 255) && px_eq(&im, 6, 0, 0, 0, 0, 255));
	dibv5_image_free(&im);
}

static void test_565(void)
{
	/* 40-byte header + 3 masks, 16bpp 565, 2x1, top-down */
	uint8_t b[40 + 12 + 4] = WINPR_C_ARRAY_INIT;
	dibv5_image im = WINPR_C_ARRAY_INIT;

	info_hdr(b, 2, -1, 16, DIBV5_BI_BITFIELDS, 0);
	put32(b + 40, 0xF800);
	put32(b + 44, 0x07E0);
	put32(b + 48, 0x001F);
	put16(b + 52, 0xF800); /* pure red   */
	put16(b + 54, 0x07E0); /* pure green */
	CHECK(dibv5_decode(b, sizeof b, 0, &im) == DIBV5_OK);
	CHECK(px_eq(&im, 0, 0, 255, 0, 0, 255) && px_eq(&im, 1, 0, 0, 255, 0, 255));
	dibv5_image_free(&im);
}

static void test_rle(void)
{
	/* RLE8 4x2: row0 = 3 x idx1 then delta to end, row1 = absolute 0,1,0 + EOB */
	uint8_t b[40 + 8 + 16] = WINPR_C_ARRAY_INIT;
	dibv5_image im = WINPR_C_ARRAY_INIT;
	static const uint8_t rle8[] = { 3, 1, 0, 0, 0, 3, 0, 1, 0, 0, 0, 1 };
	info_hdr(b, 4, 2, 8, DIBV5_BI_RLE8, 2);
	memset(b + 40, 0, 8 + 16);
	b[40 + 2] = 0xFF; /* idx0 red   */
	b[44 + 1] = 0xFF; /* idx1 green */
	memcpy(b + 48, rle8, sizeof rle8);
	CHECK(dibv5_decode(b, 48 + sizeof rle8, 0, &im) == DIBV5_OK);
	CHECK(px_eq(&im, 0, 1, 0, 255, 0, 255)); /* bottom row (y=1 top-down) */
	CHECK(px_eq(&im, 3, 1, 0, 0, 0, 0));     /* skipped -> transparent   */
	CHECK(px_eq(&im, 0, 0, 255, 0, 0, 255) && px_eq(&im, 1, 0, 0, 255, 0, 255));
	CHECK(im.has_alpha == 1);
	dibv5_image_free(&im);

	{ /* RLE4 4x1: run of 4 pixels alternating idx1/idx0 */
		static const uint8_t rle4[] = { 4, 0x10, 0, 1 };
		info_hdr(b, 4, 1, 4, DIBV5_BI_RLE4, 2);
		memcpy(b + 48, rle4, sizeof rle4);
		CHECK(dibv5_decode(b, 48 + sizeof rle4, 0, &im) == DIBV5_OK);
		CHECK(px_eq(&im, 0, 0, 0, 255, 0, 255) && px_eq(&im, 1, 0, 255, 0, 0, 255));
		CHECK(px_eq(&im, 2, 0, 0, 255, 0, 255) && px_eq(&im, 3, 0, 255, 0, 0, 255));
		dibv5_image_free(&im);
	}
}

static void test_zero_alpha_is_opaque(void)
{
	uint8_t b[40 + 8] = WINPR_C_ARRAY_INIT;
	dibv5_image im = WINPR_C_ARRAY_INIT;
	info_hdr(b, 2, 1, 32, DIBV5_BI_RGB, 0);
	b[40] = 10;
	b[41] = 20;
	b[42] = 30;
	b[43] = 0;
	b[44] = 40;
	b[45] = 50;
	b[46] = 60;
	b[47] = 0;
	CHECK(dibv5_decode(b, sizeof b, 0, &im) == DIBV5_OK);
	CHECK(px_eq(&im, 0, 0, 30, 20, 10, 255) && im.has_alpha == 0);
	dibv5_image_free(&im);
}

static void test_errors(void)
{
	uint8_t b[40 + 4] = WINPR_C_ARRAY_INIT;
	dibv5_image im = WINPR_C_ARRAY_INIT;
	info_hdr(b, 100, 100, 32, DIBV5_BI_RGB, 0);
	CHECK(dibv5_decode(b, sizeof b, 0, &im) == DIBV5_E_TRUNCATED);
	CHECK(dibv5_decode(b, 10, 0, &im) == DIBV5_E_TRUNCATED);
	info_hdr(b, 0, 1, 32, DIBV5_BI_RGB, 0);
	CHECK(dibv5_decode(b, sizeof b, 0, &im) == DIBV5_E_FORMAT);
	info_hdr(b, 1, 1, 32, 11 /* BI_CMYK */, 0);
	CHECK(dibv5_decode(b, sizeof b, 0, &im) == DIBV5_E_UNSUPPORTED);
}

/* Random byte mutations of valid buffers must never crash (run under ASan). */
static void fuzz(void)
{
	const dibv5_encoding encs[] = {
		DIBV5_ENC_BGRA32,
		DIBV5_ENC_BGR24,
#if defined(WINPR_UTILS_IMAGE_PNG)
		DIBV5_ENC_PNG,
#endif
#if defined(WINPR_UTILS_IMAGE_JPEG)
		DIBV5_ENC_JPEG,
#endif
	};
	unsigned e = 0;
	unsigned iter = 0;
	unsigned seed = 12345;
	uint8_t* src = make_test_image(9, 7, 1);
	for (e = 0; e < sizeof encs / sizeof encs[0]; e++)
	{
		uint8_t* buf = nullptr;
		size_t len = 0;
		dibv5_encode_options o;
		dibv5_encode_options_init(&o);
		o.encoding = encs[e];
		if (dibv5_encode(src, 9, 7, 0, &o, &buf, &len))
		{
			failures++;
			continue;
		}
		for (iter = 0; iter < 20000; iter++)
		{
			uint8_t* m = malloc(len);
			size_t n = len;
			int k = 0;
			dibv5_image im;
			memcpy(m, buf, len);
			for (k = 0; k < 1 + (int)(iter % 4); k++)
			{
				seed = seed * 1103515245u + 12345u;
				m[(seed >> 8) % len] = (uint8_t)(seed >> 20);
			}
			if (iter % 3 == 0)
			{
				seed = seed * 1103515245u + 12345u;
				n = (seed >> 8) % len;
			}
			if (dibv5_decode(m, n, 0, &im) == DIBV5_OK)
				dibv5_image_free(&im);
			free(m);
		}
		dibv5_free(buf);
	}
	free(src);
}

int TestDIBv5(void)
{
	test_roundtrip(DIBV5_ENC_BGRA32, 0, 1, 1);
	test_roundtrip(DIBV5_ENC_BGRA32, 1, 1, 1);
	test_roundtrip(DIBV5_ENC_BGR24, 0, 0, 0);
	test_roundtrip(DIBV5_ENC_BGR24, 1, 1, 0);
#if defined(WINPR_UTILS_IMAGE_PNG)
	test_roundtrip(DIBV5_ENC_PNG, 0, 1, 1);
	test_roundtrip(DIBV5_ENC_PNG, 0, 0, 1);
#endif
#if defined(WINPR_UTILS_IMAGE_JPEG)
	{ /* JPEG is lossy: only check that it decodes with the right size */
		uint8_t* src = make_test_image(64, 48, 0);
		uint8_t* buf = nullptr;
		size_t len = 0;
		dibv5_image im = WINPR_C_ARRAY_INIT;
		dibv5_encode_options o = WINPR_C_ARRAY_INIT;
		dibv5_encode_options_init(&o);
		o.encoding = DIBV5_ENC_JPEG;
		CHECK(dibv5_encode(src, 64, 48, 0, &o, &buf, &len) == DIBV5_OK);
		CHECK(dibv5_decode(buf, len, 0, &im) == DIBV5_OK);
		CHECK(im.width == 64 && im.height == 48 && im.compression == DIBV5_BI_JPEG);
		dibv5_image_free(&im);
		dibv5_free(buf);
		free(src);
	}
#endif
	test_premultiplied();
	test_extra_masks_quirk();
	test_pal8_and_bmpfile();
	test_core_1bpp();
	test_565();
	test_rle();
	test_zero_alpha_is_opaque();
	test_errors();
	fuzz();
	if (failures)
	{
		printf("%d failure(s)\n", failures);
		return 1;
	}
	printf("all tests passed\n");
	return 0;
}
