#include <stdio.h>
#include <winpr/string.h>
#include <winpr/assert.h>
#include <winpr/file.h>
#include <winpr/path.h>
#include <winpr/image.h>
#include <winpr/user.h>
#include <winpr/endian.h>

static const char test_src_filename[] = TEST_SOURCE_PATH "/rgb";
static const char test_bin_filename[] = TEST_BINARY_PATH "/rgb";

static BOOL test_image_equal(const wImage* imageA, const wImage* imageB)
{
	return winpr_image_equal(imageA, imageB,
	                         WINPR_IMAGE_CMP_IGNORE_DEPTH | WINPR_IMAGE_CMP_IGNORE_ALPHA |
	                             WINPR_IMAGE_CMP_FUZZY);
}

static BOOL test_equal_to(const wImage* bmp, const char* name, UINT32 format)
{
	BOOL rc = FALSE;
	wImage* cmp = winpr_image_new();
	if (!cmp)
		goto fail;

	char path[MAX_PATH] = WINPR_C_ARRAY_INIT;
	(void)_snprintf(path, sizeof(path), "%s.%s", name, winpr_image_format_extension(format));
	const int cmpSize = winpr_image_read(cmp, path);
	if (cmpSize <= 0)
	{
		(void)fprintf(stderr, "[%s] winpr_image_read failed for %s", __func__, path);
		goto fail;
	}

	rc = test_image_equal(bmp, cmp);
	if (!rc)
		(void)fprintf(stderr, "[%s] winpr_image_eqal failed", __func__);

fail:
	winpr_image_free(cmp, TRUE);
	return rc;
}

static BOOL test_equal(void)
{
	BOOL rc = FALSE;
	wImage* bmp = winpr_image_new();

	if (!bmp)
		goto fail;

	char path[MAX_PATH] = WINPR_C_ARRAY_INIT;
	if (_snprintf(path, sizeof(path), "%s.bmp", test_src_filename) < 0)
		goto fail;
	if (FAILED(PathCchConvertStyleA(path, sizeof(path), PATH_STYLE_NATIVE)))
		goto fail;

	const int bmpSize = winpr_image_read(bmp, path);
	if (bmpSize <= 0)
	{
		(void)fprintf(stderr, "[%s] winpr_image_read failed for %s", __func__, path);
		goto fail;
	}

	for (UINT32 x = 0; x < UINT8_MAX; x++)
	{
		if (!winpr_image_format_is_supported(x))
			continue;
		if (!test_equal_to(bmp, test_src_filename, x))
			goto fail;
	}

	rc = TRUE;
fail:
	winpr_image_free(bmp, TRUE);

	return rc;
}

static BOOL test_read_write_compare(const char* tname, const char* tdst, UINT32 format)
{
	BOOL rc = FALSE;
	wImage* bmp1 = winpr_image_new();
	wImage* bmp2 = winpr_image_new();
	wImage* bmp3 = winpr_image_new();
	if (!bmp1 || !bmp2 || !bmp3)
		goto fail;

	char spath[MAX_PATH] = WINPR_C_ARRAY_INIT;
	char dpath[MAX_PATH] = WINPR_C_ARRAY_INIT;
	char bpath1[MAX_PATH] = WINPR_C_ARRAY_INIT;
	char bpath2[MAX_PATH] = WINPR_C_ARRAY_INIT;
	if (_snprintf(spath, sizeof(spath), "%s.%s", tname, winpr_image_format_extension(format)) < 0)
		goto fail;
	if (_snprintf(dpath, sizeof(dpath), "%s.%s", tdst, winpr_image_format_extension(format)) < 0)
		goto fail;
	if (_snprintf(bpath1, sizeof(bpath1), "%s.src.%s", dpath,
	              winpr_image_format_extension(WINPR_IMAGE_BITMAP)) < 0)
		goto fail;
	if (_snprintf(bpath2, sizeof(bpath2), "%s.bin.%s", dpath,
	              winpr_image_format_extension(WINPR_IMAGE_BITMAP)) < 0)
		goto fail;
	if (FAILED(PathCchConvertStyleA(spath, sizeof(spath), PATH_STYLE_NATIVE)))
		goto fail;
	if (FAILED(PathCchConvertStyleA(dpath, sizeof(dpath), PATH_STYLE_NATIVE)))
		goto fail;
	if (FAILED(PathCchConvertStyleA(bpath1, sizeof(bpath1), PATH_STYLE_NATIVE)))
		goto fail;
	if (FAILED(PathCchConvertStyleA(bpath2, sizeof(bpath2), PATH_STYLE_NATIVE)))
		goto fail;

	const int bmpRSize = winpr_image_read(bmp1, spath);
	if (bmpRSize <= 0)
	{
		(void)fprintf(stderr, "[%s] winpr_image_read failed for %s", __func__, spath);
		goto fail;
	}

	const int bmpWSize = winpr_image_write(bmp1, dpath);
	if (bmpWSize <= 0)
	{
		(void)fprintf(stderr, "[%s] winpr_image_write failed for %s", __func__, dpath);
		goto fail;
	}

	const int bmp2RSize = winpr_image_read(bmp2, dpath);
	if (bmp2RSize <= 0)
	{
		(void)fprintf(stderr, "[%s] winpr_image_read failed for %s", __func__, dpath);
		goto fail;
	}

	const int bmpSrcWSize = winpr_image_write_ex(bmp1, WINPR_IMAGE_BITMAP, bpath1);
	if (bmpSrcWSize <= 0)
	{
		(void)fprintf(stderr, "[%s] winpr_image_write_ex failed for %s", __func__, bpath1);
		goto fail;
	}

	/* write a bitmap and read it back.
	 * this tests if we have the proper internal format */
	const int bmpBinWSize = winpr_image_write_ex(bmp2, WINPR_IMAGE_BITMAP, bpath2);
	if (bmpBinWSize <= 0)
	{
		(void)fprintf(stderr, "[%s] winpr_image_write_ex failed for %s", __func__, bpath2);
		goto fail;
	}

	const int bmp3RSize = winpr_image_read(bmp3, bpath2);
	if (bmp3RSize <= 0)
	{
		(void)fprintf(stderr, "[%s] winpr_image_read failed for %s", __func__, bpath2);
		goto fail;
	}

	if (!winpr_image_equal(bmp1, bmp2,
	                       WINPR_IMAGE_CMP_IGNORE_DEPTH | WINPR_IMAGE_CMP_IGNORE_ALPHA |
	                           WINPR_IMAGE_CMP_FUZZY))
	{
		(void)fprintf(stderr, "[%s] winpr_image_eqal failed bmp1 bmp2", __func__);
		goto fail;
	}

	rc = winpr_image_equal(bmp3, bmp2,
	                       WINPR_IMAGE_CMP_IGNORE_DEPTH | WINPR_IMAGE_CMP_IGNORE_ALPHA |
	                           WINPR_IMAGE_CMP_FUZZY);
	if (!rc)
		(void)fprintf(stderr, "[%s] winpr_image_eqal failed bmp3 bmp2", __func__);
fail:
	winpr_image_free(bmp1, TRUE);
	winpr_image_free(bmp2, TRUE);
	winpr_image_free(bmp3, TRUE);
	return rc;
}

static BOOL test_read_write(void)
{
	BOOL rc = TRUE;
	for (UINT32 x = 0; x < UINT8_MAX; x++)
	{
		if (!winpr_image_format_is_supported(x))
			continue;
		if (!test_read_write_compare(test_src_filename, test_bin_filename, x))
			rc = FALSE;
	}
	return rc;
}

static BOOL test_load_file(const char* name)
{
	BOOL rc = FALSE;
	wImage* image = winpr_image_new();
	if (!image || !name)
		goto fail;

	const int res = winpr_image_read(image, name);
	rc = (res > 0);

fail:
	winpr_image_free(image, TRUE);
	return rc;
}

static void put_u16(BYTE* p, UINT16 v)
{
	p[0] = (BYTE)(v & 0xff);
	p[1] = (BYTE)((v >> 8) & 0xff);
}

static void put_u32(BYTE* p, UINT32 v)
{
	p[0] = (BYTE)(v & 0xff);
	p[1] = (BYTE)((v >> 8) & 0xff);
	p[2] = (BYTE)((v >> 16) & 0xff);
	p[3] = (BYTE)((v >> 24) & 0xff);
}

/* A 24bpp BMP whose biSizeImage carries the unaligned image size
 * (width * bytesPerPixel * height) selects the unaligned read path. The decoder
 * must not consume more than biSizeImage bytes from the input buffer. The buffer
 * here is allocated to the exact BMP size, so any over-read is detectable. */
static BOOL test_unaligned_no_overread(void)
{
	BOOL rc = FALSE;
	const UINT32 width = 1;
	const UINT32 height = 10;
	const UINT32 bpp = 3;
	const UINT32 uscanline = width * bpp;          /* 3, not a multiple of 4 */
	const UINT32 biSizeImage = uscanline * height; /* 30 */
	const size_t offBits = 54;                     /* 14 + 40 */
	const size_t size = offBits + biSizeImage;     /* 84 */

	wImage* image = winpr_image_new();
	BYTE* bmp = (BYTE*)calloc(1, size);
	if (!image || !bmp)
		goto fail;

	bmp[0] = 'B';
	bmp[1] = 'M';
	put_u32(&bmp[2], (UINT32)size);              /* bfSize */
	put_u32(&bmp[10], (UINT32)offBits);          /* bfOffBits */
	put_u32(&bmp[14], 40);                       /* biSize */
	put_u32(&bmp[18], width);                    /* biWidth */
	put_u32(&bmp[22], (UINT32)(-(INT32)height)); /* biHeight, top-down */
	put_u16(&bmp[26], 1);                        /* biPlanes */
	put_u16(&bmp[28], 24);                       /* biBitCount */
	put_u32(&bmp[30], 0);                        /* biCompression BI_RGB */
	put_u32(&bmp[34], biSizeImage);              /* biSizeImage */
	for (UINT32 i = 0; i < biSizeImage; i++)
		bmp[offBits + i] = (BYTE)i;

	if (winpr_image_read_buffer(image, bmp, size) <= 0)
		goto fail;

	if ((image->width != width) || (image->height != height))
		goto fail;

	for (UINT32 row = 0; row < height; row++)
	{
		for (UINT32 b = 0; b < uscanline; b++)
		{
			if (image->data[1ULL * row * image->scanline + b] != (BYTE)(row * uscanline + b))
				goto fail;
		}
	}

	rc = TRUE;
fail:
	free(bmp);
	winpr_image_free(image, TRUE);
	return rc;
}

static BOOL test_load(void)
{
	const char* names[] = {
		"rgb.16a.bmp", "rgb.16a.nocolor.bmp", "rgb.16.bmp",  "rgb.16.nocolor.bmp",
		"rgb.16x.bmp", "rgb.16x.nocolor.bmp", "rgb.24.bmp",  "rgb.24.nocolor.bmp",
		"rgb.32.bmp",  "rgb.32.nocolor.bmp",  "rgb.32x.bmp", "rgb.32x.nocolor.bmp",
		"rgb.bmp"
	};

	for (size_t x = 0; x < ARRAYSIZE(names); x++)
	{
		const char* name = names[x];
		char* fname = GetCombinedPath(TEST_SOURCE_PATH, name);
		const BOOL res = test_load_file(fname);
		free(fname);
		if (!res)
			return FALSE;
	}

	return TRUE;
}

/* Pixel data may follow color masks and additional padding after BITMAPINFOHEADER. */
static BOOL test_bmp_offbits(UINT32 compression, UINT32 padding, BOOL topDown)
{
	BOOL rc = FALSE;
	const UINT32 width = 2;
	const UINT32 height = 2;
	const UINT32 bpp = 32;
	const UINT32 stride = width * bpp / 8;
	const UINT32 biSizeImage = stride * height;
	const size_t headerSize = 54; /* 14 byte file header + 40 byte info header */
	const size_t maskSize = (compression == BI_BITFIELDS) ? 3 * sizeof(DWORD) : 0;
	const size_t minOffset = headerSize + maskSize;
	const size_t offBits = minOffset + padding;
	const size_t size = offBits + biSizeImage;

	wImage* image = winpr_image_new();
	BYTE* bmp = (BYTE*)calloc(1, size);
	if (!image || !bmp)
		goto fail;

	bmp[0] = 'B';
	bmp[1] = 'M';
	put_u32(&bmp[2], (UINT32)size);                                 /* bfSize */
	put_u32(&bmp[10], (UINT32)offBits);                             /* bfOffBits */
	put_u32(&bmp[14], 40);                                          /* biSize */
	put_u32(&bmp[18], width);                                       /* biWidth */
	put_u32(&bmp[22], topDown ? (UINT32)(-(INT32)height) : height); /* biHeight */
	put_u16(&bmp[26], 1);                                           /* biPlanes */
	put_u16(&bmp[28], bpp);                                         /* biBitCount */
	put_u32(&bmp[30], compression);                                 /* biCompression */
	put_u32(&bmp[34], biSizeImage);                                 /* biSizeImage */
	if (compression == BI_BITFIELDS)
	{
		put_u32(&bmp[54], 0x00FF0000); /* red color mask */
		put_u32(&bmp[58], 0x0000FF00); /* green color mask */
		put_u32(&bmp[62], 0x000000FF); /* blue color mask */
	}

	{
		const BYTE pixels[16] = { 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08,
			                      0x11, 0x12, 0x13, 0x14, 0x15, 0x16, 0x17, 0x18 };
		memcpy(&bmp[offBits], pixels, sizeof(pixels));

		if (winpr_image_read_buffer(image, bmp, size) <= 0)
		{
			(void)fprintf(stderr, "[%s] failed to read BMP at offset %" PRIuz "\n", __func__,
			              offBits);
			goto fail;
		}

		if ((image->width != width) || (image->height != height) || (image->bitsPerPixel != bpp) ||
		    (image->bytesPerPixel != bpp / 8) || (image->scanline != stride) || !image->data)
		{
			(void)fprintf(stderr, "[%s] unexpected image layout\n", __func__);
			goto fail;
		}

		for (size_t row = 0; row < height; row++)
		{
			const size_t srcRow = topDown ? row : height - 1 - row;
			if (memcmp(&image->data[row * image->scanline], &pixels[srcRow * stride], stride) != 0)
			{
				(void)fprintf(stderr, "[%s] unexpected pixels in row %" PRIuz "\n", __func__, row);
				goto fail;
			}
		}
	}

	/* Reject offsets overlapping headers or masks, beyond the buffer, or leaving
	 * too few bytes for the pixel data. */
	{
		const UINT32 offsets[] = { 0,
			                       (UINT32)(headerSize - 1),
			                       (UINT32)(minOffset - 1),
			                       (UINT32)(size - 1),
			                       (UINT32)size,
			                       (UINT32)(size + 1),
			                       UINT32_MAX };
		for (size_t x = 0; x < ARRAYSIZE(offsets); x++)
		{
			winpr_image_free(image, TRUE);
			image = winpr_image_new();
			if (!image)
				goto fail;
			put_u32(&bmp[10], offsets[x]); /* bfOffBits */
			if (winpr_image_read_buffer(image, bmp, size) > 0)
			{
				(void)fprintf(stderr, "[%s] accepted invalid offset %" PRIu32 "\n", __func__,
				              offsets[x]);
				goto fail;
			}
		}
	}

	rc = TRUE;
fail:
	free(bmp);
	winpr_image_free(image, TRUE);
	return rc;
}

/* Bitmaps are written bottom-up with a plain BITMAPINFOHEADER, the layout every reader
 * understands, e.g. Windows when synthesizing CF_BITMAP from a CF_DIB. */
static BOOL test_write_bottom_up(void)
{
	BOOL rc = FALSE;
	const UINT32 width = 2;
	const UINT32 height = 2;
	const UINT32 stride = width * 4;
	const size_t offBits = 54;
	const size_t size = offBits + 1ull * stride * height;
	const BYTE pixels[16] = { 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08,
		                      0x11, 0x12, 0x13, 0x14, 0x15, 0x16, 0x17, 0x18 };

	wImage* image = winpr_image_new();
	BYTE* bmp = (BYTE*)calloc(1, size);
	BYTE* out = nullptr;
	size_t outSize = 0;
	if (!image || !bmp)
		goto fail;

	bmp[0] = 'B';
	bmp[1] = 'M';
	put_u32(&bmp[2], (UINT32)size);                      /* bfSize */
	put_u32(&bmp[10], (UINT32)offBits);                  /* bfOffBits */
	put_u32(&bmp[14], 40);                               /* biSize */
	put_u32(&bmp[18], width);                            /* biWidth */
	put_u32(&bmp[22], (UINT32)(-(INT32)height));         /* biHeight, top-down */
	put_u16(&bmp[26], 1);                                /* biPlanes */
	put_u16(&bmp[28], 32);                               /* biBitCount */
	put_u32(&bmp[30], BI_RGB);                           /* biCompression */
	put_u32(&bmp[34], (UINT32)(1ull * stride * height)); /* biSizeImage */
	memcpy(&bmp[offBits], pixels, sizeof(pixels));

	if (winpr_image_read_buffer(image, bmp, size) <= 0)
		goto fail;

	out = winpr_image_write_buffer(image, WINPR_IMAGE_BITMAP, &outSize);
	if (!out || (outSize < offBits + sizeof(pixels)))
	{
		(void)fprintf(stderr, "[%s] winpr_image_write_buffer failed\n", __func__);
		goto fail;
	}

	{
		const UINT32 bfOffBits = winpr_Data_Get_UINT32(&out[10]);
		const UINT32 biSize = winpr_Data_Get_UINT32(&out[14]);
		const INT32 biHeight = winpr_Data_Get_INT32(&out[22]);
		const UINT32 biCompression = winpr_Data_Get_UINT32(&out[30]);
		if ((biSize != 40) || (biHeight != (INT32)height) || (biCompression != BI_RGB) ||
		    (bfOffBits + sizeof(pixels) > outSize))
		{
			(void)fprintf(stderr,
			              "[%s] unexpected header biSize=%" PRIu32 " biHeight=%" PRId32
			              " biCompression=%" PRIu32 "\n",
			              __func__, biSize, biHeight, biCompression);
			goto fail;
		}

		/* the last row in the file is the top row of the image */
		if ((memcmp(&out[bfOffBits], &pixels[stride], stride) != 0) ||
		    (memcmp(&out[bfOffBits + stride], &pixels[0], stride) != 0))
		{
			(void)fprintf(stderr, "[%s] rows are not stored bottom-up\n", __func__);
			goto fail;
		}
	}

	rc = TRUE;
fail:
	free(out);
	free(bmp);
	winpr_image_free(image, TRUE);
	return rc;
}

/* The written resolution must describe square pixels, whatever the size of the image */
static BOOL test_write_resolution(void)
{
	BOOL rc = FALSE;
	BYTE pixels[3 * 4 * 2] = WINPR_C_ARRAY_INIT;
	size_t outSize = 0;

	wImage* image = winpr_image_new();
	if (!image)
		return FALSE;

	image->width = 3;
	image->height = 2;
	image->bitsPerPixel = 32;
	image->bytesPerPixel = 4;
	image->scanline = image->width * image->bytesPerPixel;
	image->data = pixels;

	BYTE* out = winpr_image_write_buffer(image, WINPR_IMAGE_BITMAP, &outSize);
	image->data = nullptr;
	if (!out || (outSize < WINPR_IMAGE_BMP_HEADER_LEN))
	{
		(void)fprintf(stderr, "[%s] winpr_image_write_buffer failed\n", __func__);
		goto fail;
	}

	{
		const INT32 xPelsPerMeter = winpr_Data_Get_INT32(&out[38]);
		const INT32 yPelsPerMeter = winpr_Data_Get_INT32(&out[42]);
		if (xPelsPerMeter != yPelsPerMeter)
		{
			(void)fprintf(stderr,
			              "[%s] biXPelsPerMeter=%" PRId32 " != biYPelsPerMeter=%" PRId32 "\n",
			              __func__, xPelsPerMeter, yPelsPerMeter);
			goto fail;
		}
	}

	rc = TRUE;
fail:
	free(out);
	winpr_image_free(image, TRUE);
	return rc;
}

/* Rows that are not padded to 4 bytes, as a 24 bpp PNG decodes to, are padded when writing */
static BOOL test_write_unpadded_rows(void)
{
	BOOL rc = FALSE;
	const UINT32 width = 3;
	const UINT32 height = 2;
	const size_t row = 3ull * width; /* 9 bytes */
	const size_t padded = 12;        /* rounded up to 4 bytes */
	const BYTE pixels[18] = { 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08, 0x09,
		                      0x11, 0x12, 0x13, 0x14, 0x15, 0x16, 0x17, 0x18, 0x19 };

	BYTE* out = nullptr;
	size_t outSize = 0;
	wImage* image = winpr_image_new();
	if (!image)
		goto fail;

	image->data = (BYTE*)malloc(sizeof(pixels));
	if (!image->data)
		goto fail;
	memcpy(image->data, pixels, sizeof(pixels));
	image->width = width;
	image->height = height;
	image->bitsPerPixel = 24;
	image->bytesPerPixel = 3;
	image->scanline = (UINT32)row;

	out = winpr_image_write_buffer(image, WINPR_IMAGE_BITMAP, &outSize);
	if (!out)
	{
		(void)fprintf(stderr, "[%s] winpr_image_write_buffer failed\n", __func__);
		goto fail;
	}

	{
		const UINT32 bfOffBits = winpr_Data_Get_UINT32(&out[10]);
		const BYTE zero[3] = WINPR_C_ARRAY_INIT;
		if ((outSize != bfOffBits + padded * height) ||
		    (memcmp(&out[bfOffBits], &pixels[row], row) != 0) ||
		    (memcmp(&out[bfOffBits + row], zero, padded - row) != 0) ||
		    (memcmp(&out[bfOffBits + padded], &pixels[0], row) != 0) ||
		    (memcmp(&out[bfOffBits + padded + row], zero, padded - row) != 0))
		{
			(void)fprintf(stderr, "[%s] unexpected pixel data\n", __func__);
			goto fail;
		}
	}

	rc = TRUE;
fail:
	free(out);
	winpr_image_free(image, TRUE);
	return rc;
}

/* PNG writes go through the png_write_data callback, which grows its buffer
 * with realloc. A failed realloc must abort the write instead of copying past
 * the end of the old buffer (CVE-2026-109256). The failure itself needs an
 * exhausted allocator and is not triggered here; this exercises the callback
 * growth path end to end so the fix cannot silently break PNG output. */
static BOOL test_png_write_roundtrip(void)
{
	BOOL rc = FALSE;
	const UINT32 width = 5;
	const UINT32 height = 4;
	const UINT32 stride = width * 4;
	BYTE* out = nullptr;
	size_t outSize = 0;
	wImage* image = winpr_image_new();
	wImage* back = winpr_image_new();
	if (!image || !back)
		goto fail;

	if (!winpr_image_format_is_supported(WINPR_IMAGE_PNG))
	{
		rc = TRUE;
		goto fail;
	}

	image->data = (BYTE*)malloc(1ull * stride * height);
	if (!image->data)
		goto fail;
	for (UINT32 y = 0; y < height; y++)
	{
		for (UINT32 x = 0; x < width; x++)
		{
			BYTE* px = &image->data[1ull * y * stride + 4ull * x];
			px[0] = (BYTE)(x * 17);
			px[1] = (BYTE)(y * 31);
			px[2] = (BYTE)(x + y);
			px[3] = 0xFF;
		}
	}
	image->width = width;
	image->height = height;
	image->bitsPerPixel = 32;
	image->bytesPerPixel = 4;
	image->scanline = stride;

	out = winpr_image_write_buffer(image, WINPR_IMAGE_PNG, &outSize);
	if (!out || (outSize < 8))
	{
		(void)fprintf(stderr, "[%s] winpr_image_write_buffer(PNG) failed\n", __func__);
		goto fail;
	}

	/* PNG signature */
	if ((out[0] != 137) || (out[1] != 'P') || (out[2] != 'N') || (out[3] != 'G'))
	{
		(void)fprintf(stderr, "[%s] missing PNG signature\n", __func__);
		goto fail;
	}

	if (winpr_image_read_buffer(back, out, outSize) <= 0)
	{
		(void)fprintf(stderr, "[%s] winpr_image_read_buffer(PNG) failed\n", __func__);
		goto fail;
	}

	if ((back->width != width) || (back->height != height))
	{
		(void)fprintf(stderr, "[%s] PNG roundtrip dimensions mismatch\n", __func__);
		goto fail;
	}

	rc = TRUE;
fail:
	free(out);
	winpr_image_free(image, TRUE);
	winpr_image_free(back, TRUE);
	return rc;
}

/* A wImage has no color table, so an 8 bpp image can not be written as PNG.
 * The writer must refuse it and release everything it allocated on the way
 * (the latter is what leak checking builds verify here). */
static BOOL test_png_write_indexed(void)
{
	BOOL rc = FALSE;
	const UINT32 width = 5;
	const UINT32 height = 4;
	BYTE* out = nullptr;
	size_t outSize = 0;
	wImage* image = winpr_image_new();
	if (!image)
		goto fail;

	if (!winpr_image_format_is_supported(WINPR_IMAGE_PNG))
	{
		rc = TRUE;
		goto fail;
	}

	image->data = (BYTE*)calloc(height, width);
	if (!image->data)
		goto fail;
	image->width = width;
	image->height = height;
	image->bitsPerPixel = 8;
	image->bytesPerPixel = 1;
	image->scanline = width;

	out = winpr_image_write_buffer(image, WINPR_IMAGE_PNG, &outSize);
	if (out || (outSize != 0))
	{
		(void)fprintf(stderr, "[%s] winpr_image_write_buffer(PNG) wrote an 8 bpp image\n",
		              __func__);
		goto fail;
	}

	rc = TRUE;
fail:
	free(out);
	winpr_image_free(image, TRUE);
	return rc;
}

int TestImage(int argc, char* argv[])
{
	int rc = 0;

	WINPR_UNUSED(argc);
	WINPR_UNUSED(argv);

	if (!test_equal())
		rc -= 1;

	if (!test_read_write())
		rc -= 2;

	if (!test_load())
		rc -= 4;

	if (!test_unaligned_no_overread())
		rc -= 8;

	if (!test_bmp_offbits(BI_BITFIELDS, 0, FALSE) || !test_bmp_offbits(BI_BITFIELDS, 4, TRUE) ||
	    !test_bmp_offbits(BI_RGB, 0, FALSE) || !test_bmp_offbits(BI_RGB, 12, TRUE))
		rc -= 16;

	if (!test_write_bottom_up() || !test_write_resolution())
		rc -= 32;

	if (!test_write_unpadded_rows())
		rc -= 64;

	if (!test_png_write_roundtrip() || !test_png_write_indexed())
		rc -= 128;

	return rc;
}
