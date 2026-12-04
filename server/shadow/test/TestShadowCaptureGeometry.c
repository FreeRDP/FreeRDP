#include <stdio.h>
#include <string.h>

#include <winpr/wtypes.h>

/* The surface implementation is library-internal: compile it into the test. */
// NOLINTNEXTLINE(bugprone-suspicious-include)
#include "../shadow_surface.c"

static BOOL expect_aligned(const RECTANGLE_16* rect, const RECTANGLE_16* clip,
                           const RECTANGLE_16* expected, const char* what)
{
	RECTANGLE_16 got = *rect;
	if (shadow_capture_align_clip_rect(&got, clip) != 1)
	{
		(void)fprintf(stderr, "%s: shadow_capture_align_clip_rect failed\n", what);
		return FALSE;
	}

	if (memcmp(&got, expected, sizeof(got)) != 0)
	{
		(void)fprintf(stderr,
		              "%s: got %" PRIu16 ",%" PRIu16 "-%" PRIu16 ",%" PRIu16 ", expected %" PRIu16
		              ",%" PRIu16 "-%" PRIu16 ",%" PRIu16 "\n",
		              what, got.left, got.top, got.right, got.bottom, expected->left, expected->top,
		              expected->right, expected->bottom);
		return FALSE;
	}
	return TRUE;
}

static BOOL test_align_clip_rect(void)
{
	BOOL ok = TRUE;
	const RECTANGLE_16 clip = { 0, 0, 64, 64 };

	/* Tile boundaries are exclusive: an already aligned rectangle stays byte-identical. */
	const RECTANGLE_16 aligned = { 0, 0, 16, 16 };
	ok &= expect_aligned(&aligned, &clip, &aligned, "already aligned");

	/* Both sides grow to the enclosing 16x16 encoder tiles. */
	const RECTANGLE_16 unaligned = { 1, 2, 17, 18 };
	const RECTANGLE_16 enclosing = { 0, 0, 32, 32 };
	ok &= expect_aligned(&unaligned, &clip, &enclosing, "grow to enclosing tiles");

	/* Growth beyond the capture area is clipped after alignment. */
	const RECTANGLE_16 atEdge = { 33, 1, 49, 17 };
	const RECTANGLE_16 smallClip = { 0, 0, 50, 20 };
	const RECTANGLE_16 clipped = { 32, 0, 50, 20 };
	ok &= expect_aligned(&atEdge, &smallClip, &clipped, "clip after alignment");

	/* An unaligned clip is authoritative: the result never grows outside it. */
	const RECTANGLE_16 large = { 0, 0, 64, 64 };
	const RECTANGLE_16 unevenClip = { 5, 6, 59, 58 };
	ok &= expect_aligned(&large, &unevenClip, &unevenClip, "uneven clip is authoritative");

	return ok;
}

static BOOL surface_shape_is_valid(const rdpShadowSurface* surface, UINT16 x, UINT16 y,
                                   UINT32 width, UINT32 height, const char* what)
{
	if (!surface)
	{
		(void)fprintf(stderr, "%s: no surface\n", what);
		return FALSE;
	}

	const UINT32 minimumScanline = width * 4ul;
	if ((surface->x != x) || (surface->y != y) || (surface->width != width) ||
	    (surface->height != height) || (surface->scanline < minimumScanline) ||
	    ((surface->scanline % 16) != 0))
	{
		(void)fprintf(stderr,
		              "%s: x=%" PRIu16 " y=%" PRIu16 " width=%" PRIu32 " height=%" PRIu32
		              " scanline=%" PRIu32 ", expected x=%" PRIu16 " y=%" PRIu16 " width=%" PRIu32
		              " height=%" PRIu32 " scanline>=%" PRIu32 " and 16-byte alignment\n",
		              what, surface->x, surface->y, surface->width, surface->height,
		              surface->scanline, x, y, width, height, minimumScanline);
		return FALSE;
	}

	/* Touch the last visible byte: the stride must describe a large enough allocation. */
	surface->data[1ull * (height - 1) * surface->scanline + minimumScanline - 1] = 0xA5;
	return TRUE;
}

static BOOL test_surface_resize(void)
{
	rdpShadowSurface* surface = shadow_surface_new(nullptr, 3, 4, 17, 5);
	if (!surface_shape_is_valid(surface, 3, 4, 17, 5, "new surface"))
		return FALSE;

	/* A same-size resize moves the surface without changing its stride. */
	const UINT32 scanline = surface->scanline;
	if (!shadow_surface_resize(surface, 30, 40, 17, 5) ||
	    !surface_shape_is_valid(surface, 30, 40, 17, 5, "same-size resize") ||
	    (surface->scanline != scanline))
	{
		(void)fprintf(stderr, "same-size resize failed or changed the stride\n");
		shadow_surface_free(surface);
		return FALSE;
	}

	/* Grow and shrink across alignment boundaries. */
	if (!shadow_surface_resize(surface, 1, 2, 33, 9) ||
	    !surface_shape_is_valid(surface, 1, 2, 33, 9, "grow resize"))
	{
		shadow_surface_free(surface);
		return FALSE;
	}

	if (!shadow_surface_resize(surface, 2, 1, 1, 1) ||
	    !surface_shape_is_valid(surface, 2, 1, 1, 1, "shrink resize"))
	{
		shadow_surface_free(surface);
		return FALSE;
	}

	shadow_surface_free(surface);
	return TRUE;
}

int TestShadowCaptureGeometry(int argc, char* argv[])
{
	WINPR_UNUSED(argc);
	WINPR_UNUSED(argv);

	if (!test_align_clip_rect())
		return -1;
	if (!test_surface_resize())
		return -1;
	return 0;
}
