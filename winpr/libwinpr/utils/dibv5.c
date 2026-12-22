/*
 * dibv5.c - CF_DIBV5 (packed BITMAPV5HEADER DIB) encoder / decoder
 *
 * Copyright 2026 Armin Novak <anovak@thincast.com>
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
#include "dibv5.h"

#include <stdlib.h>
#include <string.h>
#include <limits.h>

#include <winpr/config.h>

#if defined(WINPR_UTILS_IMAGE_PNG)
#include <png.h>
#if PNG_LIBPNG_VER < 10629
#error "libpng >= 1.6.29 is required (simplified memory read/write API)"
#endif
#endif

#if defined(WINPR_UTILS_IMAGE_JPEG)
#include <stdio.h> /* jpeglib.h needs FILE / size_t */
#include <setjmp.h>
#define INT32 INT32_WINPR
#include <jpeglib.h>
#undef INT32
#include <jerror.h>
#endif

#include <winpr/stream.h>
#include <winpr/wlog.h>
#include "../log.h"

#define DIBV5_TAG WINPR_TAG("clipboard.dibv5")
#define TAG DIBV5_TAG

#define V5_HEADER_SIZE 124u

const char* dibv5_strerror(int err)
{
	switch (err)
	{
		case DIBV5_OK:
			return "success";
		case DIBV5_E_ARG:
			return "invalid argument";
		case DIBV5_E_NOMEM:
			return "out of memory";
		case DIBV5_E_TRUNCATED:
			return "truncated data";
		case DIBV5_E_FORMAT:
			return "malformed bitmap";
		case DIBV5_E_UNSUPPORTED:
			return "unsupported bitmap variant";
		case DIBV5_E_TOO_LARGE:
			return "image too large";
		case DIBV5_E_CODEC:
			return "JPEG/PNG codec error";
		default:
			return "unknown error";
	}
}

void dibv5_free(void* p)
{
	free(p);
}

void dibv5_image_free(dibv5_image* img)
{
	if (!img)
		return;
	free(img->pixels);
	free(img->profile);
	memset(img, 0, sizeof *img);
}

WINPR_ATTR_NODISCARD
static int alloc_rgba(uint32_t w, uint32_t h, uint8_t** out)
{
	if (w == 0 || h == 0)
		return DIBV5_E_FORMAT;
	if (1ull * w * h > DIBV5_MAX_PIXELS)
		return DIBV5_E_TOO_LARGE;
	if (1ull * w * h * 4 > SIZE_MAX)
		return DIBV5_E_TOO_LARGE;

	WINPR_ASSERT(out);
	*out = (uint8_t*)calloc(1ull * w * h, 4);
	return *out ? DIBV5_OK : DIBV5_E_NOMEM;
}

/* ======================================================================== */
/* Bit-field channel extraction                                             */
/* ======================================================================== */
typedef struct
{
	uint32_t mask;
	unsigned shift, bits;
} chan_t;

WINPR_ATTR_NODISCARD
static chan_t make_chan(uint32_t mask)
{
	chan_t c = { .mask = mask, .shift = 0, .bits = 0 };
	if (!mask)
		return c;
	while (!((mask >> c.shift) & 1u))
		c.shift++;
	while (c.shift + c.bits < 32 && ((mask >> (c.shift + c.bits)) & 1u))
		c.bits++;
	return c;
}

WINPR_ATTR_NODISCARD
static uint8_t chan_get(const chan_t* c, uint32_t px, uint8_t dflt)
{
	uint32_t v = 0;
	uint32_t maxv = 0;

	WINPR_ASSERT(c);

	if (!c->bits)
		return dflt;
	v = (px & c->mask) >> c->shift;
	if (c->bits == 8)
		return (uint8_t)v;
	if (c->bits > 8)
		return (uint8_t)(v >> (c->bits - 8));
	maxv = (1u << c->bits) - 1u;
	return (uint8_t)((v * 255u + maxv / 2u) / maxv);
}

/* ======================================================================== */
/* PNG (libpng simplified API)                                              */
/* ======================================================================== */
#if defined(WINPR_UTILS_IMAGE_PNG)
WINPR_ATTR_NODISCARD
static int png_decode_mem(const uint8_t* data, size_t len, dibv5_image* out)
{
	png_image img = WINPR_C_ARRAY_INIT;
	int rc = 0;

	WINPR_ASSERT(data || (len == 0));
	WINPR_ASSERT(out);

	img.version = PNG_IMAGE_VERSION;
	if (!png_image_begin_read_from_memory(&img, data, len))
	{
		WLog_ERR(TAG, "BI_PNG payload: %s", img.message);
		return DIBV5_E_CODEC;
	}
	out->has_alpha = (img.format & PNG_FORMAT_FLAG_ALPHA) ? 1 : 0;
	img.format = PNG_FORMAT_RGBA;
	rc = alloc_rgba(img.width, img.height, &out->pixels);
	if (rc)
	{
		png_image_free(&img);
		return rc;
	}
	if (!png_image_finish_read(&img, nullptr, out->pixels, 0, nullptr))
	{
		WLog_ERR(TAG, "BI_PNG payload: %s", img.message);
		free(out->pixels);
		out->pixels = nullptr;
		return DIBV5_E_CODEC;
	}
	out->width = img.width;
	out->height = img.height;
	return DIBV5_OK;
}

WINPR_ATTR_NODISCARD
static int png_encode_mem(const uint8_t* rgba, uint32_t w, uint32_t h, size_t stride, uint8_t** out,
                          size_t* out_len)
{
	png_image img = WINPR_C_ARRAY_INIT;
	png_alloc_size_t sz = 0;
	uint8_t* tmp = nullptr;
	uint8_t* buf = nullptr;
	const void* src = rgba;
	png_int_32 row_comp = 0;
	int opaque = 1;

	for (size_t y = 0; y < h && opaque; y++)
		for (size_t x = 0; x < w; x++)
			if (rgba[3ull + y * stride + x * 4ull] != 255)
			{
				opaque = 0;
				break;
			}

	img.version = PNG_IMAGE_VERSION;
	img.width = w;
	img.height = h;

	if (opaque)
	{
		/* Write RGB to save space: repack into a tight 3-channel buffer. */
		tmp = (uint8_t*)malloc(1ull * w * h * 3);
		if (!tmp)
			return DIBV5_E_NOMEM;
		for (size_t y = 0; y < h; y++)
			for (size_t x = 0; x < w; x++)
				memcpy(tmp + (y * w + x) * 3ull, rgba + y * stride + x * 4ull, 3);
		img.format = PNG_FORMAT_RGB;
		src = tmp;
		row_comp = (png_int_32)(w * 3ull);
	}
	else
	{
		/* simplified-API stride counts components; 8-bit => equals bytes */
		if (stride > 0x7FFFFFFF)
			return DIBV5_E_TOO_LARGE;
		img.format = PNG_FORMAT_RGBA;
		row_comp = (png_int_32)stride;
	}

	if (!png_image_write_to_memory(&img, nullptr, &sz, 0, src, row_comp, nullptr))
	{
		WLog_ERR(TAG, "PNG encode: %s", img.message);
		free(tmp);
		return DIBV5_E_CODEC;
	}
	buf = (uint8_t*)malloc(sz);
	if (!buf)
	{
		free(tmp);
		return DIBV5_E_NOMEM;
	}
	if (!png_image_write_to_memory(&img, buf, &sz, 0, src, row_comp, nullptr))
	{
		WLog_ERR(TAG, "PNG encode: %s", img.message);
		free(tmp);
		free(buf);
		return DIBV5_E_CODEC;
	}
	free(tmp);
	*out = buf;
	*out_len = 1ull * sz;
	return DIBV5_OK;
}
#endif /* WINPR_UTILS_IMAGE_PNG */

/* ======================================================================== */
/* JPEG (libjpeg) - memory source / destination managers via public API     */
/* (portable to IJG libjpeg 6b..9 and libjpeg-turbo)                        */
/* ======================================================================== */
#if defined(WINPR_UTILS_IMAGE_JPEG)
typedef struct
{
	struct jpeg_error_mgr pub;
	jmp_buf jb;
} jerr_t;

WINPR_DECLSPEC_NORETURN
static void j_error_exit(j_common_ptr c)
{
	WINPR_ASSERT(c);
	longjmp(((jerr_t*)c->err)->jb, 1);
}

static void j_output_message(j_common_ptr c)
{
	char msg[JMSG_LENGTH_MAX] = WINPR_C_ARRAY_INIT;
	WINPR_ASSERT(c);

	(*c->err->format_message)(c, msg);
	WLog_WARN(TAG, "libjpeg: %s", msg);
}

/* --- source: a fixed memory block --- */
static void j_src_init(j_decompress_ptr c)
{
	(void)c;
}

WINPR_ATTR_NODISCARD
static boolean j_src_fill(j_decompress_ptr c)
{
	/* Ran out of data: feed a fake EOI so truncated files still decode. */
	static const JOCTET eoi[2] = { 0xFF, JPEG_EOI };
	WINPR_ASSERT(c);
	WINPR_ASSERT(c->src);

	WARNMS(c, JWRN_JPEG_EOF);
	c->src->next_input_byte = eoi;
	c->src->bytes_in_buffer = 2;
	return TRUE;
}

static void j_src_skip(j_decompress_ptr c, long n)
{
	WINPR_ASSERT(c);
	WINPR_ASSERT(c->src);

	if (n <= 0)
		return;

	const size_t un = WINPR_ASSERTING_INT_CAST(size_t, n);
	if (un > c->src->bytes_in_buffer)
	{
		c->src->next_input_byte += c->src->bytes_in_buffer;
		c->src->bytes_in_buffer = 0;
		(void)j_src_fill(c);
	}
	else
	{
		c->src->next_input_byte += un;
		c->src->bytes_in_buffer -= un;
	}
}

static void j_src_term(j_decompress_ptr c)
{
	(void)c;
}

/* --- destination: a growable heap buffer --- */
typedef struct
{
	struct jpeg_destination_mgr pub;
	JOCTET* buf;
	size_t cap;
} jdst_t;

static void j_dst_init(j_compress_ptr c)
{
	WINPR_ASSERT(c);

	jdst_t* d = (jdst_t*)c->dest;
	WINPR_ASSERT(d);

	d->cap = 65536;
	d->buf = (JOCTET*)malloc(d->cap);
	if (!d->buf)
		ERREXIT1(c, JERR_OUT_OF_MEMORY, 0);
	d->pub.next_output_byte = d->buf;
	d->pub.free_in_buffer = d->cap;
}

WINPR_ATTR_NODISCARD
static boolean j_dst_empty(j_compress_ptr c)
{
	WINPR_ASSERT(c);

	jdst_t* d = (jdst_t*)c->dest;
	WINPR_ASSERT(d);

	size_t ncap = d->cap * 2ull;
	JOCTET* nb = (JOCTET*)realloc(d->buf, ncap);
	if (!nb)
		ERREXIT1(c, JERR_OUT_OF_MEMORY, 0);
	d->buf = nb;
	d->pub.next_output_byte = &nb[d->cap]; /* buffer was entirely full */
	d->pub.free_in_buffer = ncap - d->cap;
	d->cap = ncap;
	return TRUE;
}

static void j_dst_term(j_compress_ptr c)
{
	(void)c;
}

WINPR_ATTR_NODISCARD
static int jpeg_decode_mem(const uint8_t* data, size_t len, dibv5_image* out)
{
	struct jpeg_decompress_struct ci = WINPR_C_ARRAY_INIT;
	struct jpeg_source_mgr src = WINPR_C_ARRAY_INIT;
	jerr_t jerr = WINPR_C_ARRAY_INIT;
	uint8_t* volatile pix = nullptr;
	uint8_t* volatile row = nullptr;
	int rc = 0;

	WINPR_ASSERT(data || (len == 0));
	WINPR_ASSERT(out);

	ci.err = jpeg_std_error(&jerr.pub);
	jerr.pub.error_exit = j_error_exit;
	jerr.pub.output_message = j_output_message;
	if (setjmp(jerr.jb))
	{
		char msg[JMSG_LENGTH_MAX] = WINPR_C_ARRAY_INIT;
		(*ci.err->format_message)((j_common_ptr)&ci, msg);
		WLog_ERR(TAG, "BI_JPEG payload: %s", msg);
		jpeg_destroy_decompress(&ci);
		free(pix);
		free(row);
		return DIBV5_E_CODEC;
	}
	jpeg_create_decompress(&ci);

	src.init_source = j_src_init;
	src.fill_input_buffer = j_src_fill;
	src.skip_input_data = j_src_skip;
	src.resync_to_restart = jpeg_resync_to_restart;
	src.term_source = j_src_term;
	src.next_input_byte = (const JOCTET*)data;
	src.bytes_in_buffer = len;
	ci.src = &src;

	jpeg_read_header(&ci, TRUE);

	switch (ci.jpeg_color_space)
	{
		case JCS_GRAYSCALE:
			ci.out_color_space = JCS_GRAYSCALE;
			break;
		case JCS_CMYK:
		case JCS_YCCK:
			ci.out_color_space = JCS_CMYK;
			break;
		default:
			ci.out_color_space = JCS_RGB;
			break;
	}
	jpeg_start_decompress(&ci);

	/* only known now: jpeg_read_header() leaves them 0 */
	if ((ci.output_width <= 0) || (ci.output_height <= 0) || (ci.output_components <= 0))
	{
		jpeg_destroy_decompress(&ci);
		return DIBV5_E_CODEC;
	}

	{
		uint8_t* p = nullptr;
		rc = alloc_rgba(ci.output_width, ci.output_height, &p);
		if (rc)
		{
			jpeg_destroy_decompress(&ci);
			return rc;
		}
		pix = p;
	}
	row = (uint8_t*)calloc(1ull * ci.output_width,
	                       WINPR_ASSERTING_INT_CAST(UINT32, ci.output_components));
	if (!row)
	{
		jpeg_destroy_decompress(&ci);
		free(pix);
		return DIBV5_E_NOMEM;
	}

	while (ci.output_scanline < ci.output_height)
	{
		JSAMPROW r = row;
		uint8_t* d = &pix[4ull * ci.output_scanline * ci.output_width];
		jpeg_read_scanlines(&ci, &r, 1);
		for (JDIMENSION x = 0; x < ci.output_width; x++, d += 4)
		{
			const uint8_t* s = &row[x * WINPR_ASSERTING_INT_CAST(size_t, ci.output_components)];
			if (ci.output_components == 1)
			{
				d[0] = d[1] = d[2] = s[0];
			}
			else if (ci.output_components == 3)
			{
				d[0] = s[0];
				d[1] = s[1];
				d[2] = s[2];
			}
			else
			{
				/* CMYK; Adobe files store inverted values */
				unsigned cc = s[0];
				unsigned m = s[1];
				unsigned yy = s[2];
				unsigned k = s[3];
				if (!ci.saw_Adobe_marker)
				{
					cc = 255 - cc;
					m = 255 - m;
					yy = 255 - yy;
					k = 255 - k;
				}
				d[0] = (uint8_t)((cc * k + 127) / 255);
				d[1] = (uint8_t)((m * k + 127) / 255);
				d[2] = (uint8_t)((yy * k + 127) / 255);
			}
			d[3] = 255;
		}
	}
	jpeg_finish_decompress(&ci);
	out->width = ci.output_width;
	out->height = ci.output_height;
	jpeg_destroy_decompress(&ci);
	free(row);
	out->pixels = pix;
	out->has_alpha = 0;
	return DIBV5_OK;
}

WINPR_ATTR_NODISCARD
static int jpeg_encode_mem(const uint8_t* rgba, uint32_t w, uint32_t h, size_t stride, int quality,
                           int32_t xppm, int32_t yppm, uint8_t** out, size_t* out_len)
{
	struct jpeg_compress_struct ci = WINPR_C_ARRAY_INIT;
	jerr_t jerr = WINPR_C_ARRAY_INIT;

	jdst_t* dst = (jdst_t*)calloc(1, sizeof(jdst_t));
	uint8_t* row = (uint8_t*)malloc(3ull * w);
	if (!dst || !row)
	{
		free(dst);
		free(row);
		return DIBV5_E_NOMEM;
	}

	ci.err = jpeg_std_error(&jerr.pub);
	jerr.pub.error_exit = j_error_exit;
	jerr.pub.output_message = j_output_message;
	if (setjmp(jerr.jb))
	{
		char msg[JMSG_LENGTH_MAX] = WINPR_C_ARRAY_INIT;
		(*ci.err->format_message)((j_common_ptr)&ci, msg);
		WLog_ERR(TAG, "JPEG encode: %s", msg);
		jpeg_destroy_compress(&ci);
		free(dst->buf);
		free(dst);
		free(row);
		return DIBV5_E_CODEC;
	}
	jpeg_create_compress(&ci);
	dst->pub.init_destination = j_dst_init;
	dst->pub.empty_output_buffer = j_dst_empty;
	dst->pub.term_destination = j_dst_term;
	ci.dest = &dst->pub;

	ci.image_width = w;
	ci.image_height = h;
	ci.input_components = 3;
	ci.in_color_space = JCS_RGB;
	jpeg_set_defaults(&ci);
	jpeg_set_quality(&ci, quality, TRUE);
	if (xppm > 0 && yppm > 0)
	{
		ci.density_unit = 2; /* dots per cm */
		ci.X_density = (UINT16)((xppm + 50) / 100);
		ci.Y_density = (UINT16)((yppm + 50) / 100);
	}
	jpeg_start_compress(&ci, TRUE);
	while (ci.next_scanline < ci.image_height)
	{
		const uint8_t* s = &rgba[1ull * ci.next_scanline * stride];
		JSAMPROW r = row;
		uint32_t x = 0;
		for (x = 0; x < w; x++)
		{
			row[x * 3 + 0] = s[x * 4 + 0];
			row[x * 3 + 1] = s[x * 4 + 1];
			row[x * 3 + 2] = s[x * 4 + 2];
		}
		jpeg_write_scanlines(&ci, &r, 1);
	}
	jpeg_finish_compress(&ci);
	*out = dst->buf;
	*out_len = dst->cap - dst->pub.free_in_buffer;
	jpeg_destroy_compress(&ci);
	free(dst);
	free(row);
	return DIBV5_OK;
}
#endif /* WINPR_UTILS_IMAGE_JPEG */

/* ======================================================================== */
/* RLE4 / RLE8                                                              */
/* ======================================================================== */
static void rle_put(dibv5_image* im, const uint8_t pal[256][4], uint32_t x, uint32_t y,
                    unsigned idx)
{
	WINPR_ASSERT(im);

	if (x >= im->width || y >= im->height)
		return;
	uint8_t* d = im->pixels + (1ull * (im->height - 1 - y) * im->width + x) * 4ull; /* bottom-up */
	memcpy(d, pal[idx & 0xFF], 4);
}

/* `s` covers exactly the RLE stream. Truncation simply ends decoding. */
static void rle_decode(wStream* s, int rle4, dibv5_image* im, const uint8_t pal[256][4])
{
	uint32_t x = 0;
	uint32_t y = 0;

	WINPR_ASSERT(im);
	while (Stream_GetRemainingLength(s) >= 2 && y < im->height)
	{
		const BYTE cnt = Stream_Get_UINT8(s);
		const BYTE val = Stream_Get_UINT8(s);

		if (cnt)
		{ /* encoded run */
			for (BYTE k = 0; k < cnt; k++, x++)
				rle_put(im, pal, x, y, rle4 ? ((k & 1) ? (val & 15u) : (val >> 4)) : val);
		}
		else if (val == 0)
		{ /* end of line */
			x = 0;
			y++;
		}
		else if (val == 1)
		{ /* end of bitmap */
			break;
		}
		else if (val == 2)
		{ /* delta */
			if (Stream_GetRemainingLength(s) < 2)
				break;
			const BYTE dx = Stream_Get_UINT8(s);
			const BYTE dy = Stream_Get_UINT8(s);
			x += dx;
			y += dy;
		}
		else
		{ /* absolute run */
			size_t bytes = rle4 ? (val + 1u) / 2u : val;
			if (Stream_GetRemainingLength(s) < bytes)
				break;

			BYTE b = 0;
			for (BYTE k = 0; k < val; k++, x++)
			{
				if (!rle4 || !(k & 1))
					b = Stream_Get_UINT8(s);
				rle_put(im, pal, x, y, rle4 ? ((k & 1) ? (b & 15u) : (b >> 4)) : b);
			}
			if ((bytes & 1) && Stream_GetRemainingLength(s) >= 1)
				Stream_Seek(s, 1); /* word alignment */
		}
	}
}

/* ======================================================================== */
/* Decoder                                                                  */
/* ======================================================================== */
int dibv5_decode(const void* data_, size_t size, unsigned flags, dibv5_image* out)
{
	const uint8_t* data = (const uint8_t*)data_;
	wStream sbuf = WINPR_C_ARRAY_INIT;
	size_t hdr = 0; /* stream position of the info header */
	size_t pix_override = 0;
	size_t pix = 0;
	size_t pal_start = 0;
	size_t avail = 0;
	size_t pal_entries = 0;
	size_t pal_entry_size = 0;
	UINT32 comp = DIBV5_BI_RGB;
	UINT32 size_image = 0;
	UINT32 clr_used = 0;
	UINT32 clr_important = 0;
	UINT32 rmask = 0;
	UINT32 gmask = 0;
	UINT32 bmask = 0;
	UINT32 amask = 0;
	UINT32 cs_type = 0;
	UINT32 intent = 0;
	UINT32 prof_off = 0;
	UINT32 prof_size = 0;
	INT32 w = 0;
	INT32 h = 0;
	INT32 xppm = 0;
	INT32 yppm = 0;
	UINT16 planes = 0;
	UINT16 bpp = 0;
	int core = 0;
	int top_down = 0;
	int src_has_alpha = 0;
	uint8_t pal[256][4];
	int rc = 0;

	if (!data || !out)
		return DIBV5_E_ARG;
	memset(out, 0, sizeof *out);

	wStream* s = Stream_StaticConstInit(&sbuf, data, size);
	if (!s)
		return DIBV5_E_ARG;

	/* Optional BITMAPFILEHEADER (a .bmp file rather than a clipboard DIB). */
	if (size >= 18 && data[0] == 'B' && data[1] == 'M')
	{
		Stream_Seek(s, 10); /* bfType, bfSize, bfReserved1/2 */
		const UINT32 bf_off = Stream_Get_UINT32(s);
		hdr = 14;
		if (bf_off >= 14)
			pix_override = bf_off;
	}

	if (!Stream_CheckAndLogRequiredLength(TAG, s, 4))
		return DIBV5_E_TRUNCATED;
	const UINT32 hs = Stream_Get_UINT32(s);
	core = (hs == 12);
	if (!core && !(hs == 40 || hs == 52 || hs == 56 || hs == 108 || hs >= V5_HEADER_SIZE))
	{
		WLog_WARN(TAG, "unsupported bitmap header size %" PRIu32, hs);
		return DIBV5_E_UNSUPPORTED; /* includes OS/2 2.x headers (16, 64) */
	}
	if (!Stream_CheckAndLogRequiredLength(TAG, s, hs - 4))
		return DIBV5_E_TRUNCATED;

	if (core)
	{ /* BITMAPCOREHEADER */
		const UINT16 cw = Stream_Get_UINT16(s);
		const UINT16 ch = Stream_Get_UINT16(s);
		planes = Stream_Get_UINT16(s);
		bpp = Stream_Get_UINT16(s);
		w = cw;
		h = ch;
	}
	else
	{ /* BITMAPINFOHEADER ... BITMAPV5HEADER */
		w = Stream_Get_INT32(s);
		h = Stream_Get_INT32(s);
		planes = Stream_Get_UINT16(s);
		bpp = Stream_Get_UINT16(s);
		comp = Stream_Get_UINT32(s);
		size_image = Stream_Get_UINT32(s);
		xppm = Stream_Get_INT32(s);
		yppm = Stream_Get_INT32(s);
		clr_used = Stream_Get_UINT32(s);
		clr_important = Stream_Get_UINT32(s);
		if (hs >= 52)
		{
			rmask = Stream_Get_UINT32(s);
			gmask = Stream_Get_UINT32(s);
			bmask = Stream_Get_UINT32(s);
		}
		if (hs >= 56)
			amask = Stream_Get_UINT32(s);
		if (hs >= 108)
		{
			cs_type = Stream_Get_UINT32(s);
			Stream_Seek(s, 36 + 12); /* CIEXYZTRIPLE endpoints, gamma R/G/B */
		}
		if (hs >= V5_HEADER_SIZE)
		{
			intent = Stream_Get_UINT32(s);
			prof_off = Stream_Get_UINT32(s);
			prof_size = Stream_Get_UINT32(s);
			Stream_Seek(s, 4); /* bV5Reserved */
		}
	}
	(void)planes;
	(void)clr_important;
	if (!Stream_SetPosition(s, hdr + hs)) /* skip any unknown header extension */
		return DIBV5_E_TRUNCATED;

	out->header_size = hs;
	out->compression = comp;
	out->bit_count = bpp;
	out->x_ppm = xppm;
	out->y_ppm = yppm;
	out->cs_type = cs_type;
	out->intent = intent;

	if (w <= 0 || h == 0 || h == INT32_MIN)
	{
		WLog_WARN(TAG, "invalid bitmap dimensions %" PRId32 "x%" PRId32, w, h);
		return DIBV5_E_FORMAT;
	}
	if (h < 0)
	{
		top_down = 1;
		h = -h;
	}
	const UINT32 uw = WINPR_ASSERTING_INT_CAST(UINT32, w);
	const UINT32 uh = WINPR_ASSERTING_INT_CAST(UINT32, h);

	/* Colour masks stored after the header. */
	if (comp == DIBV5_BI_BITFIELDS || comp == DIBV5_BI_ALPHABITFIELDS)
	{
		if (hs == 40)
		{
			size_t n = (comp == DIBV5_BI_ALPHABITFIELDS) ? 16 : 12;
			if (!Stream_CheckAndLogRequiredLength(TAG, s, n))
				return DIBV5_E_TRUNCATED;
			rmask = Stream_Get_UINT32(s);
			gmask = Stream_Get_UINT32(s);
			bmask = Stream_Get_UINT32(s);
			if (comp == DIBV5_BI_ALPHABITFIELDS)
				amask = Stream_Get_UINT32(s);
			else
				amask = 0;
		}
		else if (comp == DIBV5_BI_BITFIELDS && !pix_override && (rmask | gmask | bmask) &&
		         Stream_GetRemainingLength(s) >= 12)
		{
			/* Quirk: masks duplicated after a V4/V5 header. Skip them only if
			   they match and the remaining data is still large enough. */
			const size_t pos = Stream_GetPosition(s);
			const size_t stride = ((1ull * uw * bpp + 31) / 32) * 4;

			const UINT32 r = Stream_Get_UINT32(s);
			const UINT32 g = Stream_Get_UINT32(s);
			const UINT32 b = Stream_Get_UINT32(s);
			if (r != rmask || g != gmask || b != bmask ||
			    Stream_GetRemainingLength(s) < 1ull * stride * uh)
				if (!Stream_SetPosition(s, pos))
					return DIBV5_E_FORMAT;
		}
	}

	/* Colour table */
	pal_entry_size = core ? 3 : 4;
	if (bpp <= 8 && bpp != 0)
	{
		const size_t maxc = 1ull * 1 << bpp;
		pal_entries = (clr_used && !core) ? clr_used : maxc;
	}
	else
	{
		pal_entries = clr_used; /* optional optimisation palette, skipped */
	}
	if (pal_entries > 65536)
		return DIBV5_E_FORMAT;
	pal_start = Stream_GetPosition(s);
	{
		size_t i = 0;
		for (i = 0; i < 256; i++)
		{
			pal[i][0] = pal[i][1] = pal[i][2] = 0;
			pal[i][3] = 255;
		}
		if (!pix_override &&
		    !Stream_CheckAndLogRequiredLength(TAG, s, pal_entries * pal_entry_size))
			return DIBV5_E_TRUNCATED;
		if (bpp <= 8 && bpp != 0)
		{
			const size_t n = pal_entries < 256 ? pal_entries : 256;
			for (i = 0; i < n && Stream_GetRemainingLength(s) >= pal_entry_size; i++)
			{
				const BYTE b = Stream_Get_UINT8(s);
				const BYTE g = Stream_Get_UINT8(s);
				const BYTE r = Stream_Get_UINT8(s);
				if (!core)
					Stream_Seek(s, 1); /* rgbReserved */
				pal[i][0] = r;
				pal[i][1] = g;
				pal[i][2] = b;
				pal[i][3] = 255;
			}
		}
	}

	pix = pix_override ? pix_override : pal_start + pal_entries * pal_entry_size;
	if (pix > size)
	{
		WLog_WARN(TAG, "pixel data offset %" PRIuz " beyond buffer (%" PRIuz ")", pix, size);
		return DIBV5_E_TRUNCATED;
	}

	/* Colour profile (V5 only): offset is relative to the start of the header. */
	if (hs >= V5_HEADER_SIZE && prof_size &&
	    (cs_type == DIBV5_PROFILE_EMBEDDED || cs_type == DIBV5_PROFILE_LINKED))
	{
		if (prof_off >= hs && prof_off <= size - hdr && prof_size <= size - hdr - prof_off)
		{
			out->profile = (uint8_t*)malloc(prof_size);
			if (!out->profile)
				return DIBV5_E_NOMEM;
			if (!Stream_SetPosition(s, hdr + prof_off))
			{
				rc = DIBV5_E_TRUNCATED;
				goto fail;
			}
			Stream_Read(s, out->profile, prof_size);
			out->profile_size = prof_size;
		}
		else
		{
			WLog_WARN(TAG, "ignoring out-of-range colour profile");
		}
	}

	if (!Stream_SetPosition(s, pix))
	{
		rc = DIBV5_E_TRUNCATED;
		goto fail;
	}
	avail = Stream_GetRemainingLength(s);

	/* ---- Embedded JPEG / PNG ---- */
	if (comp == DIBV5_BI_JPEG || comp == DIBV5_BI_PNG)
	{
		const size_t len = size_image ? size_image : avail;
		if (!Stream_CheckAndLogRequiredLength(TAG, s, len))
		{
			rc = DIBV5_E_TRUNCATED;
			goto fail;
		}
		if (comp == DIBV5_BI_PNG)
		{
#if defined(WINPR_UTILS_IMAGE_PNG)
			rc = png_decode_mem(Stream_ConstPointer(s), len, out);
#else
			rc = DIBV5_E_UNSUPPORTED;
#endif
		}
		else
		{
#if defined(WINPR_UTILS_IMAGE_JPEG)
			rc = jpeg_decode_mem(Stream_ConstPointer(s), len, out);
#else
			rc = DIBV5_E_UNSUPPORTED;
#endif
		}
		if (rc)
			goto fail;
		src_has_alpha = out->has_alpha;
		goto post;
	}

	rc = alloc_rgba(uw, uh, &out->pixels);
	if (rc)
		goto fail;
	out->width = uw;
	out->height = uh;

	/* ---- RLE ---- */
	if (comp == DIBV5_BI_RLE8 || comp == DIBV5_BI_RLE4)
	{
		const size_t len = (size_image && size_image < avail) ? size_image : avail;
		wStream rbuf;
		wStream* rs = nullptr;
		uint8_t* p = nullptr;
		uint8_t* e = nullptr;
		if ((comp == DIBV5_BI_RLE8 && bpp != 8) || (comp == DIBV5_BI_RLE4 && bpp != 4) || top_down)
		{
			rc = DIBV5_E_FORMAT;
			goto fail;
		}
		rs = Stream_StaticConstInit(&rbuf, Stream_ConstPointer(s), len);
		rle_decode(rs, comp == DIBV5_BI_RLE4, out, (const uint8_t (*)[4])pal);
		/* untouched pixels stay (0,0,0,0) -> transparent */
		for (p = out->pixels, e = p + 1ull * uw * uh * 4ull; p < e; p += 4)
			if (p[3] == 0)
			{
				src_has_alpha = 1;
				break;
			}
		goto post;
	}

	/* ---- Uncompressed / bit-fields ---- */
	{
		const size_t stride = ((1ull * uw * bpp + 31) / 32) * 4;
		const size_t last_row = (1ull * uw * bpp + 7) / 8;
		chan_t cr = WINPR_C_ARRAY_INIT;
		chan_t cg = WINPR_C_ARRAY_INIT;
		chan_t cb = WINPR_C_ARRAY_INIT;
		chan_t ca = WINPR_C_ARRAY_INIT;
		int use_masks = 0;
		int alpha_heuristic = 0;

		if (comp != DIBV5_BI_RGB && comp != DIBV5_BI_BITFIELDS && comp != DIBV5_BI_ALPHABITFIELDS)
		{
			WLog_WARN(TAG, "unsupported compression %" PRIu32, comp);
			rc = DIBV5_E_UNSUPPORTED;
			goto fail;
		}
		switch (bpp)
		{
			case 1:
			case 2:
			case 4:
			case 8:
				if (comp != DIBV5_BI_RGB)
				{
					rc = DIBV5_E_FORMAT;
					goto fail;
				}
				break;
			case 16:
				use_masks = 1;
				if (comp == DIBV5_BI_RGB)
				{
					rmask = 0x7C00;
					gmask = 0x03E0;
					bmask = 0x001F;
					amask = 0;
				}
				break;
			case 24:
				if (comp != DIBV5_BI_RGB)
					use_masks = 1;
				break;
			case 32:
				use_masks = 1;
				if (comp == DIBV5_BI_RGB)
				{
					rmask = 0x00FF0000;
					gmask = 0x0000FF00;
					bmask = 0x000000FF;
					amask = 0xFF000000;
				}
				break;
			default:
				WLog_WARN(TAG, "unsupported bit count %" PRIu16, bpp);
				rc = DIBV5_E_UNSUPPORTED;
				goto fail;
		}
		if (use_masks && !(rmask | gmask | bmask))
		{
			rc = DIBV5_E_FORMAT;
			goto fail;
		}
		if (!Stream_CheckAndLogRequiredLength(TAG, s, stride * (1ull * uh - 1) + last_row))
		{
			rc = DIBV5_E_TRUNCATED;
			goto fail;
		}
		cr = make_chan(rmask);
		cg = make_chan(gmask);
		cb = make_chan(bmask);
		ca = make_chan(amask);
		alpha_heuristic = use_masks && ca.bits;

		for (size_t y = 0; y < uh; y++)
		{
			uint8_t* d = &out->pixels[y * uw * 4ull];
			if (!Stream_SetPosition(s, pix + 1ull * (top_down ? y : uh - 1 - y) * stride))
			{
				rc = DIBV5_E_TRUNCATED;
				goto fail;
			}

			if (bpp <= 8)
			{
				const unsigned m = (1u << bpp) - 1u;
				BYTE byte = 0;
				for (size_t x = 0; x < uw; x++, d += 4)
				{
					const size_t bit = x * bpp;
					if ((bit & 7) == 0)
						byte = Stream_Get_UINT8(s);
					memcpy(d, pal[(byte >> (8 - bpp - (bit & 7))) & m], 4);
				}
			}
			else if (!use_masks)
			{ /* 24-bit BGR */
				for (size_t x = 0; x < uw; x++, d += 4)
				{
					const BYTE b = Stream_Get_UINT8(s);
					const BYTE g = Stream_Get_UINT8(s);
					const BYTE r = Stream_Get_UINT8(s);
					d[0] = r;
					d[1] = g;
					d[2] = b;
					d[3] = 255;
				}
			}
			else
			{
				for (size_t x = 0; x < uw; x++, d += 4)
				{
					UINT32 px = 0;
					if (bpp == 16)
					{
						const UINT16 v = Stream_Get_UINT16(s);
						px = v;
					}
					else if (bpp == 24)
					{
						const UINT32 b0 = Stream_Get_UINT8(s);
						const UINT32 b1 = Stream_Get_UINT8(s);
						const UINT32 b2 = Stream_Get_UINT8(s);
						px = b0 | (b1 << 8) | (b2 << 16);
					}
					else
					{
						px = Stream_Get_UINT32(s);
					}
					d[0] = chan_get(&cr, px, 0);
					d[1] = chan_get(&cg, px, 0);
					d[2] = chan_get(&cb, px, 0);
					d[3] = chan_get(&ca, px, 255);
				}
			}
		}

		if (alpha_heuristic)
		{
			/* An all-zero alpha channel means "no alpha" in practice. */
			uint8_t* e = &out->pixels[uw * uh * 4ull];
			int any_nonzero = 0;
			int any_translucent = 0;
			for (uint8_t* p = out->pixels; p < e; p += 4)
			{
				if (p[3])
					any_nonzero = 1;
				if (p[3] != 255)
					any_translucent = 1;
			}
			if (!any_nonzero)
				for (uint8_t* p = out->pixels; p < e; p += 4)
					p[3] = 255;
			else
				src_has_alpha = any_translucent;
		}
	}

post:
	out->has_alpha = src_has_alpha;
	if (flags & DIBV5_DECODE_IGNORE_ALPHA)
	{
		uint8_t* e = &out->pixels[1ull * out->width * out->height * 4ull];
		for (uint8_t* p = out->pixels; p < e; p += 4)
			p[3] = 255;
		out->has_alpha = 0;
	}
	else if ((flags & DIBV5_DECODE_UNPREMULTIPLY) && out->has_alpha)
	{
		uint8_t* e = &out->pixels[1ull * out->width * out->height * 4ull];
		for (uint8_t* p = out->pixels; p < e; p += 4)
		{
			unsigned a = p[3];
			if (a == 0 || a == 255)
				continue;
			for (unsigned i = 0; i < 3; i++)
			{
				unsigned v = (p[i] * 255u + a / 2u) / a;
				p[i] = (uint8_t)(v > 255 ? 255 : v);
			}
		}
	}
	return DIBV5_OK;

fail:
	dibv5_image_free(out);
	return rc;
}

/* ======================================================================== */
/* Encoder                                                                  */
/* ======================================================================== */
void dibv5_encode_options_init(dibv5_encode_options* opt)
{
	if (!opt)
		return;
	memset(opt, 0, sizeof *opt);
	opt->encoding = DIBV5_ENC_BGRA32;
	opt->jpeg_quality = 90;
	opt->x_ppm = opt->y_ppm = 2835;
	opt->intent = DIBV5_LCS_GM_IMAGES;
}

int dibv5_encode(const uint8_t* rgba, uint32_t width, uint32_t height, size_t stride,
                 const dibv5_encode_options* opt_in, uint8_t** out_data, size_t* out_size)
{
	dibv5_encode_options opt;
	uint8_t* payload = nullptr;
	uint8_t* buf = nullptr;
	size_t payload_len = 0;
	size_t extra = 0;
	size_t prof_off = 0;
	size_t total = 0;
	size_t row_pad = 0;
	UINT32 comp = 0;
	UINT16 bpp = 0;
	wStream sbuf;
	wStream* s = nullptr;
	int rc = DIBV5_OK;

	if (out_data)
		*out_data = nullptr;
	if (out_size)
		*out_size = 0;
	if (!rgba || !out_data || !out_size || !width || !height)
		return DIBV5_E_ARG;
	if (width > INT32_MAX || height > INT32_MAX)
		return DIBV5_E_TOO_LARGE;
	if ((uint64_t)width * height * 4 > (uint64_t)UINT32_MAX - (1u << 20))
		return DIBV5_E_TOO_LARGE;
	if (stride == 0)
		stride = 1ull * width * 4;
	if (stride < 1ull * width * 4)
		return DIBV5_E_ARG;

	if (opt_in)
		opt = *opt_in;
	else
		dibv5_encode_options_init(&opt);
	if (opt.x_ppm == 0)
		opt.x_ppm = 2835;
	if (opt.y_ppm == 0)
		opt.y_ppm = 2835;
	if (opt.intent == 0)
		opt.intent = DIBV5_LCS_GM_IMAGES;
	if (opt.jpeg_quality <= 0 || opt.jpeg_quality > 100)
		opt.jpeg_quality = 90;
	if (opt.icc_size && !opt.icc_profile)
		return DIBV5_E_ARG;
	if (opt.icc_size > UINT32_MAX / 2)
		return DIBV5_E_TOO_LARGE;

	/* ---- Produce the pixel payload ---- */
	switch (opt.encoding)
	{
		case DIBV5_ENC_BGRA32:
			comp = DIBV5_BI_BITFIELDS;
			bpp = 32;
			payload_len = 1ull * width * height * 4;
			if (opt.extra_masks)
				extra = 12;
			break;
		case DIBV5_ENC_BGR24:
		{
			const size_t dstride = ((1ull * width * 24 + 31) / 32) * 4;
			comp = DIBV5_BI_RGB;
			bpp = 24;
			row_pad = dstride - 1ull * width * 3;
			payload_len = dstride * height;
			break;
		}
		case DIBV5_ENC_PNG:
#if defined(WINPR_UTILS_IMAGE_PNG)
			comp = DIBV5_BI_PNG;
			bpp = 0;
			rc = png_encode_mem(rgba, width, height, stride, &payload, &payload_len);
			if (rc)
				return rc;
			break;
#else
			return DIBV5_E_UNSUPPORTED;
#endif
		case DIBV5_ENC_JPEG:
#if defined(WINPR_UTILS_IMAGE_JPEG)
			comp = DIBV5_BI_JPEG;
			bpp = 0;
			rc = jpeg_encode_mem(rgba, width, height, stride, opt.jpeg_quality, opt.x_ppm,
			                     opt.y_ppm, &payload, &payload_len);
			if (rc)
				return rc;
			break;
#else
			return DIBV5_E_UNSUPPORTED;
#endif
		default:
			return DIBV5_E_ARG;
	}

	total = V5_HEADER_SIZE + extra + payload_len;
	if (opt.icc_size)
	{
		prof_off = (total + 3ull) & ~3ull;
		total = prof_off + opt.icc_size;
	}
	if (total > UINT32_MAX)
	{
		free(payload);
		return DIBV5_E_TOO_LARGE;
	}

	buf = (uint8_t*)calloc(1, total);
	if (!buf)
	{
		free(payload);
		return DIBV5_E_NOMEM;
	}
	s = Stream_StaticInit(&sbuf, buf, total);
	if (!s)
	{
		free(buf);
		free(payload);
		return DIBV5_E_NOMEM;
	}

	/* ---- BITMAPV5HEADER ---- */
	Stream_Write_UINT32(s, V5_HEADER_SIZE); /* bV5Size */
	Stream_Write_INT32(s, (INT32)width);    /* bV5Width */
	Stream_Write_INT32(s, (opt.top_down && bpp) ? -(INT32)height : (INT32)height);
	Stream_Write_UINT16(s, 1);                   /* bV5Planes */
	Stream_Write_UINT16(s, bpp);                 /* bV5BitCount */
	Stream_Write_UINT32(s, comp);                /* bV5Compression */
	Stream_Write_UINT32(s, (UINT32)payload_len); /* bV5SizeImage */
	Stream_Write_INT32(s, opt.x_ppm);            /* bV5XPelsPerMeter */
	Stream_Write_INT32(s, opt.y_ppm);            /* bV5YPelsPerMeter */
	Stream_Write_UINT32(s, 0);                   /* bV5ClrUsed */
	Stream_Write_UINT32(s, 0);                   /* bV5ClrImportant */
	if (opt.encoding == DIBV5_ENC_BGRA32)
	{
		Stream_Write_UINT32(s, 0x00FF0000u); /* bV5RedMask */
		Stream_Write_UINT32(s, 0x0000FF00u); /* bV5GreenMask */
		Stream_Write_UINT32(s, 0x000000FFu); /* bV5BlueMask */
		Stream_Write_UINT32(s, 0xFF000000u); /* bV5AlphaMask */
	}
	else
	{
		Stream_Zero(s, 16);
	}
	Stream_Write_UINT32(s, opt.icc_size ? DIBV5_PROFILE_EMBEDDED : DIBV5_LCS_sRGB);
	Stream_Zero(s, 36 + 12);                      /* endpoints, gamma */
	Stream_Write_UINT32(s, opt.intent);           /* bV5Intent */
	Stream_Write_UINT32(s, (UINT32)prof_off);     /* bV5ProfileData */
	Stream_Write_UINT32(s, (UINT32)opt.icc_size); /* bV5ProfileSize */
	Stream_Write_UINT32(s, 0);                    /* bV5Reserved */

	if (extra)
	{
		Stream_Write_UINT32(s, 0x00FF0000u);
		Stream_Write_UINT32(s, 0x0000FF00u);
		Stream_Write_UINT32(s, 0x000000FFu);
	}

	/* ---- Pixels ---- */
	if (payload)
	{
		Stream_Write(s, payload, payload_len);
		free(payload);
	}
	else
	{
		for (uint32_t ry = 0; ry < height; ry++)
		{
			const UINT32 sy = opt.top_down ? ry : height - 1 - ry;
			const uint8_t* p = &rgba[1ull * sy * stride];
			if (opt.encoding == DIBV5_ENC_BGRA32)
			{
				for (size_t x = 0; x < width; x++, p += 4)
				{
					UINT32 r = p[0];
					UINT32 g = p[1];
					UINT32 b = p[2];
					UINT32 a = p[3];
					if (opt.premultiply && a != 255)
					{
						r = (r * a + 127) / 255;
						g = (g * a + 127) / 255;
						b = (b * a + 127) / 255;
					}
					/* little-endian 0xAARRGGBB == bytes B,G,R,A */
					Stream_Write_UINT32(s, b | (g << 8) | (r << 16) | (a << 24));
				}
			}
			else
			{
				for (size_t x = 0; x < width; x++, p += 4)
				{
					Stream_Write_UINT8(s, p[2]);
					Stream_Write_UINT8(s, p[1]);
					Stream_Write_UINT8(s, p[0]);
				}
				if (row_pad)
					Stream_Zero(s, row_pad);
			}
		}
	}

	if (opt.icc_size)
	{
		if (!Stream_SetPosition(s, prof_off))
		{
			free(buf);
			return DIBV5_E_NOMEM;
		}
		Stream_Write(s, opt.icc_profile, opt.icc_size);
	}
	Stream_SealLength(s);

	*out_data = buf;
	*out_size = Stream_Length(s);
	return DIBV5_OK;
}
