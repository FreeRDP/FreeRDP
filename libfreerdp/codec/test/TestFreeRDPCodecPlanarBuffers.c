#include <winpr/crt.h>
#include <freerdp/codec/planar.h>
#include <freerdp/codec/color.h>

/* Small packets on a large desktop must exercise every decoder scratch path,
 * including odd-sized subsampled planes and nonzero destination offsets. */

#define DESKTOP_WIDTH 3456
#define DESKTOP_HEIGHT 1994
#define RESET_WIDTH 1920
#define RESET_HEIGHT 1080

#define MAX_PACKET_SIZE 2048
#define BYTES_PER_PIXEL 4
#define OUTPUT_WIDTH 16
#define OUTPUT_HEIGHT 16
#define OUTPUT_STRIDE (OUTPUT_WIDTH * BYTES_PER_PIXEL)
#define DST_X 2
#define DST_Y 3
#define UNTOUCHED_BYTE 0xCD
#define OPAQUE_ALPHA 0xFF
#define NONEMPTY_SIZE 3
#define ENCODER_CONTEXT_SIZE 64
#define ENCODE_BITMAP_SIZE 128

/* Color loss level in the format header; nonzero selects YCoCg. */
#define YCOCG_COLOR_LOSS_LEVEL 1
/* RLE control byte: the count of raw bytes that follow, in the high nibble. */
#define RLE_RAW_COUNT_SHIFT 4

enum
{
	PLANE_RED_LUMA = 0,
	PLANE_GREEN_CO = 1,
	PLANE_BLUE_CG = 2,
	PLANE_ALPHA = 3,
	PLANE_COUNT = 4
};

/* Plane values grow by one per pixel along x and y, so every RLE delta is +1. */
#define ALPHA_BASE 200
#define LUMA_BASE 40
#define RGB_BASE_STEP 10

enum
{
	CASE_YCOCG = 1 << 0,
	CASE_SUBSAMPLED = 1 << 1,
	CASE_RLE = 1 << 2,
	CASE_ALPHA = 1 << 3,
	CASE_FLIP = 1 << 4,
	CASE_RGBA = 1 << 5,
	CASE_CROPPED = 1 << 6,
	CASE_COUNT = 1 << 7
};

static BYTE plane_value(UINT32 plane, UINT32 x, UINT32 y, BOOL ycocg)
{
	if (plane == PLANE_ALPHA)
		return ALPHA_BASE + x + y;
	if (ycocg) /* Zero chroma: gray pixels equal to the luma. */
		return plane == PLANE_RED_LUMA ? LUMA_BASE + x + y : 0;
	return RGB_BASE_STEP * (plane + 1) + x + y;
}

/* Planar RLE stores a positive delta from the row above as twice its value. */
static BYTE rle_delta(BYTE value, BYTE above)
{
	return (BYTE)((value - above) * 2);
}

static BOOL check_decode(BITMAP_PLANAR_CONTEXT* context, UINT32 width, UINT32 height,
                         UINT32 caseFlags)
{
	const BOOL ycocg = (caseFlags & CASE_YCOCG) != 0;
	const BOOL subsampled = (caseFlags & CASE_SUBSAMPLED) != 0;
	const BOOL rle = (caseFlags & CASE_RLE) != 0;
	const BOOL alpha = (caseFlags & CASE_ALPHA) != 0;
	const BOOL flip = (caseFlags & CASE_FLIP) != 0;
	const BOOL rgba = (caseFlags & CASE_RGBA) != 0;
	const BOOL cropped = (caseFlags & CASE_CROPPED) != 0;
	const UINT32 format = rgba ? PIXEL_FORMAT_RGBA32 : PIXEL_FORMAT_BGRA32;
	const UINT32 dstWidth = cropped ? width - 1 : OUTPUT_WIDTH;
	const UINT32 dstHeight = cropped ? height - 1 : OUTPUT_HEIGHT;
	const UINT32 copyWidth = MIN(width, dstWidth - DST_X);
	const UINT32 copyHeight = MIN(height, dstHeight - DST_Y);
	BYTE packet[MAX_PACKET_SIZE] = WINPR_C_ARRAY_INIT;
	BYTE output[OUTPUT_STRIDE * OUTPUT_HEIGHT] = WINPR_C_ARRAY_INIT;
	size_t length = 0;

	packet[length++] = (ycocg ? YCOCG_COLOR_LOSS_LEVEL : 0) |
	                   (subsampled ? PLANAR_FORMAT_HEADER_CS : 0) |
	                   (rle ? PLANAR_FORMAT_HEADER_RLE : 0) | (alpha ? 0 : PLANAR_FORMAT_HEADER_NA);
	const UINT32 wireOrder[PLANE_COUNT] = { PLANE_ALPHA, PLANE_RED_LUMA, PLANE_GREEN_CO,
		                                    PLANE_BLUE_CG };
	for (UINT32 wireIndex = alpha ? 0 : 1; wireIndex < PLANE_COUNT; wireIndex++)
	{
		const UINT32 plane = wireOrder[wireIndex];
		const BOOL halfSize = subsampled && (plane == PLANE_GREEN_CO || plane == PLANE_BLUE_CG);
		const UINT32 planeWidth = halfSize ? (width + 1) / 2 : width;
		const UINT32 planeHeight = halfSize ? (height + 1) / 2 : height;
		for (UINT32 y = 0; y < planeHeight; y++)
		{
			if (rle) /* One raw segment per row. */
				packet[length++] = (BYTE)(planeWidth << RLE_RAW_COUNT_SHIFT);
			for (UINT32 x = 0; x < planeWidth; x++)
			{
				const BYTE value = plane_value(plane, x, y, ycocg);
				packet[length++] =
				    rle && y ? rle_delta(value, plane_value(plane, x, y - 1, ycocg)) : value;
			}
		}
	}
	if (!rle)
		packet[length++] = 0; /* Raw planes end with a pad byte. */

	memset(output, UNTOUCHED_BYTE, sizeof(output));
	if (!freerdp_bitmap_decompress_planar(context, packet, length, width, height, output, format,
	                                      OUTPUT_STRIDE, DST_X, DST_Y, dstWidth, dstHeight, flip))
		return FALSE;

	for (UINT32 y = 0; y < OUTPUT_HEIGHT; y++)
	{
		for (UINT32 x = 0; x < OUTPUT_WIDTH; x++)
		{
			const BYTE* pixel = output + (1ull * y * OUTPUT_WIDTH + x) * BYTES_PER_PIXEL;
			if (x < DST_X || x >= DST_X + copyWidth || y < DST_Y || y >= DST_Y + copyHeight)
			{
				for (UINT32 i = 0; i < BYTES_PER_PIXEL; i++)
				{
					if (pixel[i] != UNTOUCHED_BYTE)
						return FALSE;
				}
				continue;
			}
			const UINT32 srcX = x - DST_X;
			const UINT32 srcY = flip ? height - 1 - (y - DST_Y) : y - DST_Y;
			const BYTE red = plane_value(PLANE_RED_LUMA, srcX, srcY, ycocg);
			const BYTE green = ycocg ? red : plane_value(PLANE_GREEN_CO, srcX, srcY, FALSE);
			const BYTE blue = ycocg ? red : plane_value(PLANE_BLUE_CG, srcX, srcY, FALSE);
			const BYTE alphaValue =
			    alpha ? plane_value(PLANE_ALPHA, srcX, srcY, ycocg) : OPAQUE_ALPHA;
			if (pixel[0] != (rgba ? red : blue) || pixel[1] != green ||
			    pixel[2] != (rgba ? blue : red) || pixel[3] != alphaValue)
				return FALSE;
		}
	}
	return TRUE;
}

/* Decode at a nonzero offset into a tightly packed destination. The visible
 * source rectangle must be clipped to the destination dimensions and bytes
 * after the logical buffer must remain untouched. */
static BOOL check_tight_offset_clip(BITMAP_PLANAR_CONTEXT* context, BOOL ycocg)
{
	enum
	{
		TIGHT_WIDTH = 4,
		TIGHT_HEIGHT = 4,
		TIGHT_STRIDE = TIGHT_WIDTH * BYTES_PER_PIXEL,
		TIGHT_PACKET_SIZE = 1 + 3 * TIGHT_WIDTH * TIGHT_HEIGHT,
		TIGHT_CANARY_SIZE = 64
	};
	const size_t logicalSize = 1ull * TIGHT_STRIDE * TIGHT_HEIGHT;
	BOOL ok = FALSE;
	BYTE packet[TIGHT_PACKET_SIZE] = WINPR_C_ARRAY_INIT;
	BYTE* output = malloc(logicalSize + TIGHT_CANARY_SIZE);

	if (!output)
		return FALSE;

	packet[0] = PLANAR_FORMAT_HEADER_NA | (ycocg ? YCOCG_COLOR_LOSS_LEVEL : 0);
	memset(output, UNTOUCHED_BYTE, logicalSize + TIGHT_CANARY_SIZE);
	if (!freerdp_bitmap_decompress_planar(context, packet, sizeof(packet), TIGHT_WIDTH,
	                                      TIGHT_HEIGHT, output, PIXEL_FORMAT_BGRA32, TIGHT_STRIDE,
	                                      1, 1, TIGHT_WIDTH, TIGHT_HEIGHT, FALSE))
		goto out;

	for (UINT32 y = 0; y < TIGHT_HEIGHT; y++)
	{
		for (UINT32 x = 0; x < TIGHT_WIDTH; x++)
		{
			const BYTE* pixel = &output[1ull * y * TIGHT_STRIDE + 1ull * x * BYTES_PER_PIXEL];
			if ((x == 0) || (y == 0))
			{
				for (UINT32 i = 0; i < BYTES_PER_PIXEL; i++)
				{
					if (pixel[i] != UNTOUCHED_BYTE)
						goto out;
				}
			}
		}
	}

	for (size_t i = logicalSize; i < logicalSize + TIGHT_CANARY_SIZE; i++)
	{
		if (output[i] != UNTOUCHED_BYTE)
			goto out;
	}
	ok = TRUE;

out:
	free(output);
	return ok;
}

/* Empty source or destination rectangles are successful no-ops, without
 * reading a format header or touching a destination buffer. */
static BOOL check_empty_rects(BITMAP_PLANAR_CONTEXT* context)
{
	const struct
	{
		UINT32 srcWidth;
		UINT32 srcHeight;
		UINT32 dstWidth;
		UINT32 dstHeight;
	} emptyRects[] = { { 0, NONEMPTY_SIZE, NONEMPTY_SIZE, NONEMPTY_SIZE },
		               { NONEMPTY_SIZE, 0, NONEMPTY_SIZE, NONEMPTY_SIZE },
		               { NONEMPTY_SIZE, NONEMPTY_SIZE, 0, NONEMPTY_SIZE },
		               { NONEMPTY_SIZE, NONEMPTY_SIZE, NONEMPTY_SIZE, 0 },
		               { 0, 0, 0, 0 } };
	for (size_t i = 0; i < ARRAYSIZE(emptyRects); i++)
	{
		if (!freerdp_bitmap_decompress_planar(context, nullptr, 0, emptyRects[i].srcWidth,
		                                      emptyRects[i].srcHeight, nullptr, PIXEL_FORMAT_BGRA32,
		                                      0, 0, 0, emptyRects[i].dstWidth,
		                                      emptyRects[i].dstHeight, FALSE))
		{
			(void)fprintf(stderr, "Empty Planar rectangle failed: case=%zu\n", i);
			return FALSE;
		}
	}
	return TRUE;
}

/* The encoder sizes its buffers to the bitmap, so a bitmap larger than the
 * context size encodes, twice to reuse the grown buffers, and decodes
 * back unchanged. */
static BOOL check_encode_beyond_context_size(DWORD encoderFlags)
{
	const size_t bitmapSize = 1ull * ENCODE_BITMAP_SIZE * ENCODE_BITMAP_SIZE * BYTES_PER_PIXEL;
	const UINT32 stride = ENCODE_BITMAP_SIZE * BYTES_PER_PIXEL;
	BOOL ok = FALSE;
	BYTE* bitmap = calloc(1, bitmapSize);
	BYTE* decoded = calloc(1, bitmapSize);
	BITMAP_PLANAR_CONTEXT* encoder =
	    freerdp_bitmap_planar_context_new(encoderFlags, ENCODER_CONTEXT_SIZE, ENCODER_CONTEXT_SIZE);
	BITMAP_PLANAR_CONTEXT* decoder =
	    freerdp_bitmap_planar_context_new(0, ENCODE_BITMAP_SIZE, ENCODE_BITMAP_SIZE);
	if (!bitmap || !decoded || !encoder || !decoder)
		goto out;

	for (UINT32 y = 0; y < ENCODE_BITMAP_SIZE; y++)
	{
		for (UINT32 x = 0; x < ENCODE_BITMAP_SIZE; x++)
		{
			BYTE* pixel = bitmap + 1ull * y * stride + 1ull * x * BYTES_PER_PIXEL;
			pixel[0] = (BYTE)x;
			pixel[1] = (BYTE)y;
			pixel[2] = (BYTE)(x + y);
			pixel[3] = OPAQUE_ALPHA;
		}
	}

	for (size_t attempt = 0; attempt < 2; attempt++)
	{
		UINT32 packetSize = 0;
		BYTE* packet =
		    freerdp_bitmap_compress_planar(encoder, bitmap, PIXEL_FORMAT_BGRA32, ENCODE_BITMAP_SIZE,
		                                   ENCODE_BITMAP_SIZE, stride, nullptr, &packetSize);
		if (!packet)
			goto out;
		const BOOL decodedOk = freerdp_bitmap_decompress_planar(
		    decoder, packet, packetSize, ENCODE_BITMAP_SIZE, ENCODE_BITMAP_SIZE, decoded,
		    PIXEL_FORMAT_BGRA32, stride, 0, 0, ENCODE_BITMAP_SIZE, ENCODE_BITMAP_SIZE, TRUE);
		free(packet);
		if (!decodedOk || (memcmp(bitmap, decoded, bitmapSize) != 0))
			goto out;
	}
	ok = TRUE;

out:
	if (!ok)
		(void)fprintf(stderr, "Planar encode beyond context size failed: flags=0x%08" PRIx32 "\n",
		              encoderFlags);
	freerdp_bitmap_planar_context_free(decoder);
	freerdp_bitmap_planar_context_free(encoder);
	free(decoded);
	free(bitmap);
	return ok;
}

int TestFreeRDPCodecPlanarBuffers(int argc, char* argv[])
{
	WINPR_UNUSED(argc);
	WINPR_UNUSED(argv);
	/* A small square, then an odd size before a reset, then the small square again. */
	const struct
	{
		UINT32 width;
		UINT32 height;
		BOOL resetAfter;
	} passes[] = { { 5, 5, FALSE }, { 9, 5, TRUE }, { 5, 5, FALSE } };
	BITMAP_PLANAR_CONTEXT* context =
	    freerdp_bitmap_planar_context_new(0, DESKTOP_WIDTH, DESKTOP_HEIGHT);
	if (!context)
		return -1;
	if (!check_empty_rects(context))
	{
		freerdp_bitmap_planar_context_free(context);
		return -4;
	}
	if (!check_tight_offset_clip(context, FALSE) || !check_tight_offset_clip(context, TRUE))
	{
		(void)fprintf(stderr, "Planar tight destination offset clipping failed\n");
		freerdp_bitmap_planar_context_free(context);
		return -6;
	}
	for (size_t pass = 0; pass < ARRAYSIZE(passes); pass++)
	{
		for (UINT32 caseFlags = 0; caseFlags < CASE_COUNT; caseFlags++)
		{
			if ((caseFlags & CASE_SUBSAMPLED) && !(caseFlags & CASE_YCOCG))
				continue; /* Chroma subsampling exists only for YCoCg. */
			if (!check_decode(context, passes[pass].width, passes[pass].height, caseFlags))
			{
				(void)fprintf(stderr,
				              "Planar buffer test failed: pass=%zu caseFlags=0x%02" PRIx32 "\n",
				              pass, caseFlags);
				freerdp_bitmap_planar_context_free(context);
				return -2;
			}
		}
		if (passes[pass].resetAfter &&
		    !freerdp_bitmap_planar_context_reset(context, RESET_WIDTH, RESET_HEIGHT))
		{
			freerdp_bitmap_planar_context_free(context);
			return -3;
		}
	}
	freerdp_bitmap_planar_context_free(context);
	if (!check_encode_beyond_context_size(0) ||
	    !check_encode_beyond_context_size(PLANAR_FORMAT_HEADER_RLE))
		return -5;
	return 0;
}
