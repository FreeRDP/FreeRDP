/**
 * FreeRDP: A Remote Desktop Protocol Implementation
 * X11 Event Handling
 *
 * Copyright 2011 Marc-Andre Moreau <marcandre.moreau@gmail.com>
 * Copyright 2023 HP Development Company, L.P.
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
#include <winpr/sysinfo.h>
#include "xf_reconnect.h"

#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <X11/keysym.h>

#include <string.h>
#include <math.h>

#include <winpr/assert.h>
#include <winpr/path.h>

#include <freerdp/log.h>
#include <freerdp/locale/keyboard.h>

#include "xf_rail.h"
#include "xf_window.h"
#include "xf_cliprdr.h"
#include "xf_disp.h"
#include "xf_input.h"
#include "xf_gfx.h"
#include "xf_graphics.h"
#include "xf_utils.h"

#include "xf_debug.h"
#include "xf_event.h"

#define CLAMP_COORDINATES(x, y) \
	do                          \
	{                           \
		if ((x) < 0)            \
			(x) = 0;            \
		if ((y) < 0)            \
			(y) = 0;            \
	} while (0)

static const DWORD mouseLogLevel = WLOG_TRACE;

const char* x11_event_string(int event)
{
	switch (event)
	{
		case KeyPress:
			return "KeyPress";

		case KeyRelease:
			return "KeyRelease";

		case ButtonPress:
			return "ButtonPress";

		case ButtonRelease:
			return "ButtonRelease";

		case MotionNotify:
			return "MotionNotify";

		case EnterNotify:
			return "EnterNotify";

		case LeaveNotify:
			return "LeaveNotify";

		case FocusIn:
			return "FocusIn";

		case FocusOut:
			return "FocusOut";

		case KeymapNotify:
			return "KeymapNotify";

		case Expose:
			return "Expose";

		case GraphicsExpose:
			return "GraphicsExpose";

		case NoExpose:
			return "NoExpose";

		case VisibilityNotify:
			return "VisibilityNotify";

		case CreateNotify:
			return "CreateNotify";

		case DestroyNotify:
			return "DestroyNotify";

		case UnmapNotify:
			return "UnmapNotify";

		case MapNotify:
			return "MapNotify";

		case MapRequest:
			return "MapRequest";

		case ReparentNotify:
			return "ReparentNotify";

		case ConfigureNotify:
			return "ConfigureNotify";

		case ConfigureRequest:
			return "ConfigureRequest";

		case GravityNotify:
			return "GravityNotify";

		case ResizeRequest:
			return "ResizeRequest";

		case CirculateNotify:
			return "CirculateNotify";

		case CirculateRequest:
			return "CirculateRequest";

		case PropertyNotify:
			return "PropertyNotify";

		case SelectionClear:
			return "SelectionClear";

		case SelectionRequest:
			return "SelectionRequest";

		case SelectionNotify:
			return "SelectionNotify";

		case ColormapNotify:
			return "ColormapNotify";

		case ClientMessage:
			return "ClientMessage";

		case MappingNotify:
			return "MappingNotify";

		case GenericEvent:
			return "GenericEvent";

		default:
			return "UNKNOWN";
	}
}

static BOOL xf_action_script_append(xfContext* xfc, const char* buffer, size_t size,
                                    WINPR_ATTR_UNUSED void* user, const char* what, const char* arg)
{
	WINPR_ASSERT(xfc);
	WINPR_UNUSED(what);
	WINPR_UNUSED(arg);

	if (!buffer || (size == 0))
		return TRUE;

	if (!ArrayList_Append(xfc->xevents, buffer))
	{
		ArrayList_Clear(xfc->xevents);
		return FALSE;
	}
	return TRUE;
}

BOOL xf_event_action_script_init(xfContext* xfc)
{
	WINPR_ASSERT(xfc);

	xf_event_action_script_free(xfc);

	xfc->xevents = ArrayList_New(TRUE);

	if (!xfc->xevents)
		return FALSE;

	wObject* obj = ArrayList_Object(xfc->xevents);
	WINPR_ASSERT(obj);
	obj->fnObjectNew = winpr_ObjectStringClone;
	obj->fnObjectFree = winpr_ObjectStringFree;

	return run_action_script(xfc, "xevent", nullptr, xf_action_script_append, nullptr);
}

void xf_event_action_script_free(xfContext* xfc)
{
	if (xfc->xevents)
	{
		ArrayList_Free(xfc->xevents);
		xfc->xevents = nullptr;
	}
}

static BOOL action_script_run(xfContext* xfc, const char* buffer, size_t size, void* user,
                              const char* what, const char* arg)
{
	WINPR_UNUSED(xfc);
	if (!xfc->isActionScriptAllowed)
		return TRUE;

	WINPR_UNUSED(what);
	WINPR_UNUSED(arg);
	WINPR_ASSERT(user);
	int* pstatus = user;

	if (size == 0)
	{
		WLog_Print(xfc->log, WLOG_WARN, "ActionScript xevent: script did not return data");
		return FALSE;
	}

	if (winpr_PathFileExists(buffer))
	{
		char* cmd = nullptr;
		size_t cmdlen = 0;
		winpr_asprintf(&cmd, &cmdlen, "%s %s %s", buffer, what, arg);
		if (!cmd)
			return FALSE;

		// NOLINTNEXTLINE(bugprone-command-processor)
		FILE* fp = popen(cmd, "w");
		free(cmd);
		if (!fp)
		{
			WLog_Print(xfc->log, WLOG_ERROR, "Failed to execute '%s'", buffer);
			return FALSE;
		}

		*pstatus = pclose(fp);
		if (*pstatus < 0)
		{
			WLog_Print(xfc->log, WLOG_ERROR, "Command '%s' returned %d", buffer, *pstatus);
			return FALSE;
		}
	}
	else
	{
		WLog_Print(xfc->log, WLOG_WARN, "ActionScript xevent: No such file '%s'", buffer);
		return FALSE;
	}

	return TRUE;
}

static BOOL xf_event_execute_action_script(xfContext* xfc, const XEvent* event)
{
	size_t count = 0;
	char* name = nullptr;
	BOOL match = FALSE;
	const char* xeventName = nullptr;

	if (!xfc->actionScriptExists || !xfc->xevents || !xfc->window)
		return FALSE;

	if (event->type > LASTEvent)
		return FALSE;

	xeventName = x11_event_string(event->type);
	count = ArrayList_Count(xfc->xevents);

	for (size_t index = 0; index < count; index++)
	{
		name = (char*)ArrayList_GetItem(xfc->xevents, index);

		if (_stricmp(name, xeventName) == 0)
		{
			match = TRUE;
			break;
		}
	}

	if (!match)
		return FALSE;

	char command[2048] = WINPR_C_ARRAY_INIT;
	char arg[2048] = WINPR_C_ARRAY_INIT;
	(void)_snprintf(command, sizeof(command), "xevent %s", xeventName);
	(void)_snprintf(arg, sizeof(arg), "%lu", (unsigned long)xfc->window->handle);
	return run_action_script(xfc, command, arg, action_script_run, nullptr);
}

void xf_adjust_coordinates_to_screen(xfContext* xfc, UINT32* x, UINT32* y)
{
	if (!xfc || !xfc->common.context.settings || !y || !x)
		return;

	rdpSettings* settings = xfc->common.context.settings;
	INT64 tx = *x;
	INT64 ty = *y;
	if (!xfc->remote_app)
	{
#ifdef WITH_XRENDER

		if (xf_picture_transform_required(xfc))
		{
			const double dw = freerdp_settings_get_uint32(settings, FreeRDP_DesktopWidth);
			const double dh = freerdp_settings_get_uint32(settings, FreeRDP_DesktopHeight);
			double xScalingFactor = xfc->scaledWidth / dw;
			double yScalingFactor = xfc->scaledHeight / dh;
			tx = (INT64)lround((1.0 * (*x) + xfc->offset_x) * xScalingFactor);
			ty = (INT64)lround((1.0 * (*y) + xfc->offset_y) * yScalingFactor);
		}

#endif
	}

	CLAMP_COORDINATES(tx, ty);
	*x = (UINT32)tx;
	*y = (UINT32)ty;
}

void xf_event_adjust_coordinates(xfContext* xfc, int* x, int* y)
{
	if (!xfc || !xfc->common.context.settings || !y || !x)
		return;

	if (!xfc->remote_app)
	{
#ifdef WITH_XRENDER
		rdpSettings* settings = xfc->common.context.settings;
		if (xf_picture_transform_required(xfc))
		{
			double xScalingFactor = freerdp_settings_get_uint32(settings, FreeRDP_DesktopWidth) /
			                        (double)xfc->scaledWidth;
			double yScalingFactor = freerdp_settings_get_uint32(settings, FreeRDP_DesktopHeight) /
			                        (double)xfc->scaledHeight;
			*x = (int)((*x - xfc->offset_x) * xScalingFactor);
			*y = (int)((*y - xfc->offset_y) * yScalingFactor);
		}

#endif
	}

	CLAMP_COORDINATES(*x, *y);
}

static BOOL xf_event_Expose(xfContext* xfc, const XExposeEvent* event, BOOL app)
{
	WINPR_ASSERT(xfc);
	WINPR_ASSERT(event);

	rdpSettings* settings = xfc->common.context.settings;
	WINPR_ASSERT(settings);

	if (!app && (freerdp_settings_get_bool(settings, FreeRDP_SmartSizing) ||
	             freerdp_settings_get_bool(settings, FreeRDP_MultiTouchGestures)))
	{
		xfc->exposedArea.x = 0;
		xfc->exposedArea.y = 0;
		xfc->exposedArea.w = WINPR_ASSERTING_INT_CAST(
		    int, freerdp_settings_get_uint32(settings, FreeRDP_DesktopWidth));
		xfc->exposedArea.h = WINPR_ASSERTING_INT_CAST(
		    int, freerdp_settings_get_uint32(settings, FreeRDP_DesktopHeight));
	}
	else
	{
		xfc->exposedArea.x = event->x;
		xfc->exposedArea.y = event->y;
		xfc->exposedArea.w = event->width;
		xfc->exposedArea.h = event->height;
	}

	xfc->exposedWindow = event->window;
	xfc->exposeRequested = true;

	return TRUE;
}

static BOOL xf_event_VisibilityNotify(xfContext* xfc, const XVisibilityEvent* event, BOOL app)
{
	WINPR_UNUSED(app);
	xfc->unobscured = event->state == VisibilityUnobscured;
	return TRUE;
}

static BOOL xf_event_local_move_pointer(xfContext* xfc, int type, int button, BOOL positioned,
                                        int rootX, int rootY, BOOL* handled)
{
	*handled = FALSE;
	if (!xfc->remote_app || !xfc->railLocalMoveWindowId)
		return TRUE;
	xfAppWindow* owner = xf_rail_get_window(xfc, xfc->railLocalMoveWindowId, FALSE, FALSE);
	if (!owner)
	{
		xfc->railLocalMoveWindowId = 0;
		return TRUE;
	}
	BOOL rc = TRUE;
	if (owner->local_move.state == LMS_TERMINATING)
	{
		/* A WM ungrab and the selected input path may report the same release.
		 * A new press starts a different physical gesture and must pass. */
		*handled = (type == ButtonRelease) && (button == Button1);
		if (type == ButtonPress)
			xfc->railLocalMoveWindowId = 0;
		goto out;
	}
	if (owner->local_move.state == LMS_NOT_ACTIVE)
	{
		xfc->railLocalMoveWindowId = 0;
		goto out;
	}
	*handled = (type == MotionNotify) || (type == ButtonPress) || (type == ButtonRelease) ||
	           (type == FocusIn) || (type == FocusOut);
	if ((owner->local_move.direction == NET_WM_MOVERESIZE_MOVE_KEYBOARD) ||
	    (owner->local_move.direction == NET_WM_MOVERESIZE_SIZE_KEYBOARD))
		goto out;
	BOOL release = (type == ButtonRelease) && (button == Button1);
	if ((type == 0) || (type == MotionNotify) || (type == FocusIn) || (type == FocusOut) ||
	    (release && !positioned))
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
		           owner->windowId, owner->local_move.state, type, rootX, rootY);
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

BOOL xf_event_check_local_move(xfContext* xfc)
{
	BOOL handled = FALSE;
	return xf_event_local_move_pointer(xfc, 0, 0, FALSE, 0, 0, &handled);
}

BOOL xf_generic_MotionNotify_(xfContext* xfc, int x, int y, Window window, BOOL app,
                              const char* file, const char* fkt, size_t line)
{
	Window childWindow = None;

	if (WLog_IsLevelActive(xfc->log, mouseLogLevel))
		WLog_PrintTextMessage(xfc->log, mouseLogLevel, line, file, fkt,
		                      "%s: x=%d, y=%d, window=0x%08lx, app=%d", __func__, x, y, window,
		                      app);

	WINPR_ASSERT(xfc);
	WINPR_ASSERT(xfc->common.context.settings);

	if (app)
	{
		BOOL handled = FALSE;
		if (!xf_event_local_move_pointer(xfc, MotionNotify, 0, FALSE, 0, 0, &handled))
			return FALSE;
		if (handled)
			return TRUE;
		/* make sure window exists */
		xfAppWindow* appWindow = xf_AppWindowFromX11Window(xfc, window, TRUE);
		const BOOL localMove = appWindow && ((appWindow->local_move.state == LMS_STARTING) ||
		                                     (appWindow->local_move.state == LMS_ACTIVE));
		xf_rail_return_window(appWindow, FALSE, TRUE);
		if (!appWindow || localMove)
			return TRUE;

		/* Translate to desktop coordinates */
		XTranslateCoordinates(xfc->display, window, RootWindowOfScreen(xfc->screen), x, y, &x, &y,
		                      &childWindow);
	}

	xf_event_adjust_coordinates(xfc, &x, &y);
	freerdp_client_send_button_event(&xfc->common, FALSE, PTR_FLAGS_MOVE, x, y);

	if (xfc->fullscreen && !app)
	{
		if (xfc->window)
			XSetInputFocus(xfc->display, xfc->window->handle, RevertToPointerRoot, CurrentTime);
	}

	return TRUE;
}

BOOL xf_generic_RawMotionNotify_(xfContext* xfc, int x, int y, WINPR_ATTR_UNUSED Window window,
                                 BOOL app, const char* file, const char* fkt, size_t line)
{
	WINPR_ASSERT(xfc);

	if (WLog_IsLevelActive(xfc->log, mouseLogLevel))
		WLog_PrintTextMessage(xfc->log, mouseLogLevel, line, file, fkt,
		                      "%s: x=%d, y=%d, window=0x%08lx, app=%d", __func__, x, y, window,
		                      app);

	if (app)
	{
		WLog_Print(xfc->log, WLOG_ERROR,
		           "Relative mouse input is not supported with remoate app mode!");
		return FALSE;
	}

	return freerdp_client_send_button_event(&xfc->common, TRUE, PTR_FLAGS_MOVE, x, y);
}

static BOOL xf_event_MotionNotify(xfContext* xfc, const XMotionEvent* event, BOOL app)
{
	WINPR_ASSERT(xfc);

	if (xfc->window)
		xf_floatbar_set_root_y(xfc->window->floatbar, event->y);

	if (xfc->xi_event || xfc->xi_rawevent || (xfc->common.mouse_grabbed && xf_use_rel_mouse(xfc)))
		return TRUE;

	return xf_generic_MotionNotify(xfc, event->x, event->y, event->window, app);
}

BOOL xf_generic_ButtonEvent_(xfContext* xfc, int x, int y, int button, Window window, BOOL app,
                             BOOL down, const char* file, const char* fkt, size_t line)
{
	UINT16 flags = 0;
	Window childWindow = None;

	if (WLog_IsLevelActive(xfc->log, mouseLogLevel))
		WLog_PrintTextMessage(xfc->log, mouseLogLevel, line, file, fkt,
		                      "%s: x=%d, y=%d, button=%d, window=0x%08lx, app=%d, down=%d",
		                      __func__, x, y, button, window, app, down);

	WINPR_ASSERT(xfc);
	if (button < 0)
		return FALSE;

	/* XI2 events reach this common path without a core XButtonEvent, so
	 * apply the same lifecycle rule here as in xf_event_suppress_events. */
	if (app)
	{
		BOOL handled = FALSE;
		if (!xf_event_local_move_pointer(xfc, down ? ButtonPress : ButtonRelease, button, FALSE, 0,
		                                 0, &handled))
			return FALSE;
		if (handled)
			return TRUE;
		xfAppWindow* appWindow = xf_AppWindowFromX11Window(xfc, window, FALSE);
		if (appWindow && ((appWindow->local_move.state == LMS_STARTING) ||
		                  (appWindow->local_move.state == LMS_ACTIVE)))
		{
			const BOOL rc = (down || (button != Button1)) || xf_rail_end_local_move(xfc, appWindow);
			xf_rail_return_window(appWindow, FALSE, FALSE);
			return rc;
		}
		xf_rail_return_window(appWindow, FALSE, FALSE);
	}

	for (size_t i = 0; i < ARRAYSIZE(xfc->button_map); i++)
	{
		const button_map* cur = &xfc->button_map[i];

		if (cur->button == (UINT32)button)
		{
			flags = cur->flags;
			break;
		}
	}

	if (flags != 0)
	{
		if (flags & (PTR_FLAGS_WHEEL | PTR_FLAGS_HWHEEL))
		{
			if (down)
			{
				if (!xf_keyboard_flush_deferred_alt(xfc))
					return FALSE;
				freerdp_client_send_wheel_event(&xfc->common, flags);
			}
		}
		else
		{
			BOOL extended = FALSE;

			if (flags & (PTR_XFLAGS_BUTTON1 | PTR_XFLAGS_BUTTON2))
			{
				extended = TRUE;

				if (down)
					flags |= PTR_XFLAGS_DOWN;
			}
			else if (flags & (PTR_FLAGS_BUTTON1 | PTR_FLAGS_BUTTON2 | PTR_FLAGS_BUTTON3))
			{
				if (down)
					flags |= PTR_FLAGS_DOWN;
			}

			if (app)
			{
				/* make sure window exists */
				xfAppWindow* appWindow = xf_AppWindowFromX11Window(xfc, window, FALSE);
				if (appWindow && down && appWindow->inputHandle &&
				    (window == appWindow->inputHandle))
				{
					/* An input-only margin has no WM focus policy of its own. */
					const Atom active = XInternAtom(xfc->display, "_NET_ACTIVE_WINDOW", False);
					xf_SendClientEvent(xfc, appWindow->handle, active, 3, 1,
					                   (int)xfc->lastInputTime, None);
				}
				xf_rail_return_window(appWindow, FALSE, FALSE);
				if (!appWindow)
					return TRUE;

				/* Focus crossings also occur for menus and grabs. Activate only
				 * on deliberate button input, before Windows hit-tests the click. */
				if (down && !xf_rail_send_activate(xfc, window, TRUE))
					return FALSE;

				/* Translate to desktop coordinates */
				XTranslateCoordinates(xfc->display, window, RootWindowOfScreen(xfc->screen), x, y,
				                      &x, &y, &childWindow);
			}

			xf_event_adjust_coordinates(xfc, &x, &y);

			if (!xf_keyboard_flush_deferred_alt(xfc))
				return FALSE;
			if (extended)
				freerdp_client_send_extended_button_event(&xfc->common, FALSE, flags, x, y);
			else
				freerdp_client_send_button_event(&xfc->common, FALSE, flags, x, y);
		}
	}

	return TRUE;
}

static BOOL xf_grab_mouse(xfContext* xfc)
{
	WINPR_ASSERT(xfc);

	if (!xfc->window)
		return FALSE;

	if (freerdp_settings_get_bool(xfc->common.context.settings, FreeRDP_GrabMouse))
	{
		XGrabPointer(xfc->display, xfc->window->handle, False,
		             ButtonPressMask | ButtonReleaseMask | PointerMotionMask | FocusChangeMask |
		                 EnterWindowMask | LeaveWindowMask,
		             GrabModeAsync, GrabModeAsync, xfc->window->handle, None, CurrentTime);
		xfc->common.mouse_grabbed = TRUE;
	}
	return TRUE;
}

static BOOL xf_grab_kbd(xfContext* xfc)
{
	WINPR_ASSERT(xfc);

	if (!xfc->window)
		return FALSE;

	XGrabKeyboard(xfc->display, xfc->window->handle, TRUE, GrabModeAsync, GrabModeAsync,
	              CurrentTime);
	return TRUE;
}

static BOOL xf_event_ButtonPress(xfContext* xfc, const XButtonEvent* event, BOOL app)
{
	xfc->lastInputTime = event->time;
	xf_grab_mouse(xfc);

	if (xfc->xi_event || xfc->xi_rawevent || (xfc->common.mouse_grabbed && xf_use_rel_mouse(xfc)))
		return TRUE;
	if (!app && xfc_is_floatbar_window(xfc, event->window))
		return TRUE;
	return xf_generic_ButtonEvent(xfc, event->x, event->y,
	                              WINPR_ASSERTING_INT_CAST(int, event->button), event->window, app,
	                              TRUE);
}

static BOOL xf_event_ButtonRelease(xfContext* xfc, const XButtonEvent* event, BOOL app)
{
	xfc->lastInputTime = event->time;
	xf_grab_mouse(xfc);

	if (xfc->xi_event || xfc->xi_rawevent || (xfc->common.mouse_grabbed && xf_use_rel_mouse(xfc)))
		return TRUE;
	return xf_generic_ButtonEvent(xfc, event->x, event->y,
	                              WINPR_ASSERTING_INT_CAST(int, event->button), event->window, app,
	                              FALSE);
}

static BOOL xf_event_KeyPress(xfContext* xfc, const XKeyEvent* event, BOOL app)
{
	KeySym keysym = 0;
	char str[256] = WINPR_C_ARRAY_INIT;
	union
	{
		const XKeyEvent* cev;
		XKeyEvent* ev;
	} cnv;
	cnv.cev = event;
	WINPR_UNUSED(app);
	XLookupString(cnv.ev, str, sizeof(str), &keysym, nullptr);
	xf_keyboard_key_press(xfc, event, keysym);
	return TRUE;
}

static BOOL xf_event_KeyRelease(xfContext* xfc, const XKeyEvent* event, BOOL app)
{
	KeySym keysym = 0;
	char str[256] = WINPR_C_ARRAY_INIT;
	union
	{
		const XKeyEvent* cev;
		XKeyEvent* ev;
	} cnv;
	cnv.cev = event;

	WINPR_UNUSED(app);
	XLookupString(cnv.ev, str, sizeof(str), &keysym, nullptr);
	xf_keyboard_key_release(xfc, event, keysym);
	return TRUE;
}

/* Release a key, but ignore the event in case of autorepeat.
 */
static BOOL xf_event_KeyReleaseOrIgnore(xfContext* xfc, const XKeyEvent* event, BOOL app)
{
	WINPR_ASSERT(xfc);
	WINPR_ASSERT(event);

	/* Only without detectable auto repeat (see xf_client.c): the X server then sends a held key as
	 * KeyRelease + KeyPress with the same time, and a fast typist or a barcode scanner pressing
	 * the same key twice within one millisecond looks the same - one of the two is lost. */
	if (!xfc->detectable_autorepeat && (event->type == KeyRelease) &&
	    XEventsQueued(xfc->display, QueuedAfterReading))
	{
		XEvent nev = WINPR_C_ARRAY_INIT;
		XPeekEvent(xfc->display, &nev);

		if ((nev.type == KeyPress) && (nev.xkey.time == event->time) &&
		    (nev.xkey.keycode == event->keycode))
		{
			/* Key wasn’t actually released */
			return TRUE;
		}
	}

	return xf_event_KeyRelease(xfc, event, app);
}

static BOOL xf_event_FocusIn(xfContext* xfc, const XFocusInEvent* event, BOOL app)
{
	if (event->mode == NotifyGrab)
		return TRUE;

	xfc->focused = TRUE;
	/* RemoteApp focus can return without the FocusOut that releases forwarded keys, for
	 * example after a window manager keyboard grab consumed their releases. Release the keys
	 * that are no longer physically held; keys still held stay down. */
	if (app)
		xf_keyboard_reconcile(xfc);

	if (xfc->mouse_active && !app)
	{
		xf_grab_mouse(xfc);
		if (!xf_grab_kbd(xfc))
			return FALSE;
	}

	/* Release all keys, should already be done at FocusOut but might be missed
	 * if the WM decided to use an alternate event order */
	if (!app)
		xf_keyboard_release_all_keypress(xfc);
	else
	{
		/* Do not send TS_RAIL_ORDER_ACTIVATE to the server.
		 *
		 * In a RemoteApp session the server treats "this window became active"
		 * as "the previously active window became inactive". A drop-down menu
		 * is a separate top level window, so opening it deactivates the owner
		 * window and Windows closes the menu again: the menu only flashes.
		 * Skipping the notification keeps drop-down/context menus usable.
		 *
		 * See issues #4660, #1528 and #7460. */
	}

	xf_pointer_update_scale(xfc);

	if (app)
	{
		BOOL redraw = FALSE;
		UINT64 windowId = 0;
		UINT32 surfaceId = 0;
		xfAppWindow* appWindow = xf_AppWindowFromX11Window(xfc, event->window, FALSE);

		/* Update the server with any window changes that occurred while the window was not focused.
		 */
		if (appWindow)
		{
			xf_rail_adjust_position(xfc, appWindow, &redraw);
			windowId = appWindow->windowId;
			surfaceId = appWindow->surfaceId;
			redraw |= appWindow->surfaceStale;
		}
		xf_rail_return_window(appWindow, FALSE, FALSE);
		if (redraw)
			xf_AppWindowRepaintFromSurface(xfc, windowId, surfaceId, FALSE, FALSE);
	}

	xf_keyboard_focus_in(xfc);
	return TRUE;
}

static BOOL xf_event_FocusOut(xfContext* xfc, const XFocusOutEvent* event, BOOL app)
{
	if (event->mode == NotifyUngrab)
		return TRUE;

	xfc->focused = FALSE;

	if (event->mode == NotifyWhileGrabbed)
		XUngrabKeyboard(xfc->display, CurrentTime);

	/* NotifyGrab matters even when the WM consumes Tab without changing focus. */
	xf_keyboard_release_all_keypress(xfc);
	if (app)
	{
		/* A pointer grab belongs to the previously focused RemoteApp window.
		 * Keeping it would route clicks on local foreground windows back to it. */
		xf_ungrab(xfc);
		/* Same as in xf_event_FocusIn(): reporting the deactivation would close
		 * a popup menu that has just been opened. */
		return TRUE;
	}

	return TRUE;
}

static BOOL xf_event_MappingNotify(xfContext* xfc, const XMappingEvent* event, BOOL app)
{
	WINPR_UNUSED(app);

	switch (event->request)
	{
		case MappingModifier:
			return xf_keyboard_update_modifier_map(xfc);
		case MappingKeyboard:
			WLog_Print(xfc->log, WLOG_TRACE, "[%d] MappingKeyboard", event->request);
			return xf_keyboard_init(xfc);
		case MappingPointer:
			WLog_Print(xfc->log, WLOG_TRACE, "[%d] MappingPointer", event->request);
			xf_button_map_init(xfc);
			return TRUE;
		default:
			WLog_Print(xfc->log, WLOG_WARN,
			           "[%d] Unsupported MappingNotify::request, must be one "
			           "of[MappingModifier(%d), MappingKeyboard(%d), MappingPointer(%d)]",
			           event->request, MappingModifier, MappingKeyboard, MappingPointer);
			return FALSE;
	}
}

static BOOL xf_event_ClientMessage(xfContext* xfc, const XClientMessageEvent* event, BOOL app)
{
	if ((event->message_type == xfc->WM_PROTOCOLS) &&
	    ((Atom)event->data.l[0] == xfc->WM_DELETE_WINDOW))
	{
		if (app)
		{
			BOOL rc = TRUE;
			xfAppWindow* appWindow = xf_AppWindowFromX11Window(xfc, event->window, FALSE);

			if (appWindow)
				rc = xf_rail_send_client_system_command(xfc, appWindow->windowId, SC_CLOSE);
			xf_rail_return_window(appWindow, FALSE, FALSE);
			return rc;
		}
		else
		{
			WLog_Print(xfc->log, WLOG_TRACE, "Main window closed");
			return FALSE;
		}
	}

	return TRUE;
}

static BOOL xf_event_EnterNotify(xfContext* xfc, const XEnterWindowEvent* event, BOOL app)
{
	if (!app)
	{
		if (!xfc->window)
			return FALSE;

		xfc->mouse_active = TRUE;

		if (xfc->fullscreen)
			XSetInputFocus(xfc->display, xfc->window->handle, RevertToPointerRoot, CurrentTime);

		if (xfc->focused)
			xf_grab_kbd(xfc);
	}
	else
	{
		xfAppWindow* appWindow = xf_AppWindowFromX11Window(xfc, event->window, FALSE);

		/* keep track of which window has focus so that we can apply pointer updates */
		xfc->appWindow = appWindow;
		xf_rail_return_window(appWindow, FALSE, FALSE);
	}

	return TRUE;
}

static BOOL xf_event_LeaveNotify(xfContext* xfc, const XLeaveWindowEvent* event, BOOL app)
{
	if (event->mode == NotifyGrab || event->mode == NotifyUngrab)
		return TRUE;
	if (!app)
	{
		xfc->mouse_active = FALSE;
		XUngrabKeyboard(xfc->display, CurrentTime);
	}
	else
	{
		xfAppWindow* appWindow = xf_AppWindowFromX11Window(xfc, event->window, FALSE);

		/* keep track of which window has focus so that we can apply pointer updates */
		if (xfc->appWindow == appWindow)
			xfc->appWindow = nullptr;
		xf_rail_return_window(appWindow, FALSE, FALSE);
	}
	return TRUE;
}

static BOOL xf_event_ConfigureNotify(xfContext* xfc, const XConfigureEvent* event, BOOL app)
{
	xfAppWindow* appWindow = nullptr;

	WINPR_ASSERT(xfc);
	WINPR_ASSERT(event);

	const rdpSettings* settings = xfc->common.context.settings;
	WINPR_ASSERT(settings);

	WLog_Print(xfc->log, WLOG_DEBUG, "x=%" PRId32 ", y=%" PRId32 ", w=%" PRId32 ", h=%" PRId32,
	           event->x, event->y, event->width, event->height);

	if (!app)
	{
		if (!xfc->window)
			return FALSE;

		if (xfc->window->left != event->x)
			xfc->window->left = event->x;

		if (xfc->window->top != event->y)
			xfc->window->top = event->y;

		if (xfc->window->width != event->width || xfc->window->height != event->height)
		{
			xfc->window->width = event->width;
			xfc->window->height = event->height;
#ifdef WITH_XRENDER
			xfc->offset_x = 0;
			xfc->offset_y = 0;

			if (freerdp_settings_get_bool(settings, FreeRDP_SmartSizing) ||
			    freerdp_settings_get_bool(settings, FreeRDP_MultiTouchGestures))
			{
				xfc->scaledWidth = xfc->window->width;
				xfc->scaledHeight = xfc->window->height;
				xf_draw_screen(
				    xfc, 0, 0,
				    WINPR_ASSERTING_INT_CAST(
				        int32_t, freerdp_settings_get_uint32(settings, FreeRDP_DesktopWidth)),
				    WINPR_ASSERTING_INT_CAST(
				        int32_t, freerdp_settings_get_uint32(settings, FreeRDP_DesktopHeight)));
			}
			else
			{
				xfc->scaledWidth = WINPR_ASSERTING_INT_CAST(
				    int, freerdp_settings_get_uint32(settings, FreeRDP_DesktopWidth));
				xfc->scaledHeight = WINPR_ASSERTING_INT_CAST(
				    int, freerdp_settings_get_uint32(settings, FreeRDP_DesktopHeight));
			}

#endif
		}

		if (freerdp_settings_get_bool(settings, FreeRDP_DynamicResolutionUpdate))
		{
			const int alignedWidth = (xfc->window->width / 2) * 2;
			const int alignedHeight = (xfc->window->height / 2) * 2;
			/* ask the server to resize using the display channel */
			xf_disp_handle_configureNotify(xfc, alignedWidth, alignedHeight);
		}
	}
	else
	{
		BOOL redraw = FALSE;
		UINT64 windowId = 0;
		UINT32 surfaceId = 0;
		appWindow = xf_AppWindowFromX11Window(xfc, event->window, FALSE);

		if (appWindow)
		{
			if (!xf_rail_update_configure_geometry(xfc, appWindow, event))
			{
				xf_rail_return_window(appWindow, FALSE, FALSE);
				return TRUE;
			}

			/*
			 * Additional checks for not in a local move and not ignoring configure to send
			 * position update to server, also should the window not be focused then do not
			 * send to server yet (i.e. resizing using window decoration).
			 * The server will be updated when the window gets refocused.
			 */
			if (appWindow->decorations)
			{
				/* moving resizing using window decoration */
				xf_rail_adjust_position(xfc, appWindow, &redraw);
			}
			else
			{
				if ((!event->send_event || appWindow->local_move.state == LMS_NOT_ACTIVE) &&
				    !appWindow->rail_ignore_configure && xfc->focused)
					xf_rail_adjust_position(xfc, appWindow, &redraw);
			}
			redraw |= appWindow->surfaceStale;
			windowId = appWindow->windowId;
			surfaceId = appWindow->surfaceId;
		}
		xf_rail_return_window(appWindow, FALSE, FALSE);
		if (redraw)
			xf_AppWindowRepaintFromSurface(xfc, windowId, surfaceId, FALSE, FALSE);
	}
	return xf_pointer_update_scale(xfc);
}

static BOOL xf_event_MapNotify(xfContext* xfc, const XMapEvent* event, BOOL app)
{
	WINPR_ASSERT(xfc);
	if (!app)
	{
		if (!gdi_send_suppress_output(xfc->common.context.gdi, FALSE))
			return FALSE;
	}
	else
	{
		xfAppWindow* appWindow = xf_AppWindowFromX11Window(xfc, event->window, FALSE);

		if (appWindow)
		{
			/* local restore event */
			/* This is now handled as part of the PropertyNotify
			 * Doing this here would inhibit the ability to restore a maximized window
			 * that is minimized back to the maximized state
			 */
			// xf_rail_send_client_system_command(xfc, appWindow->windowId, SC_RESTORE);
			appWindow->is_mapped = TRUE;
			if (appWindow->stateGeometryPending)
				xf_rail_schedule_geometry(xfc, appWindow, 0);
			xf_UpdateWindowInputRegion(xfc, appWindow);
			if (appWindow->surfaceStale)
			{
				const UINT64 windowId = appWindow->windowId;
				const UINT32 surfaceId = appWindow->surfaceId;
				xf_rail_return_window(appWindow, FALSE, FALSE);
				return xf_AppWindowRepaintFromSurface(xfc, windowId, surfaceId, FALSE, FALSE);
			}
		}
		xf_rail_return_window(appWindow, FALSE, FALSE);
	}

	return TRUE;
}

static BOOL xf_event_UnmapNotify(xfContext* xfc, const XUnmapEvent* event, BOOL app)
{
	WINPR_ASSERT(xfc);
	WINPR_ASSERT(event);

	if (!app)
		xf_keyboard_release_all_keypress(xfc);

	if (!app)
		return gdi_send_suppress_output(xfc->common.context.gdi, TRUE);

	{
		xfAppWindow* appWindow = xf_AppWindowFromX11Window(xfc, event->window, FALSE);

		if (appWindow)
		{
			appWindow->is_mapped = FALSE;
			xf_UpdateWindowInputRegion(xfc, appWindow);
		}
		xf_rail_return_window(appWindow, FALSE, FALSE);
	}

	return TRUE;
}

static BOOL xf_event_PropertyNotify(xfContext* xfc, const XPropertyEvent* event, BOOL app)
{
	BOOL rc = TRUE;
	WINPR_ASSERT(xfc);
	WINPR_ASSERT(event);

	const Window root = DefaultRootWindow(xfc->display);
	if ((event->window == root) &&
	    ((event->atom == xfc->NET_WORKAREA) || (event->atom == xfc->NET_CURRENT_DESKTOP)))
	{
		if (xfc->remote_app && xfc->rail)
			return xf_rail_schedule_workarea(xfc);
	}

	/*
	 * This section handles sending the appropriate commands to the rail server
	 * when the window has been minimized, maximized, restored locally
	 * ie. not using the buttons on the rail window itself
	 */
	if (((event->atom == xfc->NET_WM_STATE) && (event->state != PropertyDelete)) ||
	    ((event->atom == xfc->WM_STATE) && (event->state != PropertyDelete)))
	{
		BOOL status = FALSE;
		BOOL minimized = FALSE;
		BOOL minimizedChanged = FALSE;
		BOOL fullscreen = FALSE;
		unsigned long nitems = 0;
		unsigned long bytes = 0;
		unsigned char* prop = nullptr;
		xfAppWindow* appWindow = nullptr;

		if (app)
		{
			appWindow = xf_AppWindowFromX11Window(xfc, event->window, FALSE);

			if (!appWindow)
				goto fail;
		}

		if (event->atom == xfc->NET_WM_STATE)
		{
			status = xf_GetWindowProperty(xfc, event->window, xfc->NET_WM_STATE, 12, &nitems,
			                              &bytes, &prop);

			if (status)
			{
				if (appWindow)
				{
					appWindow->maxVert = FALSE;
					appWindow->maxHorz = FALSE;
				}
				for (unsigned long i = 0; i < nitems; i++)
				{
					if ((Atom)WINPR_PACKED_ALIGN_CAST(UINT16**, prop)[i] ==
					    xfc->NET_WM_STATE_FULLSCREEN)
						fullscreen = TRUE;
					if ((Atom)(WINPR_PACKED_ALIGN_CAST(UINT16**, prop))[i] ==
					    Logging_XInternAtom(xfc->log, xfc->display, "_NET_WM_STATE_MAXIMIZED_VERT",
					                        False))
					{
						if (appWindow)
							appWindow->maxVert = TRUE;
					}

					if ((Atom)(WINPR_PACKED_ALIGN_CAST(UINT16**, prop)[i]) ==
					    Logging_XInternAtom(xfc->log, xfc->display, "_NET_WM_STATE_MAXIMIZED_HORZ",
					                        False))
					{
						if (appWindow)
							appWindow->maxHorz = TRUE;
					}
				}

				XFree(prop);

				if (appWindow && appWindow->rail_fullscreen_normalizing)
				{
					if (!fullscreen && appWindow->maxVert && appWindow->maxHorz)
					{
						/* Normal maximized state has been restored. */
						appWindow->rail_fullscreen_normalizing = FALSE;
					}
					else
					{
						/* Ignore all transient WM states produced while Cinnamon
						 * transitions from legacy fullscreen back to maximized. */
						if (fullscreen)
							xf_SendClientEvent(xfc, appWindow->handle, xfc->NET_WM_STATE, 4,
							                   NET_WM_STATE_REMOVE, xfc->NET_WM_STATE_FULLSCREEN, 0,
							                   0);

						if (!appWindow->maxVert || !appWindow->maxHorz)
							xf_SendClientEvent(xfc, appWindow->handle, xfc->NET_WM_STATE, 4,
							                   NET_WM_STATE_ADD, xfc->NET_WM_STATE_MAXIMIZED_VERT,
							                   xfc->NET_WM_STATE_MAXIMIZED_HORZ, 0);

						goto fail;
					}
				}
				else if (appWindow && fullscreen &&
				         (appWindow->rail_state == WINDOW_SHOW_MAXIMIZED))
				{
					/* Cinnamon/Muffin incorrectly turns the server-driven RAIL
					 * maximize resize into fullscreen. Normalize this over the
					 * following PropertyNotify events without feeding transient
					 * states back to the RAIL server. */
					appWindow->rail_fullscreen_normalizing = TRUE;

					xf_SendClientEvent(xfc, appWindow->handle, xfc->NET_WM_STATE, 4,
					                   NET_WM_STATE_REMOVE, xfc->NET_WM_STATE_FULLSCREEN, 0, 0);

					if (!appWindow->maxVert || !appWindow->maxHorz)
						xf_SendClientEvent(xfc, appWindow->handle, xfc->NET_WM_STATE, 4,
						                   NET_WM_STATE_ADD, xfc->NET_WM_STATE_MAXIMIZED_VERT,
						                   xfc->NET_WM_STATE_MAXIMIZED_HORZ, 0);

					goto fail;
				}
			}
		}

		if (event->atom == xfc->WM_STATE)
		{
			status =
			    xf_GetWindowProperty(xfc, event->window, xfc->WM_STATE, 1, &nitems, &bytes, &prop);

			if (status)
			{
				/* If the window is in the iconic state */
				if (((UINT32)*prop == 3) && !IsGnome())
				{
					minimized = TRUE;
					if (appWindow)
						appWindow->minimized = TRUE;
				}
				else
				{
					minimized = FALSE;
					if (appWindow)
						appWindow->minimized = FALSE;
				}

				minimizedChanged = TRUE;
				XFree(prop);
			}
		}

		if (app)
		{
			WINPR_ASSERT(appWindow);
			/* Local focus/normal-state notifications can precede the server's
			 * restored bounds. Do not report the minimized placeholder back. */
			if ((appWindow->rail_state == WINDOW_SHOW_MINIMIZED) && !appWindow->minimized)
				xf_rail_begin_state_transition(xfc, appWindow);
			if (appWindow->maxVert && appWindow->maxHorz && !appWindow->minimized)
			{
				if (appWindow->rail_state != WINDOW_SHOW_MAXIMIZED)
				{
					appWindow->rail_state = WINDOW_SHOW_MAXIMIZED;
					rc = xf_rail_send_client_system_command(xfc, appWindow->windowId, SC_MAXIMIZE);
				}
			}
			else if (appWindow->minimized)
			{
				if (appWindow->rail_state != WINDOW_SHOW_MINIMIZED)
				{
					appWindow->rail_state = WINDOW_SHOW_MINIMIZED;
					rc = xf_rail_send_client_system_command(xfc, appWindow->windowId, SC_MINIMIZE);
				}
			}
			else
			{
				if (appWindow->rail_state != WINDOW_SHOW && appWindow->rail_state != WINDOW_HIDE)
				{
					appWindow->rail_state = WINDOW_SHOW;
					rc = xf_rail_send_client_system_command(xfc, appWindow->windowId, SC_RESTORE);
				}
			}
		}
		else if (minimizedChanged)
			rc = gdi_send_suppress_output(xfc->common.context.gdi, minimized);

	fail:
		xf_rail_return_window(appWindow, FALSE, FALSE);
	}

	return rc;
}

BOOL xf_event_suppress_events(xfContext* xfc, xfAppWindow* appWindow, const XEvent* event)
{
	if (!xfc->remote_app)
		return FALSE;

	if (((event->type == UnmapNotify) && (event->xunmap.window == appWindow->handle)) ||
	    ((event->type == DestroyNotify) && (event->xdestroywindow.window == appWindow->handle)))
	{
		/* Discard completion work when its drawable disappears. */
		appWindow->local_move.state = LMS_NOT_ACTIVE;
		appWindow->local_move.completionPending = FALSE;
		appWindow->configureGeometryPending = FALSE;
		appWindow->windowGeometryPending = FALSE;
		appWindow->serverConfigure = FALSE;
		appWindow->serverMoveActive = FALSE;
		appWindow->localMoveGeometryTime = 0;
		appWindow->visibilityShapeDeferred = FALSE;
		if (xfc->railLocalMoveWindowId == appWindow->windowId)
			xfc->railLocalMoveWindowId = 0;
		if (event->type == UnmapNotify)
			xf_UpdateWindowVisibilityRects(xfc, appWindow);
		return FALSE;
	}

	switch (appWindow->local_move.state)
	{
		case LMS_NOT_ACTIVE:

			/* No local move in progress, nothing to do */

			/* Prevent Configure from happening during indeterminant state of Horz or Vert Max only
			 */
			if ((event->type == ConfigureNotify) && appWindow->rail_ignore_configure)
			{
				appWindow->rail_ignore_configure = FALSE;
				return TRUE;
			}

			break;

		case LMS_STARTING:

			/* Local move initiated by RDP server, but we have not yet seen any updates from the X
			 * server */
			switch (event->type)
			{
				case ConfigureNotify:
					/* Starting to see move events from the X server. Local move is now in progress.
					 */
					appWindow->local_move.state = LMS_ACTIVE;
					/* Allow these events to be processed during move to keep our state up to date.
					 */
					break;

				default:
					break;
			}
			/* A window manager may send no configure until pointer release.
			 * Starting and active gestures therefore share completion rules. */
			WINPR_FALLTHROUGH

		case LMS_ACTIVE:

			/* Local move is in progress */
			switch (event->type)
			{
				case ButtonRelease:
					/* Core and XI2 can describe the same physical release. The
					 * selected XI2 path completes it in the generic handler. */
					if (xfc->xi_event || xfc->xi_rawevent)
						return TRUE;
					if (event->xbutton.button == Button1)
					{
						/* end_local_move sends the single RDP release itself. */
						return xf_rail_end_local_move(xfc, appWindow);
					}
					return TRUE;

				case KeyPress:
					if ((appWindow->local_move.direction == NET_WM_MOVERESIZE_MOVE_KEYBOARD) ||
					    (appWindow->local_move.direction == NET_WM_MOVERESIZE_SIZE_KEYBOARD))
					{
						XKeyEvent keyEvent = event->xkey;
						const KeySym key = XLookupKeysym(&keyEvent, 0);
						if ((key == XK_Return) || (key == XK_KP_Enter))
						{
							if (!xf_rail_end_local_move(xfc, appWindow))
							{
								/* Suppression is not an error return. Consume a failed
								 * completion and terminate through the connection path. */
								appWindow->local_move.completionPending = FALSE;
								appWindow->local_move.state = LMS_TERMINATING;
								appWindow->localMoveGeometryTime = 0;
								xf_rail_cancel_geometry(xfc, appWindow);
								WLog_Print(xfc->log, WLOG_ERROR,
								           "Failed to complete keyboard window move");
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
					{
						XKeyEvent keyEvent = event->xkey;
						return !IsModifierKey(XLookupKeysym(&keyEvent, 0));
					}

				case KeyRelease:
					/* Balance keys already sent before the WM took the pointer grab. */
					return FALSE;

				case ConfigureNotify:
				case VisibilityNotify:
				case PropertyNotify:
				case Expose:
				case GravityNotify:
					/* Keep us up to date on position */
					break;

				default:
					/* Motion, crossings, grab/focus changes and unrelated buttons
					 * are normal during local moves. They must neither synthesize
					 * an early RDP button-up nor escape to the remote application. */
					return TRUE;
			}

			break;

		case LMS_TERMINATING:
			/* Already sent RDP end move to server. Allow events to pass. */
			break;
		default:
			break;
	}

	return FALSE;
}

BOOL xf_event_process(freerdp* instance, const XEvent* event)
{
	BOOL status = TRUE;

	WINPR_ASSERT(instance);
	WINPR_ASSERT(event);

	xfContext* xfc = (xfContext*)instance->context;
	WINPR_ASSERT(xfc);
	if (!xf_reconnect_event(xfc, event))
		return FALSE;

	rdpSettings* settings = xfc->common.context.settings;
	WINPR_ASSERT(settings);

	if (xfc->remote_app && xfc->railWindows && xf_WindowInputAncestorEvent(xfc, event))
		return TRUE;
	if (xfc->remote_app && xfc->railLocalMoveWindowId)
	{
		BOOL handled = FALSE;
		BOOL rc = TRUE;
		WLog_Print(xfc->log, WLOG_TRACE,
		           "[rail-geometry] local move event owner=0x%08" PRIx64 " target=0x%08lX type=%d",
		           xfc->railLocalMoveWindowId, event->xany.window, event->type);
		if (!xfc->xi_event && !xfc->xi_rawevent &&
		    ((event->type == ButtonPress) || (event->type == ButtonRelease)))
			rc =
			    xf_event_local_move_pointer(xfc, event->type, (int)event->xbutton.button, TRUE,
			                                event->xbutton.x_root, event->xbutton.y_root, &handled);
		else if (!xfc->xi_event && !xfc->xi_rawevent && (event->type == MotionNotify))
			rc = xf_event_local_move_pointer(xfc, MotionNotify, 0, TRUE, event->xmotion.x_root,
			                                 event->xmotion.y_root, &handled);
		else if (((event->type == EnterNotify) || (event->type == LeaveNotify)) &&
		         (event->xcrossing.mode == NotifyUngrab))
			rc = xf_event_local_move_pointer(xfc, 0, 0, TRUE, event->xcrossing.x_root,
			                                 event->xcrossing.y_root, &handled);
		else if ((event->type == FocusIn) || (event->type == FocusOut))
		{
			if (event->type == FocusIn)
				xf_keyboard_reconcile(xfc);
			rc = xf_event_local_move_pointer(xfc, event->type, 0, FALSE, 0, 0, &handled);
		}
		if (!rc || handled)
			return rc;
	}

	if (xfc->remote_app)
	{
		Window target = event->xany.window;
		if (event->type == ConfigureNotify)
			target = event->xconfigure.window;
		else if (event->type == MapNotify)
			target = event->xmap.window;
		else if (event->type == UnmapNotify)
			target = event->xunmap.window;
		else if (event->type == DestroyNotify)
			target = event->xdestroywindow.window;
		xfAppWindow* appWindow = xf_AppWindowFromX11Window(xfc, target, TRUE);

		if (appWindow)
		{
			if (appWindow->inputHandle && (target == appWindow->inputHandle) &&
			    (event->type != MotionNotify) && (event->type != ButtonPress) &&
			    (event->type != ButtonRelease) && (event->type != EnterNotify) &&
			    (event->type != LeaveNotify))
			{
				/* Auxiliary mapping/configure events are not application geometry. */
				xf_rail_return_window(appWindow, FALSE, TRUE);
				return TRUE;
			}
			/* Update "current" window for cursor change orders */
			xfc->appWindow = appWindow;

			const BOOL rc = xf_event_suppress_events(xfc, appWindow, event);
			xf_rail_return_window(appWindow, FALSE, TRUE);
			if (rc)
				return TRUE;
		}
	}

	if (xfc->window)
	{
		xfFloatbar* floatbar = xfc->window->floatbar;
		if (xf_floatbar_check_event(floatbar, event))
		{
			xf_floatbar_event_process(floatbar, event);
			return TRUE;
		}

		if (xf_floatbar_is_locked(floatbar))
		{
			/* Filter input events, floatbar is locked do not forward anything to the session */
			switch (event->type)
			{
				case MotionNotify:
				case ButtonPress:
				case ButtonRelease:
				case KeyPress:
				case KeyRelease:
				case FocusIn:
				case FocusOut:
				case EnterNotify:
				case LeaveNotify:
					return TRUE;
				default:
					break;
			}
		}
	}

	xf_event_execute_action_script(xfc, event);

	if (event->type != MotionNotify)
	{
		WLog_Print(xfc->log, WLOG_TRACE, "%s Event(%d): wnd=0x%08lX", x11_event_string(event->type),
		           event->type, (unsigned long)event->xany.window);
	}

	switch (event->type)
	{
		case Expose:
			status = xf_event_Expose(xfc, &event->xexpose, xfc->remote_app);
			break;

		case VisibilityNotify:
			status = xf_event_VisibilityNotify(xfc, &event->xvisibility, xfc->remote_app);
			break;

		case MotionNotify:
			status = xf_event_MotionNotify(xfc, &event->xmotion, xfc->remote_app);
			break;

		case ButtonPress:
			status = xf_event_ButtonPress(xfc, &event->xbutton, xfc->remote_app);
			break;

		case ButtonRelease:
			status = xf_event_ButtonRelease(xfc, &event->xbutton, xfc->remote_app);
			break;

		case KeyPress:
			status = xf_event_KeyPress(xfc, &event->xkey, xfc->remote_app);
			break;

		case KeyRelease:
			status = xf_event_KeyReleaseOrIgnore(xfc, &event->xkey, xfc->remote_app);
			break;

		case FocusIn:
			status = xf_event_FocusIn(xfc, &event->xfocus, xfc->remote_app);
			break;

		case FocusOut:
			status = xf_event_FocusOut(xfc, &event->xfocus, xfc->remote_app);
			break;

		case EnterNotify:
			status = xf_event_EnterNotify(xfc, &event->xcrossing, xfc->remote_app);
			break;

		case LeaveNotify:
			status = xf_event_LeaveNotify(xfc, &event->xcrossing, xfc->remote_app);
			break;

		case NoExpose:
			break;

		case GraphicsExpose:
			break;

		case ConfigureNotify:
			status = xf_event_ConfigureNotify(xfc, &event->xconfigure, xfc->remote_app);
			break;

		case MapNotify:
			status = xf_event_MapNotify(xfc, &event->xmap, xfc->remote_app);
			break;

		case UnmapNotify:
			status = xf_event_UnmapNotify(xfc, &event->xunmap, xfc->remote_app);
			break;

		case ReparentNotify:
			if (xfc->remote_app)
			{
				xfAppWindow* owner = xf_AppWindowFromX11Window(xfc, event->xreparent.window, TRUE);
				if (owner)
					xf_UpdateWindowInputRegion(xfc, owner);
				xf_rail_return_window(owner, FALSE, TRUE);
			}
			break;

		case MappingNotify:
			status = xf_event_MappingNotify(xfc, &event->xmapping, xfc->remote_app);
			break;

		case ClientMessage:
			status = xf_event_ClientMessage(xfc, &event->xclient, xfc->remote_app);
			break;

		case PropertyNotify:
			status = xf_event_PropertyNotify(xfc, &event->xproperty, xfc->remote_app);
			break;

		default:
			if (freerdp_settings_get_bool(settings, FreeRDP_SupportDisplayControl))
				xf_disp_handle_xevent(xfc, event);

			break;
	}

	xfWindow* window = xfc->window;
	xfFloatbar* floatbar = nullptr;
	if (window)
		floatbar = window->floatbar;

	xf_cliprdr_handle_xevent(xfc, event);
	if (!xf_floatbar_check_event(floatbar, event) && !xf_floatbar_is_locked(floatbar))
	{
		if (xf_input_handle_event(xfc, event) < 0)
			return FALSE;
	}

	LogDynAndXSync(xfc->log, xfc->display, FALSE);
	return status;
}

BOOL xf_generic_RawButtonEvent_(xfContext* xfc, int button, BOOL app, BOOL down, const char* file,
                                const char* fkt, size_t line)
{
	UINT16 flags = 0;

	if (WLog_IsLevelActive(xfc->log, mouseLogLevel))
		WLog_PrintTextMessage(xfc->log, mouseLogLevel, line, file, fkt,
		                      "%s: button=%d, app=%d, down=%d", __func__, button, app, down);

	if (app || (button < 0))
		return FALSE;

	for (size_t i = 0; i < ARRAYSIZE(xfc->button_map); i++)
	{
		const button_map* cur = &xfc->button_map[i];

		if (cur->button == (UINT32)button)
		{
			flags = cur->flags;
			break;
		}
	}

	if (flags != 0)
	{
		if (flags & (PTR_FLAGS_WHEEL | PTR_FLAGS_HWHEEL))
		{
			if (down)
			{
				if (!xf_keyboard_flush_deferred_alt(xfc))
					return FALSE;
				freerdp_client_send_wheel_event(&xfc->common, flags);
			}
		}
		else
		{
			BOOL extended = FALSE;

			if (flags & (PTR_XFLAGS_BUTTON1 | PTR_XFLAGS_BUTTON2))
			{
				extended = TRUE;

				if (down)
					flags |= PTR_XFLAGS_DOWN;
			}
			else if (flags & (PTR_FLAGS_BUTTON1 | PTR_FLAGS_BUTTON2 | PTR_FLAGS_BUTTON3))
			{
				if (down)
					flags |= PTR_FLAGS_DOWN;
			}

			if (!xf_keyboard_flush_deferred_alt(xfc))
				return FALSE;
			if (extended)
				freerdp_client_send_extended_button_event(&xfc->common, TRUE, flags, 0, 0);
			else
				freerdp_client_send_button_event(&xfc->common, TRUE, flags, 0, 0);
		}
	}

	return TRUE;
}

BOOL xf_event_update_screen(freerdp* instance)
{
	WINPR_ASSERT(instance);

	xfContext* xfc = (xfContext*)instance->context;
	WINPR_ASSERT(xfc);

	if (!xfc->exposeRequested)
		return TRUE;
	xfc->exposeRequested = false;

	if (!xfc->remote_app)
	{
		if (xfc->common.context.gdi->gfx)
		{
			xf_OutputExpose(xfc, WINPR_ASSERTING_INT_CAST(uint32_t, xfc->exposedArea.x),
			                WINPR_ASSERTING_INT_CAST(uint32_t, xfc->exposedArea.y),
			                WINPR_ASSERTING_INT_CAST(uint32_t, xfc->exposedArea.w),
			                WINPR_ASSERTING_INT_CAST(uint32_t, xfc->exposedArea.h));
			return TRUE;
		}
		xf_draw_screen(xfc, xfc->exposedArea.x, xfc->exposedArea.y, xfc->exposedArea.w,
		               xfc->exposedArea.h);
	}
	else
	{
		BOOL redraw = FALSE;
		UINT32 surfaceId = 0;
		UINT64 windowId = 0;
		xfAppWindow* appWindow = xf_AppWindowFromX11Window(xfc, xfc->exposedWindow, FALSE);
		if (appWindow)
		{
			redraw = xf_UpdateWindowArea(xfc, appWindow, xfc->exposedArea.x, xfc->exposedArea.y,
			                             xfc->exposedArea.w, xfc->exposedArea.h);
			surfaceId = appWindow->surfaceId;
			windowId = appWindow->windowId;
		}
		xf_rail_return_window(appWindow, FALSE, FALSE);
		if (redraw)
			xf_AppWindowRepaintFromSurface(xfc, windowId, surfaceId, FALSE, FALSE);
	}
	return TRUE;
}
