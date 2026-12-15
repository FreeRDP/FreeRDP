/*
 * dibv5.h - CF_DIBV5 (packed BITMAPV5HEADER DIB) encoder / decoder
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
#pragma once

#include <winpr/wtypes.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C"
{
#endif

	/* ---- Error codes -------------------------------------------------------- */
	enum
	{
		DIBV5_OK = 0,
		DIBV5_E_ARG = -1,         /* bad argument                               */
		DIBV5_E_NOMEM = -2,       /* allocation failed                          */
		DIBV5_E_TRUNCATED = -3,   /* buffer shorter than the header claims      */
		DIBV5_E_FORMAT = -4,      /* malformed / inconsistent header or data    */
		DIBV5_E_UNSUPPORTED = -5, /* valid but unsupported (e.g. BI_CMYK)        */
		DIBV5_E_TOO_LARGE = -6,   /* dimensions exceed DIBV5_MAX_PIXELS         */
		DIBV5_E_CODEC = -7        /* libjpeg / libpng reported an error         */
	};

/* Upper bound on width*height accepted by the decoder (default 256 Mpx). */
#ifndef DIBV5_MAX_PIXELS
#define DIBV5_MAX_PIXELS (1u << 28)
#endif

/* ---- Values used in BITMAPV5HEADER ------------------------------------- */
#define DIBV5_BI_RGB 0u
#define DIBV5_BI_RLE8 1u
#define DIBV5_BI_RLE4 2u
#define DIBV5_BI_BITFIELDS 3u
#define DIBV5_BI_JPEG 4u
#define DIBV5_BI_PNG 5u
#define DIBV5_BI_ALPHABITFIELDS 6u

#define DIBV5_LCS_CALIBRATED_RGB 0x00000000u
#define DIBV5_LCS_sRGB 0x73524742u                /* 'sRGB' */
#define DIBV5_LCS_WINDOWS_COLOR_SPACE 0x57696E20u /* 'Win ' */
#define DIBV5_PROFILE_LINKED 0x4C494E4Bu          /* 'LINK' */
#define DIBV5_PROFILE_EMBEDDED 0x4D424544u        /* 'MBED' */

#define DIBV5_LCS_GM_BUSINESS 1u
#define DIBV5_LCS_GM_GRAPHICS 2u
#define DIBV5_LCS_GM_IMAGES 4u
#define DIBV5_LCS_GM_ABS_COLORIMETRIC 8u

	/* ---- Decoded image ------------------------------------------------------ */
	typedef struct
	{
		uint32_t width;
		uint32_t height;
		uint8_t* pixels; /* RGBA, 8 bits per channel, top-down,
		                    stride = width * 4, non-premultiplied        */

		/* Information carried over from the header (0 if absent). */
		uint32_t header_size; /* 12, 40, 52, 56, 108 or 124                    */
		uint32_t compression; /* DIBV5_BI_*                                    */
		uint16_t bit_count;   /* 0 for JPEG/PNG                                */
		int32_t x_ppm, y_ppm; /* pixels per metre                              */
		uint32_t cs_type;     /* DIBV5_LCS_* / DIBV5_PROFILE_*                 */
		uint32_t intent;      /* DIBV5_LCS_GM_*                                */
		int has_alpha;        /* 1 if the source carried meaningful alpha      */

		/* Embedded ICC profile (PROFILE_EMBEDDED) or linked profile file name
		   (PROFILE_LINKED, Windows-1252 bytes incl. terminating NUL). Owned copy. */
		uint8_t* profile;
		size_t profile_size;
	} dibv5_image;

/* Decode flags */
#define DIBV5_DECODE_UNPREMULTIPLY 0x1u /* source alpha is premultiplied  */
#define DIBV5_DECODE_IGNORE_ALPHA 0x2u  /* force alpha = 255              */

	/*
	 * Decode a CF_DIBV5 / CF_DIB buffer (or a .bmp file image) into RGBA.
	 * On success fills *out (free with dibv5_image_free) and returns DIBV5_OK.
	 *
	 * Alpha handling:
	 *   - BI_BITFIELDS / BI_ALPHABITFIELDS with a non-zero alpha mask: alpha used.
	 *   - 32 bpp BI_RGB: the 4th byte is used as alpha unless it is zero for
	 *     every pixel, in which case the image is treated as opaque (this matches
	 *     what browsers and most clipboard consumers do).
	 *   - Everything else is opaque. RLE "skipped" pixels are transparent.
	 */
	WINPR_ATTR_NODISCARD
	int dibv5_decode(const void* data, size_t size, unsigned flags, dibv5_image* out);

	void dibv5_image_free(dibv5_image* img);

	/* ---- Encoder ------------------------------------------------------------ */
	typedef enum
	{
		DIBV5_ENC_BGRA32 = 0, /* 32 bpp BI_BITFIELDS, A=0xFF000000 (default)   */
		DIBV5_ENC_BGR24,      /* 24 bpp BI_RGB, alpha discarded                */
		DIBV5_ENC_PNG,        /* BI_PNG, alpha preserved (needs libpng)        */
		DIBV5_ENC_JPEG        /* BI_JPEG, alpha discarded (needs libjpeg)      */
	} dibv5_encoding;

	typedef struct
	{
		dibv5_encoding encoding;
		int jpeg_quality;           /* 1..100, 0 = default (90)                     */
		int top_down;               /* raw formats only: negative biHeight          */
		int premultiply;            /* BGRA32 only: store premultiplied alpha       */
		int extra_masks;            /* BGRA32 only: also write the 3 DWORD masks
		                               after the header (compat quirk some readers
		                               expect, e.g. code that treats it as CF_DIB)  */
		int32_t x_ppm, y_ppm;       /* 0 = 2835 (72 dpi)                            */
		uint32_t intent;            /* 0 = LCS_GM_IMAGES                            */
		const uint8_t* icc_profile; /* optional embedded ICC profile           */
		size_t icc_size;
	} dibv5_encode_options;

	/* Fill *opt with defaults (BGRA32, bottom-up, sRGB, 72 dpi). */
	void dibv5_encode_options_init(dibv5_encode_options* opt);

	/*
	 * Encode an RGBA image (8-bit channels, non-premultiplied, top-down) into
	 * a CF_DIBV5 buffer. `stride` is the byte distance between rows (0 = w*4).
	 * On success *out_data is a malloc'd buffer (free with dibv5_free) and
	 * *out_size its length - suitable for GlobalAlloc + SetClipboardData(CF_DIBV5).
	 * `opt` may be NULL for defaults.
	 */
	WINPR_ATTR_NODISCARD
	int dibv5_encode(const uint8_t* rgba, uint32_t width, uint32_t height, size_t stride,
	                 const dibv5_encode_options* opt, uint8_t** out_data, size_t* out_size);

	void dibv5_free(void* p);

	WINPR_ATTR_NODISCARD
	const char* dibv5_strerror(int err);

#ifdef __cplusplus
}
#endif
