
#include <stdlib.h>
#include <string.h>

#include <freerdp/freerdp.h>
#include <freerdp/codec/color.h>
#include <freerdp/codec/av1.h>

static void* allocRGB(uint32_t format, uint32_t width, uint32_t height, uint32_t* pstride)
{
	const size_t bpp = FreeRDPGetBytesPerPixel(format);
	const size_t stride = bpp * width + 32;
	WINPR_ASSERT(pstride);
	*pstride = WINPR_ASSERTING_INT_CAST(uint32_t, stride);

	uint8_t* rgb = calloc(stride, height);
	if (!rgb)
		return nullptr;

	for (size_t x = 0; x < height; x++)
	{
		if (winpr_RAND(&rgb[x * stride], width * bpp) < 0)
		{
			free(rgb);
			return nullptr;
		}
	}
	return rgb;
}

static BOOL testEncodeDecode(uint32_t format, uint32_t width, uint32_t height)
{
	BOOL rc = FALSE;
	void* src = nullptr;
	void* out = nullptr;
	RDPGFX_H264_METABLOCK meta = WINPR_C_ARRAY_INIT;
	FREERDP_AV1_CONTEXT* enc = freerdp_av1_context_new(TRUE);
	FREERDP_AV1_CONTEXT* dec = freerdp_av1_context_new(FALSE);
	if (!enc || !dec)
		goto fail;

	if (!freerdp_av1_context_reset(enc, width, height))
		goto fail;
	if (!freerdp_av1_context_reset(dec, width, height))
		goto fail;

	uint32_t stride = 0;
	uint32_t ostride = 0;
	src = allocRGB(format, width, height, &stride);
	out = allocRGB(format, width, height, &ostride);
	if (!src || !out || (stride < width) || (stride != ostride))
		goto fail;

	const RECTANGLE_16 rect = { .left = 0, .top = 0, .right = width, .bottom = height };
	uint8_t* dst = nullptr;
	uint32_t dstsize = 0;
	if (freerdp_av1_compress(enc, src, format, stride, width, height, &rect, &dst, &dstsize,
	                         &meta) < 0)
		goto fail;
	if ((dstsize == 0) || !dst)
		goto fail;

	/* AV1 is a lossy codec, so this only checks that the bitstream produced by the
	 * encoder (always libaom) round-trips through whichever decoder backend is active
	 * (dav1d or libaom) without error. It does not compare decoded pixels. */
	rc = freerdp_av1_decompress(dec, dst, dstsize, out, format, stride, width, height, &rect, 1) >=
	     0;

fail:
	freerdp_av1_context_free(enc);
	freerdp_av1_context_free(dec);
	free_h264_metablock(&meta);
	free(src);
	free(out);
	return rc;
}

/* A short stream at a desktop size, a bar moving over a gradient: every frame decodes, through
 * whichever backend is active (a hardware decoder too: they don't take tiny pictures), and the
 * picture stays close to the source. */
static BOOL testSequence(uint32_t width, uint32_t height, uint32_t profile)
{
	const uint32_t format = PIXEL_FORMAT_BGRX32;
	const uint32_t bpp = FreeRDPGetBytesPerPixel(format);
	const uint32_t stride = width * bpp;
	BOOL rc = FALSE;
	uint8_t* src = calloc(stride, height);
	uint8_t* out = calloc(stride, height);
	RDPGFX_H264_METABLOCK meta = WINPR_C_ARRAY_INIT;
	FREERDP_AV1_CONTEXT* enc = freerdp_av1_context_new(TRUE);
	FREERDP_AV1_CONTEXT* dec = freerdp_av1_context_new(FALSE);
	if (!src || !out || !enc || !dec)
		goto fail;

	if (!freerdp_av1_context_reset(enc, width, height) ||
	    !freerdp_av1_context_reset(dec, width, height))
		goto fail;
	if (!freerdp_av1_context_set_option(enc, FREERDP_AV1_CONTEXT_OPTION_PROFILE, profile))
		goto fail;

	const RECTANGLE_16 rect = { .left = 0, .top = 0, .right = width, .bottom = height };
	for (uint32_t frame = 0; frame < 8; frame++)
	{
		const uint32_t barLeft = frame * (width / 16);
		for (uint32_t y = 0; y < height; y++)
		{
			for (uint32_t x = 0; x < width; x++)
			{
				const BOOL bar = (x >= barLeft) && (x < barLeft + width / 8);
				const BYTE r = bar ? 0xE0 : (BYTE)(x * 255 / width);
				const BYTE g = bar ? 0x30 : (BYTE)(y * 255 / height);
				const BYTE b = bar ? 0x40 : 0x80;
				if (!FreeRDPWriteColor(&src[y * stride + x * bpp], format,
				                       FreeRDPGetColor(format, r, g, b, 0xFF)))
					goto fail;
			}
		}

		uint8_t* dst = nullptr;
		uint32_t dstsize = 0;
		if (freerdp_av1_compress(enc, src, format, stride, width, height, &rect, &dst, &dstsize,
		                         &meta) < 0)
			goto fail;
		if (freerdp_av1_decompress(dec, dst, dstsize, out, format, stride, width, height, &rect,
		                           1) < 0)
		{
			(void)fprintf(stderr, "[%s] frame %" PRIu32 " did not decode\n", __func__, frame);
			goto fail;
		}

		UINT64 sum = 0;
		for (uint32_t y = 0; y < height; y++)
		{
			for (uint32_t x = 0; x < width; x++)
			{
				BYTE r1 = 0;
				BYTE g1 = 0;
				BYTE b1 = 0;
				BYTE r2 = 0;
				BYTE g2 = 0;
				BYTE b2 = 0;
				FreeRDPSplitColor(FreeRDPReadColor(&src[y * stride + x * bpp], format), format, &r1,
				                  &g1, &b1, nullptr, nullptr);
				FreeRDPSplitColor(FreeRDPReadColor(&out[y * stride + x * bpp], format), format, &r2,
				                  &g2, &b2, nullptr, nullptr);
				sum += (UINT64)abs(r1 - r2) + (UINT64)abs(g1 - g2) + (UINT64)abs(b1 - b2);
			}
		}
		const double mean = (double)sum / (3.0 * width * height);
		(void)fprintf(stderr,
		              "[%s] %" PRIu32 "x%" PRIu32 " profile %" PRIu32 " frame %" PRIu32 ": %" PRIu32
		              " bytes, mean colour difference %.2f\n",
		              __func__, width, height, profile, frame, dstsize, mean);
		if (mean > 8.0)
			goto fail;
	}
	rc = TRUE;

fail:
	freerdp_av1_context_free(enc);
	freerdp_av1_context_free(dec);
	free_h264_metablock(&meta);
	free(src);
	free(out);
	return rc;
}

WINPR_ATTR_NODISCARD
static BOOL checkLastDecode(FREERDP_AV1_CONTEXT* dec, FREERDP_DECODE_STATUS status)
{
	FREERDP_DECODE_RESULT result = WINPR_C_ARRAY_INIT;
	if (!freerdp_av1_context_get_last_decode(dec, &result))
		return FALSE;
#if defined(WITH_DAV1D)
	const char* backend = "dav1d";
#else
	const char* backend = "libaom";
#endif
#if defined(WITH_AV1_VIDEOTOOLBOX)
	/* A Mac with an AV1 decoder in hardware: VideoToolbox takes the stream first */
	if (result.backend && (strcmp(result.backend, "VideoToolbox") == 0))
		backend = "VideoToolbox";
#endif
	if ((result.status != status) || !result.backend || (strcmp(result.backend, backend) != 0))
	{
		(void)fprintf(stderr, "[%s] got status %d backend %s, expected status %d backend %s\n",
		              __func__, result.status, result.backend, status, backend);
		return FALSE;
	}
	return TRUE;
}

/* The return value says nothing about pictures, the last decode must: what was decoded, what was
 * only taken and what was refused. */
WINPR_ATTR_NODISCARD
static BOOL testLastDecode(void)
{
	BOOL rc = FALSE;
	const UINT32 format = PIXEL_FORMAT_BGRA32;
	const UINT32 width = 64;
	const UINT32 height = 64;
	void* src = nullptr;
	void* out = nullptr;
	RDPGFX_H264_METABLOCK meta = WINPR_C_ARRAY_INIT;
	RDPGFX_H264_METABLOCK meta2 = WINPR_C_ARRAY_INIT;
	FREERDP_AV1_CONTEXT* enc = freerdp_av1_context_new(TRUE);
	FREERDP_AV1_CONTEXT* dec = freerdp_av1_context_new(FALSE);
	if (!enc || !dec || !freerdp_av1_context_reset(enc, width, height) ||
	    !freerdp_av1_context_reset(dec, width, height))
		goto fail;

	FREERDP_DECODE_RESULT none = WINPR_C_ARRAY_INIT;
	if (!freerdp_av1_context_get_last_decode(dec, &none) || (none.status != FREERDP_DECODE_NONE))
		goto fail;
	if (freerdp_av1_context_get_last_decode(dec, nullptr) ||
	    freerdp_av1_context_get_last_decode(nullptr, &none))
		goto fail;

	uint32_t stride = 0;
	uint32_t ostride = 0;
	src = allocRGB(format, width, height, &stride);
	out = allocRGB(format, width, height, &ostride);
	if (!src || !out || (stride != ostride))
		goto fail;

	const RECTANGLE_16 rect = { .left = 0, .top = 0, .right = width, .bottom = height };
	uint8_t* dst = nullptr;
	uint32_t dstsize = 0;

	if (freerdp_av1_compress(enc, src, format, stride, width, height, &rect, &dst, &dstsize,
	                         &meta) < 0)
		goto fail;
	if (!dst || (dstsize < 4))
		goto fail;

	/* The stream starts with a temporal delimiter and the sequence header, no picture in them.
	 * dav1d takes that, libaom refuses a temporal unit without a frame. */
	const size_t headers = 4ull + dst[3];
	if ((dst[0] != 0x12) || (dst[1] != 0) || (dst[2] != 0x0a) || (dst[3] >= 0x80) ||
	    (headers >= dstsize))
		goto fail;
	const INT32 res = freerdp_av1_decompress(dec, dst, (UINT32)headers, out, format, stride, width,
	                                         height, &rect, 1);
#if defined(WITH_DAV1D)
	FREERDP_DECODE_STATUS headersStatus = FREERDP_DECODE_NO_PICTURE;
#else
	FREERDP_DECODE_STATUS headersStatus = FREERDP_DECODE_FAILED;
#endif
#if defined(WITH_AV1_VIDEOTOOLBOX)
	/* VideoToolbox opens its session on the sequence header and shows nothing */
	FREERDP_DECODE_RESULT first = WINPR_C_ARRAY_INIT;
	if (!freerdp_av1_context_get_last_decode(dec, &first))
		goto fail;
	if (first.backend && (strcmp(first.backend, "VideoToolbox") == 0))
		headersStatus = FREERDP_DECODE_NO_PICTURE;
#endif
	if (((res >= 0) != (headersStatus == FREERDP_DECODE_NO_PICTURE)) ||
	    !checkLastDecode(dec, headersStatus))
		goto fail;

	/* cut inside of the frame, the size of its OBU says more: refused */
	if (freerdp_av1_decompress(dec, dst, dstsize / 2, out, format, stride, width, height, &rect,
	                           1) >= 0)
		goto fail;
	if (!checkLastDecode(dec, FREERDP_DECODE_FAILED))
		goto fail;

	/* cut right after the first header byte */
	if (freerdp_av1_decompress(dec, dst, 1, out, format, stride, width, height, &rect, 1) >= 0)
		goto fail;
	if (!checkLastDecode(dec, FREERDP_DECODE_FAILED))
		goto fail;

	/* the whole key frame */
	if (freerdp_av1_decompress(dec, dst, dstsize, out, format, stride, width, height, &rect, 1) < 0)
		goto fail;
	if (!checkLastDecode(dec, FREERDP_DECODE_PICTURE))
		goto fail;

	/* the next frame is predicted from the first one */
	if (winpr_RAND(src, 64) < 0)
		goto fail;
	if (freerdp_av1_compress(enc, src, format, stride, width, height, &rect, &dst, &dstsize,
	                         &meta2) < 0)
		goto fail;
	if (!dst || (dstsize == 0))
		goto fail;
	if (freerdp_av1_decompress(dec, dst, dstsize, out, format, stride, width, height, &rect, 1) < 0)
		goto fail;
	if (!checkLastDecode(dec, FREERDP_DECODE_PICTURE))
		goto fail;

	rc = TRUE;
fail:
	if (!rc)
		(void)fprintf(stderr, "[%s] failed\n", __func__);
	freerdp_av1_context_free(enc);
	freerdp_av1_context_free(dec);
	free_h264_metablock(&meta);
	free_h264_metablock(&meta2);
	free(src);
	free(out);
	return rc;
}

/* Encodes a picture, whose chroma differs within each 2x2 block, in YUV444 (AV1 profile 1)
 * and checks the colours of the decoded picture. A YUV444 conversion, that treats the first
 * chroma sample of a 2x2 block as the average of the block (as done for AVC444), corrupts
 * the first pixel of each 2x2 block. */
static BOOL testYUV444Colours(uint32_t width, uint32_t height)
{
	const uint32_t format = PIXEL_FORMAT_BGRX32;
	const uint32_t bpp = FreeRDPGetBytesPerPixel(format);
	const uint32_t stride = width * bpp;
	BOOL rc = FALSE;
	uint8_t* src = calloc(stride, height);
	uint8_t* out = calloc(stride, height);
	RDPGFX_H264_METABLOCK meta = WINPR_C_ARRAY_INIT;
	FREERDP_AV1_CONTEXT* enc = freerdp_av1_context_new(TRUE);
	FREERDP_AV1_CONTEXT* dec = freerdp_av1_context_new(FALSE);
	if (!src || !out || !enc || !dec)
		goto fail;

	if (!freerdp_av1_context_reset(enc, width, height) ||
	    !freerdp_av1_context_reset(dec, width, height))
		goto fail;
	if (!freerdp_av1_context_set_option(enc, FREERDP_AV1_CONTEXT_OPTION_PROFILE, 1) ||
	    !freerdp_av1_context_set_option(enc, FREERDP_AV1_CONTEXT_OPTION_RATECONTROL,
	                                    FREERDP_AV1_VBR) ||
	    !freerdp_av1_context_set_option(enc, FREERDP_AV1_CONTEXT_OPTION_BITRATE, 100000))
		goto fail;

	for (uint32_t y = 0; y < height; y++)
	{
		for (uint32_t x = 0; x < width; x++)
		{
			const BOOL first = ((x % 2) == 0) && ((y % 2) == 0);
			const uint32_t color = first ? FreeRDPGetColor(format, 0xA0, 0x60, 0x60, 0xFF)
			                             : FreeRDPGetColor(format, 0x60, 0x60, 0xA0, 0xFF);
			if (!FreeRDPWriteColor(&src[y * stride + x * bpp], format, color))
				goto fail;
		}
	}

	const RECTANGLE_16 rect = { .left = 0, .top = 0, .right = width, .bottom = height };
	uint8_t* dst = nullptr;
	uint32_t dstsize = 0;
	if (freerdp_av1_compress(enc, src, format, stride, width, height, &rect, &dst, &dstsize,
	                         &meta) < 0)
		goto fail;
	if (freerdp_av1_decompress(dec, dst, dstsize, out, format, stride, width, height, &rect, 1) < 0)
		goto fail;

	int maxDiff = 0;
	for (uint32_t y = 0; y < height; y++)
	{
		for (uint32_t x = 0; x < width; x++)
		{
			BYTE r1 = 0;
			BYTE g1 = 0;
			BYTE b1 = 0;
			BYTE r2 = 0;
			BYTE g2 = 0;
			BYTE b2 = 0;
			FreeRDPSplitColor(FreeRDPReadColor(&src[y * stride + x * bpp], format), format, &r1,
			                  &g1, &b1, nullptr, nullptr);
			FreeRDPSplitColor(FreeRDPReadColor(&out[y * stride + x * bpp], format), format, &r2,
			                  &g2, &b2, nullptr, nullptr);
			maxDiff = MAX(maxDiff, abs(r1 - r2));
			maxDiff = MAX(maxDiff, abs(g1 - g2));
			maxDiff = MAX(maxDiff, abs(b1 - b2));
		}
	}

	(void)fprintf(stderr, "[%s] %" PRIu32 "x%" PRIu32 ": maximum colour difference %d\n", __func__,
	              width, height, maxDiff);
	rc = maxDiff <= 32;

fail:
	freerdp_av1_context_free(enc);
	freerdp_av1_context_free(dec);
	free_h264_metablock(&meta);
	free(src);
	free(out);
	return rc;
}

/* The tuning options: kept before the first reset, checked, applied by it, and a frame comes
 * out in constant quality; out of range values are refused. */
static BOOL testTuning(uint32_t width, uint32_t height)
{
	BOOL rc = FALSE;
	void* src = nullptr;
	void* out = nullptr;
	RDPGFX_H264_METABLOCK meta = WINPR_C_ARRAY_INIT;
	FREERDP_AV1_CONTEXT* enc = freerdp_av1_context_new(TRUE);
	FREERDP_AV1_CONTEXT* dec = freerdp_av1_context_new(FALSE);
	if (!enc || !dec)
		goto fail;

	const struct
	{
		FREERDP_AV1_CONTEXT_OPTION option;
		UINT32 value;
		UINT32 bad;
	} options[] = {
		{ FREERDP_AV1_CONTEXT_OPTION_CQ_LEVEL, 28, 64 },
		{ FREERDP_AV1_CONTEXT_OPTION_THREADS, 2, 65 },
		{ FREERDP_AV1_CONTEXT_OPTION_SPEED, 10, 13 },
	};
	if (!freerdp_av1_context_set_option(enc, FREERDP_AV1_CONTEXT_OPTION_RATECONTROL, FREERDP_AV1_Q))
		goto fail;
	for (size_t x = 0; x < ARRAYSIZE(options); x++)
	{
		if (freerdp_av1_context_set_option(enc, options[x].option, options[x].bad) ||
		    !freerdp_av1_context_set_option(enc, options[x].option, options[x].value) ||
		    (freerdp_av1_context_get_option(enc, options[x].option) != options[x].value))
			goto fail;
	}

	if (!freerdp_av1_context_reset(enc, width, height) ||
	    !freerdp_av1_context_reset(dec, width, height))
		goto fail;
	if (freerdp_av1_context_get_option(enc, FREERDP_AV1_CONTEXT_OPTION_RATECONTROL) !=
	    FREERDP_AV1_Q)
		goto fail;

	uint32_t stride = 0;
	uint32_t ostride = 0;
	src = allocRGB(PIXEL_FORMAT_BGRA32, width, height, &stride);
	out = allocRGB(PIXEL_FORMAT_BGRA32, width, height, &ostride);
	if (!src || !out || (stride != ostride))
		goto fail;

	const RECTANGLE_16 rect = { .left = 0, .top = 0, .right = width, .bottom = height };
	for (size_t frame = 0; frame < 3; frame++)
	{
		/* the next frames after a change once the encoder runs: it starts again, the last one
		 * in constrained quality, the quality up to a bit rate */
		if ((frame == 1) &&
		    !freerdp_av1_context_set_option(enc, FREERDP_AV1_CONTEXT_OPTION_CQ_LEVEL, 32))
			goto fail;
		if ((frame == 2) &&
		    (!freerdp_av1_context_set_option(enc, FREERDP_AV1_CONTEXT_OPTION_BITRATE, 500) ||
		     !freerdp_av1_context_set_option(enc, FREERDP_AV1_CONTEXT_OPTION_RATECONTROL,
		                                     FREERDP_AV1_CQ) ||
		     (freerdp_av1_context_get_option(enc, FREERDP_AV1_CONTEXT_OPTION_RATECONTROL) !=
		      FREERDP_AV1_CQ)))
			goto fail;
		uint8_t* dst = nullptr;
		uint32_t dstsize = 0;
		if ((freerdp_av1_compress(enc, src, PIXEL_FORMAT_BGRA32, stride, width, height, &rect, &dst,
		                          &dstsize, &meta) < 0) ||
		    (dstsize == 0) || !dst)
			goto fail;
		free_h264_metablock(&meta);
		if (freerdp_av1_decompress(dec, dst, dstsize, out, PIXEL_FORMAT_BGRA32, stride, width,
		                           height, &rect, 1) < 0)
			goto fail;
	}
	rc = TRUE;

fail:
	freerdp_av1_context_free(enc);
	freerdp_av1_context_free(dec);
	free_h264_metablock(&meta);
	free(src);
	free(out);
	return rc;
}

/* A screen of text, 2880x1440, as wide desktops send it with the default settings: libaom 3.15
 * wrote its key frame with invalid intra block copy vectors, which no decoder accepts. */
WINPR_ATTR_NODISCARD
static BOOL testWideText(void)
{
	const uint32_t width = 2880;
	const uint32_t height = 1440;
	const uint32_t format = PIXEL_FORMAT_BGRX32;
	const size_t stride = 4ull * width;
	BOOL rc = FALSE;
	RDPGFX_H264_METABLOCK meta = WINPR_C_ARRAY_INIT;
	FREERDP_AV1_CONTEXT* enc = freerdp_av1_context_new(TRUE);
	FREERDP_AV1_CONTEXT* dec = freerdp_av1_context_new(FALSE);
	uint8_t* src = calloc(stride, height);
	uint8_t* out = calloc(stride, height);
	uint8_t* text = calloc((height - 200) / 17, (width - 320) / 8);
	if (!enc || !dec || !src || !out || !text)
		goto fail;
	if (!freerdp_av1_context_reset(enc, width, height) ||
	    !freerdp_av1_context_reset(dec, width, height))
		goto fail;

	/* a label of 8x17 glyph cells (13 px monospace) from 260,100 on, a font of 36 random glyphs
	 * with a one pixel margin, light grey on dark grey; the rest is background */
	uint8_t glyphs[36][17][8] = WINPR_C_ARRAY_INIT;
	if (winpr_RAND(glyphs, sizeof(glyphs)) < 0)
		goto fail;
	for (size_t y = 0; y < height; y++)
	{
		for (size_t x = 0; x < width; x++)
		{
			uint8_t* px = &src[y * stride + 4 * x];
			px[0] = px[1] = px[2] = 0x20;
			px[3] = 0xff;
		}
	}
	const size_t cols = (width - 320) / 8;
	const size_t rows = (height - 200) / 17;
	if (winpr_RAND(text, cols * rows) < 0)
		goto fail;
	for (size_t r = 0; r < rows; r++)
	{
		for (size_t c = 0; c < cols; c++)
		{
			const size_t glyph = text[r * cols + c] % ARRAYSIZE(glyphs);
			for (size_t y = 3; y < 14; y++)
			{
				for (size_t x = 1; x < 7; x++)
				{
					if ((glyphs[glyph][y][x] % 3) != 0)
						continue;
					uint8_t* px = &src[(100 + r * 17 + y) * stride + 4 * (260 + c * 8 + x)];
					px[0] = px[1] = px[2] = 0xdd;
				}
			}
		}
	}

	const RECTANGLE_16 rect = { .left = 0, .top = 0, .right = width, .bottom = height };
	uint8_t* dst = nullptr;
	uint32_t dstsize = 0;
	if (freerdp_av1_compress(enc, src, format, (uint32_t)stride, width, height, &rect, &dst,
	                         &dstsize, &meta) < 0)
		goto fail;
	if (freerdp_av1_decompress(dec, dst, dstsize, out, format, (uint32_t)stride, width, height,
	                           &rect, 1) < 0)
	{
		(void)fprintf(
		    stderr, "[%s] the key frame of a %" PRIu32 "x%" PRIu32 " text screen does not decode\n",
		    __func__, width, height);
		goto fail;
	}
	rc = checkLastDecode(dec, FREERDP_DECODE_PICTURE);

fail:
	freerdp_av1_context_free(enc);
	freerdp_av1_context_free(dec);
	free_h264_metablock(&meta);
	free(src);
	free(out);
	free(text);
	return rc;
}

int TestFreeRDPCodecAV1(int argc, char* argv[])
{
	WINPR_UNUSED(argc);
	WINPR_UNUSED(argv);

#if !defined(WITH_LIBAOM)
	(void)fprintf(stderr, "[%s] skipping, no AV1 encoder support compiled in\n", __func__);
	return 0;
#else
	const UINT32 width = 124;
	const UINT32 height = 54;
	const UINT32 formats[] = { PIXEL_FORMAT_BGRA32, PIXEL_FORMAT_RGB16 };

	for (size_t x = 0; x < ARRAYSIZE(formats); x++)
	{
		if (!testEncodeDecode(formats[x], width, height))
			return -1;
	}

	if (!testYUV444Colours(64, 64))
		return -1;

	if (!testSequence(1280, 720, 0) || !testSequence(1280, 720, 1))
		return -1;

	if (!testTuning(128, 64))
		return -1;

	if (!testLastDecode())
		return -1;

	if (!testWideText())
		return -1;

	return 0;
#endif
}
