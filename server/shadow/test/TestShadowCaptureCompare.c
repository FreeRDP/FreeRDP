#include <inttypes.h>
#include <stdio.h>
#include <string.h>

#include <winpr/wtypes.h>
#include <freerdp/codec/color.h>
#include <freerdp/server/shadow.h>

/* The same picture in any 32 bpp format. */
WINPR_ATTR_NODISCARD
static BOOL fill(BYTE* data, size_t width, size_t height, UINT32 format, BYTE pad)
{
	for (size_t y = 0; y < height; y++)
	{
		for (size_t x = 0; x < width; x++)
		{
			BYTE* pixel = &data[(y * width + x) * 4ull];
			const UINT32 color =
			    FreeRDPGetColor(format, (BYTE)(x * 4ull), (BYTE)(y * 5ull), (BYTE)(x ^ y), pad);
			if (!FreeRDPWriteColor(pixel, format, color))
				return FALSE;
		}
	}
	return TRUE;
}

WINPR_ATTR_NODISCARD
static BOOL expect(const BYTE* surface, size_t surfaceWidth, size_t surfaceHeight,
                   const BYTE* capture, size_t captureWidth, size_t captureHeight, const char* what,
                   UINT32 format1, UINT32 format2, int expectedStatus,
                   const RECTANGLE_16* expectedRect)
{
	RECTANGLE_16 rect = { 0 };
	const int status = shadow_capture_compare_with_format(surface, format1, surfaceWidth * 4ull,
	                                                      surfaceWidth, surfaceHeight, capture,
	                                                      format2, captureWidth * 4ull, &rect);
	BOOL ok = (status == expectedStatus);
	if (ok && expectedRect)
		ok = (memcmp(&rect, expectedRect, sizeof(rect)) == 0);
	if (!ok)
		(void)fprintf(stderr,
		              "%s: %s vs %s: status %d, rect %" PRIu16 ",%" PRIu16 "-%" PRIu16 ",%" PRIu16
		              ", expected status %d\n",
		              what, FreeRDPGetColorFormatName(format1), FreeRDPGetColorFormatName(format2),
		              status, rect.left, rect.top, rect.right, rect.bottom, expectedStatus);
	return ok;
}

/* The padding byte of an X format pixel lives where the alpha of its A twin does. */
static void set_padding(BYTE* data, size_t width, size_t height, UINT32 alphaFormat, BYTE pad)
{
	BYTE alpha[4] = { 0 };
	(void)FreeRDPWriteColor(alpha, alphaFormat, FreeRDPGetColor(alphaFormat, 0, 0, 0, 0xFF));
	for (size_t i = 0; i < width * height; i++)
	{
		for (size_t b = 0; b < 4; b++)
		{
			if (alpha[b] != 0)
				data[i * 4ull + b] = pad;
		}
	}
}

/* The old per-pixel rule, kept here as the reference: equal when every pixel's colour channels
 * are, read as colours of their formats. */
WINPR_ATTR_NODISCARD
static BOOL reference_equal(const BYTE* a, UINT32 formatA, size_t strideA, const BYTE* b,
                            UINT32 formatB, size_t strideB, size_t width, size_t height)
{
	const UINT32 mask = FreeRDPGetColor(formatA, 0xFF, 0xFF, 0xFF, 0x00);
	for (size_t y = 0; y < height; y++)
	{
		for (size_t x = 0; x < width; x++)
		{
			const UINT32 ca = FreeRDPReadColor(&a[y * strideA + x * 4ull], formatA);
			const UINT32 cb = FreeRDPReadColor(&b[y * strideB + x * 4ull], formatB);
			if (((ca ^ cb) & mask) != 0)
				return FALSE;
		}
	}
	return TRUE;
}

/* Odd sizes and padded rows (the last tile is narrower and lower than 16): each byte of a pixel
 * flipped alone is reported exactly when the reference says its colour changed, so a change in
 * the alpha or padding byte alone stays equal and one colour bit does not. */
WINPR_ATTR_NODISCARD
static BOOL odd_sizes(UINT32 surfaceFormat, UINT32 captureFormat)
{
	const size_t width = 37;
	const size_t height = 19;
	const size_t strideA = width * 4ull + 12;
	const size_t strideB = width * 4ull + 28;
	BYTE a[(37 * 4 + 12) * 19] = WINPR_C_ARRAY_INIT;
	BYTE b[(37 * 4 + 28) * 19] = WINPR_C_ARRAY_INIT;

	for (size_t y = 0; y < height; y++)
	{
		for (size_t x = 0; x < width; x++)
		{
			const BYTE r = (BYTE)(x * 7ull + y);
			const BYTE g = (BYTE)(y * 13ull);
			const BYTE bl = (BYTE)(x ^ (y * 3ull));
			if (!FreeRDPWriteColor(&a[y * strideA + x * 4ull], surfaceFormat,
			                       FreeRDPGetColor(surfaceFormat, r, g, bl, 0xFF)) ||
			    !FreeRDPWriteColor(&b[y * strideB + x * 4ull], captureFormat,
			                       FreeRDPGetColor(captureFormat, r, g, bl, 0x00)))
				return FALSE;
		}
		/* the bytes past each row's end are no picture: they differ, and must not count */
		memset(&a[y * strideA + width * 4ull], 0x5A, strideA - width * 4ull);
		memset(&b[y * strideB + width * 4ull], 0xA5, strideB - width * 4ull);
	}

	/* the pixels in the last, partial tile and one inside a whole tile */
	const size_t spots[][2] = { { 36, 18 }, { 33, 17 }, { 5, 3 } };
	for (size_t s = 0; s < ARRAYSIZE(spots); s++)
	{
		for (size_t byte = 0; byte < 4; byte++)
		{
			for (BYTE bit = 1; bit != 0; bit = (BYTE)(bit << 1))
			{
				BYTE* p = &b[spots[s][1] * strideB + spots[s][0] * 4ull + byte];
				*p ^= bit;
				RECTANGLE_16 rect = { 0 };
				const int status = shadow_capture_compare_with_format(
				    a, surfaceFormat, (UINT32)strideA, (UINT32)width, (UINT32)height, b,
				    captureFormat, (UINT32)strideB, &rect);
				const BOOL equal = reference_equal(a, surfaceFormat, strideA, b, captureFormat,
				                                   strideB, width, height);
				*p ^= bit;
				if ((status == 0) != equal)
				{
					(void)fprintf(stderr,
					              "odd sizes: %s vs %s: pixel %" PRIuz ",%" PRIuz " byte %" PRIuz
					              " bit 0x%02" PRIx8 ": status %d, reference %s\n",
					              FreeRDPGetColorFormatName(surfaceFormat),
					              FreeRDPGetColorFormatName(captureFormat), spots[s][0],
					              spots[s][1], byte, bit, status, equal ? "equal" : "changed");
					return FALSE;
				}
				if (!equal)
				{
					const RECTANGLE_16 tile = { (UINT16)(spots[s][0] / 16 * 16),
						                        (UINT16)(spots[s][1] / 16 * 16),
						                        (UINT16)MIN(spots[s][0] / 16 * 16 + 16, width),
						                        (UINT16)MIN(spots[s][1] / 16 * 16 + 16, height) };
					if (memcmp(&rect, &tile, sizeof(rect)) != 0)
					{
						(void)fprintf(stderr, "odd sizes: %s vs %s: wrong tile\n",
						              FreeRDPGetColorFormatName(surfaceFormat),
						              FreeRDPGetColorFormatName(captureFormat));
						return FALSE;
					}
				}
			}
		}
	}

	RECTANGLE_16 rect = { 0 };
	if (shadow_capture_compare_with_format(a, surfaceFormat, (UINT32)strideA, (UINT32)width,
	                                       (UINT32)height, b, captureFormat, (UINT32)strideB,
	                                       &rect) != 0)
	{
		(void)fprintf(stderr, "odd sizes: %s vs %s: the same colours differ\n",
		              FreeRDPGetColorFormatName(surfaceFormat),
		              FreeRDPGetColorFormatName(captureFormat));
		return FALSE;
	}
	return TRUE;
}

int TestShadowCaptureCompare(int argc, char* argv[])
{
	WINPR_UNUSED(argc);
	WINPR_UNUSED(argv);

#define WIDTH 64ul
#define HEIGHT 48ull

	BYTE surface[WIDTH * HEIGHT * 4ull] = WINPR_C_ARRAY_INIT;
	BYTE capture[WIDTH * HEIGHT * 4ull] = WINPR_C_ARRAY_INIT;

	/* surface format with padding, capture format with alpha, as the X11 backend has them */
	const UINT32 pairs[][2] = { { PIXEL_FORMAT_BGRX32, PIXEL_FORMAT_BGRA32 },
		                        { PIXEL_FORMAT_RGBX32, PIXEL_FORMAT_RGBA32 },
		                        { PIXEL_FORMAT_XRGB32, PIXEL_FORMAT_ARGB32 },
		                        { PIXEL_FORMAT_XBGR32, PIXEL_FORMAT_ABGR32 } };

	for (size_t i = 0; i < ARRAYSIZE(pairs); i++)
	{
		const UINT32 surfaceFormat = pairs[i][0];
		const UINT32 captureFormat = pairs[i][1];

		for (int pad = 0; pad < 2; pad++)
		{
			if (!fill(surface, WIDTH, HEIGHT, surfaceFormat, 0xFF) ||
			    !fill(capture, WIDTH, HEIGHT, captureFormat, 0x00))
				return -1;
			/* X server images leave the alpha byte 0, the surface may hold either value */
			set_padding(surface, WIDTH, HEIGHT, captureFormat, pad ? 0xFF : 0x00);
			set_padding(capture, WIDTH, HEIGHT, captureFormat, 0x00);

			if (!expect(surface, WIDTH, HEIGHT, capture, WIDTH, HEIGHT, "identical colours",
			            surfaceFormat, captureFormat, 0, nullptr))
				return -1;

			/* one pixel changes: only its 16x16 tile is reported */
			BYTE* pixel = &capture[(20ull * WIDTH + 40ull) * 4ull];
			pixel[0] ^= 0x80;
			pixel[1] ^= 0x80;
			pixel[2] ^= 0x80;
			pixel[3] ^= 0x80;
			const RECTANGLE_16 tile = { 32, 16, 48, 32 };
			if (!expect(surface, WIDTH, HEIGHT, capture, WIDTH, HEIGHT, "one pixel changed",
			            surfaceFormat, captureFormat, 1, &tile))
				return -1;
		}

		if (!odd_sizes(surfaceFormat, captureFormat))
			return -1;
	}

	/* the same format keeps comparing every byte */
	if (!fill(surface, WIDTH, HEIGHT, PIXEL_FORMAT_BGRA32, 0xFF) ||
	    !fill(capture, WIDTH, HEIGHT, PIXEL_FORMAT_BGRA32, 0xFF))
		return -1;
	if (!expect(surface, WIDTH, HEIGHT, capture, WIDTH, HEIGHT, "same format", PIXEL_FORMAT_BGRA32,
	            PIXEL_FORMAT_BGRA32, 0, nullptr))
		return -1;
	capture[3] = 0x00;
	if (!expect(surface, WIDTH, HEIGHT, capture, WIDTH, HEIGHT, "same format, alpha changed",
	            PIXEL_FORMAT_BGRA32, PIXEL_FORMAT_BGRA32, 1, nullptr))
		return -1;

	return 0;
}
