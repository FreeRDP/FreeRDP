/* FreeRDP: Licensed under the Apache License, Version 2.0. */
#include "../xfreerdp.h"
#include "../xf_window.h"

#include <freerdp/client/rdpgfx.h>
#include <freerdp/gdi/gdi.h>
#include <freerdp/gdi/gfx.h>
#include <winpr/collections.h>

#include <X11/Xutil.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* A RemoteApp window is an ARGB32 window with a transparent background. Once it showed a
 * frame, no X event may leave pixels of that frame transparent until the next frame from
 * the GFX surface is painted. The checks read independent X server pixels, no RDP
 * connection, mocked blit or synthesized Expose is involved. */

#define W0 40
#define H0 20
#define W1 60
#define H1 30
#define FRAME 0xff123456UL
#define JUNK 0xff654321UL

static unsigned exposes = 0;
static unsigned repaints = 0;

/* What xf_event.c does for a RemoteApp window, without the repaint from the GFX surface:
 * that one needs the server, the checks look at the time before it arrives. */
static void pump(xfContext* xfc, xfAppWindow* app)
{
	for (int pass = 0; pass < 3; pass++)
	{
		XSync(xfc->display, False);
		while (XPending(xfc->display))
		{
			XEvent event = { 0 };
			XNextEvent(xfc->display, &event);
			switch (event.type)
			{
				case MapNotify:
					app->is_mapped = TRUE;
					break;
				case UnmapNotify:
					app->is_mapped = FALSE;
					break;
				case ConfigureNotify:
					app->width = event.xconfigure.width;
					app->height = event.xconfigure.height;
					(void)xf_AppWindowResize(xfc, app);
					break;
				case Expose:
					exposes++;
					/* xf_event.c repaints from the surface on TRUE, there is none here */
					if (xf_UpdateWindowArea(xfc, app, event.xexpose.x, event.xexpose.y,
					                        event.xexpose.width, event.xexpose.height))
						repaints++;
					break;
				default:
					break;
			}
		}
	}
}

static UINT32 window_key_hash(const void* key)
{
	return (UINT32) * (const UINT64*)key;
}

static BOOL window_key_equals(const void* key1, const void* key2)
{
	return *(const UINT64*)key1 == *(const UINT64*)key2;
}

/* Paint the first frame like a session does: from a GFX surface mapped to the window */
static BOOL paint_from_surface(xfContext* xfc, xfAppWindow* app)
{
	BOOL rc = FALSE;
	gdiGfxSurface surface = WINPR_C_ARRAY_INIT;
	region16_init(&surface.invalidRegion);
	UINT32* data = calloc(W0 * H0, sizeof(UINT32));
	xfc->railWindows = HashTable_New(TRUE);
	if (!data || !xfc->railWindows || !HashTable_SetHashFunction(xfc->railWindows, window_key_hash))
		goto fail;
	{
		wObject* obj = HashTable_KeyObject(xfc->railWindows);
		obj->fnObjectEquals = window_key_equals;
	}
	app->xfc = xfc;
	app->windowId = 0x1234;
	if (!HashTable_Insert(xfc->railWindows, &app->windowId, app))
		goto fail;
	if (!freerdp_settings_set_bool(xfc->common.context.settings, FreeRDP_SoftwareGdi, TRUE))
		goto fail;

	for (size_t x = 0; x < W0 * H0; x++)
		data[x] = (UINT32)FRAME;
	surface.surfaceId = 1;
	surface.windowId = app->windowId;
	surface.windowMapped = TRUE;
	surface.width = W0;
	surface.height = H0;
	surface.scanline = W0 * sizeof(UINT32);
	surface.data = (BYTE*)data;
	rc = xf_AppUpdateWindowFromSurface(xfc, &surface, FALSE, FALSE) == CHANNEL_RC_OK;
	xf_AppWindowDestroyImage(app);
	pump(xfc, app);
fail:
	HashTable_Free(xfc->railWindows);
	xfc->railWindows = nullptr;
	region16_uninit(&surface.invalidRegion);
	free(data);
	return rc;
}

/* Count the pixels that are not opaque, split into the area of the first frame and the rest */
static BOOL count(Display* display, Drawable drawable, int width, int height, unsigned* kept,
                  unsigned* grown)
{
	XImage* image =
	    XGetImage(display, drawable, 0, 0, (unsigned)width, (unsigned)height, AllPlanes, ZPixmap);
	if (!image)
		return FALSE;
	*kept = 0;
	*grown = 0;
	for (int y = 0; y < height; y++)
	{
		for (int x = 0; x < width; x++)
		{
			if (((XGetPixel(image, x, y) >> 24) & 0xff) == 0xff)
				continue;
			if ((x < W0) && (y < H0))
				(*kept)++;
			else
				(*grown)++;
		}
	}
	XDestroyImage(image);
	return TRUE;
}

int main(int argc, char** argv)
{
	static const char* modes[] = { "resize-grow",      "resize-expose", "stale-expose",
		                           "surface-unmapped", "remap",         "remap-clean",
		                           "remap-no-surface", "new-window",    "surface-paint" };
	if (argc != 2)
		return 2;
	const char* mode = nullptr;
	for (size_t x = 0; x < ARRAYSIZE(modes); x++)
	{
		if (strcmp(argv[1], modes[x]) == 0)
			mode = modes[x];
	}
	if (!mode)
		return 2;
	const int resize = (strcmp(mode, "resize-grow") == 0) || (strcmp(mode, "resize-expose") == 0);
	const int new_window = strcmp(mode, "new-window") == 0;
	/* The first frame is painted by xf_AppUpdateWindowFromSurface(), not filled in by the test */
	const int surface_paint = strcmp(mode, "surface-paint") == 0;

	Display* display = XOpenDisplay(nullptr);
	if (!display)
		return 77;
	int rc = 4;
	xfContext context = WINPR_C_ARRAY_INIT;
	xfAppWindow app = WINPR_C_ARRAY_INIT;
	rdpGdi gdi = WINPR_C_ARRAY_INIT;
	Colormap colormap = None;
	context.display = display;
	context.log = WLog_Get("com.freerdp.client.keep-frame");
	context.common.context.settings = freerdp_settings_new(0);
	gdi.gfx = calloc(1, sizeof(RdpgfxClientContext));
	context.common.context.gdi = &gdi;
	if (!context.common.context.settings || !gdi.gfx)
		goto done;
	const Window root = DefaultRootWindow(display);
	XVisualInfo info = WINPR_C_ARRAY_INIT;
	if (!XMatchVisualInfo(display, DefaultScreen(display), 32, TrueColor, &info))
	{
		rc = 77;
		goto done;
	}
	colormap = XCreateColormap(display, root, info.visual, AllocNone);
	if (!colormap)
		goto done;
	context.depth = 32;
	context.visual = info.visual;
	context.drawable = root;
	context.scanline_pad = 32;
	context.UseXThreads = TRUE;

	/* Same attributes as xf_create_window() uses for RemoteApp windows */
	XSetWindowAttributes attributes = { 0 };
	attributes.colormap = colormap;
	attributes.border_pixel = 0;
	attributes.background_pixel = 0;
	attributes.backing_store = Always;
	attributes.override_redirect = False;
	attributes.bit_gravity = NorthWestGravity;
	attributes.win_gravity = NorthWestGravity;
	app.handle = XCreateWindow(display, root, 10, 10, W0, H0, 0, 32, InputOutput, info.visual,
	                           CWBackPixel | CWBackingStore | CWOverrideRedirect | CWColormap |
	                               CWBorderPixel | CWWinGravity | CWBitGravity,
	                           &attributes);
	if (!app.handle)
		goto done;
	app.pixmap = XCreatePixmap(display, root, W0, H0, 32);
	if (!app.pixmap)
		goto done;
	app.pixmapWidth = W0;
	app.pixmapHeight = H0;
	app.gc = XCreateGC(display, app.pixmap, 0, nullptr);
	if (!app.gc)
		goto done;
	app.width = W0;
	app.height = H0;
	/* A new window has no surface, see xf_rail_window_common() and xf_UnmapSurfaceToWindow */
	app.surfaceId = (new_window || surface_paint) ? UINT32_MAX : 1;
	XSelectInput(display, app.handle, ExposureMask | StructureNotifyMask);
	/* The first frame, as xf_AppUpdateWindowFromSurface() leaves it in the pixmap. A new
	 * window never got one: opaque junk shows if anything is painted from its pixmap. */
	XSetForeground(display, app.gc, new_window ? JUNK : FRAME);
	XFillRectangle(display, app.pixmap, app.gc, 0, 0, W0, H0);
	app.pixmapHasFrame = !new_window && !surface_paint;
	XMapWindow(display, app.handle);
	pump(&context, &app);
	if (!exposes || !app.is_mapped)
		goto done;

	if (surface_paint && !paint_from_surface(&context, &app))
		goto done;

	unsigned kept = 0;
	unsigned grown = 0;
	if (!count(display, app.handle, W0, H0, &kept, &grown))
		goto done;
	if (!new_window && (kept != 0))
	{
		/* The first frame has to be visible before anything is checked */
		rc = 3;
		goto done;
	}

	int width = W0;
	int height = H0;
	if (resize)
	{
		width = W1;
		height = H1;
		XResizeWindow(display, app.handle, W1, H1);
		pump(&context, &app);
		if (strcmp(mode, "resize-expose") == 0)
		{
			XClearArea(display, app.handle, 0, 0, 0, 0, True);
			pump(&context, &app);
		}
	}
	else if ((strcmp(mode, "stale-expose") == 0) || surface_paint)
	{
		/* A full repaint from the surface is pending, e.g. after an update for a hidden window */
		app.surfaceStale = TRUE;
		XClearArea(display, app.handle, 0, 0, 0, 0, True);
		pump(&context, &app);
	}
	else if (strcmp(mode, "surface-unmapped") == 0)
	{
		/* xf_UnmapSurfaceToWindow: the server replaces the surface, e.g. for a new size */
		app.surfaceId = UINT32_MAX;
		app.surfaceStale = FALSE;
		XClearArea(display, app.handle, 0, 0, 0, 0, True);
		pump(&context, &app);
	}
	else if (!new_window)
	{
		XUnmapWindow(display, app.handle);
		pump(&context, &app);
		if (app.is_mapped)
			goto done;
		/* xf_AppUpdateWindowFromSurface() skips the upload for a hidden window */
		if (strcmp(mode, "remap") == 0)
			app.surfaceStale = TRUE;
		/* The server drops the surface of a hidden window and maps a new one after the
		 * window is shown again, see xf_UnmapSurfaceToWindow */
		if (strcmp(mode, "remap-no-surface") == 0)
		{
			app.surfaceId = UINT32_MAX;
			app.surfaceStale = FALSE;
		}
		XMapWindow(display, app.handle);
		pump(&context, &app);
		if (!app.is_mapped)
			goto done;
	}

	unsigned cache_kept = 0;
	unsigned cache_grown = 0;
	if (!count(display, app.handle, width, height, &kept, &grown))
		goto done;
	{
		/* Is the first frame still in the pixmap an Expose is painted from? */
		XImage* cached = XGetImage(display, app.pixmap, 0, 0, W0, H0, AllPlanes, ZPixmap);
		if (!cached)
			goto done;
		for (int y = 0; y < H0; y++)
			for (int x = 0; x < W0; x++)
				cache_kept += (XGetPixel(cached, x, y) & 0xffffffffUL) != FRAME;
		XDestroyImage(cached);
		(void)cache_grown;
	}
	printf("{\"mode\":\"%s\",\"exposes\":%u,\"repaints\":%u,\"kept_nonopaque\":%u,"
	       "\"kept_total\":%d,\"grown_nonopaque\":%u,\"grown_total\":%d,"
	       "\"cache_kept_mismatches\":%u}\n",
	       mode, exposes, repaints, kept, W0 * H0, grown, width * height - W0 * H0, cache_kept);
	if (new_window)
		rc = (kept == W0 * H0) ? 0 : 1; /* stays empty until its surface is mapped */
	else
		rc = (kept == 0) ? 0 : 1;
done:
	if (app.gc)
		XFreeGC(display, app.gc);
	if (app.pixmap)
		XFreePixmap(display, app.pixmap);
	if (app.handle)
		XDestroyWindow(display, app.handle);
	if (colormap)
		XFreeColormap(display, colormap);
	free(gdi.gfx);
	freerdp_settings_free(context.common.context.settings);
	XCloseDisplay(display);
	return rc;
}
