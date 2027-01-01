/**
 * FreeRDP: A Remote Desktop Protocol Implementation
 * X11 RAIL
 *
 * Copyright 2011 Marc-Andre Moreau <marcandre.moreau@gmail.com>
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

#include <freerdp/config.h>

#include <X11/Xlib.h>
#include <X11/Xatom.h>
#include <X11/Xutil.h>
#include <X11/Xresource.h>

#include <winpr/cast.h>
#include <winpr/assert.h>
#include <winpr/wlog.h>
#include <winpr/print.h>
#include <winpr/sysinfo.h>

#include <freerdp/client/rail.h>

#include "xf_window.h"
#include "xf_rail.h"
#include "xf_utils.h"

#include <freerdp/log.h>

WINPR_ATTR_NODISCARD
static const char* error_code2str(UINT32 code)
{
#define EVCASE(x) \
	case x:       \
		return #x
	switch (code)
	{
		EVCASE(RAIL_EXEC_S_OK);
		EVCASE(RAIL_EXEC_E_HOOK_NOT_LOADED);
		EVCASE(RAIL_EXEC_E_DECODE_FAILED);
		EVCASE(RAIL_EXEC_E_NOT_IN_ALLOWLIST);
		EVCASE(RAIL_EXEC_E_FILE_NOT_FOUND);
		EVCASE(RAIL_EXEC_E_FAIL);
		EVCASE(RAIL_EXEC_E_SESSION_LOCKED);
		default:
			return "RAIL_EXEC_E_UNKNOWN";
	}
#undef EVCASE
}

WINPR_ATTR_NODISCARD
static const char* movetype2str(UINT32 code)
{
#define EVCASE(x) \
	case x:       \
		return #x

	switch (code)
	{

		EVCASE(RAIL_WMSZ_LEFT);
		EVCASE(RAIL_WMSZ_RIGHT);
		EVCASE(RAIL_WMSZ_TOP);
		EVCASE(RAIL_WMSZ_TOPLEFT);
		EVCASE(RAIL_WMSZ_TOPRIGHT);
		EVCASE(RAIL_WMSZ_BOTTOM);
		EVCASE(RAIL_WMSZ_BOTTOMLEFT);
		EVCASE(RAIL_WMSZ_BOTTOMRIGHT);
		EVCASE(RAIL_WMSZ_MOVE);
		EVCASE(RAIL_WMSZ_KEYMOVE);
		EVCASE(RAIL_WMSZ_KEYSIZE);
		default:
			return "RAIL_WMSZ_INVALID";
	}
#undef EVCASE
}

struct xf_rail_icon
{
	long* data;
	int length;
};
typedef struct xf_rail_icon xfRailIcon;

struct xf_rail_icon_cache
{
	xfRailIcon* entries;
	UINT32 numCaches;
	UINT32 numCacheEntries;
	xfRailIcon scratch;
};

typedef struct
{
	xfContext* xfc;
	const RECTANGLE_16* rect;
} rail_paint_fn_arg_t;

BOOL xf_rail_enable_remoteapp_mode(xfContext* xfc)
{
	WINPR_ASSERT(xfc);

	/* The channel threads (e.g. RDPGFX) use the windows replaced here.
	 * Keep the lock order of BeginPaint/EndPaint: update lock first, X11 lock second */
	rdp_update_lock(xfc->common.context.update);
	xf_lock_x11(xfc);
	if (!xfc->remote_app)
	{
		rdpGdi* gdi = xfc->common.context.gdi;
		WINPR_ASSERT(gdi);

		const BOOL old = gdi->suppressOutput;
		gdi->suppressOutput = TRUE;
		xfc->remote_app = TRUE;
		xfc->drawable = xf_CreateDummyWindow(xfc);
		xf_DestroyDesktopWindow(xfc, xfc->window);
		xfc->window = nullptr;

		gdi->suppressOutput = old;
	}
	xf_unlock_x11(xfc);
	rdp_update_unlock(xfc->common.context.update);
	return TRUE;
}

BOOL xf_rail_disable_remoteapp_mode(xfContext* xfc)
{
	WINPR_ASSERT(xfc);

	/* Also called outside of BeginPaint/EndPaint (logon error info): the window, image, GCs
	 * and pixmaps replaced here are used by DesktopResize and EndPaint on the channel threads.
	 * Keep the lock order of BeginPaint/EndPaint: update lock first, X11 lock second */
	rdp_update_lock(xfc->common.context.update);
	xf_lock_x11(xfc);
	if (xfc->remote_app)
	{
		rdpGdi* gdi = xfc->common.context.gdi;
		WINPR_ASSERT(gdi);

		const BOOL old = gdi->suppressOutput;
		gdi->suppressOutput = TRUE;

		xfc->remote_app = FALSE;
		xf_DestroyDummyWindow(xfc, xfc->drawable);
		xf_destroy_window(xfc);
		xf_create_window(xfc);
		xf_create_image(xfc);

		gdi->suppressOutput = old;
	}
	xf_unlock_x11(xfc);
	rdp_update_unlock(xfc->common.context.update);
	return TRUE;
}

WINPR_ATTR_NODISCARD
static BOOL xf_rail_select_workarea_events(xfContext* xfc)
{
	WINPR_ASSERT(xfc);

	XWindowAttributes attributes = WINPR_C_ARRAY_INIT;
	const Window root = DefaultRootWindow(xfc->display);
	const int rc = LogDynAndXGetWindowAttributes(xfc->log, xfc->display, root, &attributes);
	if (rc != 1)
		return FALSE;

	LogDynAndXSelectInput(xfc->log, xfc->display, root,
	                      attributes.your_event_mask | PropertyChangeMask);
	return TRUE;
}

WINPR_ATTR_NODISCARD
static BOOL xf_rail_get_workarea(xfContext* xfc, xfWorkArea* workArea)
{
	WINPR_ASSERT(xfc);
	WINPR_ASSERT(workArea);

	/* xf_GetWorkArea overwrites xfc->workArea; restore it (RAIL keeps it full). */
	const xfWorkArea saved = xfc->workArea;
	const BOOL rc = xf_GetWorkArea(xfc);
	*workArea = xfc->workArea;
	xfc->workArea = saved;
	return rc;
}

/* Report the real work area so the server maximizes RemoteApp windows within the panel. */
WINPR_ATTR_NODISCARD
static UINT xf_rail_send_workarea(xfContext* xfc)
{
	WINPR_ASSERT(xfc);

	if (!xfc->remote_app || !xfc->rail)
		return CHANNEL_RC_OK;

	xfWorkArea current = WINPR_C_ARRAY_INIT;
	if (!xf_rail_get_workarea(xfc, &current))
		return CHANNEL_RC_OK;

	if ((current.x == xfc->railWorkArea.x) && (current.y == xfc->railWorkArea.y) &&
	    (current.width == xfc->railWorkArea.width) && (current.height == xfc->railWorkArea.height))
	{
		WLog_Print(xfc->log, WLOG_DEBUG,
		           "Suppressing work area %" PRId32 ",%" PRId32 " %" PRIu32 "x%" PRIu32
		           ": unchanged",
		           current.x, current.y, current.width, current.height);
		return CHANNEL_RC_OK;
	}

	const INT64 right = (INT64)current.x + current.width;
	const INT64 bottom = (INT64)current.y + current.height;
	const RAIL_SYSPARAM_ORDER sysparam = { .params = SPI_MASK_SET_WORK_AREA,
		                                   .workArea.left =
		                                       WINPR_CXX_COMPAT_CAST(UINT16, current.x),
		                                   .workArea.top = WINPR_CXX_COMPAT_CAST(UINT16, current.y),
		                                   .workArea.right = WINPR_CXX_COMPAT_CAST(UINT16, right),
		                                   .workArea.bottom =
		                                       WINPR_CXX_COMPAT_CAST(UINT16, bottom) };

	WLog_Print(xfc->log, WLOG_DEBUG,
	           "Sending work area %" PRId32 ",%" PRId32 " %" PRIu32 "x%" PRIu32, current.x,
	           current.y, current.width, current.height);
	const UINT rc = xfc->rail->ClientSystemParam(xfc->rail, &sysparam);
	if (rc == CHANNEL_RC_OK)
		xfc->railWorkArea = current;

	return rc;
}

BOOL xf_rail_schedule_workarea(xfContext* xfc)
{
	WINPR_ASSERT(xfc);

	xfWorkArea current = WINPR_C_ARRAY_INIT;
	if (!xf_rail_get_workarea(xfc, &current))
	{
		WLog_Print(xfc->log, WLOG_DEBUG, "Suppressing work area update: current value unavailable");
		return TRUE;
	}

	return xf_rail_send_workarea(xfc) == CHANNEL_RC_OK;
}

WINPR_ATTR_NODISCARD
static xfAppWindow* xf_rail_find_window(xfContext* xfc, UINT32 windowId)
{
	WINPR_ASSERT(xfc);
	const UINT64 key = windowId;
	if (!xfc->railWindows || (windowId == 0))
		return nullptr;
	return HashTable_GetItemValue(xfc->railWindows, &key);
}

/* The owners are server data: an owner can be unknown and a chain of owners can be a loop. */
WINPR_ATTR_NODISCARD
static BOOL xf_rail_is_owned_by(xfContext* xfc, const xfAppWindow* appWindow,
                                const xfAppWindow* owner)
{
	const size_t maxDepth = 32;

	WINPR_ASSERT(owner);
	for (size_t i = 0; appWindow && (i < maxDepth); i++)
	{
		appWindow = xf_rail_find_window(xfc, appWindow->ownerWindowId);
		if (appWindow == owner)
			return TRUE;
	}
	return FALSE;
}

WINPR_ATTR_NODISCARD
static BOOL xf_rail_can_activate(const xfAppWindow* appWindow)
{
	WINPR_ASSERT(appWindow);
	/* Do not use WS_MINIMIZE: it is still set when a window has just been restored locally. Menus,
	 * tooltips and windows with WS_EX_NOACTIVATE are override redirect. */
	return appWindow->is_mapped && !appWindow->override_redirect && !appWindow->minimized &&
	       (appWindow->rail_state != WINDOW_SHOW_MINIMIZED);
}

typedef struct
{
	xfContext* xfc;
	const xfAppWindow* owner;
	const xfAppWindow* dialog;
} rail_dialog_fn_arg_t;

WINPR_ATTR_NODISCARD
static BOOL rail_dialog_fn(WINPR_ATTR_UNUSED const void* pvkey, void* value, void* pvarg)
{
	const xfAppWindow* appWindow = value;
	rail_dialog_fn_arg_t* arg = pvarg;
	WINPR_ASSERT(appWindow);
	WINPR_ASSERT(arg);

	if ((appWindow == arg->owner) || !xf_rail_can_activate(appWindow) ||
	    ((appWindow->dwStyle & WS_DISABLED) != 0))
		return TRUE;
	if (arg->dialog && (arg->dialog->lastActive >= appWindow->lastActive))
		return TRUE;
	if (xf_rail_is_owned_by(arg->xfc, appWindow, arg->owner))
		arg->dialog = appWindow;
	return TRUE;
}

/* The server reports the window, or an open menu or drop-down list of it, as active: activating the
 * owner would close the menu. While a request is open the last report is outdated. */
WINPR_ATTR_NODISCARD
static BOOL xf_rail_is_active(xfContext* xfc, const xfAppWindow* appWindow)
{
	WINPR_ASSERT(xfc);
	const xfAppWindow* active = xf_rail_find_window(xfc, xfc->railActiveWindowId);
	return active && !xfc->railRequestOpen &&
	       ((active == appWindow) ||
	        (active->override_redirect && xf_rail_is_owned_by(xfc, active, appWindow)));
}

/* Usually the server reports the activation after 10 to 40 ms. */
static const UINT64 railReportTimeoutMs = 75;

WINPR_ATTR_NODISCARD
static UINT64 xf_rail_now(void)
{
	return winpr_GetTickCount64NS() / 1000000ULL;
}

/* Call with the window list locked. */
static void xf_rail_send_activate(xfContext* xfc, BOOL repeated)
{
	WINPR_ASSERT(xfc);
	xfAppWindow* appWindow = xf_rail_find_window(xfc, xfc->railWantedWindowId);
	const RAIL_ACTIVATE_ORDER activate = { .windowId = xfc->railWantedWindowId, .enabled = TRUE };

	xfc->railRequestOpen = FALSE;
	xfc->railWaitEnd = 0;
	xfc->railRequestRepeated = repeated;
	xfc->railInputSeen = FALSE;
	if (!appWindow || !xf_rail_can_activate(appWindow))
		return;

	if (xfc->rail->ClientActivate(xfc->rail, &activate) != CHANNEL_RC_OK)
	{
		/* The connection may be lost, which is noticed and handled by the main loop. */
		WLog_Print(xfc->log, WLOG_WARN, "Failed to activate window 0x%08" PRIx32,
		           activate.windowId);
		return;
	}
	appWindow->activationTime = xf_rail_now();
	xfc->railRequestOpen = TRUE;
	xfc->railWaitEnd = appWindow->activationTime + railReportTimeoutMs;
}

BOOL xf_rail_is_activating(xfContext* xfc, BOOL button)
{
	WINPR_ASSERT(xfc);
	const UINT64 now = xf_rail_now();
	if ((xfc->railWaitEnd != 0) && (now >= xfc->railWaitEnd))
	{
		const BOOL other = xfc->railActiveWindowId != xfc->railWantedWindowId;
		xfc->railWaitEnd = 0;
		if (xfc->railRequestOpen &&
		    (!xfc->railRequestRepeated || (other && (now < xfc->railStartEnd))))
		{
			xf_AppWindowsLock(xfc, TRUE);
			xf_rail_send_activate(xfc, TRUE);
			xf_AppWindowsUnlock(xfc, TRUE);
		}
		else if (xfc->railRequestOpen)
		{
			WLog_Print(xfc->log, WLOG_DEBUG, "window 0x%08" PRIx32 " not reported as active",
			           xfc->railWantedWindowId);
			/* The report can still come, unless the window was active all the time. */
			xfc->railRequestOpen = other;
		}
	}
	return (xfc->railWaitEnd != 0) && (button || xfc->railRequestOpen);
}

DWORD xf_rail_get_activation_timeout(xfContext* xfc)
{
	WINPR_ASSERT(xfc);
	if (xfc->railWaitEnd == 0)
		return INFINITE;

	const UINT64 now = xf_rail_now();
	return (now < xfc->railWaitEnd) ? (DWORD)(xfc->railWaitEnd - now) : 0;
}

/* Only activation is reported, never deactivation: a drop-down menu is a top level window of its
 * own, and the server closes it when its owner is deactivated. See #1528, #4660 and #7460. */
void xf_rail_activate(xfContext* xfc, Window xwindow)
{
	/* Right after the connection the server can drop orders, or need up to 0.7 s for them */
	const UINT64 startMs = 1000;

	WINPR_ASSERT(xfc);
	const xfAppWindow* appWindow =
	    xfc->appActivate ? xf_AppWindowFromX11Window(xfc, xwindow, FALSE) : nullptr;
	if (!appWindow)
		return;
	if (xfc->railStartEnd == 0)
		xfc->railStartEnd = xf_rail_now() + startMs;

	/* A modal dialog disables its owner. The window manager can focus the owner nevertheless, the
	 * input belongs to the dialog then. Like GetLastActivePopup() take the last active one, an
	 * application can have other enabled windows, e.g. a search window. */
	const xfAppWindow* target = appWindow;
	if (((appWindow->dwStyle & WS_DISABLED) != 0) && xf_rail_can_activate(appWindow))
	{
		rail_dialog_fn_arg_t arg = { .xfc = xfc, .owner = appWindow, .dialog = nullptr };
		if (HashTable_Foreach(xfc->railWindows, rail_dialog_fn, &arg) && arg.dialog)
			target = arg.dialog;
	}

	WINPR_ASSERT(target->windowId <= UINT32_MAX);
	const UINT32 windowId = (UINT32)target->windowId;
	const BOOL wanted = windowId == xfc->railWantedWindowId;
	const BOOL send = !target->override_redirect && !xf_rail_is_active(xfc, target) &&
	                  !(wanted && xfc->railRequestOpen && (xfc->railWaitEnd != 0));

	WLog_Print(xfc->log, WLOG_DEBUG,
	           "window 0x%08lx: activate 0x%08" PRIx32 ", active on the server 0x%08" PRIx32,
	           xwindow, send ? windowId : 0, xfc->railActiveWindowId);
	if (!wanted && !target->override_redirect)
	{
		xfc->railWantedWindowId = windowId;
		xfc->railCorrectionCount = 0;
	}
	if (send)
		xf_rail_send_activate(xfc, FALSE);
	xf_AppWindowsUnlock(xfc, FALSE);
}

static void xf_rail_set_active_window(xfContext* xfc, UINT32 windowId)
{
	/* After its report the server needs some more time to pass clicks to the window */
	const UINT64 clickDelayMs = 40;
	const UINT64 lateReportMs = 1000;
	const UINT32 maxCorrections = 4;

	WINPR_ASSERT(xfc);
	xf_AppWindowsLock(xfc, FALSE);
	xfAppWindow* active = xf_rail_find_window(xfc, windowId);
	const xfAppWindow* wanted = xf_rail_find_window(xfc, xfc->railWantedWindowId);
	/* The server repeats its last report with each change of the window list. */
	const BOOL news = active && wanted && (windowId != xfc->railActiveWindowId);
	/* The server drops an order that follows another one within about 10 ms, and a slow
	 * application can become active after the one that was wanted later. Orders go only to the
	 * wanted window, so any other one was ordered before the last switch. That switch may have
	 * needed no order, e.g. to a dialog that an application has just opened. Leave it alone if the
	 * server activates a window on its own account. */
	const BOOL late =
	    news && (active != wanted) && (xf_rail_now() < active->activationTime + lateReportMs);

	xfc->railActiveWindowId = windowId;
	if (active)
		active->lastActive = winpr_GetTickCount64NS();

	if (late && (xfc->railCorrectionCount < maxCorrections))
	{
		xfc->railCorrectionCount++;
		xf_rail_send_activate(xfc, FALSE);
	}
	/* Instead of the window its dialog or menu can become active. */
	else if (news && !late && ((active == wanted) || xf_rail_is_owned_by(xfc, active, wanted)))
	{
		xfc->railRequestOpen = FALSE;
		xfc->railWaitEnd = xf_rail_now() + clickDelayMs;
	}
	xf_AppWindowsUnlock(xfc, FALSE);
}

BOOL xf_rail_send_client_system_command(xfContext* xfc, UINT64 windowId, UINT16 command)
{
	WINPR_ASSERT(xfc);
	WINPR_ASSERT(xfc->rail);
	WINPR_ASSERT(xfc->rail->ClientSystemCommand);
	if (windowId > UINT32_MAX)
		return FALSE;

	const RAIL_SYSCOMMAND_ORDER syscommand = { .windowId = (UINT32)windowId, .command = command };
	const UINT rc = xfc->rail->ClientSystemCommand(xfc->rail, &syscommand);
	return rc == CHANNEL_RC_OK;
}

WINPR_ATTR_NODISCARD
static INT16 clamp(INT32 value)
{
	if (value < INT16_MIN)
		return INT16_MIN;
	if (value > INT16_MAX)
		return INT16_MAX;
	return (INT16)value;
}

WINPR_ATTR_NODISCARD
static INT16 clampu(UINT32 value)
{
	if (value > INT16_MAX)
		return INT16_MAX;
	return (INT16)value;
}

BOOL xf_rail_window_can_resize(const xfAppWindow* appWindow)
{
	WINPR_ASSERT(appWindow);
	/* Missing style information is not an explicit fixed-size contract. */
	if (appWindow->resizeCapabilityKnown)
		return appWindow->canResize;
	return !appWindow->windowStyleKnown || ((appWindow->dwStyle & WS_SIZEBOX) != 0);
}

void xf_rail_update_window_style(xfAppWindow* appWindow, UINT32 style, UINT32 extendedStyle)
{
	WINPR_ASSERT(appWindow);
	/* The server can temporarily strip the frame and visibility bits while
	 * updating activation or show state. Retain the last established capability
	 * until a normal style update supplies it again, including genuine changes
	 * from a resizable framed window to a fixed one. */
	const UINT32 frame = WS_CAPTION | WS_SIZEBOX | WS_VISIBLE;
	if (!appWindow->resizeCapabilityKnown || (style & frame))
	{
		appWindow->canResize = (style & WS_SIZEBOX) != 0;
		appWindow->hasServerFrame = (style & WS_CAPTION) != 0;
		appWindow->resizeCapabilityKnown = TRUE;
	}
	appWindow->dwStyle = style;
	appWindow->dwExStyle = extendedStyle;
	appWindow->windowStyleKnown = TRUE;
}

/**
 * The position of the X window can become out of sync with the RDP window
 * if the X window is moved locally by the window manager.  In this event
 * send an update to the RDP server informing it of the new window position
 * and size.
 */
BOOL xf_rail_adjust_position(xfContext* xfc, xfAppWindow* appWindow)
{
	RAIL_WINDOW_MOVE_ORDER windowMove = WINPR_C_ARRAY_INIT;

	WINPR_ASSERT(xfc);
	WINPR_ASSERT(appWindow);

	if (!appWindow->is_mapped || appWindow->local_move.state != LMS_NOT_ACTIVE)
		return FALSE;

	/* Only the server places override-redirect windows. */
	if (appWindow->override_redirect)
		return TRUE;

	/* NOTE: this geometry report is required - if it is dropped the server no
	 * longer knows where the window manager placed the window and all mouse
	 * events are routed to the wrong coordinates (buttons stop responding).
	 * The window size feedback loop is handled in xf_rail_window_common(). */
	if (appWindow->x != appWindow->windowOffsetX || appWindow->y != appWindow->windowOffsetY ||
	    appWindow->width != (INT64)appWindow->windowWidth ||
	    appWindow->height != (INT64)appWindow->windowHeight)
	{
		WINPR_ASSERT(appWindow->windowId <= UINT32_MAX);
		windowMove.windowId = (UINT32)appWindow->windowId;
		/*
		 * Calculate new size/position for the rail window(new values for
		 * windowOffsetX/windowOffsetY/windowWidth/windowHeight) on the server
		 */
		const INT16 left = clampu(appWindow->resizeMarginLeft);
		const INT16 right = clampu(appWindow->resizeMarginRight);
		const INT16 top = clampu(appWindow->resizeMarginTop);
		const INT16 bottom = clampu(appWindow->resizeMarginBottom);
		windowMove.left = clamp(appWindow->x - left);
		windowMove.top = clamp(appWindow->y - top);
		windowMove.right = clamp(appWindow->x + appWindow->width + right);
		windowMove.bottom = clamp(appWindow->y + appWindow->height + bottom);
		const UINT rc = xfc->rail->ClientWindowMove(xfc->rail, &windowMove);
		return rc == CHANNEL_RC_OK;
	}
	return TRUE;
}

BOOL xf_rail_end_local_move(xfContext* xfc, xfAppWindow* appWindow)
{
	int x = 0;
	int y = 0;
	int child_x = 0;
	int child_y = 0;
	unsigned int mask = 0;
	Window root_window = 0;
	Window child_window = 0;

	WINPR_ASSERT(xfc);
	WINPR_ASSERT(appWindow);

	if ((appWindow->local_move.direction == NET_WM_MOVERESIZE_MOVE_KEYBOARD) ||
	    (appWindow->local_move.direction == NET_WM_MOVERESIZE_SIZE_KEYBOARD))
	{
		RAIL_WINDOW_MOVE_ORDER windowMove = WINPR_C_ARRAY_INIT;

		/*
		 * For keyboard moves send and explicit update to RDP server
		 */
		WINPR_ASSERT(appWindow->windowId <= UINT32_MAX);
		windowMove.windowId = (UINT32)appWindow->windowId;
		/*
		 * Calculate new size/position for the rail window(new values for
		 * windowOffsetX/windowOffsetY/windowWidth/windowHeight) on the server
		 *
		 */
		const INT16 left = clampu(appWindow->resizeMarginLeft);
		const INT16 right = clampu(appWindow->resizeMarginRight);
		const INT16 top = clampu(appWindow->resizeMarginTop);
		const INT16 bottom = clampu(appWindow->resizeMarginBottom);
		const INT16 w = clamp(appWindow->width + right);
		const INT16 h = clamp(appWindow->height + bottom);
		windowMove.left = clamp(appWindow->x - left);
		windowMove.top = clamp(appWindow->y - top);
		windowMove.right = clamp(appWindow->x + w); /* In the update to
		          RDP the position is one past the window */
		windowMove.bottom = clamp(appWindow->y + h);
		const UINT rc = xfc->rail->ClientWindowMove(xfc->rail, &windowMove);
		if (rc != CHANNEL_RC_OK)
			return FALSE;
	}

	/*
	 * Simulate button up at new position to end the local move (per RDP spec)
	 */
	XQueryPointer(xfc->display, appWindow->handle, &root_window, &child_window, &x, &y, &child_x,
	              &child_y, &mask);

	/* only send the mouse coordinates if not a keyboard move or size */
	if ((appWindow->local_move.direction != NET_WM_MOVERESIZE_MOVE_KEYBOARD) &&
	    (appWindow->local_move.direction != NET_WM_MOVERESIZE_SIZE_KEYBOARD))
	{
		if (!freerdp_client_send_button_event(&xfc->common, FALSE, PTR_FLAGS_BUTTON1, x, y))
			return FALSE;
	}

	/*
	 * Proactively update the RAIL window dimensions.  There is a race condition where
	 * we can start to receive GDI orders for the new window dimensions before we
	 * receive the RAIL ORDER for the new window size.  This avoids that race condition.
	 */
	appWindow->windowOffsetX = appWindow->x;
	appWindow->windowOffsetY = appWindow->y;
	appWindow->windowWidth = WINPR_ASSERTING_INT_CAST(uint32_t, appWindow->width);
	appWindow->windowHeight = WINPR_ASSERTING_INT_CAST(uint32_t, appWindow->height);
	appWindow->local_move.state = LMS_TERMINATING;
	return TRUE;
}

BOOL xf_rail_paint_surface(xfContext* xfc, UINT64 windowId, const RECTANGLE_16* rect,
                           BOOL haveX11Lock, BOOL haveWindowLock)
{
	BOOL rc = FALSE;
	BOOL redraw = FALSE;
	REGION16 windowInvalidRegion = WINPR_C_ARRAY_INIT;
	xfAppWindow* appWindow = xf_rail_get_window(xfc, windowId, haveWindowLock, haveX11Lock);

	WINPR_ASSERT(rect);

	if (!appWindow)
		return FALSE;

	const int x = MAX(appWindow->x, 0);
	const int y = MAX(appWindow->y, 0);
	const int w = MAX(appWindow->x + appWindow->width, 0);
	const int h = MAX(appWindow->y + appWindow->height, 0);

	const RECTANGLE_16 windowRect = { .left = WINPR_ASSERTING_INT_CAST(UINT16, MIN(UINT16_MAX, x)),
		                              .top = WINPR_ASSERTING_INT_CAST(UINT16, MIN(UINT16_MAX, y)),
		                              .right = WINPR_ASSERTING_INT_CAST(UINT16, MIN(UINT16_MAX, w)),
		                              .bottom =
		                                  WINPR_ASSERTING_INT_CAST(UINT16, MIN(UINT16_MAX, h)) };

	region16_init(&windowInvalidRegion);
	if (!region16_union_rect(&windowInvalidRegion, &windowInvalidRegion, &windowRect))
		goto fail;
	if (!region16_intersect_rect(&windowInvalidRegion, &windowInvalidRegion, rect))
		goto fail;

	if (!region16_is_empty(&windowInvalidRegion))
	{
		const RECTANGLE_16* extents = region16_extents(&windowInvalidRegion);

		const int l = MAX(0, extents->left - appWindow->x);
		const int t = MAX(0, extents->top - appWindow->y);
		const int r = MAX(0, extents->right - appWindow->x);
		const int b = MAX(0, extents->bottom - appWindow->y);

		const RECTANGLE_16 updateRect = {
			.left = WINPR_ASSERTING_INT_CAST(UINT16, MIN(UINT16_MAX, l)),
			.top = WINPR_ASSERTING_INT_CAST(UINT16, MIN(UINT16_MAX, t)),
			.right = WINPR_ASSERTING_INT_CAST(UINT16, MIN(UINT16_MAX, r)),
			.bottom = WINPR_ASSERTING_INT_CAST(UINT16, MIN(UINT16_MAX, b))
		};

		redraw = xf_UpdateWindowArea(xfc, appWindow, updateRect.left, updateRect.top,
		                             updateRect.right - updateRect.left,
		                             updateRect.bottom - updateRect.top);
	}
	rc = TRUE;
fail:
{
	const UINT32 surfaceId = appWindow->surfaceId;
	region16_uninit(&windowInvalidRegion);
	xf_rail_return_window(appWindow, haveWindowLock, haveX11Lock);
	if (redraw)
		xf_AppWindowRepaintFromSurface(xfc, windowId, surfaceId, haveWindowLock, haveX11Lock);
}
	return rc;
}

WINPR_ATTR_NODISCARD
static BOOL rail_paint_fn(const void* pvkey, WINPR_ATTR_UNUSED void* value, void* pvarg)
{
	rail_paint_fn_arg_t* arg = pvarg;
	WINPR_ASSERT(pvkey);
	WINPR_ASSERT(arg);

	const UINT64 key = *(const UINT64*)pvkey;
	return xf_rail_paint_surface(arg->xfc, key, arg->rect, TRUE, TRUE);
}

BOOL xf_rail_paint(xfContext* xfc, const RECTANGLE_16* rect)
{
	rail_paint_fn_arg_t arg = { .xfc = xfc, .rect = rect };

	WINPR_ASSERT(xfc);
	WINPR_ASSERT(rect);

	BOOL rc = FALSE;
	xf_AppWindowsLock(xfc, TRUE);
	if (xfc->railWindows)
		rc = HashTable_Foreach(xfc->railWindows, rail_paint_fn, &arg);
	xf_AppWindowsUnlock(xfc, TRUE);
	return rc;
}

#define window_state_log_style(log, windowState) \
	window_state_log_style_int((log), (windowState), __FILE__, __func__, __LINE__)
static void window_state_log_style_int(wLog* log, const WINDOW_STATE_ORDER* windowState,
                                       const char* file, const char* fkt, size_t line)
{
	const DWORD log_level = WLOG_DEBUG;

	WINPR_ASSERT(log);
	WINPR_ASSERT(windowState);
	if (WLog_IsLevelActive(log, log_level))
	{
		char buffer1[128] = WINPR_C_ARRAY_INIT;
		char buffer2[128] = WINPR_C_ARRAY_INIT;

		window_styles_to_string(windowState->style, buffer1, sizeof(buffer1));
		window_styles_ex_to_string(windowState->extendedStyle, buffer2, sizeof(buffer2));
		WLog_PrintTextMessage(log, log_level, line, file, fkt, "windowStyle={%s, %s}", buffer1,
		                      buffer2);
	}
}

/* RemoteApp Core Protocol Extension */
WINPR_ATTR_NODISCARD
static BOOL xf_rail_window_common(rdpContext* context, const WINDOW_ORDER_INFO* orderInfo,
                                  const WINDOW_STATE_ORDER* windowState)
{
	BOOL rc = FALSE;
	BOOL redraw = FALSE;
	UINT32 surfaceId = 0;
	UINT64 windowId = 0;
	xfContext* xfc = (xfContext*)context;

	WINPR_ASSERT(xfc);
	WINPR_ASSERT(orderInfo);
	WINPR_ASSERT(windowState);

	UINT32 fieldFlags = orderInfo->fieldFlags;
	BOOL position_or_size_updated = FALSE;
	xfAppWindow* appWindow = xf_rail_get_window(xfc, orderInfo->windowId, FALSE, FALSE);

	if (fieldFlags & WINDOW_ORDER_STATE_NEW)
	{
		if (!appWindow)
			appWindow = xf_rail_add_window(xfc, orderInfo->windowId, windowState->windowOffsetX,
			                               windowState->windowOffsetY, windowState->windowWidth,
			                               windowState->windowHeight, 0xFFFFFFFF);

		if (!appWindow)
			goto fail;

		xf_rail_update_window_style(appWindow, windowState->style, windowState->extendedStyle);
		window_state_log_style(xfc->log, windowState);

		/* Ensure window always gets a window title */
		if (fieldFlags & WINDOW_ORDER_FIELD_TITLE)
		{
			char* title = rail_string_to_utf8_string(&windowState->titleInfo);
			if (!title)
			{
				WLog_Print(xfc->log, WLOG_ERROR, "failed to duplicate window title string");
				/* error handled below */
			}

			appWindow->title = title;
		}
		else
		{
			if (!(appWindow->title = _strdup("RdpRailWindow")))
				WLog_Print(xfc->log, WLOG_ERROR, "failed to duplicate default window title string");
		}

		if (!appWindow->title)
			goto fail;

		const BOOL hidden = ((fieldFlags & WINDOW_ORDER_FIELD_SHOW) != 0) &&
		                    (windowState->showState == WINDOW_HIDE);
		if (xf_AppWindowInit(xfc, appWindow, hidden))
			redraw = TRUE;
	}

	if (!appWindow)
		return FALSE;

	surfaceId = appWindow->surfaceId;
	windowId = appWindow->windowId;

	/* Keep track of any position/size update so that we can force a refresh of the window */
	if ((fieldFlags & WINDOW_ORDER_FIELD_WND_OFFSET) ||
	    (fieldFlags & WINDOW_ORDER_FIELD_WND_SIZE) ||
	    (fieldFlags & WINDOW_ORDER_FIELD_CLIENT_AREA_OFFSET) ||
	    (fieldFlags & WINDOW_ORDER_FIELD_CLIENT_AREA_SIZE) ||
	    (fieldFlags & WINDOW_ORDER_FIELD_WND_CLIENT_DELTA) ||
	    (fieldFlags & WINDOW_ORDER_FIELD_VIS_OFFSET) ||
	    (fieldFlags & WINDOW_ORDER_FIELD_VISIBILITY))
	{
		position_or_size_updated = TRUE;
	}

	/* Update Parameters */

	if (fieldFlags & WINDOW_ORDER_FIELD_WND_OFFSET)
	{
		appWindow->windowOffsetX = windowState->windowOffsetX;
		appWindow->windowOffsetY = windowState->windowOffsetY;
	}

	if (fieldFlags & WINDOW_ORDER_FIELD_WND_SIZE)
	{
		/* Coalesce bursts of server side window size updates.
		 *
		 * When a RemoteApp dialog opens, the server sends a sequence of window
		 * sizes (~45 frames, ~15ms apart) - a window open animation performed
		 * by rdpshell. The client applies every frame and reports the resulting
		 * geometry back, which makes the server shrink the window again by its
		 * frame size. That feedback loop runs away and collapses the dialog to
		 * a 1px wide strip: it "flashes and disappears".
		 *
		 * Keep only the first update of such a burst (which is close to the
		 * real size) and ignore the rest for a second. Positions are still
		 * reported, so mouse input keeps working. */
		const UINT64 now = winpr_GetTickCount64NS() / 1000000ULL;
		const BOOL burst =
		    (appWindow->lastWndSizeUpdate != 0) && ((now - appWindow->lastWndSizeUpdate) < 1000);
		const UINT32 newW = windowState->windowWidth;
		const UINT32 newH = windowState->windowHeight;
		const BOOL degenerate = (newW < 32) || (newH < 32);
		const BOOL hadSane = (appWindow->windowWidth >= 32) && (appWindow->windowHeight >= 32);

		if ((degenerate && hadSane) || burst)
		{
			WLog_Print(xfc->log, WLOG_DEBUG,
			           "coalescing RAIL window size %" PRIu32 "x%" PRIu32
			           " (burst=%d degenerate=%d)",
			           newW, newH, burst, degenerate);
		}
		else
		{
			appWindow->windowWidth = newW;
			appWindow->windowHeight = newH;
			appWindow->lastWndSizeUpdate = now;
		}
	}

	if (fieldFlags & WINDOW_ORDER_FIELD_RESIZE_MARGIN_X)
	{
		appWindow->resizeMarginLeft = windowState->resizeMarginLeft;
		appWindow->resizeMarginRight = windowState->resizeMarginRight;
	}

	if (fieldFlags & WINDOW_ORDER_FIELD_RESIZE_MARGIN_Y)
	{
		appWindow->resizeMarginTop = windowState->resizeMarginTop;
		appWindow->resizeMarginBottom = windowState->resizeMarginBottom;
	}

	if (fieldFlags & WINDOW_ORDER_FIELD_OWNER)
	{
		appWindow->ownerWindowId = windowState->ownerWindowId;
	}

	if (fieldFlags & WINDOW_ORDER_FIELD_STYLE)
	{
		xf_rail_update_window_style(appWindow, windowState->style, windowState->extendedStyle);
		window_state_log_style(xfc->log, windowState);
	}

	if (fieldFlags & WINDOW_ORDER_FIELD_SHOW)
	{
		appWindow->showState = windowState->showState;
	}

	if (fieldFlags & WINDOW_ORDER_FIELD_TITLE)
	{
		char* title = rail_string_to_utf8_string(&windowState->titleInfo);
		if (!title)
		{
			WLog_Print(xfc->log, WLOG_ERROR, "failed to duplicate window title string");
			goto fail;
		}

		free(appWindow->title);
		appWindow->title = title;
	}

	if (fieldFlags & WINDOW_ORDER_FIELD_CLIENT_AREA_OFFSET)
	{
		appWindow->clientOffsetX = windowState->clientOffsetX;
		appWindow->clientOffsetY = windowState->clientOffsetY;
	}

	if (fieldFlags & WINDOW_ORDER_FIELD_CLIENT_AREA_SIZE)
	{
		appWindow->clientAreaWidth = windowState->clientAreaWidth;
		appWindow->clientAreaHeight = windowState->clientAreaHeight;
	}

	if (fieldFlags & WINDOW_ORDER_FIELD_WND_CLIENT_DELTA)
	{
		appWindow->windowClientDeltaX = windowState->windowClientDeltaX;
		appWindow->windowClientDeltaY = windowState->windowClientDeltaY;
	}

	if (fieldFlags & WINDOW_ORDER_FIELD_WND_RECTS)
	{
		if (appWindow->windowRects)
		{
			free(appWindow->windowRects);
			appWindow->windowRects = nullptr;
		}

		appWindow->numWindowRects = windowState->numWindowRects;

		if (appWindow->numWindowRects)
		{
			appWindow->windowRects =
			    (RECTANGLE_16*)calloc(appWindow->numWindowRects, sizeof(RECTANGLE_16));

			if (!appWindow->windowRects)
				goto fail;

			CopyMemory(appWindow->windowRects, windowState->windowRects,
			           appWindow->numWindowRects * sizeof(RECTANGLE_16));
		}
	}

	if (fieldFlags & WINDOW_ORDER_FIELD_VIS_OFFSET)
	{
		appWindow->visibleOffsetX = windowState->visibleOffsetX;
		appWindow->visibleOffsetY = windowState->visibleOffsetY;
	}

	if (fieldFlags & WINDOW_ORDER_FIELD_VISIBILITY)
	{
		if (appWindow->visibilityRects)
		{
			free(appWindow->visibilityRects);
			appWindow->visibilityRects = nullptr;
		}

		appWindow->numVisibilityRects = windowState->numVisibilityRects;

		if (appWindow->numVisibilityRects)
		{
			appWindow->visibilityRects =
			    (RECTANGLE_16*)calloc(appWindow->numVisibilityRects, sizeof(RECTANGLE_16));

			if (!appWindow->visibilityRects)
				goto fail;

			CopyMemory(appWindow->visibilityRects, windowState->visibilityRects,
			           appWindow->numVisibilityRects * sizeof(RECTANGLE_16));
		}
	}

	/* Update Window */
	/* A show order can restore a window whose size changed while it was minimized. */
	if (fieldFlags & (WINDOW_ORDER_STATE_NEW | WINDOW_ORDER_FIELD_STYLE |
	                  WINDOW_ORDER_FIELD_WND_SIZE | WINDOW_ORDER_FIELD_SHOW))
		xf_UpdateWindowSizeHints(xfc, appWindow);

	if (fieldFlags & WINDOW_ORDER_FIELD_STYLE)
	{
	}

	if (fieldFlags & WINDOW_ORDER_FIELD_SHOW)
	{
		if (xf_ShowWindow(xfc, appWindow, WINPR_ASSERTING_INT_CAST(UINT8, appWindow->showState)))
			redraw = TRUE;
	}

	if (fieldFlags & WINDOW_ORDER_FIELD_TITLE)
	{
		if (appWindow->title)
			xf_SetWindowText(xfc, appWindow, appWindow->title);
	}

	if (position_or_size_updated)
	{
		const INT32 visibilityRectsOffsetX =
		    (appWindow->visibleOffsetX -
		     (appWindow->clientOffsetX - appWindow->windowClientDeltaX));
		const INT32 visibilityRectsOffsetY =
		    (appWindow->visibleOffsetY -
		     (appWindow->clientOffsetY - appWindow->windowClientDeltaY));

		/*
		 * The rail server like to set the window to a small size when it is minimized even though
		 * it is hidden in some cases this can cause the window not to restore back to its original
		 * size. Therefore we don't update our local window when that rail window state is minimized
		 */
		if (appWindow->rail_state != WINDOW_SHOW_MINIMIZED)
		{
			const BOOL maximized = (appWindow->dwStyle & WS_MAXIMIZE) != 0;
			/* Leave maximized windows to the WM, which honors the work area. */
			if (maximized || (appWindow->x == (INT64)appWindow->windowOffsetX &&
			                  appWindow->y == (INT64)appWindow->windowOffsetY &&
			                  appWindow->width == (INT64)appWindow->windowWidth &&
			                  appWindow->height == (INT64)appWindow->windowHeight))
			{
				if (xf_UpdateWindowArea(xfc, appWindow, 0, 0,
				                        WINPR_ASSERTING_INT_CAST(int, appWindow->windowWidth),
				                        WINPR_ASSERTING_INT_CAST(int, appWindow->windowHeight)))
					redraw = TRUE;
			}
			else
			{
				if (xf_MoveWindow(xfc, appWindow, appWindow->windowOffsetX,
				                  appWindow->windowOffsetY,
				                  WINPR_ASSERTING_INT_CAST(int, appWindow->windowWidth),
				                  WINPR_ASSERTING_INT_CAST(int, appWindow->windowHeight)))
					redraw = TRUE;
			}

			/* Show a maximized window fully; its frame-inset visibility rects would clip it. */
			if (maximized)
				xf_ClearWindowVisibilityRects(xfc, appWindow);
			else
				xf_SetWindowVisibilityRects(xfc, appWindow, visibilityRectsOffsetX,
				                            visibilityRectsOffsetY, appWindow->visibilityRects,
				                            appWindow->numVisibilityRects);
		}

		if (appWindow->rail_state == WINDOW_SHOW_MAXIMIZED)
		{
			xf_SendClientEvent(xfc, appWindow->handle, xfc->NET_WM_STATE, 4, NET_WM_STATE_ADD,
			                   xfc->NET_WM_STATE_MAXIMIZED_VERT, xfc->NET_WM_STATE_MAXIMIZED_HORZ,
			                   0, 0);
		}
	}

	if (fieldFlags & (WINDOW_ORDER_STATE_NEW | WINDOW_ORDER_FIELD_STYLE))
		xf_SetWindowStyle(xfc, appWindow, appWindow->dwStyle, appWindow->dwExStyle);

	/* We should only be using the visibility rects for shaping the window */
	/*if (fieldFlags & WINDOW_ORDER_FIELD_WND_RECTS)
	{
	    xf_SetWindowRects(xfc, appWindow, appWindow->windowRects, appWindow->numWindowRects);
	}*/
	rc = TRUE;
fail:
	xf_rail_return_window(appWindow, FALSE, FALSE);
	if (redraw)
		xf_AppWindowRepaintFromSurface(xfc, windowId, surfaceId, FALSE, FALSE);
	return rc;
}

WINPR_ATTR_NODISCARD
static BOOL xf_rail_window_delete(rdpContext* context, const WINDOW_ORDER_INFO* orderInfo)
{
	xfContext* xfc = (xfContext*)context;
	WINPR_ASSERT(xfc);
	return xf_rail_del_window(xfc, orderInfo->windowId);
}

static void RailIconCache_Free(xfRailIconCache* cache)
{
	if (!cache)
		return;

	for (UINT32 i = 0; i < cache->numCaches * cache->numCacheEntries; i++)
	{
		xfRailIcon* cur = &cache->entries[i];
		free(cur->data);
	}

	free(cache->scratch.data);
	free(cache->entries);
	free(cache);
}

WINPR_ATTR_MALLOC(RailIconCache_Free, 1)
static xfRailIconCache* RailIconCache_New(wLog* log, rdpSettings* settings)
{
	xfRailIconCache* cache = calloc(1, sizeof(xfRailIconCache));

	if (!cache)
		return nullptr;

	cache->numCaches = freerdp_settings_get_uint32(settings, FreeRDP_RemoteAppNumIconCaches);
	cache->numCacheEntries =
	    freerdp_settings_get_uint32(settings, FreeRDP_RemoteAppNumIconCacheEntries);
	cache->entries = calloc(1ull * cache->numCaches * cache->numCacheEntries, sizeof(xfRailIcon));

	if (!cache->entries)
	{
		WLog_Print(log, WLOG_ERROR,
		           "failed to allocate icon cache %" PRIu32 " x %" PRIu32 " entries",
		           cache->numCaches, cache->numCacheEntries);
		free(cache);
		return nullptr;
	}

	return cache;
}

WINPR_ATTR_NODISCARD
static xfRailIcon* RailIconCache_Lookup(xfRailIconCache* cache, UINT8 cacheId, UINT16 cacheEntry)
{
	WINPR_ASSERT(cache);
	/*
	 * MS-RDPERP 2.2.1.2.3 Icon Info (TS_ICON_INFO)
	 *
	 * CacheId (1 byte):
	 *     If the value is 0xFFFF, the icon SHOULD NOT be cached.
	 *
	 * Yes, the spec says "0xFFFF" in the 2018-03-16 revision,
	 * but the actual protocol field is 1-byte wide.
	 */
	if (cacheId == 0xFF)
		return &cache->scratch;

	if (cacheId >= cache->numCaches)
		return nullptr;

	if (cacheEntry >= cache->numCacheEntries)
		return nullptr;

	return &cache->entries[cache->numCacheEntries * cacheId + cacheEntry];
}

/*
 * _NET_WM_ICON format is defined as "array of CARDINAL" values which for
 * Xlib must be represented with an array of C's "long" values. Note that
 * "long" != "INT32" on 64-bit systems. Therefore we can't simply cast
 * the bitmap data as (unsigned char*), we have to copy all the pixels.
 *
 * The first two values are width and height followed by actual color data
 * in ARGB format (e.g., 0xFFFF0000L is opaque red), pixels are in normal,
 * left-to-right top-down order.
 */
WINPR_ATTR_NODISCARD
static BOOL convert_rail_icon(const ICON_INFO* iconInfo, xfRailIcon* railIcon)
{
	WINPR_ASSERT(iconInfo);
	WINPR_ASSERT(railIcon);

	BYTE* nextPixel = nullptr;
	long* pixels = nullptr;
	BYTE* argbPixels = calloc(1ull * iconInfo->width * iconInfo->height, 4);

	if (!argbPixels)
		goto error;

	if (!freerdp_image_copy_from_icon_data(
	        argbPixels, PIXEL_FORMAT_ARGB32, 0, 0, 0,
	        WINPR_ASSERTING_INT_CAST(UINT16, iconInfo->width),
	        WINPR_ASSERTING_INT_CAST(UINT16, iconInfo->height), iconInfo->bitsColor,
	        WINPR_ASSERTING_INT_CAST(UINT16, iconInfo->cbBitsColor), iconInfo->bitsMask,
	        WINPR_ASSERTING_INT_CAST(UINT16, iconInfo->cbBitsMask), iconInfo->colorTable,
	        WINPR_ASSERTING_INT_CAST(UINT16, iconInfo->cbColorTable), iconInfo->bpp))
		goto error;

	{
		const UINT32 nelements = 2 + iconInfo->width * iconInfo->height;
		pixels = realloc(railIcon->data, nelements * sizeof(long));

		if (!pixels)
			goto error;

		railIcon->data = pixels;

		railIcon->length = WINPR_ASSERTING_INT_CAST(int, nelements);
		pixels[0] = iconInfo->width;
		pixels[1] = iconInfo->height;
		nextPixel = argbPixels;

		for (UINT32 i = 2; i < nelements; i++)
		{
			pixels[i] = FreeRDPReadColor(nextPixel, PIXEL_FORMAT_BGRA32);
			nextPixel += 4;
		}
	}

	free(argbPixels);
	return TRUE;
error:
	free(argbPixels);
	return FALSE;
}

static void xf_rail_set_window_icon(xfContext* xfc, xfAppWindow* railWindow, xfRailIcon* icon,
                                    BOOL replace)
{
	WINPR_ASSERT(xfc);

	LogDynAndXChangeProperty(xfc->log, xfc->display, railWindow->handle, xfc->NET_WM_ICON,
	                         XA_CARDINAL, 32, replace ? PropModeReplace : PropModeAppend,
	                         (unsigned char*)icon->data, icon->length);
	LogDynAndXFlush(xfc->log, xfc->display);
}

WINPR_ATTR_NODISCARD
static BOOL xf_rail_window_icon(rdpContext* context, const WINDOW_ORDER_INFO* orderInfo,
                                const WINDOW_ICON_ORDER* windowIcon)
{
	BOOL rc = FALSE;
	xfContext* xfc = (xfContext*)context;
	BOOL replaceIcon = 0;
	xfAppWindow* railWindow = xf_rail_get_window(xfc, orderInfo->windowId, FALSE, FALSE);

	if (!railWindow)
		return TRUE;

	WINPR_ASSERT(windowIcon);
	WINPR_ASSERT(windowIcon->iconInfo);
	xfRailIcon* icon = RailIconCache_Lookup(
	    xfc->railIconCache, WINPR_ASSERTING_INT_CAST(UINT8, windowIcon->iconInfo->cacheId),
	    WINPR_ASSERTING_INT_CAST(UINT16, windowIcon->iconInfo->cacheEntry));

	if (!icon)
	{
		WLog_Print(xfc->log, WLOG_WARN, "failed to get icon from cache %02X:%04X",
		           windowIcon->iconInfo->cacheId, windowIcon->iconInfo->cacheEntry);
	}
	else if (!convert_rail_icon(windowIcon->iconInfo, icon))
	{
		WLog_Print(xfc->log, WLOG_WARN, "failed to convert icon for window %08X",
		           orderInfo->windowId);
	}
	else
	{
		replaceIcon = !!(orderInfo->fieldFlags & WINDOW_ORDER_STATE_NEW);
		xf_rail_set_window_icon(xfc, railWindow, icon, replaceIcon);
		rc = TRUE;
	}
	xf_rail_return_window(railWindow, FALSE, FALSE);
	return rc;
}

WINPR_ATTR_NODISCARD
static BOOL xf_rail_window_cached_icon(rdpContext* context, const WINDOW_ORDER_INFO* orderInfo,
                                       const WINDOW_CACHED_ICON_ORDER* windowCachedIcon)
{
	BOOL rc = FALSE;
	xfContext* xfc = (xfContext*)context;
	WINPR_ASSERT(orderInfo);

	BOOL replaceIcon = 0;
	xfAppWindow* railWindow = xf_rail_get_window(xfc, orderInfo->windowId, FALSE, FALSE);

	if (!railWindow)
		return TRUE;

	WINPR_ASSERT(windowCachedIcon);

	xfRailIcon* icon = RailIconCache_Lookup(
	    xfc->railIconCache, WINPR_ASSERTING_INT_CAST(UINT8, windowCachedIcon->cachedIcon.cacheId),
	    WINPR_ASSERTING_INT_CAST(UINT16, windowCachedIcon->cachedIcon.cacheEntry));

	if (!icon)
	{
		WLog_Print(xfc->log, WLOG_WARN, "failed to get icon from cache %02X:%04X",
		           windowCachedIcon->cachedIcon.cacheId, windowCachedIcon->cachedIcon.cacheEntry);
	}
	else
	{
		replaceIcon = !!(orderInfo->fieldFlags & WINDOW_ORDER_STATE_NEW);
		xf_rail_set_window_icon(xfc, railWindow, icon, replaceIcon);
		rc = TRUE;
	}
	xf_rail_return_window(railWindow, FALSE, FALSE);
	return rc;
}

WINPR_ATTR_NODISCARD
static BOOL
xf_rail_notify_icon_common(WINPR_ATTR_UNUSED rdpContext* context,
                           const WINDOW_ORDER_INFO* orderInfo,
                           WINPR_ATTR_UNUSED const NOTIFY_ICON_STATE_ORDER* notifyIconState)
{
	xfContext* xfc = (xfContext*)context;
	WINPR_ASSERT(xfc);

	WLog_Print(xfc->log, WLOG_ERROR, "TODO: implement");
	if (orderInfo->fieldFlags & WINDOW_ORDER_FIELD_NOTIFY_VERSION)
	{
	}

	if (orderInfo->fieldFlags & WINDOW_ORDER_FIELD_NOTIFY_TIP)
	{
	}

	if (orderInfo->fieldFlags & WINDOW_ORDER_FIELD_NOTIFY_INFO_TIP)
	{
	}

	if (orderInfo->fieldFlags & WINDOW_ORDER_FIELD_NOTIFY_STATE)
	{
	}

	if (orderInfo->fieldFlags & WINDOW_ORDER_ICON)
	{
	}

	if (orderInfo->fieldFlags & WINDOW_ORDER_CACHED_ICON)
	{
	}

	return TRUE;
}

WINPR_ATTR_NODISCARD
static BOOL xf_rail_notify_icon_create(rdpContext* context, const WINDOW_ORDER_INFO* orderInfo,
                                       const NOTIFY_ICON_STATE_ORDER* notifyIconState)
{
	return xf_rail_notify_icon_common(context, orderInfo, notifyIconState);
}

WINPR_ATTR_NODISCARD
static BOOL xf_rail_notify_icon_update(rdpContext* context, const WINDOW_ORDER_INFO* orderInfo,
                                       const NOTIFY_ICON_STATE_ORDER* notifyIconState)
{
	return xf_rail_notify_icon_common(context, orderInfo, notifyIconState);
}

WINPR_ATTR_NODISCARD
static BOOL xf_rail_notify_icon_delete(WINPR_ATTR_UNUSED rdpContext* context,
                                       WINPR_ATTR_UNUSED const WINDOW_ORDER_INFO* orderInfo)
{
	xfContext* xfc = (xfContext*)context;
	WINPR_ASSERT(xfc);

	WLog_Print(xfc->log, WLOG_ERROR, "TODO: implement");
	return TRUE;
}

WINPR_ATTR_NODISCARD
static BOOL
xf_rail_monitored_desktop(WINPR_ATTR_UNUSED rdpContext* context,
                          WINPR_ATTR_UNUSED const WINDOW_ORDER_INFO* orderInfo,
                          WINPR_ATTR_UNUSED const MONITORED_DESKTOP_ORDER* monitoredDesktop)
{
	const UINT32 mask = WINDOW_ORDER_TYPE_DESKTOP | WINDOW_ORDER_FIELD_DESKTOP_HOOKED |
	                    WINDOW_ORDER_FIELD_DESKTOP_ARC_BEGAN |
	                    WINDOW_ORDER_FIELD_DESKTOP_ARC_COMPLETED |
	                    WINDOW_ORDER_FIELD_DESKTOP_ACTIVE_WND | WINDOW_ORDER_FIELD_DESKTOP_ZORDER;
	xfContext* xfc = (xfContext*)context;

	if (!context || !orderInfo || !monitoredDesktop)
		return FALSE;

	if ((orderInfo->fieldFlags & WINDOW_ORDER_TYPE_DESKTOP) == 0)
	{
		WLog_Print(xfc->log, WLOG_WARN, "WINDOW_ORDER_TYPE_DESKTOP flag missing!");
		return FALSE;
	}

	if ((orderInfo->fieldFlags & WINDOW_ORDER_FIELD_DESKTOP_ARC_BEGAN) &&
	    (orderInfo->fieldFlags & WINDOW_ORDER_FIELD_DESKTOP_HOOKED))
	{
		// discard all windows/notify icons
		WLog_Print(xfc->log, WLOG_WARN,
		           "TODO: implement WINDOW_ORDER_FIELD_DESKTOP_ARC_BEGAN && "
		           "WINDOW_ORDER_FIELD_DESKTOP_HOOKED");
	}
	else if (orderInfo->fieldFlags & WINDOW_ORDER_FIELD_DESKTOP_HOOKED)
	{
		WLog_Print(xfc->log, WLOG_WARN, "TODO: implement WINDOW_ORDER_FIELD_DESKTOP_HOOKED");
	}
	if (orderInfo->fieldFlags & WINDOW_ORDER_FIELD_DESKTOP_ARC_COMPLETED)
	{
		WLog_Print(xfc->log, WLOG_DEBUG,
		           "WINDOW_ORDER_FIELD_DESKTOP_ARC_COMPLETED -> switch to RAILS mode");
		if (!xf_rail_enable_remoteapp_mode(xfc))
			return FALSE;

		if (!xf_rail_select_workarea_events(xfc))
			return FALSE;

		const char* app =
		    freerdp_settings_get_string(context->settings, FreeRDP_RemoteApplicationProgram);
		if ((app != nullptr) && (strnlen(app, 1) > 0))
		{
			if (client_rail_server_start_cmd(xfc->rail) != CHANNEL_RC_OK)
				return FALSE;
		}
		if (xf_rail_send_workarea(xfc) != CHANNEL_RC_OK)
			return FALSE;
	}
	if (orderInfo->fieldFlags & WINDOW_ORDER_FIELD_DESKTOP_ACTIVE_WND)
	{
		xf_rail_set_active_window(xfc, monitoredDesktop->activeWindowId);
	}
	if (orderInfo->fieldFlags & WINDOW_ORDER_FIELD_DESKTOP_ZORDER)
	{
		WLog_Print(xfc->log, WLOG_WARN, "TODO: implement WINDOW_ORDER_FIELD_DESKTOP_ZORDER");
	}
	if (orderInfo->fieldFlags & ~mask)
	{
		WLog_Print(xfc->log, WLOG_WARN, "unknown flags 0x%08" PRIx32 "!", orderInfo->fieldFlags);
	}
	return TRUE;
}

WINPR_ATTR_NODISCARD
static BOOL xf_rail_non_monitored_desktop(rdpContext* context,
                                          WINPR_ATTR_UNUSED const WINDOW_ORDER_INFO* orderInfo)
{
	xfContext* xfc = (xfContext*)context;
	const UINT32 mask = WINDOW_ORDER_TYPE_DESKTOP | WINDOW_ORDER_FIELD_DESKTOP_NONE;

	if (!context || !orderInfo)
		return FALSE;

	if ((orderInfo->fieldFlags & WINDOW_ORDER_TYPE_DESKTOP) == 0)
	{
		WLog_Print(xfc->log, WLOG_WARN, "TODO: implement WINDOW_ORDER_TYPE_DESKTOP");
		return FALSE;
	}
	if (orderInfo->fieldFlags & WINDOW_ORDER_FIELD_DESKTOP_NONE)
	{
		WLog_Print(xfc->log, WLOG_WARN, "TODO: implement WINDOW_ORDER_FIELD_DESKTOP_NONE");
	}
	if (orderInfo->fieldFlags & ~mask)
	{
		WLog_Print(xfc->log, WLOG_WARN, "unknown flags 0x%08" PRIx32 "!", orderInfo->fieldFlags);
	}

	return xf_rail_disable_remoteapp_mode(xfc);
}

static void xf_rail_register_update_callbacks(rdpUpdate* update)
{
	WINPR_ASSERT(update);

	rdpWindowUpdate* window = update->window;
	WINPR_ASSERT(window);

	window->WindowCreate = xf_rail_window_common;
	window->WindowUpdate = xf_rail_window_common;
	window->WindowDelete = xf_rail_window_delete;
	window->WindowIcon = xf_rail_window_icon;
	window->WindowCachedIcon = xf_rail_window_cached_icon;
	window->NotifyIconCreate = xf_rail_notify_icon_create;
	window->NotifyIconUpdate = xf_rail_notify_icon_update;
	window->NotifyIconDelete = xf_rail_notify_icon_delete;
	window->MonitoredDesktop = xf_rail_monitored_desktop;
	window->NonMonitoredDesktop = xf_rail_non_monitored_desktop;
}

/* RemoteApp Virtual Channel Extension */

/**
 * Function description
 *
 * @return 0 on success, otherwise a Win32 error code
 */
WINPR_ATTR_NODISCARD
static UINT xf_rail_server_execute_result(RailClientContext* context,
                                          const RAIL_EXEC_RESULT_ORDER* execResult)
{
	WINPR_ASSERT(context);
	WINPR_ASSERT(execResult);

	xfContext* xfc = (xfContext*)context->custom;
	WINPR_ASSERT(xfc);

	if (execResult->execResult != RAIL_EXEC_S_OK)
	{
		WLog_Print(
		    xfc->log, WLOG_ERROR, "RAIL exec error: execResult=%s [0x%08" PRIx32 "] NtError=0x%X\n",
		    error_code2str(execResult->execResult), execResult->execResult, execResult->rawResult);
		if (!freerdp_settings_get_bool(xfc->common.context.settings,
		                               FreeRDP_RemoteApplicationExecFromPipe))
			freerdp_abort_connect_context(&xfc->common.context);
	}

	return CHANNEL_RC_OK;
}

/**
 * Function description
 *
 * @return 0 on success, otherwise a Win32 error code
 */
WINPR_ATTR_NODISCARD
static UINT xf_rail_server_system_param(WINPR_ATTR_UNUSED RailClientContext* context,
                                        WINPR_ATTR_UNUSED const RAIL_SYSPARAM_ORDER* sysparam)
{
	WINPR_ASSERT(context);

	xfContext* xfc = (xfContext*)context->custom;
	WINPR_ASSERT(xfc);

	// TODO: Actually apply param
	WLog_Print(xfc->log, WLOG_ERROR, "TODO: implement");
	return CHANNEL_RC_OK;
}

/**
 * Function description
 *
 * @return 0 on success, otherwise a Win32 error code
 */
WINPR_ATTR_NODISCARD
static UINT xf_rail_server_local_move_size(RailClientContext* context,
                                           const RAIL_LOCALMOVESIZE_ORDER* localMoveSize)
{
	int x = 0;
	int y = 0;
	int direction = 0;
	Window child_window = 0;
	WINPR_ASSERT(context);
	WINPR_ASSERT(localMoveSize);

	xfContext* xfc = (xfContext*)context->custom;
	xfAppWindow* appWindow = xf_rail_get_window(xfc, localMoveSize->windowId, FALSE, FALSE);

	if (!appWindow)
		return ERROR_INTERNAL_ERROR;

	WLog_Print(xfc->log, WLOG_TRACE, "%s [0x%08" PRIx32 "]",
	           movetype2str(localMoveSize->moveSizeType), localMoveSize->moveSizeType);
	switch (localMoveSize->moveSizeType)
	{
		case RAIL_WMSZ_LEFT:
			direction = NET_WM_MOVERESIZE_SIZE_LEFT;
			x = localMoveSize->posX;
			y = localMoveSize->posY;
			break;

		case RAIL_WMSZ_RIGHT:
			direction = NET_WM_MOVERESIZE_SIZE_RIGHT;
			x = localMoveSize->posX;
			y = localMoveSize->posY;
			break;

		case RAIL_WMSZ_TOP:
			direction = NET_WM_MOVERESIZE_SIZE_TOP;
			x = localMoveSize->posX;
			y = localMoveSize->posY;
			break;

		case RAIL_WMSZ_TOPLEFT:
			direction = NET_WM_MOVERESIZE_SIZE_TOPLEFT;
			x = localMoveSize->posX;
			y = localMoveSize->posY;
			break;

		case RAIL_WMSZ_TOPRIGHT:
			direction = NET_WM_MOVERESIZE_SIZE_TOPRIGHT;
			x = localMoveSize->posX;
			y = localMoveSize->posY;
			break;

		case RAIL_WMSZ_BOTTOM:
			direction = NET_WM_MOVERESIZE_SIZE_BOTTOM;
			x = localMoveSize->posX;
			y = localMoveSize->posY;
			break;

		case RAIL_WMSZ_BOTTOMLEFT:
			direction = NET_WM_MOVERESIZE_SIZE_BOTTOMLEFT;
			x = localMoveSize->posX;
			y = localMoveSize->posY;
			break;

		case RAIL_WMSZ_BOTTOMRIGHT:
			direction = NET_WM_MOVERESIZE_SIZE_BOTTOMRIGHT;
			x = localMoveSize->posX;
			y = localMoveSize->posY;
			break;

		case RAIL_WMSZ_MOVE:
			direction = NET_WM_MOVERESIZE_MOVE;
			XTranslateCoordinates(xfc->display, appWindow->handle, RootWindowOfScreen(xfc->screen),
			                      localMoveSize->posX, localMoveSize->posY, &x, &y, &child_window);
			break;

		case RAIL_WMSZ_KEYMOVE:
			direction = NET_WM_MOVERESIZE_MOVE_KEYBOARD;
			x = localMoveSize->posX;
			y = localMoveSize->posY;
			/* FIXME: local keyboard moves not working */
			break;

		case RAIL_WMSZ_KEYSIZE:
			direction = NET_WM_MOVERESIZE_SIZE_KEYBOARD;
			x = localMoveSize->posX;
			y = localMoveSize->posY;
			/* FIXME: local keyboard moves not working */
			break;
		default:
			break;
	}

	if (localMoveSize->isMoveSizeStart)
		xf_StartLocalMoveSize(xfc, appWindow, direction, x, y);
	else
		xf_EndLocalMoveSize(xfc, appWindow);

	xf_rail_return_window(appWindow, FALSE, FALSE);
	return CHANNEL_RC_OK;
}

/**
 * Function description
 *
 * @return 0 on success, otherwise a Win32 error code
 */
WINPR_ATTR_NODISCARD
static UINT xf_rail_server_min_max_info(RailClientContext* context,
                                        const RAIL_MINMAXINFO_ORDER* minMaxInfo)
{
	WINPR_ASSERT(context);
	WINPR_ASSERT(minMaxInfo);

	xfContext* xfc = (xfContext*)context->custom;
	xfAppWindow* appWindow = xf_rail_get_window(xfc, minMaxInfo->windowId, FALSE, FALSE);

	if (appWindow)
	{
		xf_SetWindowMinMaxInfo(xfc, appWindow, minMaxInfo->maxWidth, minMaxInfo->maxHeight,
		                       minMaxInfo->maxPosX, minMaxInfo->maxPosY, minMaxInfo->minTrackWidth,
		                       minMaxInfo->minTrackHeight, minMaxInfo->maxTrackWidth,
		                       minMaxInfo->maxTrackHeight);
	}
	xf_rail_return_window(appWindow, FALSE, FALSE);

	return CHANNEL_RC_OK;
}

/**
 * Function description
 *
 * @return 0 on success, otherwise a Win32 error code
 */
WINPR_ATTR_NODISCARD
static UINT
xf_rail_server_language_bar_info(WINPR_ATTR_UNUSED RailClientContext* context,
                                 WINPR_ATTR_UNUSED const RAIL_LANGBAR_INFO_ORDER* langBarInfo)
{
	WINPR_ASSERT(context);

	xfContext* xfc = (xfContext*)context->custom;
	WINPR_ASSERT(xfc);

	WLog_Print(xfc->log, WLOG_ERROR, "TODO: implement");
	return CHANNEL_RC_OK;
}

/**
 * Function description
 *
 * @return 0 on success, otherwise a Win32 error code
 */
WINPR_ATTR_NODISCARD
static UINT
xf_rail_server_get_appid_response(WINPR_ATTR_UNUSED RailClientContext* context,
                                  WINPR_ATTR_UNUSED const RAIL_GET_APPID_RESP_ORDER* getAppIdResp)
{
	WINPR_ASSERT(context);

	xfContext* xfc = (xfContext*)context->custom;
	WINPR_ASSERT(xfc);

	WLog_Print(xfc->log, WLOG_ERROR, "TODO: implement");
	return CHANNEL_RC_OK;
}

WINPR_ATTR_NODISCARD
static BOOL rail_window_key_equals(const void* key1, const void* key2)
{
	const UINT64* k1 = (const UINT64*)key1;
	const UINT64* k2 = (const UINT64*)key2;

	if (!k1 || !k2)
		return FALSE;

	return *k1 == *k2;
}

WINPR_ATTR_NODISCARD
static UINT32 rail_window_key_hash(const void* key)
{
	const UINT64* k1 = (const UINT64*)key;
	return (UINT32)*k1;
}

static void rail_window_free(void* value)
{
	xfAppWindow* appWindow = (xfAppWindow*)value;

	if (!appWindow)
		return;

	xf_DestroyWindow(appWindow->xfc, appWindow);
}

int xf_rail_init(xfContext* xfc, RailClientContext* rail)
{
	rdpContext* context = (rdpContext*)xfc;

	if (!xfc || !rail)
		return 0;

	xf_lock_x11(xfc);
	xfc->rail = rail;
	xf_rail_register_update_callbacks(context->update);
	rail->custom = (void*)xfc;
	rail->ServerExecuteResult = xf_rail_server_execute_result;
	rail->ServerSystemParam = xf_rail_server_system_param;
	rail->ServerLocalMoveSize = xf_rail_server_local_move_size;
	rail->ServerMinMaxInfo = xf_rail_server_min_max_info;
	rail->ServerLanguageBarInfo = xf_rail_server_language_bar_info;
	rail->ServerGetAppIdResponse = xf_rail_server_get_appid_response;
	xfc->railWindowContext = XUniqueContext();
	xfc->railWindows = HashTable_New(TRUE);

	if (!xfc->railWindows)
		goto fail;

	if (!HashTable_SetHashFunction(xfc->railWindows, rail_window_key_hash))
		goto fail;
	{
		wObject* obj = HashTable_KeyObject(xfc->railWindows);
		obj->fnObjectEquals = rail_window_key_equals;
	}
	{
		wObject* obj = HashTable_ValueObject(xfc->railWindows);
		obj->fnObjectFree = rail_window_free;
	}
	xfc->railIconCache = RailIconCache_New(xfc->log, xfc->common.context.settings);

	if (!xfc->railIconCache)
		goto fail;

	xf_unlock_x11(xfc);
	return 1;
fail:
	xf_unlock_x11(xfc);
	xf_rail_uninit(xfc, rail);
	return 0;
}

int xf_rail_uninit(xfContext* xfc, RailClientContext* rail)
{
	WINPR_UNUSED(rail);

	xf_lock_x11(xfc);
	if (xfc->rail)
	{
		xfc->rail->custom = nullptr;
		xfc->rail = nullptr;
	}

	if (xfc->railWindows)
	{
		HashTable_Free(xfc->railWindows);
		xfc->railWindows = nullptr;
	}
	xfc->railActiveWindowId = 0;
	xfc->railWantedWindowId = 0;
	xfc->railRequestOpen = FALSE;
	xfc->railStartEnd = 0;

	if (xfc->railIconCache)
	{
		RailIconCache_Free(xfc->railIconCache);
		xfc->railIconCache = nullptr;
	}
	xf_unlock_x11(xfc);

	return 1;
}

xfAppWindow* xf_rail_add_window(xfContext* xfc, UINT64 id, INT32 x, INT32 y, UINT32 width,
                                UINT32 height, UINT32 surfaceId)
{
	if (!xfc)
		return nullptr;

	xfAppWindow* appWindow = (xfAppWindow*)calloc(1, sizeof(xfAppWindow));

	if (!appWindow)
		return nullptr;

	appWindow->xfc = xfc;
	appWindow->windowId = id;
	appWindow->surfaceId = surfaceId;
	appWindow->x = x;
	appWindow->y = y;
	appWindow->width = WINPR_ASSERTING_INT_CAST(int, width);
	appWindow->height = WINPR_ASSERTING_INT_CAST(int, height);

	xf_AppWindowsLock(xfc, FALSE);
	if (!xf_AppWindowCreate(xfc, appWindow))
		goto fail;

	if (!HashTable_Insert(xfc->railWindows, &appWindow->windowId, (void*)appWindow))
		goto fail;
	return appWindow;
fail:
	rail_window_free(appWindow);
	xf_AppWindowsUnlock(xfc, FALSE);
	return nullptr;
}

BOOL xf_rail_del_window(xfContext* xfc, UINT64 id)
{
	if (!xfc)
		return FALSE;

	xf_AppWindowsLock(xfc, FALSE);
	BOOL res = FALSE;
	if (xfc->railWindows)
		res = HashTable_Remove(xfc->railWindows, &id);
	/* The server can use the id again for another window */
	if (xfc->railActiveWindowId == id)
		xfc->railActiveWindowId = 0;
	if (xfc->railWantedWindowId == id)
	{
		xfc->railWantedWindowId = 0;
		xfc->railRequestOpen = FALSE;
	}
	xf_AppWindowsUnlock(xfc, FALSE);
	return res;
}

void xf_rail_return_windowFrom(xfAppWindow* window, BOOL alreadyLocked, BOOL keepX11Lock,
                               const char* file, const char* fkt, size_t line)
{
	if (!window)
		return;

	if (alreadyLocked)
		return;

	xfAppWindowsUnlockFrom(window->xfc, keepX11Lock, file, fkt, line);
}
