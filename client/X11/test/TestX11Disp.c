/* FreeRDP: Licensed under the Apache License, Version 2.0. */
#include <freerdp/config.h>
#include <winpr/synch.h>
#include <X11/extensions/Xrandr.h>
#include "../xfreerdp.h"
#include "../xf_disp.h"
#include "../xf_monitor.h"

/* xf_disp.c delays layouts sent within 500ms of the previous one with a timer, wait longer so the
 * calls below send directly. */
#define RESIZE_WAIT_MS 600

static UINT32 sent_calls;
static UINT32 sent_monitors;
static UINT32 sent_width;
static UINT32 sent_height;

static UINT record_layout(WINPR_ATTR_UNUSED DispClientContext* disp, UINT32 count,
                          DISPLAY_CONTROL_MONITOR_LAYOUT* layouts)
{
	sent_calls++;
	sent_monitors = count;
	sent_width = layouts[0].Width;
	sent_height = layouts[0].Height;
	return CHANNEL_RC_OK;
}

/* monitors == 0: no layout must be sent */
static BOOL check_sent(const char* name, UINT32 monitors, UINT32 width, UINT32 height)
{
	const UINT32 calls = (monitors > 0) ? 1 : 0;
	const BOOL rc = (sent_calls == calls) &&
	                ((calls == 0) || ((sent_monitors == monitors) && (sent_width == width) &&
	                                  (sent_height == height)));
	if (!rc)
		(void)fprintf(stderr,
		              "%s: expected %u layouts with %u monitors, first %ux%u, got %u with %u, "
		              "first %ux%u\n",
		              name, calls, monitors, width, height, sent_calls, sent_monitors, sent_width,
		              sent_height);
	return rc;
}

static BOOL check_resize(xfContext* xfc, const char* name, BOOL fullscreen, int width, int height,
                         UINT32 monitors, UINT32 expect_width, UINT32 expect_height)
{
	Sleep(RESIZE_WAIT_MS);
	sent_calls = 0;
	xfc->fullscreen = fullscreen;
	if (!xf_disp_handle_configureNotify(xfc, width, height))
		return FALSE;
	return check_sent(name, monitors, expect_width, expect_height);
}

/* The server resized the desktop: the window follows and no layout must be sent back */
static BOOL check_server_resize(xfContext* xfc, const char* name, UINT32 width, UINT32 height)
{
	rdpSettings* settings = xfc->common.context.settings;

	Sleep(RESIZE_WAIT_MS);
	sent_calls = 0;
	xfc->fullscreen = FALSE;
	if (!freerdp_settings_set_uint32(settings, FreeRDP_DesktopWidth, width) ||
	    !freerdp_settings_set_uint32(settings, FreeRDP_DesktopHeight, height))
		return FALSE;
	xf_disp_resized(xfc->xfDisp);
	if (!xf_disp_handle_configureNotify(xfc, WINPR_ASSERTING_INT_CAST(int, width),
	                                    WINPR_ASSERTING_INT_CAST(int, height)))
		return FALSE;
	return check_sent(name, 0, 0, 0);
}

static BOOL check_screen_change(xfContext* xfc, const char* name, int type, BOOL fullscreen,
                                UINT32 monitors, UINT32 expect_width, UINT32 expect_height)
{
	XEvent event = WINPR_C_ARRAY_INIT;
	event.type = type;
	sent_calls = 0;
	xfc->fullscreen = fullscreen;
	if (!xf_disp_handle_xevent(xfc, &event))
		return FALSE;
	return check_sent(name, monitors, expect_width, expect_height);
}

static BOOL test_layouts(Display* display, int screen_change, BOOL multimon)
{
	MONITOR_INFO monitors[16] = WINPR_C_ARRAY_INIT;
	xfContext xfc = WINPR_C_ARRAY_INIT;
	DispClientContext disp = WINPR_C_ARRAY_INIT;
	UINT32 width = 0;
	UINT32 height = 0;
	BOOL rc = FALSE;
	const UINT32 count = multimon ? 2 : 1;

	rdpSettings* settings = freerdp_settings_new(0);
	xfc.display = display;
	xfc.screen = DefaultScreenOfDisplay(display);
	xfc.log = WLog_Get("com.freerdp.client.x11.test");
	xfc.vscreen.monitors = monitors;
	xfc.common.context.settings = settings;
	xfc.common.context.pubSub = PubSub_New(FALSE);
	disp.SendMonitorLayout = record_layout;
	if (!settings || !xfc.common.context.pubSub)
		goto out;
	PubSub_AddEventTypes(xfc.common.context.pubSub,
	                     (wEventType[]){ DEFINE_EVENT_ENTRY(Activated),
	                                     DEFINE_EVENT_ENTRY(GraphicsReset),
	                                     DEFINE_EVENT_ENTRY(WindowStateChange) },
	                     3);

	if (!freerdp_settings_set_bool(settings, FreeRDP_Fullscreen, TRUE) ||
	    !freerdp_settings_set_bool(settings, FreeRDP_UseMultimon, multimon) ||
	    !freerdp_settings_set_bool(settings, FreeRDP_DynamicResolutionUpdate, TRUE) ||
	    !xf_detect_monitors(&xfc, &width, &height) ||
	    (freerdp_settings_get_uint32(settings, FreeRDP_MonitorCount) != count))
	{
		(void)fprintf(stderr, "monitor setup failed\n");
		goto out;
	}

	xfc.xfDisp = xf_disp_new(&xfc);
	if (!xfc.xfDisp || !xf_disp_init(xfc.xfDisp, &disp) ||
	    (disp.DisplayControlCaps(&disp, 16, 8192, 8192) != CHANNEL_RC_OK))
		goto out;

	const int full_width = multimon ? 3120 : 1200;
	rc = TRUE;
	if (!check_server_resize(&xfc, "first size from the server", 1280, 800))
		rc = FALSE;
	if (!check_resize(&xfc, "leave fullscreen", FALSE, 1500, 800, 1, 1500, 800))
		rc = FALSE;
	if (!check_resize(&xfc, "resize window", FALSE, 1400, 700, 1, 1400, 700))
		rc = FALSE;
	if (!check_server_resize(&xfc, "server resize", 1280, 800))
		rc = FALSE;
	if (!check_server_resize(&xfc, "second server resize", 1920, 1080))
		rc = FALSE;
	if (!check_resize(&xfc, "resize window after the server", FALSE, 1400, 700, 1, 1400, 700))
		rc = FALSE;
	if (!check_screen_change(&xfc, "screen change in window", screen_change, FALSE, 0, 0, 0))
		rc = FALSE;
	if (!check_resize(&xfc, "enter fullscreen", TRUE, full_width, 1920, count, 1200, 1920))
		rc = FALSE;
	if (!check_screen_change(&xfc, "screen change in fullscreen", screen_change, TRUE, count, 1200,
	                         1920))
		rc = FALSE;
	if (!rc)
		(void)fprintf(stderr, "failed with %u monitor(s)\n", count);
out:
	if (xfc.xfDisp)
		(void)xf_disp_uninit(xfc.xfDisp, &disp);
	xf_disp_free(xfc.xfDisp);
	PubSub_Free(xfc.common.context.pubSub);
	freerdp_settings_free(settings);
	return rc;
}

/* The window still reports its old size after the server resized the desktop. The request is
 * delayed with a timer, which needs a full context. */
static BOOL test_late_configure(Display* display)
{
	BOOL rc = FALSE;
	DispClientContext disp = WINPR_C_ARRAY_INIT;
	GraphicsResetEventArgs e = WINPR_C_ARRAY_INIT;
	xfContext* xfc = nullptr;

	freerdp* instance = freerdp_new();
	if (!instance)
		return FALSE;
	instance->ContextSize = sizeof(xfContext);
	if (!freerdp_context_new(instance))
		goto out;

	xfc = (xfContext*)instance->context;
	xfc->display = display;
	disp.SendMonitorLayout = record_layout;

	rdpSettings* settings = xfc->common.context.settings;
	if (!freerdp_settings_set_bool(settings, FreeRDP_DynamicResolutionUpdate, TRUE) ||
	    !freerdp_settings_set_uint32(settings, FreeRDP_DesktopWidth, 1280) ||
	    !freerdp_settings_set_uint32(settings, FreeRDP_DesktopHeight, 800))
		goto out;

	xfc->xfDisp = xf_disp_new(xfc);
	if (!xfc->xfDisp || !xf_disp_init(xfc->xfDisp, &disp) ||
	    (disp.DisplayControlCaps(&disp, 1, 8192, 8192) != CHANNEL_RC_OK))
		goto out;

	Sleep(RESIZE_WAIT_MS);
	sent_calls = 0;
	if (!freerdp_settings_set_uint32(settings, FreeRDP_DesktopWidth, 1920) ||
	    !freerdp_settings_set_uint32(settings, FreeRDP_DesktopHeight, 1080))
		goto out;
	xf_disp_resized(xfc->xfDisp);
	EventArgsInit(&e, "test");
	e.width = 1920;
	e.height = 1080;
	if ((PubSub_OnGraphicsReset(xfc->common.context.pubSub, xfc, &e) < 0) ||
	    !xf_disp_handle_configureNotify(xfc, 1280, 800) ||
	    !xf_disp_handle_configureNotify(xfc, 1920, 1080))
		goto out;
	rc = check_sent("late report of the old size", 0, 0, 0);
out:
	if (xfc)
	{
		if (xfc->xfDisp)
			(void)xf_disp_uninit(xfc->xfDisp, &disp);
		xf_disp_free(xfc->xfDisp);
		xfc->xfDisp = nullptr;
	}
	freerdp_context_free(instance);
	freerdp_free(instance);
	return rc;
}

int main(int argc, char* argv[])
{
	WINPR_UNUSED(argc);
	WINPR_UNUSED(argv);
	Display* display = XOpenDisplay(nullptr);
	if (!display)
		return 1;
	const Window root = DefaultRootWindow(display);
	XRRScreenResources* resources = XRRGetScreenResourcesCurrent(display, root);
	XRRMonitorInfo* left = XRRAllocateMonitor(display, 1);
	XRRMonitorInfo* right = XRRAllocateMonitor(display, 0);
	int event_base = 0;
	int error_base = 0;
	int rc = 1;
	if (!resources || resources->noutput < 1 || !left || !right ||
	    !XRRQueryExtension(display, &event_base, &error_base))
		goto out;

	left->name = XInternAtom(display, "left", False);
	left->primary = True;
	left->width = 1200;
	left->height = 1920;
	left->mwidth = 300;
	left->mheight = 480;
	left->outputs[0] = resources->outputs[0];
	right->name = XInternAtom(display, "right", False);
	right->x = 1200;
	right->width = 1920;
	right->height = 1200;
	right->mwidth = 480;
	right->mheight = 300;
	XRRSetMonitor(display, root, left);
	XRRSetMonitor(display, root, right);
	XWarpPointer(display, None, root, 0, 0, 0, 0, 100, 100);
	XSync(display, False);

	rc = 0;
	if (!test_layouts(display, event_base + RRScreenChangeNotify, TRUE))
		rc = 1;
	if (!test_layouts(display, event_base + RRScreenChangeNotify, FALSE))
		rc = 1;
	if (!test_late_configure(display))
		rc = 1;
out:
	if (resources)
		XRRFreeScreenResources(resources);
	if (left)
		XRRFreeMonitors(left);
	if (right)
		XRRFreeMonitors(right);
	XCloseDisplay(display);
	return rc;
}
