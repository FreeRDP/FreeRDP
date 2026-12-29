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
#include <winpr/synch.h>

#include <freerdp/client/rail.h>
#include <freerdp/channels/channels.h>

#include "xf_window.h"
#include "xf_rail.h"
#include "xf_utils.h"
#include "xf_keyboard.h"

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
	return xf_rail_send_workarea(xfc) == CHANNEL_RC_OK;
}

BOOL xf_rail_send_activate(xfContext* xfc, Window xwindow, BOOL enabled)
{
	RAIL_ACTIVATE_ORDER activate = WINPR_C_ARRAY_INIT;
	xfAppWindow* appWindow = xf_AppWindowFromX11Window(xfc, xwindow, FALSE);

	if (!appWindow)
	{
		WLog_Print(xfc->log, WLOG_DEBUG, "xf_rail_send_activate: ignoring unknown window 0x%08lx",
		           xwindow);
		return TRUE;
	}

	/* A deliberate application click may raise its X11 window without
	 * changing the Windows stacking order. Do not activate menus, tooltips,
	 * disabled owners or windows that explicitly reject activation. */
	if (enabled && (!appWindow->is_mapped || appWindow->is_transient ||
	                (appWindow->rail_state == WINDOW_SHOW_MINIMIZED) ||
	                (appWindow->dwExStyle & WS_EX_NOACTIVATE) ||
	                (appWindow->dwStyle & (WS_DISABLED | WS_MINIMIZE)) ||
	                (xfc->xfRail->activeWindowId == appWindow->windowId)))
	{
		xf_rail_return_window(appWindow, FALSE, FALSE);
		return TRUE;
	}

	WINPR_ASSERT(appWindow->windowId <= UINT32_MAX);
	activate.windowId = (UINT32)appWindow->windowId;
	xf_rail_return_window(appWindow, FALSE, FALSE);

	activate.enabled = enabled;
	if (!xfc->rail || !xfc->rail->ClientActivate)
		return FALSE;
	const UINT rc = xfc->rail->ClientActivate(xfc->rail, &activate);
	if (rc != CHANNEL_RC_OK)
		return FALSE;
	/* The X11 input path runs on the RDP main thread. Drain the channel
	 * write queue before fast-path input can overtake this activation. */
	return freerdp_channels_process_pending_messages(xfc->common.context.instance) == 1;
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

static BOOL xf_rail_apply_configure_geometry(xfContext* xfc, xfAppWindow* appWindow, int x, int y,
                                             int width, int height)
{
	BOOL pending = FALSE;
	if (appWindow->windowGeometryPending)
	{
		const xfWindowGeometry* target = &appWindow->requestedGeometry;
		const BOOL matches = (target->x == x) && (target->y == y) && (target->width == width) &&
		                     (target->height == height);
		/* A WM may publish intermediate bounds before processing the target.
		 * Observe them, but do not report a clamp until the response settles.
		 * Otherwise an older restore size can undo a just-completed tile. */
		pending = !matches &&
		          (winpr_GetTickCount64NS() - appWindow->lastGeometryRequest < 500ULL * 1000000ULL);
		if (!matches && !pending)
			appWindow->serverConfigure = FALSE;
	}
	else if ((appWindow->x != x) || (appWindow->y != y) || (appWindow->width != width) ||
	         (appWindow->height != height))
		appWindow->serverConfigure = FALSE;
	/* A retry after a failed backing allocation reads the same size again. */
	const BOOL sizeChanged = (appWindow->width != width) || (appWindow->height != height);
	appWindow->windowGeometryPending = pending;
	appWindow->configureGeometryPending = pending;
	appWindow->x = x;
	appWindow->y = y;
	appWindow->width = width;
	appWindow->height = height;
	/* The window is where the server has it, a restore was not refused. */
	if ((x == appWindow->windowOffsetX) && (y == appWindow->windowOffsetY) &&
	    (width == (INT64)appWindow->windowWidth) && (height == (INT64)appWindow->windowHeight))
		appWindow->restoreAttempts = 0;
	appWindow->observedGeometryGeneration++;
	/* Only a button release can get lost, see xf_rail_report_resting_size(). */
	if (sizeChanged && (appWindow->local_move.state == LMS_ACTIVE) &&
	    !appWindow->local_move.completionPending &&
	    (appWindow->local_move.direction != NET_WM_MOVERESIZE_MOVE) &&
	    (appWindow->local_move.direction != NET_WM_MOVERESIZE_MOVE_KEYBOARD) &&
	    (appWindow->local_move.direction != NET_WM_MOVERESIZE_SIZE_KEYBOARD))
	{
		appWindow->local_move.sizeReportPending = TRUE;
		appWindow->local_move.sizeReportDeadline = winpr_GetTickCount64NS() + 500ULL * 1000000ULL;
		xf_rail_schedule_geometry(xfc, appWindow, 500);
	}
	const BOOL rc = xf_AppWindowResize(xfc, appWindow);
	if (!rc)
		appWindow->configureGeometryPending = TRUE;
	if (appWindow->configureGeometryPending)
		xf_rail_schedule_geometry(xfc, appWindow, MAX(50, appWindow->backingRetryDelay));
	xf_UpdateWindowVisibilityRects(xfc, appWindow);
	xf_UpdateWindowInputRegion(xfc, appWindow);
	return rc;
}

BOOL xf_rail_update_configure_geometry(xfContext* xfc, xfAppWindow* appWindow,
                                       const XConfigureEvent* event)
{
	WINPR_ASSERT(xfc);
	WINPR_ASSERT(appWindow);
	WINPR_ASSERT(event);

	if ((event->width <= 0) || (event->height <= 0))
		return FALSE;
	/* Do not treat an older queued configure as the answer to a newer
	 * asynchronous geometry request. Xlib expands server sequence numbers. */
	if (appWindow->windowGeometryPending && event->serial &&
	    ((long)(event->serial - appWindow->geometryRequestSerial) < 0))
		return FALSE;

	int x = event->x;
	int y = event->y;
	if (!event->send_event)
	{
		Window root = None;
		Window parent = None;
		Window* children = nullptr;
		unsigned int count = 0;
		const Status status =
		    XQueryTree(xfc->display, appWindow->handle, &root, &parent, &children, &count);
		if (children)
			XFree(children);
		if (!status)
			return FALSE;

		if (parent != root)
		{
			/* ICCCM permits real-only resize notifications. Coalesce the batch
			 * so a following synthetic snapshot wins; otherwise query BOTH the
			 * current root position and size, never a new position + old event size. */
			appWindow->configureGeometryPending = TRUE;
			xf_rail_schedule_geometry(xfc, appWindow, 0);
			xf_UpdateWindowInputRegion(xfc, appWindow);
			WLog_Print(xfc->log, WLOG_DEBUG,
			           "[rail-geometry] defer child configure windowId=0x%08" PRIx64
			           " event=%d,%d %dx%d until end of X11 event batch",
			           appWindow->windowId, event->x, event->y, event->width, event->height);
			return FALSE;
		}
		/* Without reparenting, the event coordinates are already root-space. */
	}
	/* ICCCM 4.1.5: synthetic coordinates are already in root space. Querying
	 * the current X window instead mixes a newer position with this event's
	 * older size and can reflect a transient reparenting position over RAIL. */
	WLog_Print(xfc->log, WLOG_DEBUG,
	           "[rail-geometry] configure windowId=0x%08" PRIx64
	           " synthetic=%d event=%d,%d %dx%d root=%d,%d server=%" PRId32 ",%" PRId32 " %" PRIu32
	           "x%" PRIu32,
	           appWindow->windowId, event->send_event, event->x, event->y, event->width,
	           event->height, x, y, appWindow->windowOffsetX, appWindow->windowOffsetY,
	           appWindow->windowWidth, appWindow->windowHeight);
	return xf_rail_apply_configure_geometry(xfc, appWindow, x, y, event->width, event->height);
}

BOOL xf_rail_sync_configure_geometry(xfContext* xfc, xfAppWindow* appWindow)
{
	WINPR_ASSERT(xfc);
	WINPR_ASSERT(appWindow);
	if (!appWindow->configureGeometryPending)
		return TRUE;
	/* Validate two current snapshots without grabbing the X server. A WM may
	 * update its frame and child separately; retry a changing snapshot, with
	 * later ConfigureNotify/DestroyNotify events handling a continuing change. */
	for (size_t attempt = 0; attempt < 2; attempt++)
	{
		XWindowAttributes before = WINPR_C_ARRAY_INIT;
		XWindowAttributes after = WINPR_C_ARRAY_INIT;
		Window child = None;
		int x = 0;
		int y = 0;
		int checkedX = 0;
		int checkedY = 0;
		if (!XGetWindowAttributes(xfc->display, appWindow->handle, &before) ||
		    !XTranslateCoordinates(xfc->display, appWindow->handle, before.root, 0, 0, &x, &y,
		                           &child) ||
		    !XGetWindowAttributes(xfc->display, appWindow->handle, &after) ||
		    !XTranslateCoordinates(xfc->display, appWindow->handle, after.root, 0, 0, &checkedX,
		                           &checkedY, &child))
			return FALSE;
		if ((before.root != after.root) || (before.x != after.x) || (before.y != after.y) ||
		    (before.width != after.width) || (before.height != after.height) ||
		    (before.border_width != after.border_width) || (x != checkedX) || (y != checkedY))
			continue;
		if ((after.width <= 0) || (after.height <= 0))
			return FALSE;
		WLog_Print(xfc->log, WLOG_DEBUG,
		           "[rail-geometry] queried configure windowId=0x%08" PRIx64 " root=%d,%d %dx%d",
		           appWindow->windowId, x, y, after.width, after.height);
		/* An unchanged query immediately after XMoveResizeWindow does not
		 * acknowledge a request redirected to a different WM client. Allow
		 * that client to answer before treating a no-op/rejection as final. */
		if (appWindow->windowGeometryPending && (x == appWindow->x) && (y == appWindow->y) &&
		    (after.width == appWindow->width) && (after.height == appWindow->height) &&
		    (winpr_GetTickCount64NS() - appWindow->lastGeometryRequest < 500ULL * 1000000ULL))
			return FALSE;
		return xf_rail_apply_configure_geometry(xfc, appWindow, x, y, after.width, after.height);
	}
	return FALSE;
}

DWORD xf_rail_geometry_timeout(xfContext* xfc, DWORD timeout)
{
	xf_lock_x11(xfc);
	if (!xfc->xfRail)
	{
		xf_unlock_x11(xfc);
		return timeout;
	}
	/* Reset and snapshot under the scheduling lock. Work queued after this
	 * snapshot leaves the event signalled, even before the loop starts waiting.
	 * Geometry runs on the client thread, not under a core timer callback lock. */
	if (!ResetEvent(xfc->xfRail->geometryEvent))
	{
		WLog_Print(xfc->log, WLOG_ERROR, "Failed to reset pending window geometry event");
		if (xfc->common.context.rdp)
			(void)freerdp_abort_connect_context(&xfc->common.context);
	}
	UINT64 earliest = UINT64_MAX;
	for (xfAppWindow* w = xfc->xfRail->geometryPending; w; w = w->geometryNext)
		earliest = MIN(earliest, w->geometryDeadline);
	/* The loop flushes geometry only in RemoteApp mode. Work queued before the
	 * server left it waits for its return; a due deadline must not spin the loop. */
	if (xfc->remote_app && xfc->xfRail->geometryPending)
	{
		const UINT64 now = winpr_GetTickCount64NS();
		const UINT64 remaining = earliest > now ? earliest - now : 0;
		/* Round up without overflowing or turning a long finite wait into INFINITE. */
		const UINT64 milliseconds = remaining / 1000000ULL + (remaining % 1000000ULL != 0);
		timeout = MIN(timeout, (DWORD)MIN(milliseconds, INFINITE - 1ULL));
	}
	xf_unlock_x11(xfc);
	return timeout;
}

HANDLE xf_rail_geometry_event(xfContext* xfc)
{
	/* Keep the event in the wait set even while idle. A channel
	 * thread can enqueue work after the client has constructed that set. */
	xf_lock_x11(xfc);
	HANDLE event = xfc->xfRail ? xfc->xfRail->geometryEvent : nullptr;
	xf_unlock_x11(xfc);
	return event;
}

void xf_rail_begin_state_transition(xfContext* xfc, xfAppWindow* appWindow)
{
	/* The server confirms a state change of the WM with a show order. */
	if (!appWindow->stateGeometryPending)
		appWindow->stateGeometryLocal = FALSE;
	appWindow->stateGeometryPending = TRUE;
	appWindow->stateGeometryDeadline = winpr_GetTickCount64NS() + 500ULL * 1000000ULL;
	xf_rail_schedule_geometry(xfc, appWindow, 500);
}

void xf_rail_begin_local_state_transition(xfContext* xfc, xfAppWindow* appWindow)
{
	/* The bounds of the WM are reported when the server has confirmed the state. Without
	 * an answer the window returns to the bounds of the server, so give it more time
	 * than a server-driven change. The deadline only ends the wait, it does not make
	 * the margins of the previous state valid. */
	xf_rail_begin_state_transition(xfc, appWindow);
	appWindow->stateGeometryLocal = TRUE;
	appWindow->stateGeometryDeadline = winpr_GetTickCount64NS() + 2000ULL * 1000000ULL;
}

static xfResizeMargins* xf_rail_state_margins(xfAppWindow* appWindow, UINT32 showState)
{
	switch (showState)
	{
		case WINDOW_SHOW:
			return &appWindow->stateMargins[0];
		case WINDOW_SHOW_MINIMIZED:
			return &appWindow->stateMargins[1];
		case WINDOW_SHOW_MAXIMIZED:
			return &appWindow->stateMargins[2];
		default:
			return nullptr;
	}
}

/* A window can have other margins when it is maximized or minimized. The server sends only the
 * values which differ from the last ones it sent, and the protocol does not link them to a show
 * state. So a missing value is either unchanged or still to come. It is taken as unchanged only
 * if the window had the last sent value in this state before. Otherwise the margins are unknown
 * until the server sends them, new bounds or a timeout do not make them valid. */
static void xf_rail_set_margin_state(xfAppWindow* appWindow, UINT32 showState)
{
	/* A hidden window keeps its margins. */
	if ((showState == WINDOW_HIDE) || (showState == appWindow->marginState))
		return;
	appWindow->marginState = showState;
	const xfResizeMargins* margins = xf_rail_state_margins(appWindow, showState);
	appWindow->resizeMarginXKnown = margins && margins->xKnown &&
	                                (margins->left == appWindow->resizeMarginLeft) &&
	                                (margins->right == appWindow->resizeMarginRight);
	appWindow->resizeMarginYKnown = margins && margins->yKnown &&
	                                (margins->top == appWindow->resizeMarginTop) &&
	                                (margins->bottom == appWindow->resizeMarginBottom);
}

/* The show state an order names besides its margins, or WINDOW_HIDE. Margins which come alone can
 * already be the ones of the next state. They are the last ones the server sent and valid as
 * such, but no evidence for a later omission. The style tells the state of a window which was
 * not shown yet, otherwise both have to agree. */
WINPR_ATTR_NODISCARD
static UINT32 xf_rail_named_state(const xfAppWindow* appWindow, UINT32 fieldFlags,
                                  const WINDOW_STATE_ORDER* windowState)
{
	UINT32 state = WINDOW_HIDE;
	if (fieldFlags & WINDOW_ORDER_FIELD_STYLE)
	{
		if (windowState->style & WS_MINIMIZE)
			state = WINDOW_SHOW_MINIMIZED;
		else if (windowState->style & WS_MAXIMIZE)
			state = WINDOW_SHOW_MAXIMIZED;
		else
			state = WINDOW_SHOW;
	}
	else if (fieldFlags & WINDOW_ORDER_FIELD_SHOW)
		state = windowState->showState;
	if ((appWindow->marginState != WINDOW_HIDE) && (appWindow->marginState != state))
		return WINDOW_HIDE;
	return state;
}

static void xf_rail_update_margins(xfAppWindow* appWindow, UINT32 fieldFlags,
                                   const WINDOW_STATE_ORDER* windowState)
{
	xfResizeMargins* margins =
	    xf_rail_state_margins(appWindow, xf_rail_named_state(appWindow, fieldFlags, windowState));
	if (fieldFlags & WINDOW_ORDER_FIELD_RESIZE_MARGIN_X)
	{
		appWindow->resizeMarginLeft = windowState->resizeMarginLeft;
		appWindow->resizeMarginRight = windowState->resizeMarginRight;
		appWindow->resizeMarginXKnown = TRUE;
		if (margins)
		{
			margins->left = windowState->resizeMarginLeft;
			margins->right = windowState->resizeMarginRight;
			margins->xKnown = TRUE;
		}
	}
	if (fieldFlags & WINDOW_ORDER_FIELD_RESIZE_MARGIN_Y)
	{
		appWindow->resizeMarginTop = windowState->resizeMarginTop;
		appWindow->resizeMarginBottom = windowState->resizeMarginBottom;
		appWindow->resizeMarginYKnown = TRUE;
		if (margins)
		{
			margins->top = windowState->resizeMarginTop;
			margins->bottom = windowState->resizeMarginBottom;
			margins->yKnown = TRUE;
		}
	}
}

void xf_rail_schedule_geometry(xfContext* xfc, xfAppWindow* appWindow, UINT32 delayMs)
{
	xf_lock_x11(xfc);
	if (!xfc->xfRail)
	{
		xf_unlock_x11(xfc);
		return;
	}
	const UINT64 deadline = winpr_GetTickCount64NS() + (UINT64)delayMs * 1000000ULL;
	const BOOL changed = !appWindow->geometryQueued || deadline < appWindow->geometryDeadline;
	if (!appWindow->geometryQueued)
	{
		appWindow->geometryDeadline = deadline;
		appWindow->geometryGeneration = ++xfc->xfRail->geometryGeneration;
		appWindow->geometryNext = xfc->xfRail->geometryPending;
		xfc->xfRail->geometryPending = appWindow;
		appWindow->geometryQueued = TRUE;
	}
	else
		appWindow->geometryDeadline = MIN(appWindow->geometryDeadline, deadline);
	if (changed && !SetEvent(xfc->xfRail->geometryEvent))
	{
		WLog_Print(xfc->log, WLOG_ERROR, "Failed to signal pending window geometry");
		if (xfc->common.context.rdp)
			(void)freerdp_abort_connect_context(&xfc->common.context);
	}
	xf_unlock_x11(xfc);
}

void xf_rail_cancel_geometry(xfContext* xfc, xfAppWindow* appWindow)
{
	xf_lock_x11(xfc);
	if (!xfc->xfRail)
	{
		xf_unlock_x11(xfc);
		return;
	}
	for (xfAppWindow** p = &xfc->xfRail->geometryPending; *p; p = &(*p)->geometryNext)
	{
		if (*p != appWindow)
			continue;
		*p = appWindow->geometryNext;
		break;
	}
	appWindow->geometryQueued = FALSE;
	appWindow->geometryNext = nullptr;
	appWindow->geometryDeadline = 0;
	xf_unlock_x11(xfc);
}

WINPR_ATTR_NODISCARD
static BOOL xf_rail_retire_local_move(xfContext* xfc, xfAppWindow* appWindow)
{
	WINPR_ASSERT(xfc);
	WINPR_ASSERT(appWindow);
	BOOL rc = TRUE;
	const BOOL active = (appWindow->local_move.state == LMS_STARTING) ||
	                    (appWindow->local_move.state == LMS_ACTIVE);
	const BOOL pointer = (appWindow->local_move.direction != NET_WM_MOVERESIZE_MOVE_KEYBOARD) &&
	                     (appWindow->local_move.direction != NET_WM_MOVERESIZE_SIZE_KEYBOARD);
	/* The server finishes a mouse move only after a button release. Without
	 * one it can remain in its modal loop after the window disappeared.
	 * A terminating gesture already forwarded its release. */
	if (active && pointer)
	{
		int x = appWindow->local_move.release_x;
		int y = appWindow->local_move.release_y;
		BOOL held = FALSE;
		if (!appWindow->local_move.completionPending)
		{
			/* The window may already be destroyed. Query relative to the root. */
			Window root = None;
			Window child = None;
			int rootX = 0;
			int rootY = 0;
			int childX = 0;
			int childY = 0;
			unsigned int mask = 0;
			x = appWindow->local_move.root_x;
			y = appWindow->local_move.root_y;
			held = TRUE;
			if (XQueryPointer(xfc->display, RootWindowOfScreen(xfc->screen), &root, &child, &rootX,
			                  &rootY, &childX, &childY, &mask))
			{
				x = rootX;
				y = rootY;
				held = (mask & Button1Mask) != 0;
			}
		}
		WLog_Print(xfc->log, WLOG_DEBUG,
		           "[rail-geometry] retire pointer move windowId=0x%08" PRIx64
		           " release=%d,%d held=%d",
		           appWindow->windowId, x, y, held);
		rc = freerdp_client_send_button_event(&xfc->common, FALSE, PTR_FLAGS_BUTTON1, x, y);
		if (rc && xfc->xfRail)
			xfc->xfRail->retiredPointerHeld = held;
	}
	appWindow->local_move.state = LMS_NOT_ACTIVE;
	appWindow->local_move.completionPending = FALSE;
	appWindow->localMoveGeometryTime = 0;
	if (xfc->xfRail && (xfc->xfRail->localMoveWindowId == appWindow->windowId))
		xfc->xfRail->localMoveWindowId = 0;
	return rc;
}

void xf_rail_window_withdrawn(xfContext* xfc, xfAppWindow* appWindow, BOOL unmapped)
{
	WINPR_ASSERT(xfc);
	WINPR_ASSERT(appWindow);
	const BOOL retired = xf_rail_retire_local_move(xfc, appWindow);
	appWindow->configureGeometryPending = FALSE;
	appWindow->windowGeometryPending = FALSE;
	appWindow->serverConfigure = FALSE;
	appWindow->serverMoveActive = FALSE;
	appWindow->visibilityShapeDeferred = FALSE;
	if (unmapped)
		xf_UpdateWindowVisibilityRects(xfc, appWindow);
	if (!retired)
	{
		WLog_Print(xfc->log, WLOG_ERROR, "Failed to retire hidden window move");
		if (xfc->common.context.rdp)
			(void)freerdp_abort_connect_context(&xfc->common.context);
	}
}

void xf_rail_local_move_configured(xfAppWindow* appWindow)
{
	WINPR_ASSERT(appWindow);
	/* The WM has taken over the gesture; later events keep it up to date. */
	if (appWindow->local_move.state == LMS_STARTING)
		appWindow->local_move.state = LMS_ACTIVE;
}

BOOL xf_rail_local_move_key(xfContext* xfc, xfAppWindow* appWindow, KeySym key)
{
	WINPR_ASSERT(xfc);
	WINPR_ASSERT(appWindow);
	if ((appWindow->local_move.direction != NET_WM_MOVERESIZE_MOVE_KEYBOARD) &&
	    (appWindow->local_move.direction != NET_WM_MOVERESIZE_SIZE_KEYBOARD))
	{
		/* Keys pressed during a pointer gesture belong to the WM, but modifier
		 * state must stay balanced on the server. */
		return !IsModifierKey(key);
	}
	if ((key == XK_Return) || (key == XK_KP_Enter))
	{
		if (!xf_rail_end_local_move(xfc, appWindow))
		{
			/* Consume a failed completion and terminate through the connection
			 * path, like a failed pointer completion. */
			appWindow->local_move.completionPending = FALSE;
			appWindow->local_move.state = LMS_TERMINATING;
			appWindow->localMoveGeometryTime = 0;
			xf_rail_cancel_geometry(xfc, appWindow);
			WLog_Print(xfc->log, WLOG_ERROR, "Failed to complete keyboard window move");
			if (xfc->common.context.rdp)
				(void)freerdp_abort_connect_context(&xfc->common.context);
			return TRUE;
		}
	}
	else if (key == XK_Escape)
	{
		appWindow->local_move.completionPending = FALSE;
		appWindow->local_move.state = LMS_TERMINATING;
	}
	/* Arrow keys and Escape/Enter must reach the server. */
	return FALSE;
}

WINPR_ATTR_NODISCARD
static BOOL xf_rail_report_resting_size(xfContext* xfc, xfAppWindow* appWindow);

/* The server did not answer a maximize or restore of the WM, for example because a modal dialog
 * disables the window. A WM ignores new bounds for a maximized window, so also take back the
 * state, in the same way as for a show order. Otherwise input would miss its target. A late
 * answer is applied like any other change of the server. */
WINPR_ATTR_NODISCARD
static BOOL xf_rail_return_to_server_state(xfContext* xfc, xfAppWindow* appWindow)
{
	WLog_Print(xfc->log, WLOG_DEBUG,
	           "[rail-geometry] no answer to state=%" PRIu8 " windowId=0x%08" PRIx64
	           ", return to server-state=%" PRIu32,
	           appWindow->rail_state, appWindow->windowId, appWindow->showState);
	xf_rail_begin_state_transition(xfc, appWindow);
	const BOOL redraw =
	    xf_ShowWindow(xfc, appWindow, WINPR_ASSERTING_INT_CAST(UINT8, appWindow->showState));
	return xf_rail_reconcile_window(xfc, appWindow) || redraw;
}

void xf_rail_flush_configure_geometry(xfContext* xfc)
{
	WINPR_ASSERT(xfc);
	xf_lock_x11(xfc);
	if (!xfc->xfRail || !xfc->xfRail->windows)
	{
		xf_unlock_x11(xfc);
		return;
	}
	const UINT64 now = winpr_GetTickCount64NS();
	size_t count = 0;
	for (xfAppWindow* w = xfc->xfRail->geometryPending; w; w = w->geometryNext)
		count += w->geometryDeadline <= now;
	if (!count)
	{
		xf_unlock_x11(xfc);
		return;
	}
	struct geometry_work
	{
		UINT64 id;
		UINT64 generation;
	};
	struct geometry_work* windows = calloc(count, sizeof(*windows));
	if (!windows)
	{
		WLog_Print(xfc->log, WLOG_ERROR, "Failed to allocate pending geometry work");
		if (xfc->common.context.rdp)
			(void)freerdp_abort_connect_context(&xfc->common.context);
		xf_unlock_x11(xfc);
		return;
	}
	size_t collected = 0;
	for (xfAppWindow** p = &xfc->xfRail->geometryPending; *p;)
	{
		xfAppWindow* w = *p;
		if (w->geometryDeadline > now)
		{
			p = &w->geometryNext;
			continue;
		}
		windows[collected++] =
		    (struct geometry_work){ .id = w->windowId, .generation = w->geometryGeneration };
		*p = w->geometryNext;
		w->geometryQueued = FALSE;
		w->geometryNext = nullptr;
		w->geometryDeadline = 0;
	}
	xf_unlock_x11(xfc);
	for (size_t index = 0; index < count; index++)
	{
		BOOL redraw = FALSE;
		xfAppWindow* window = xf_rail_get_window(xfc, windows[index].id, FALSE, FALSE);
		if (!window)
			continue;
		if (window->geometryGeneration != windows[index].generation)
		{
			xf_rail_return_window(window, FALSE, FALSE);
			continue;
		}
		if (!window->is_mapped)
		{
			window->configureGeometryPending = FALSE;
			if (!xf_rail_retire_local_move(xfc, window))
			{
				WLog_Print(xfc->log, WLOG_ERROR, "Failed to retire hidden window move");
				if (xfc->common.context.rdp)
					(void)freerdp_abort_connect_context(&xfc->common.context);
			}
		}
		else if (window->stateGeometryPending && now >= window->stateGeometryDeadline &&
		         !(window->dwStyle & WS_MINIMIZE) && window->rail_state != WINDOW_SHOW_MINIMIZED)
		{
			/* A remap/no-op restore need not produce Window Information.
			 * Only a stable complete snapshot can retire its bounded guard.
			 * A recorded snapshot qualifies even if its backing replacement
			 * failed; that retry follows the allocation backoff instead. */
			const UINT64 observed = window->observedGeometryGeneration;
			window->configureGeometryPending = TRUE;
			if (xf_rail_sync_configure_geometry(xfc, window) ||
			    (observed != window->observedGeometryGeneration))
			{
				const BOOL unanswered =
				    window->stateGeometryLocal && (window->rail_state != window->showState);
				window->stateGeometryPending = FALSE;
				window->rail_ignore_configure = FALSE;
				if (unanswered)
					redraw = xf_rail_return_to_server_state(xfc, window);
				else
					(void)xf_rail_adjust_position(xfc, window, &redraw);
			}
		}
		else if (window->local_move.completionPending)
		{
			/* Retry a received release once at this batch boundary. A changing
			 * WM snapshot must not require another click to finish the gesture. */
			if (!xf_rail_end_local_move(xfc, window))
			{
				/* A deferred input/channel failure has the same terminal meaning
				 * as a failure returned by the direct event path. Never replay an
				 * already received physical release indefinitely. */
				window->local_move.completionPending = FALSE;
				window->local_move.state = LMS_TERMINATING;
				WLog_Print(xfc->log, WLOG_ERROR, "Failed to complete local window move");
				if (xfc->common.context.rdp)
					(void)freerdp_abort_connect_context(&xfc->common.context);
			}
		}
		else
		{
			/* A failed backing replacement still records the observed geometry.
			 * Its bounded retries must not keep the completion guard alive. */
			const UINT64 observed = window->observedGeometryGeneration;
			const BOOL geometry = !window->configureGeometryPending ||
			                      xf_rail_sync_configure_geometry(xfc, window) ||
			                      (observed != window->observedGeometryGeneration);
			if (geometry && (window->localMoveGeometryTime || window->decorations ||
			                 (xfc->focused && !window->rail_ignore_configure)))
				(void)xf_rail_adjust_position(xfc, window, &redraw);
			if (geometry && !xf_rail_report_resting_size(xfc, window))
			{
				WLog_Print(xfc->log, WLOG_ERROR, "Failed to report the size of a local resize");
				if (xfc->common.context.rdp)
					(void)freerdp_abort_connect_context(&xfc->common.context);
			}
		}
		redraw |= window->surfaceStale && window->is_mapped;
		if (window->is_mapped &&
		    (window->configureGeometryPending || window->local_move.completionPending ||
		     window->localMoveGeometryTime || window->stateGeometryPending))
		{
			const UINT32 delay = window->local_move.completionPending ||
			                             window->localMoveGeometryTime ||
			                             window->stateGeometryPending
			                         ? 50
			                         : MAX(50, window->backingRetryDelay);
			xf_rail_schedule_geometry(xfc, window, delay);
		}
		else if (window->is_mapped && window->local_move.sizeReportPending)
		{
			const UINT64 deadline = window->local_move.sizeReportDeadline;
			const UINT64 wait = deadline > now ? (deadline - now) / 1000000ULL + 1 : 0;
			xf_rail_schedule_geometry(xfc, window, WINPR_ASSERTING_INT_CAST(UINT32, wait));
		}
		const UINT32 surfaceId = window->surfaceId;
		xf_rail_return_window(window, FALSE, FALSE);
		if (redraw)
			xf_AppWindowRepaintFromSurface(xfc, windows[index].id, surfaceId, FALSE, FALSE);
	}
	free(windows);
}

BOOL xf_rail_has_resize_margins(const xfAppWindow* appWindow)
{
	WINPR_ASSERT(appWindow);
	return appWindow->resizeMarginXKnown && appWindow->resizeMarginYKnown;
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

static BOOL xf_rail_can_use_window_move(const xfAppWindow* appWindow)
{
	/* Use margins only when the local state matches the last reported server state.
	 * A maximize/restore round trip can restore that match without a show reply.
	 * Both requests precede WINDOWMOVE on the channel, but transmission order does
	 * not acknowledge completion of the server's state changes. Later server bounds
	 * still take precedence. */
	if (!xf_rail_has_resize_margins(appWindow) || (appWindow->rail_state != appWindow->showState))
		return FALSE;
	/* A fixed framed window can advertise zero hit-test resize margins
	 * without exposing its transparent frame extents. Sending its visible
	 * size as an outer rectangle can then shrink it on every WM move.
	 * Retain server-driven movement rather than infer those frame extents. */
	return xf_rail_window_can_resize(appWindow) || !appWindow->hasServerFrame ||
	       appWindow->resizeMarginLeft || appWindow->resizeMarginRight ||
	       appWindow->resizeMarginTop || appWindow->resizeMarginBottom;
}

BOOL xf_rail_reconcile_window(xfContext* xfc, xfAppWindow* appWindow)
{
	WINPR_ASSERT(xfc);
	WINPR_ASSERT(appWindow);
	if ((appWindow->windowWidth == 0) || (appWindow->windowHeight == 0))
		return FALSE;
	appWindow->serverGeometryPending = FALSE;
	if ((appWindow->x == appWindow->windowOffsetX) && (appWindow->y == appWindow->windowOffsetY) &&
	    (appWindow->width == (INT64)appWindow->windowWidth) &&
	    (appWindow->height == (INT64)appWindow->windowHeight))
		return FALSE;
	return xf_MoveWindow(xfc, appWindow, appWindow->windowOffsetX, appWindow->windowOffsetY,
	                     WINPR_ASSERTING_INT_CAST(int, appWindow->windowWidth),
	                     WINPR_ASSERTING_INT_CAST(int, appWindow->windowHeight));
}

static BOOL xf_rail_send_window_move(xfContext* xfc, xfAppWindow* appWindow, UINT* channelStatus)
{
	if (channelStatus)
		*channelStatus = CHANNEL_RC_OK;
	if (!xf_rail_can_use_window_move(appWindow))
	{
		/* A visible rectangle is not necessarily an outer rectangle, even
		 * for a fixed-size dialog. Never silently turn a move into a resize.
		 * Native mouse moves need only a final button release. Other native
		 * operations remain server-driven until their margins are known. */
		if (!appWindow->unknownMarginWarning)
		{
			WLog_Print(xfc->log, WLOG_WARN,
			           "[rail-geometry] refusing WINDOWMOVE with unusable resize margins"
			           " windowId=0x%08" PRIx64 " known-x=%d known-y=%d framed=%d resizable=%d"
			           " state=%" PRIu8 " server-state=%" PRIu32,
			           appWindow->windowId, appWindow->resizeMarginXKnown,
			           appWindow->resizeMarginYKnown, appWindow->hasServerFrame,
			           xf_rail_window_can_resize(appWindow), appWindow->rail_state,
			           appWindow->showState);
			appWindow->unknownMarginWarning = TRUE;
		}
		return FALSE;
	}
	/* RAIL uses signed 16-bit rectangle coordinates. Validate before casting:
	 * wrapping a drifting X11 coordinate creates another remote move. */
	const INT64 left = (INT64)appWindow->x - appWindow->resizeMarginLeft;
	const INT64 top = (INT64)appWindow->y - appWindow->resizeMarginTop;
	const INT64 right = (INT64)appWindow->x + appWindow->width + appWindow->resizeMarginRight;
	const INT64 bottom = (INT64)appWindow->y + appWindow->height + appWindow->resizeMarginBottom;
	if ((left < INT16_MIN) || (left > INT16_MAX) || (top < INT16_MIN) || (top > INT16_MAX) ||
	    (right < INT16_MIN) || (right > INT16_MAX) || (bottom < INT16_MIN) ||
	    (bottom > INT16_MAX) || (right <= left) || (bottom <= top))
	{
		WLog_Print(xfc->log, WLOG_WARN,
		           "[rail-geometry] refusing invalid WINDOWMOVE windowId=0x%08" PRIx64
		           " rect=%" PRId64 ",%" PRId64 ",%" PRId64 ",%" PRId64,
		           appWindow->windowId, left, top, right, bottom);
		return FALSE;
	}

	WINPR_ASSERT(appWindow->windowId <= UINT32_MAX);
	const RAIL_WINDOW_MOVE_ORDER windowMove = { .windowId = (UINT32)appWindow->windowId,
		                                        .left = (INT16)left,
		                                        .top = (INT16)top,
		                                        .right = (INT16)right,
		                                        .bottom = (INT16)bottom };
	const RAIL_WINDOW_MOVE_ORDER* last = &appWindow->lastWindowMove;
	const UINT64 now = winpr_GetTickCount64NS();
	/* A clamped/no-op move need not generate a server update. Bound the
	 * in-flight cache so a later identical user request can still retry.
	 * This never delays or drops incoming server geometry or new rectangles. */
	const UINT64 duplicateInterval = 500ULL * 1000000ULL;
	if (appWindow->windowMovePending &&
	    ((now - appWindow->lastWindowMoveTime) < duplicateInterval) &&
	    (last->left == windowMove.left) && (last->top == windowMove.top) &&
	    (last->right == windowMove.right) && (last->bottom == windowMove.bottom))
	{
		WLog_Print(xfc->log, WLOG_DEBUG,
		           "[rail-geometry] skip duplicate pending WINDOWMOVE windowId=0x%08" PRIx64,
		           appWindow->windowId);
		return TRUE;
	}

	WLog_Print(xfc->log, WLOG_DEBUG,
	           "[rail-geometry] WINDOWMOVE windowId=0x%08" PRIx64 " rect=%" PRId64 ",%" PRId64
	           ",%" PRId64 ",%" PRId64 " margins=%" PRIu32 ",%" PRIu32 ",%" PRIu32 ",%" PRIu32,
	           appWindow->windowId, left, top, right, bottom, appWindow->resizeMarginLeft,
	           appWindow->resizeMarginTop, appWindow->resizeMarginRight,
	           appWindow->resizeMarginBottom);
	const UINT rc = xfc->rail->ClientWindowMove(xfc->rail, &windowMove);
	if (rc != CHANNEL_RC_OK)
	{
		if (channelStatus)
			*channelStatus = rc;
		return FALSE;
	}
	appWindow->lastWindowMove = windowMove;
	appWindow->lastWindowMoveTime = now;
	appWindow->windowMovePending = TRUE;
	return TRUE;
}

/* Below Xwayland a button release outside of all X11 windows is not reported at all, and
 * XQueryPointer keeps returning the pressed button until the pointer enters one again. So
 * the end of a resize can stay unknown for any time. Do not guess it: the user can as well
 * rest with the button pressed. Only bring the server to the size on the screen, the
 * gesture stays active. A size which cannot be reported is skipped, the result is FALSE
 * only if the channel failed. */
static BOOL xf_rail_report_resting_size(xfContext* xfc, xfAppWindow* appWindow)
{
	WINPR_ASSERT(xfc);
	WINPR_ASSERT(appWindow);
	if (!appWindow->local_move.sizeReportPending ||
	    (winpr_GetTickCount64NS() < appWindow->local_move.sizeReportDeadline))
		return TRUE;
	appWindow->local_move.sizeReportPending = FALSE;
	if ((appWindow->local_move.state != LMS_ACTIVE) || appWindow->local_move.completionPending ||
	    !xf_rail_window_can_resize(appWindow) || !xf_rail_can_use_window_move(appWindow) ||
	    ((appWindow->width == (INT64)appWindow->windowWidth) &&
	     (appWindow->height == (INT64)appWindow->windowHeight)))
		return TRUE;
	UINT status = CHANNEL_RC_OK;
	return xf_rail_send_window_move(xfc, appWindow, &status) || (status == CHANNEL_RC_OK);
}

/* Undo a local move which cannot be reported to the server. Restores are at least 500 ms
 * apart, a move in between waits for the next one. Otherwise input would miss its target.
 *
 * A WM can refuse the request without any further event. Only these attempts are counted:
 * the third one from the same bounds is the last, until the bounds change or a second has
 * passed. A granted restore starts over, see xf_rail_apply_configure_geometry. A WM which
 * grants the request and then moves the window back looks like a user and is answered at
 * this rate for as long as it continues. */
static BOOL xf_rail_restore_server_bounds(xfContext* xfc, xfAppWindow* appWindow)
{
	const UINT64 interval = 500ULL * 1000000ULL;
	const UINT64 now = winpr_GetTickCount64NS();
	const UINT64 elapsed = now - appWindow->lastUnknownMarginReconcile;
	const BOOL first = appWindow->lastUnknownMarginReconcile == 0;
	const xfWindowGeometry* last = &appWindow->restoredGeometry;
	if (first || (elapsed >= 2 * interval) || (last->x != appWindow->x) ||
	    (last->y != appWindow->y) || (last->width != appWindow->width) ||
	    (last->height != appWindow->height))
		appWindow->restoreAttempts = 0;
	if (appWindow->restoreAttempts >= 3)
		return FALSE;
	if (!first && (elapsed < interval))
	{
		const UINT32 delay = WINPR_ASSERTING_INT_CAST(UINT32, (interval - elapsed) / 1000000ULL);
		xf_rail_schedule_geometry(xfc, appWindow, delay + 1);
		return FALSE;
	}
	appWindow->restoreAttempts++;
	appWindow->restoredGeometry = (xfWindowGeometry){
		.x = appWindow->x, .y = appWindow->y, .width = appWindow->width, .height = appWindow->height
	};
	appWindow->lastUnknownMarginReconcile = now;
	return xf_rail_reconcile_window(xfc, appWindow);
}

/**
 * The position of the X window can become out of sync with the RDP window
 * if the X window is moved locally by the window manager.  In this event
 * send an update to the RDP server informing it of the new window position
 * and size.
 */
BOOL xf_rail_adjust_position(xfContext* xfc, xfAppWindow* appWindow, BOOL* redraw)
{
	WINPR_ASSERT(xfc);
	WINPR_ASSERT(appWindow);
	if (redraw)
		*redraw = FALSE;
	/* Only the server places override-redirect windows. */
	if (appWindow->override_redirect)
		return TRUE;

	if (!appWindow->is_mapped || appWindow->local_move.state == LMS_STARTING ||
	    appWindow->local_move.state == LMS_ACTIVE || appWindow->stateGeometryPending ||
	    appWindow->windowGeometryPending ||
	    (appWindow->serverConfigure && !appWindow->localMoveGeometryTime) ||
	    (appWindow->dwStyle & WS_MINIMIZE))
		return FALSE;
	if (appWindow->localMoveGeometryTime != 0)
	{
		const UINT64 elapsed = winpr_GetTickCount64NS() - appWindow->localMoveGeometryTime;
		/* A matching server move-end can precede the WM's final tile configure.
		 * Keep ownership until the completion batch has had time to settle. */
		if (elapsed < 50ULL * 1000000ULL)
		{
			xf_rail_schedule_geometry(xfc, appWindow, 50);
			return FALSE;
		}
		const BOOL matches = appWindow->x == appWindow->windowOffsetX &&
		                     appWindow->y == appWindow->windowOffsetY &&
		                     appWindow->width == (INT64)appWindow->windowWidth &&
		                     appWindow->height == (INT64)appWindow->windowHeight;
		/* Move-end and Window Information have no shared acknowledgement ID.
		 * Give a pure move its normal reply, then report a complete WM result,
		 * including a tile which only changes position. Do not replay a stale
		 * server rectangle during this bounded settling interval. */
		if (elapsed < 1000ULL * 1000000ULL)
		{
			const xfWindowGeometry current = { .x = appWindow->x,
				                               .y = appWindow->y,
				                               .width = appWindow->width,
				                               .height = appWindow->height };
			const xfWindowGeometry* last = &appWindow->completionGeometry;
			if (!matches && xf_rail_can_use_window_move(appWindow) &&
			    (!appWindow->completionGeometryReported || last->x != current.x ||
			     last->y != current.y || last->width != current.width ||
			     last->height != current.height))
			{
				if (xf_rail_send_window_move(xfc, appWindow, nullptr))
				{
					appWindow->supersededGeometry = appWindow->completionGeometry;
					appWindow->completionGeometry = current;
					appWindow->completionGeometryReported = TRUE;
					appWindow->completionGeometryAcknowledged = FALSE;
				}
			}
			xf_rail_schedule_geometry(xfc, appWindow, 50);
			return FALSE;
		}
		appWindow->localMoveGeometryTime = 0;
		if (appWindow->local_move.state == LMS_TERMINATING)
		{
			/* The server normally ends its move before this deadline. Do not
			 * keep the gesture, its rectangular shape and deferred bounds
			 * forever when that end is missing. RAIL orders are sequential,
			 * so a late end cannot follow a newer start. */
			const BOOL repaint = xf_EndLocalMoveSize(xfc, appWindow);
			if (redraw)
				*redraw |= repaint;
		}
		xf_UpdateWindowVisibilityRects(xfc, appWindow);
		/* A persistent adjusted reply wins after the bounded conflict interval.
		 * A rejected/unsafe rectangle must not be sent repeatedly forever. */
		if (!matches && appWindow->completionGeometryReported &&
		    appWindow->completionGeometry.x == appWindow->x &&
		    appWindow->completionGeometry.y == appWindow->y &&
		    appWindow->completionGeometry.width == appWindow->width &&
		    appWindow->completionGeometry.height == appWindow->height)
		{
			const BOOL repaint = xf_rail_reconcile_window(xfc, appWindow);
			if (redraw)
				*redraw |= repaint;
			return TRUE;
		}
	}

	/* Keep legitimate local moves: the server needs the WM's final geometry
	 * to route mouse input correctly. Matching server echoes need no report. */
	if (!xf_rail_window_can_resize(appWindow) && xf_rail_can_use_window_move(appWindow) &&
	    appWindow->windowWidth && appWindow->windowHeight &&
	    ((appWindow->width != (INT64)appWindow->windowWidth) ||
	     (appWindow->height != (INT64)appWindow->windowHeight)))
	{
		/* A WM may ignore the size hints. Keep a valid move, but never turn
		 * it into a programmatic resize of a fixed-size Windows application. */
		const BOOL repaint = xf_MoveWindow(xfc, appWindow, appWindow->x, appWindow->y,
		                                   WINPR_ASSERTING_INT_CAST(int, appWindow->windowWidth),
		                                   WINPR_ASSERTING_INT_CAST(int, appWindow->windowHeight));
		if (redraw)
			*redraw |= repaint;
		if (appWindow->windowGeometryPending)
		{
			/* Restoring a fixed size preserves this independent local move. */
			appWindow->serverConfigure = FALSE;
			return FALSE;
		}
	}
	if (appWindow->x != appWindow->windowOffsetX || appWindow->y != appWindow->windowOffsetY ||
	    appWindow->width != (INT64)appWindow->windowWidth ||
	    appWindow->height != (INT64)appWindow->windowHeight)
	{
		if (!xf_rail_can_use_window_move(appWindow))
		{
			/* An independent WM/client configure is not a native RAIL mouse
			 * move. Reject its unsafe rectangle and restore authoritative
			 * bounds, rather than shrink the remote window or leave input at
			 * a different position from the local picture. */
			(void)xf_rail_send_window_move(xfc, appWindow, nullptr);
			const BOOL repaint = xf_rail_restore_server_bounds(xfc, appWindow);
			if (redraw)
				*redraw |= repaint;
			return TRUE;
		}
		return xf_rail_send_window_move(xfc, appWindow, nullptr);
	}
	return TRUE;
}

BOOL xf_rail_handle_local_move(xfContext* xfc, int type, int detail, BOOL positioned, int rootX,
                               int rootY, BOOL* handled)
{
	*handled = FALSE;
	if (!xfc->remote_app || !xfc->xfRail)
		return TRUE;
	if (xfc->xfRail->retiredPointerHeld && ((type == ButtonPress) || (type == ButtonRelease)) &&
	    (detail == Button1))
	{
		/* The release was already forwarded when the gesture was retired.
		 * A new press starts a different gesture. */
		xfc->xfRail->retiredPointerHeld = FALSE;
		*handled = type == ButtonRelease;
		return TRUE;
	}
	if (!xfc->xfRail->localMoveWindowId)
		return TRUE;
	xfAppWindow* owner = xf_rail_get_window(xfc, xfc->xfRail->localMoveWindowId, FALSE, FALSE);
	if (!owner)
	{
		xfc->xfRail->localMoveWindowId = 0;
		return TRUE;
	}
	BOOL rc = TRUE;
	if (owner->local_move.state == LMS_TERMINATING)
	{
		/* A WM ungrab and the selected input path may report the same release.
		 * A new press starts a different physical gesture and must pass. */
		*handled = (type == ButtonRelease) && (detail == Button1);
		if (type == ButtonPress)
			xfc->xfRail->localMoveWindowId = 0;
		goto out;
	}
	if (owner->local_move.state == LMS_NOT_ACTIVE)
	{
		xfc->xfRail->localMoveWindowId = 0;
		goto out;
	}
	/* WM grab transitions belong to the gesture. A genuine focus change still
	 * needs normal focus, keyboard release and pointer ungrab handling. */
	const BOOL focus = (type == FocusIn) || (type == FocusOut);
	*handled = (type == MotionNotify) || (type == ButtonPress) || (type == ButtonRelease) ||
	           (focus && ((detail == NotifyGrab) || (detail == NotifyUngrab)));
	if ((owner->local_move.direction == NET_WM_MOVERESIZE_MOVE_KEYBOARD) ||
	    (owner->local_move.direction == NET_WM_MOVERESIZE_SIZE_KEYBOARD))
		goto out;
	BOOL release = (type == ButtonRelease) && (detail == Button1);
	if ((type == 0) || (type == MotionNotify) || focus || (release && !positioned))
	{
		Window root = None;
		Window child = None;
		int x = 0;
		int y = 0;
		int childX = 0;
		int childY = 0;
		unsigned int mask = 0;
		if (!XQueryPointer(xfc->display, owner->handle, &root, &child, &x, &y, &childX, &childY,
		                   &mask))
			goto out;
		/* Queued motion can precede the consumed release. Only an actual
		 * ButtonRelease provides an authoritative event-position snapshot. */
		if (!positioned || (type == MotionNotify))
		{
			rootX = x;
			rootY = y;
		}
		release = release || !(mask & Button1Mask);
	}
	if (release)
	{
		WLog_Print(xfc->log, WLOG_DEBUG,
		           "[rail-geometry] pointer completion owner=0x%08" PRIx64
		           " state=%d event=%d release=%d,%d",
		           owner->windowId, WINPR_ASSERTING_INT_CAST(int, owner->local_move.state), type,
		           rootX, rootY);
		if (!owner->local_move.completionPending)
		{
			owner->local_move.release_x = rootX;
			owner->local_move.release_y = rootY;
			owner->local_move.completionPending = TRUE;
			owner->local_move.completionTime = winpr_GetTickCount64NS();
			/* The WM can finish before its last ConfigureNotify is dispatched. */
			owner->configureGeometryPending = TRUE;
		}
		rc = xf_rail_end_local_move(xfc, owner);
	}
out:
	xf_rail_return_window(owner, FALSE, FALSE);
	return rc;
}

BOOL xf_rail_check_local_move(xfContext* xfc)
{
	BOOL handled = FALSE;
	return xf_rail_handle_local_move(xfc, 0, 0, FALSE, 0, 0, &handled);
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

	if (appWindow->local_move.state == LMS_TERMINATING)
		return TRUE;
	if (appWindow->local_move.state == LMS_NOT_ACTIVE)
		return FALSE;
	const BOOL pointer = (appWindow->local_move.direction != NET_WM_MOVERESIZE_MOVE_KEYBOARD) &&
	                     (appWindow->local_move.direction != NET_WM_MOVERESIZE_SIZE_KEYBOARD);
	if (!appWindow->local_move.completionPending)
	{
		if (pointer && !XQueryPointer(xfc->display, appWindow->handle, &root_window, &child_window,
		                              &x, &y, &child_x, &child_y, &mask))
			return FALSE;
		appWindow->local_move.release_x = x;
		appWindow->local_move.release_y = y;
		appWindow->local_move.completionPending = TRUE;
		appWindow->local_move.completionTime = winpr_GetTickCount64NS();
	}
	if (!appWindow->local_move.completionTime)
		appWindow->local_move.completionTime = winpr_GetTickCount64NS();
	/* A stable native snapshot remains usable if only backing allocation
	 * failed. Bound retries for an unstable WM so a real physical release
	 * cannot strand the remote gesture indefinitely. */
	const UINT64 generation = appWindow->observedGeometryGeneration;
	const BOOL geometryAvailable = !appWindow->configureGeometryPending ||
	                               xf_rail_sync_configure_geometry(xfc, appWindow) ||
	                               generation != appWindow->observedGeometryGeneration;
	if (!geometryAvailable &&
	    winpr_GetTickCount64NS() - appWindow->local_move.completionTime < 500ULL * 1000000ULL)
	{
		xf_rail_schedule_geometry(xfc, appWindow, 50);
		return TRUE;
	}

	const BOOL snapshot =
	    (appWindow->local_move.window_width > 0) && (appWindow->local_move.window_height > 0);
	const BOOL resized = snapshot && ((appWindow->width != appWindow->local_move.window_width) ||
	                                  (appWindow->height != appWindow->local_move.window_height));
	const BOOL wmChanged = resized || (appWindow->x != appWindow->local_move.window_x) ||
	                       (appWindow->y != appWindow->local_move.window_y);
	/* If the WM never changed the window, do not report its old rectangle
	 * over newer server geometry. Apply that geometry after the server ends. */
	appWindow->local_move.reconcileOnEnd =
	    !geometryAvailable ||
	    (snapshot && !wmChanged && (appWindow->local_move.state == LMS_STARTING) &&
	     appWindow->serverGeometryPending);
	/* Dragging a maximized window can restore it on the server. A changed
	 * start/end size alone is not a new client resize when Windows already
	 * supplied those dimensions. Report only a remaining local size change. */
	const BOOL localResize = resized && ((appWindow->width != (INT64)appWindow->windowWidth) ||
	                                     (appWindow->height != (INT64)appWindow->windowHeight));
	const BOOL snapped = localResize && xf_rail_window_can_resize(appWindow) &&
	                     xf_rail_can_use_window_move(appWindow);
	/* A mouse move does not change the size. If only the server changed it during the gesture,
	 * for example after a reconnect at another scale, the X11 size is the old one. */
	const BOOL serverSized =
	    snapshot && !resized && !appWindow->local_move.reconcileOnEnd &&
	    (appWindow->local_move.direction == NET_WM_MOVERESIZE_MOVE) &&
	    (appWindow->serverSizeGeneration != appWindow->local_move.sizeGeneration) &&
	    !(appWindow->dwStyle & WS_MAXIMIZE);
	UINT moveStatus = CHANNEL_RC_OK;
	BOOL reported = FALSE;
	if (!appWindow->local_move.reconcileOnEnd &&
	    ((appWindow->local_move.direction != NET_WM_MOVERESIZE_MOVE) || snapped))
	{
		/* MS-RDPERP 1.3.2.5: all resizes and keyboard moves need a
		 * WINDOWMOVE. A WM can also resize during a mouse move by tiling.
		 * Pure mouse moves need only the final button release. */
		reported = xf_rail_send_window_move(xfc, appWindow, &moveStatus);
		if (!reported)
			appWindow->local_move.reconcileOnEnd = TRUE;
	}

	/*
	 * Simulate button up at new position to end the local move (per RDP spec)
	 */
	/* only send the mouse coordinates if not a keyboard move or size */
	if (pointer)
	{
		if (!freerdp_client_send_button_event(&xfc->common, FALSE, PTR_FLAGS_BUTTON1,
		                                      appWindow->local_move.release_x,
		                                      appWindow->local_move.release_y))
			return FALSE;
	}

	/* Keep server bounds authoritative. A local completion is not a server
	 * acknowledgement, and the returned visible rectangle may be adjusted. */
	appWindow->local_move.state = LMS_TERMINATING;
	appWindow->local_move.completionPending = FALSE;
	appWindow->localMoveGeometryTime = winpr_GetTickCount64NS();
	appWindow->completionGeometryReported = reported;
	appWindow->completionGeometryAcknowledged = FALSE;
	appWindow->completionGeometry = (xfWindowGeometry){
		.x = appWindow->x, .y = appWindow->y, .width = appWindow->width, .height = appWindow->height
	};
	if (serverSized)
	{
		/* Requests are not sent during the gesture. Keep the position of the WM and take
		 * the size of the server, otherwise the old size would be reported back. */
		appWindow->completionGeometry.width = WINPR_ASSERTING_INT_CAST(int, appWindow->windowWidth);
		appWindow->completionGeometry.height =
		    WINPR_ASSERTING_INT_CAST(int, appWindow->windowHeight);
		if (xf_MoveWindow(xfc, appWindow, appWindow->x, appWindow->y,
		                  appWindow->completionGeometry.width,
		                  appWindow->completionGeometry.height))
			appWindow->surfaceStale = TRUE;
	}
	appWindow->supersededGeometry = appWindow->completionGeometry;
	xf_rail_schedule_geometry(xfc, appWindow, 0);
	xf_keyboard_reconcile(xfc);
	WLog_Print(xfc->log, WLOG_DEBUG,
	           "[rail-geometry] local move completion windowId=0x%08" PRIx64 " direction=%d",
	           appWindow->windowId, appWindow->local_move.direction);
	return moveStatus == CHANNEL_RC_OK;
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

	BOOL rc = TRUE;
	xf_AppWindowsLock(xfc, TRUE);
	if (xfc->xfRail && xfc->xfRail->windows)
		rc = HashTable_Foreach(xfc->xfRail->windows, rail_paint_fn, &arg);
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

static BOOL xf_rail_is_geometry(const xfWindowGeometry* geometry, INT64 x, INT64 y, INT64 width,
                                INT64 height)
{
	return geometry->x == x && geometry->y == y && geometry->width == width &&
	       geometry->height == height;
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

		if (fieldFlags & WINDOW_ORDER_FIELD_STYLE)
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
	if (fieldFlags & (WINDOW_ORDER_FIELD_WND_OFFSET | WINDOW_ORDER_FIELD_WND_SIZE |
	                  WINDOW_ORDER_FIELD_RESIZE_MARGIN_X | WINDOW_ORDER_FIELD_RESIZE_MARGIN_Y))
	{
		/* RAIL reports visible bounds, whereas WINDOWMOVE includes resize
		 * margins. A reply can legitimately differ from the requested rectangle.
		 * Accept it as authoritative and permit subsequent genuine requests;
		 * do not wait for an exact echo or permanently suppress retries. */
		appWindow->windowMovePending = FALSE;
	}
	const UINT32 nextWidth = (fieldFlags & WINDOW_ORDER_FIELD_WND_SIZE) ? windowState->windowWidth
	                                                                    : appWindow->windowWidth;
	const UINT32 nextHeight = (fieldFlags & WINDOW_ORDER_FIELD_WND_SIZE) ? windowState->windowHeight
	                                                                     : appWindow->windowHeight;
	const INT32 nextX = (fieldFlags & WINDOW_ORDER_FIELD_WND_OFFSET) ? windowState->windowOffsetX
	                                                                 : appWindow->windowOffsetX;
	const INT32 nextY = (fieldFlags & WINDOW_ORDER_FIELD_WND_OFFSET) ? windowState->windowOffsetY
	                                                                 : appWindow->windowOffsetY;
	BOOL supersededReply = FALSE;
	if (appWindow->localMoveGeometryTime &&
	    (fieldFlags & (WINDOW_ORDER_FIELD_WND_OFFSET | WINDOW_ORDER_FIELD_WND_SIZE)))
	{
		const xfWindowGeometry* completed = &appWindow->completionGeometry;
		const BOOL matchesCompletion =
		    xf_rail_is_geometry(completed, nextX, nextY, nextWidth, nextHeight);
		/* The WM can tile the window right after its bounds were reported. Then
		 * a late reply to those bounds must not undo the tile. */
		const BOOL tiled =
		    !appWindow->serverConfigure && !appWindow->windowGeometryPending &&
		    (appWindow->x != nextX || appWindow->y != nextY ||
		     appWindow->width != (INT64)nextWidth || appWindow->height != (INT64)nextHeight);
		const BOOL changed =
		    nextX != appWindow->windowOffsetX || nextY != appWindow->windowOffsetY ||
		    nextWidth != appWindow->windowWidth || nextHeight != appWindow->windowHeight;
		/* A matching reply can precede a WM tile, so keep its bounded ownership.
		 * Once acknowledged, a distinct server rectangle is a new authoritative
		 * update, not another echo to suppress or overwrite with old local bounds. */
		if (matchesCompletion)
		{
			appWindow->completionGeometryAcknowledged = TRUE;
			supersededReply = tiled;
		}
		else if (appWindow->completionGeometryAcknowledged && changed &&
		         !appWindow->windowGeometryPending && !appWindow->configureGeometryPending &&
		         appWindow->local_move.state != LMS_STARTING &&
		         appWindow->local_move.state != LMS_ACTIVE)
		{
			appWindow->localMoveGeometryTime = 0;
			appWindow->completionGeometryAcknowledged = FALSE;
		}
		else
			supersededReply = tiled && xf_rail_is_geometry(&appWindow->supersededGeometry, nextX,
			                                               nextY, nextWidth, nextHeight);
	}
	/* RAIL replies and WM events share no sequence number. Keep completion
	 * ownership to its bounded deadline even if a reply matches. Server sizes are
	 * recorded at once and distinct ones also applied, but the echo of a
	 * superseded report must not undo newer WM bounds. */
	const BOOL adjustedSize =
	    !supersededReply && (fieldFlags & WINDOW_ORDER_FIELD_WND_SIZE) &&
	    (appWindow->width != (INT64)nextWidth || appWindow->height != (INT64)nextHeight);
	const BOOL awaitingGeometry =
	    appWindow->localMoveGeometryTime && !adjustedSize &&
	    (winpr_GetTickCount64NS() - appWindow->localMoveGeometryTime < 1000ULL * 1000000ULL);

	if (fieldFlags & WINDOW_ORDER_FIELD_WND_OFFSET)
	{
		appWindow->serverPositionGeneration++;
		appWindow->windowOffsetX = windowState->windowOffsetX;
		appWindow->windowOffsetY = windowState->windowOffsetY;
	}

	if (fieldFlags & WINDOW_ORDER_FIELD_WND_SIZE)
	{
		appWindow->serverSizeGeneration++;
		/* The server size must stay in sync with its RDPGFX surface. Dropping
		 * updates for one second leaves old X11 geometry paired with a new
		 * surface and turns the discrepancy into another ClientWindowMove. */
		appWindow->windowWidth = windowState->windowWidth;
		appWindow->windowHeight = windowState->windowHeight;
		WLog_Print(xfc->log, WLOG_DEBUG,
		           "[rail-geometry] server-size windowId=0x%08" PRIx64 " size=%" PRIu32 "x%" PRIu32,
		           appWindow->windowId, appWindow->windowWidth, appWindow->windowHeight);
	}

	const BOOL hadMargins = xf_rail_has_resize_margins(appWindow);
	/* Margins in the same order are the ones of the new state. */
	if (fieldFlags & WINDOW_ORDER_FIELD_SHOW)
		xf_rail_set_margin_state(appWindow, windowState->showState);
	xf_rail_update_margins(appWindow, fieldFlags, windowState);
	/* A WM can keep bounds which could not be reported without the margins. */
	if (!hadMargins && xf_rail_has_resize_margins(appWindow) && appWindow->is_mapped)
		xf_rail_schedule_geometry(xfc, appWindow, 50);
	if (xf_rail_can_use_window_move(appWindow))
		appWindow->unknownMarginWarning = FALSE;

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
		/* Show state and its visible bounds can arrive in separate orders.
		 * A WM configure caused by this order is not an independent resize. */
		if ((appWindow->showState != windowState->showState) &&
		    ((windowState->showState == WINDOW_SHOW_MAXIMIZED) ||
		     ((windowState->showState == WINDOW_SHOW) &&
		      ((appWindow->showState == WINDOW_SHOW_MINIMIZED) ||
		       (appWindow->showState == WINDOW_SHOW_MAXIMIZED)))))
			xf_rail_begin_state_transition(xfc, appWindow);
		/* Not the state the WM has set: the bounds of the WM belong to another state. */
		if (windowState->showState != appWindow->rail_state)
			appWindow->stateGeometryLocal = FALSE;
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
	/* Publish the current capabilities and limits before the WM can process
	 * a show/maximize request. Earlier stripped styles must not constrain that
	 * request to the previous normal size. */
	if (fieldFlags & (WINDOW_ORDER_STATE_NEW | WINDOW_ORDER_FIELD_STYLE))
		xf_SetWindowStyle(xfc, appWindow, appWindow->dwStyle, appWindow->dwExStyle);
	/* A show order can restore a window whose size changed while it was minimized. */
	if (fieldFlags & (WINDOW_ORDER_STATE_NEW | WINDOW_ORDER_FIELD_STYLE |
	                  WINDOW_ORDER_FIELD_WND_SIZE | WINDOW_ORDER_FIELD_SHOW))
		xf_UpdateWindowSizeHints(xfc, appWindow);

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
		/* The server restores its own normal bounds. The WM can have chosen others, for
		 * example a tile. They are reported when the transition ends, do not undo them.
		 * An answer to an earlier request, or one without the margins, does not end the wait. */
		const BOOL confirmed = (appWindow->rail_state == appWindow->showState) &&
		                       xf_rail_has_resize_margins(appWindow);
		const BOOL localState = appWindow->stateGeometryPending && appWindow->stateGeometryLocal &&
		                        !appWindow->windowGeometryPending;
		if ((fieldFlags & (WINDOW_ORDER_FIELD_WND_OFFSET | WINDOW_ORDER_FIELD_WND_SIZE)) &&
		    !(appWindow->dwStyle & WS_MINIMIZE) && (appWindow->rail_state != WINDOW_SHOW_MINIMIZED))
		{
			if (localState && confirmed)
			{
				/* The configure of the WM can still be under way, so compare its bounds
				 * after a short settling time. */
				const UINT64 settled = winpr_GetTickCount64NS() + 50ULL * 1000000ULL;
				appWindow->stateGeometryDeadline = MIN(appWindow->stateGeometryDeadline, settled);
				xf_rail_schedule_geometry(xfc, appWindow, 50);
			}
			else if (!localState)
				appWindow->stateGeometryPending = FALSE;
		}
		if (appWindow->local_move.state != LMS_NOT_ACTIVE)
			appWindow->serverGeometryPending = TRUE;
		/* A field which is not in this order is no new decision of the server. Its last value
		 * can be older than a request still in flight or than a move which has just ended. */
		xfWindowGeometry target = { .x = appWindow->windowOffsetX,
			                        .y = appWindow->windowOffsetY,
			                        .width = WINPR_ASSERTING_INT_CAST(int, appWindow->windowWidth),
			                        .height =
			                            WINPR_ASSERTING_INT_CAST(int, appWindow->windowHeight) };
		if (appWindow->windowGeometryPending || appWindow->localMoveGeometryTime)
		{
			const BOOL pending = appWindow->windowGeometryPending;
			const xfWindowGeometry* requested = &appWindow->requestedGeometry;
			if ((fieldFlags & WINDOW_ORDER_FIELD_WND_OFFSET) == 0)
			{
				target.x = pending ? requested->x : appWindow->x;
				target.y = pending ? requested->y : appWindow->y;
			}
			if ((fieldFlags & WINDOW_ORDER_FIELD_WND_SIZE) == 0)
			{
				target.width = pending ? requested->width : appWindow->width;
				target.height = pending ? requested->height : appWindow->height;
			}
		}
		/* An older request still in flight would replace bounds that only match
		 * for now. xf_MoveWindow supersedes it or skips a duplicate. */
		const BOOL replaceRequest = appWindow->windowGeometryPending &&
		                            !xf_rail_is_geometry(&appWindow->requestedGeometry, target.x,
		                                                 target.y, target.width, target.height);
		/*
		 * The rail server like to set the window to a small size when it is minimized even though
		 * it is hidden in some cases this can cause the window not to restore back to its original
		 * size. Therefore we don't update our local window when that rail window state is minimized
		 */
		if ((appWindow->rail_state != WINDOW_SHOW_MINIMIZED) &&
		    (!awaitingGeometry || replaceRequest))
		{
			const BOOL maximized = (appWindow->dwStyle & WS_MAXIMIZE) != 0;
			/* Leave maximized windows to the WM, which honors the work area. */
			if (maximized ||
			    (!replaceRequest && xf_rail_is_geometry(&target, appWindow->x, appWindow->y,
			                                            appWindow->width, appWindow->height)))
			{
				if (xf_UpdateWindowArea(xfc, appWindow, 0, 0,
				                        WINPR_ASSERTING_INT_CAST(int, appWindow->windowWidth),
				                        WINPR_ASSERTING_INT_CAST(int, appWindow->windowHeight)))
					redraw = TRUE;
			}
			else if (!localState)
			{
				if (xf_MoveWindow(xfc, appWindow, target.x, target.y, target.width, target.height))
					redraw = TRUE;
			}

			xf_UpdateWindowVisibilityRects(xfc, appWindow);
		}
	}
	/* A later style-only update can repair the limits of a pending maximize.
	 * ShowWindow already requests it when SHOW is present in this order. */
	if ((appWindow->rail_state == WINDOW_SHOW_MAXIMIZED) &&
	    !(fieldFlags & WINDOW_ORDER_FIELD_SHOW) &&
	    (position_or_size_updated || (fieldFlags & WINDOW_ORDER_FIELD_STYLE)))
		xf_SendClientEvent(xfc, appWindow->handle, xfc->NET_WM_STATE, 4, NET_WM_STATE_ADD,
		                   xfc->NET_WM_STATE_MAXIMIZED_VERT, xfc->NET_WM_STATE_MAXIMIZED_HORZ, 0);

	/* We should only be using the visibility rects for shaping the window */
	/*if (fieldFlags & WINDOW_ORDER_FIELD_WND_RECTS)
	{
	    xf_SetWindowRects(xfc, appWindow, appWindow->windowRects, appWindow->numWindowRects);
	}*/
	xf_UpdateWindowInputRegion(xfc, appWindow);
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
	/* MS-RDPERP 2.2.1.1.2: the capability carries an 8 bit cache count and a 16 bit
	 * entry count. Within these limits the entry count and every index fit in 32 bit. */
	if ((cache->numCaches > UINT8_MAX) || (cache->numCacheEntries > UINT16_MAX))
	{
		WLog_Print(log, WLOG_ERROR, "invalid icon cache size %" PRIu32 " x %" PRIu32 " entries",
		           cache->numCaches, cache->numCacheEntries);
		free(cache);
		return nullptr;
	}

	const size_t count = (size_t)cache->numCaches * cache->numCacheEntries;
	cache->entries = calloc(count, sizeof(xfRailIcon));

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
	    xfc->xfRail->iconCache, WINPR_ASSERTING_INT_CAST(UINT8, windowIcon->iconInfo->cacheId),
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
	    xfc->xfRail->iconCache,
	    WINPR_ASSERTING_INT_CAST(UINT8, windowCachedIcon->cachedIcon.cacheId),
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
		/* Cache only server-confirmed activation, not an optimistic client echo.
		 * The update callbacks outlive the channel's private context, which is
		 * published and released under the X11 lock. */
		xf_lock_x11(xfc);
		if (xfc->xfRail)
			xfc->xfRail->activeWindowId = monitoredDesktop->activeWindowId;
		xf_unlock_x11(xfc);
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

	if (!localMoveSize->isMoveSizeStart)
	{
		/* A Window Information position received during the gesture takes
		 * precedence. Otherwise the end PDU supplies the signed final position;
		 * its coordinates are not pointer offsets and contain no dimensions. */
		const BOOL usePosition =
		    (appWindow->serverMoveActive || appWindow->local_move.state != LMS_NOT_ACTIVE) &&
		    (appWindow->serverPositionGeneration == appWindow->local_move.positionGeneration);
		const BOOL sized = appWindow->serverSizeGeneration != appWindow->local_move.sizeGeneration;
		if (usePosition)
		{
			appWindow->windowOffsetX = localMoveSize->posX;
			appWindow->windowOffsetY = localMoveSize->posY;
			/* Do not replay an old cached size before the final drawing-channel
			 * update. Preserve observed dimensions when no newer size arrived. */
			appWindow->serverGeometryPending = FALSE;
		}
		WLog_Print(xfc->log, WLOG_DEBUG,
		           "[rail-geometry] server move end windowId=0x%08" PRIx64 " position=%" PRId16
		           ",%" PRId16 " state=%d",
		           appWindow->windowId, localMoveSize->posX, localMoveSize->posY,
		           WINPR_ASSERTING_INT_CAST(int, appWindow->local_move.state));
		const BOOL completedLocally = appWindow->local_move.state == LMS_TERMINATING;
		BOOL redraw = xf_EndLocalMoveSize(xfc, appWindow);
		appWindow->serverMoveActive = FALSE;
		if (usePosition && (!completedLocally || !appWindow->localMoveGeometryTime) &&
		    xf_MoveWindow(
		        xfc, appWindow, localMoveSize->posX, localMoveSize->posY,
		        sized ? WINPR_ASSERTING_INT_CAST(int, appWindow->windowWidth) : appWindow->width,
		        sized ? WINPR_ASSERTING_INT_CAST(int, appWindow->windowHeight) : appWindow->height))
			redraw = TRUE;
		const UINT64 windowId = appWindow->windowId;
		const UINT32 surfaceId = appWindow->surfaceId;
		xf_rail_return_window(appWindow, FALSE, FALSE);
		if (redraw)
			xf_AppWindowRepaintFromSurface(xfc, windowId, surfaceId, FALSE, FALSE);
		return CHANNEL_RC_OK;
	}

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
			xf_rail_return_window(appWindow, FALSE, FALSE);
			return ERROR_INVALID_DATA;
	}

	/* A new start implies that the server finished its previous move, even
	 * if that move-end was lost. Do not ignore the new gesture. */
	BOOL redraw = FALSE;
	if (appWindow->local_move.state == LMS_TERMINATING)
		redraw = xf_EndLocalMoveSize(xfc, appWindow);

	appWindow->serverMoveActive = TRUE;
	appWindow->local_move.positionGeneration = appWindow->serverPositionGeneration;
	appWindow->local_move.sizeGeneration = appWindow->serverSizeGeneration;

	/* Keep keyboard moves and resizes server-driven if their required
	 * outer rectangle cannot be formed safely. Do not inherit an owner's
	 * frame or guess a DPI-dependent border for this window. */
	if ((direction != NET_WM_MOVERESIZE_MOVE) && !xf_rail_can_use_window_move(appWindow))
	{
		WLog_Print(xfc->log, WLOG_DEBUG,
		           "[rail-geometry] server-driven move/resize windowId=0x%08" PRIx64
		           " direction=%d: outer bounds unavailable",
		           appWindow->windowId, direction);
	}
	else
		xf_StartLocalMoveSize(xfc, appWindow, direction, x, y);

	const UINT64 windowId = appWindow->windowId;
	const UINT32 surfaceId = appWindow->surfaceId;
	xf_rail_return_window(appWindow, FALSE, FALSE);
	if (redraw)
		xf_AppWindowRepaintFromSurface(xfc, windowId, surfaceId, FALSE, FALSE);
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
	xf_rail_cancel_geometry(appWindow->xfc, appWindow);

	xf_DestroyWindow(appWindow->xfc, appWindow);
}

int xf_rail_init(xfContext* xfc, RailClientContext* rail)
{
	if (!xfc || !rail)
		return 0;

	xf_lock_x11(xfc);
	if (xfc->xfRail)
	{
		xf_unlock_x11(xfc);
		return 0;
	}
	xfRailContext* context = calloc(1, sizeof(*context));
	if (!context)
	{
		xf_unlock_x11(xfc);
		return 0;
	}
	context->windows = HashTable_New(TRUE);
	if (!context->windows)
		goto fail;
	context->geometryEvent = CreateEvent(nullptr, TRUE, FALSE, nullptr);
	if (!context->geometryEvent)
		goto fail;

	if (!HashTable_SetHashFunction(context->windows, rail_window_key_hash))
		goto fail;
	HashTable_KeyObject(context->windows)->fnObjectEquals = rail_window_key_equals;
	HashTable_ValueObject(context->windows)->fnObjectFree = rail_window_free;
	context->iconCache = RailIconCache_New(xfc->log, xfc->common.context.settings);
	if (!context->iconCache)
		goto fail;
	/* Maps managed and resize-margin X11 handles to their window, see
	 * xf_AppWindowFromX11WindowFrom. Entries are removed with their X11 windows. */
	context->windowContext = XUniqueContext();

	/* Publish only initialized resources. Channel callbacks keep their existing
	 * xfContext binding; backend state belongs to the private RAIL context. */
	xfc->xfRail = context;
	xfc->rail = rail;
	xf_rail_register_update_callbacks(xfc->common.context.update);
	rail->custom = (void*)xfc;
	rail->ServerExecuteResult = xf_rail_server_execute_result;
	rail->ServerSystemParam = xf_rail_server_system_param;
	rail->ServerLocalMoveSize = xf_rail_server_local_move_size;
	rail->ServerMinMaxInfo = xf_rail_server_min_max_info;
	rail->ServerLanguageBarInfo = xf_rail_server_language_bar_info;
	rail->ServerGetAppIdResponse = xf_rail_server_get_appid_response;
	xf_unlock_x11(xfc);
	return 1;
fail:
	if (context->geometryEvent)
		CloseHandle(context->geometryEvent);
	HashTable_Free(context->windows);
	RailIconCache_Free(context->iconCache);
	free(context);
	xf_unlock_x11(xfc);
	return 0;
}

int xf_rail_uninit(xfContext* xfc, RailClientContext* rail)
{
	WINPR_UNUSED(rail);
	if (!xfc)
		return 1;
	xf_lock_x11(xfc);
	if (!xfc->xfRail)
	{
		xf_unlock_x11(xfc);
		return 1;
	}

	xfRailContext* context = xfc->xfRail;
	context->localMoveWindowId = 0;
	context->geometryPending = nullptr;
	if (context->geometryEvent)
	{
		/* Static channel disconnect runs on the client thread, outside its wait.
		 * The X11 lock excludes channel-thread scheduling during teardown. */
		CloseHandle(context->geometryEvent);
		context->geometryEvent = nullptr;
	}

	if (xfc->rail)
	{
		xfc->rail->custom = nullptr;
		xfc->rail = nullptr;
	}

	/* Window destructors still use the context to cancel queued work and
	 * release shared ancestor watches. Free it only after their cleanup. */
	HashTable_Free(context->windows);
	context->windows = nullptr;
	xf_ClearWindowInputWatches(xfc);
	RailIconCache_Free(context->iconCache);
	xfc->appWindow = nullptr;
	xfc->xfRail = nullptr;
	free(context);
	xf_unlock_x11(xfc);
	return 1;
}

xfAppWindow* xf_rail_add_window(xfContext* xfc, UINT64 id, INT32 x, INT32 y, UINT32 width,
                                UINT32 height, UINT32 surfaceId)
{
	if (!xfc || !xfc->xfRail)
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
	appWindow->windowOffsetX = x;
	appWindow->windowOffsetY = y;
	appWindow->windowWidth = width;
	appWindow->windowHeight = height;

	xf_AppWindowsLock(xfc, FALSE);
	if (!xfc->xfRail || !xfc->xfRail->windows)
	{
		free(appWindow);
		xf_AppWindowsUnlock(xfc, FALSE);
		return nullptr;
	}
	if (!xf_AppWindowCreate(xfc, appWindow))
		goto fail;

	if (!HashTable_Insert(xfc->xfRail->windows, &appWindow->windowId, (void*)appWindow))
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
	if (xfc->xfRail && xfc->xfRail->windows)
		res = HashTable_Remove(xfc->xfRail->windows, &id);
	if (res && xfc->xfRail->activeWindowId == id)
		xfc->xfRail->activeWindowId = 0;
	if (res && xfc->xfRail->localMoveWindowId == id)
		xfc->xfRail->localMoveWindowId = 0;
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
