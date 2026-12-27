/* FreeRDP: Licensed under the Apache License, Version 2.0. */
#include <freerdp/config.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <X11/Xutil.h>
#include <X11/keysym.h>
#include <freerdp/client.h>
#include <freerdp/input.h>
#include <freerdp/window.h>
#include <winpr/environment.h>
#include <winpr/sysinfo.h>
#include "../xfreerdp.h"
#include "../xf_event.h"
#include "../xf_rail.h"

/* Run the real event loop and RAIL window callbacks with windows of a real X server. The test
 * replaces the connection: channel orders wait in a queue until the main loop runs again, input is
 * written at once. So the trace shows what the server gets in which order:
 * A<id> activate, M window move, C<command> system command, K key, B button, W wheel */

#define CHECK(condition)                                                          \
	do                                                                            \
	{                                                                             \
		if (!(condition))                                                         \
		{                                                                         \
			(void)fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #condition); \
			goto out;                                                             \
		}                                                                         \
	} while (0)

#define EXPECT(expected)                                                                  \
	do                                                                                    \
	{                                                                                     \
		const BOOL same = strcmp(wire, (expected)) == 0;                                  \
		if (!same)                                                                        \
			(void)fprintf(stderr, "%s:%d: expected '%s', got '%s'\n", __FILE__, __LINE__, \
			              (expected), wire);                                              \
		wire[0] = '\0';                                                                   \
		if (!same)                                                                        \
			goto out;                                                                     \
	} while (0)

static char wire[256];
static char queue[16][16];
static size_t queued;
static BOOL failOrder;
static UINT64 clockMs = 1000;

UINT64 winpr_GetTickCount64NS(void)
{
	return clockMs * 1000000ULL;
}

static void written(const char* what)
{
	const size_t used = strlen(wire);
	(void)_snprintf(&wire[used], sizeof(wire) - used, "%s%s", used ? " " : "", what);
}

WINPR_ATTR_NODISCARD WINPR_ATTR_FORMAT_ARG(1, 2) static UINT enqueue(const char* fmt, ...)
{
	va_list ap = WINPR_C_ARRAY_INIT;
	if (failOrder || (queued >= ARRAYSIZE(queue)))
		return ERROR_INTERNAL_ERROR;
	va_start(ap, fmt);
	(void)vsnprintf(queue[queued++], sizeof(queue[0]), fmt, ap);
	va_end(ap);
	return CHANNEL_RC_OK;
}

BOOL freerdp_input_send_keyboard_event_ex(WINPR_ATTR_UNUSED rdpInput* input, BOOL down,
                                          WINPR_ATTR_UNUSED BOOL repeat,
                                          WINPR_ATTR_UNUSED UINT32 rdp_scancode)
{
	if (down)
		written("K");
	return TRUE;
}

BOOL freerdp_client_send_button_event(WINPR_ATTR_UNUSED rdpClientContext* cctx,
                                      WINPR_ATTR_UNUSED BOOL relative, UINT16 mflags,
                                      WINPR_ATTR_UNUSED INT32 x, WINPR_ATTR_UNUSED INT32 y)
{
	written((mflags & PTR_FLAGS_DOWN) ? "B+" : "B-");
	return TRUE;
}

BOOL freerdp_client_send_wheel_event(WINPR_ATTR_UNUSED rdpClientContext* cctx,
                                     WINPR_ATTR_UNUSED UINT16 mflags)
{
	written("W");
	return TRUE;
}

WINPR_ATTR_NODISCARD
static UINT send_activate(WINPR_ATTR_UNUSED RailClientContext* rail,
                          const RAIL_ACTIVATE_ORDER* order)
{
	return enqueue("%s%" PRIX32, order->enabled ? "A" : "deactivate", order->windowId);
}

WINPR_ATTR_NODISCARD
static UINT send_move(WINPR_ATTR_UNUSED RailClientContext* rail,
                      WINPR_ATTR_UNUSED const RAIL_WINDOW_MOVE_ORDER* order)
{
	return enqueue("M");
}

WINPR_ATTR_NODISCARD
static UINT send_command(WINPR_ATTR_UNUSED RailClientContext* rail,
                         const RAIL_SYSCOMMAND_ORDER* order)
{
	return enqueue("C%" PRIX16, order->command);
}

static int ignore_error(WINPR_ATTR_UNUSED Display* display, WINPR_ATTR_UNUSED XErrorEvent* error)
{
	return 0;
}

/* Server side: window and desktop orders */

WINPR_ATTR_NODISCARD
static BOOL server_window(xfContext* xfc, UINT32 id, UINT32 flags, UINT32 owner, UINT32 style,
                          UINT32 exStyle)
{
	const WINDOW_ORDER_INFO info = { .windowId = id,
		                             .fieldFlags = WINDOW_ORDER_TYPE_WINDOW | flags };
	const WINDOW_STATE_ORDER state = { .ownerWindowId = owner,
		                               .style = style,
		                               .extendedStyle = exStyle,
		                               .windowWidth = 100,
		                               .windowHeight = 100,
		                               .showState = WINDOW_SHOW };
	rdpContext* context = &xfc->common.context;
	return context->update->window->WindowUpdate(context, &info, &state);
}

WINPR_ATTR_NODISCARD
static BOOL server_active(xfContext* xfc, UINT32 id)
{
	const WINDOW_ORDER_INFO info = { .fieldFlags = WINDOW_ORDER_TYPE_DESKTOP |
		                                           WINDOW_ORDER_FIELD_DESKTOP_ACTIVE_WND };
	const MONITORED_DESKTOP_ORDER desktop = { .activeWindowId = id };
	rdpContext* context = &xfc->common.context;
	return context->update->window->MonitoredDesktop(context, &info, &desktop);
}

WINPR_ATTR_NODISCARD
static BOOL server_delete(xfContext* xfc, UINT32 id)
{
	const WINDOW_ORDER_INFO info = { .windowId = id };
	rdpContext* context = &xfc->common.context;
	return context->update->window->WindowDelete(context, &info);
}

/* Like the main loop, until nothing is left to do but to wait */
WINPR_ATTR_NODISCARD
static BOOL run(xfContext* xfc)
{
	do
	{
		for (size_t i = 0; i < queued; i++)
			written(queue[i]);
		queued = 0;
		if (!xf_process_x_events(xfc->common.context.instance))
			return FALSE;
	} while (queued > 0);
	return TRUE;
}

WINPR_ATTR_NODISCARD
static BOOL wait_ms(xfContext* xfc, UINT32 ms)
{
	clockMs += ms;
	return run(xfc);
}

/* Local side: X11 events */

WINPR_ATTR_NODISCARD
static Window handle_of(xfContext* xfc, UINT32 id)
{
	const xfAppWindow* appWindow = xf_rail_get_window(xfc, id, TRUE, TRUE);
	return appWindow ? appWindow->handle : None;
}

WINPR_ATTR_NODISCARD
static BOOL post(xfContext* xfc, UINT32 id, int type, int detail)
{
	XEvent event = WINPR_C_ARRAY_INIT;
	event.xany.type = type;
	event.xany.display = xfc->display;
	event.xany.window = handle_of(xfc, id);
	switch (type)
	{
		case FocusIn:
		case FocusOut:
			event.xfocus.mode = detail;
			break;
		case ButtonPress:
		case ButtonRelease:
			event.xbutton.button = (unsigned)detail;
			break;
		case KeyPress:
		case KeyRelease:
			event.xkey.keycode = XKeysymToKeycode(xfc->display, XK_f);
			break;
		case MapNotify:
			event.xmap.window = event.xany.window;
			break;
		case UnmapNotify:
			event.xunmap.window = event.xany.window;
			break;
		case PropertyNotify:
			event.xproperty.atom = xfc->WM_STATE;
			break;
		default:
			break;
	}

	/* Append it: there is only a function to put an event in front of the others */
	XEvent events[16] = WINPR_C_ARRAY_INIT;
	size_t count = 0;
	while (XPending(xfc->display) > 0)
	{
		if (count >= ARRAYSIZE(events))
			return FALSE;
		XNextEvent(xfc->display, &events[count++]);
	}
	XPutBackEvent(xfc->display, &event);
	while (count > 0)
		XPutBackEvent(xfc->display, &events[--count]);
	return TRUE;
}

WINPR_ATTR_NODISCARD
static BOOL dispatch(xfContext* xfc, UINT32 id, int type, int detail)
{
	return post(xfc, id, type, detail) && run(xfc);
}

/* The window manager changes WM_STATE: 1 normal, 3 iconic */
WINPR_ATTR_NODISCARD
static BOOL wm_state(xfContext* xfc, UINT32 id, long state)
{
	long data[] = { state, None };
	XChangeProperty(xfc->display, handle_of(xfc, id), xfc->WM_STATE, xfc->WM_STATE, 32,
	                PropModeReplace, (const unsigned char*)data, ARRAYSIZE(data));
	return dispatch(xfc, id, PropertyNotify, 0);
}

#define FOCUS(id) CHECK(dispatch(xfc, (id), FocusIn, NotifyNormal))
#define KEY(id) CHECK(dispatch(xfc, (id), KeyPress, 0))
#define CLICK(id) CHECK(dispatch(xfc, (id), ButtonPress, Button1))
#define REPORT(id) CHECK(server_active(xfc, (id)) && run(xfc))
#define WAIT(ms) CHECK(wait_ms(xfc, (ms)))
/* Without an order, long after the last one */
#define OWN_ACCOUNT(id) \
	do                  \
	{                   \
		WAIT(1000);     \
		REPORT(id);     \
	} while (0)

static const UINT32 normal = WS_VISIBLE | WS_CAPTION | WS_SYSMENU | WS_SIZEBOX;
static const UINT32 dialog = WS_VISIBLE | WS_CAPTION | WS_SYSMENU | WS_POPUP;
static const UINT32 popup = WS_VISIBLE | WS_POPUP;

WINPR_ATTR_NODISCARD
static BOOL create_window(xfContext* xfc, UINT32 id, UINT32 owner, UINT32 style, UINT32 exStyle)
{
	const UINT32 flags = WINDOW_ORDER_STATE_NEW | WINDOW_ORDER_FIELD_OWNER |
	                     WINDOW_ORDER_FIELD_STYLE | WINDOW_ORDER_FIELD_SHOW |
	                     WINDOW_ORDER_FIELD_WND_SIZE | WINDOW_ORDER_FIELD_WND_OFFSET;
	if (!server_window(xfc, id, flags, owner, style, exStyle))
		return FALSE;
	/* Only the events of the test */
	XSelectInput(xfc->display, handle_of(xfc, id), NoEventMask);
	XSync(xfc->display, True);
	return dispatch(xfc, id, MapNotify, 0);
}

WINPR_ATTR_NODISCARD
static BOOL set_style(xfContext* xfc, UINT32 id, UINT32 style)
{
	return server_window(xfc, id, WINDOW_ORDER_FIELD_STYLE, 0, style, 0);
}

WINPR_ATTR_NODISCARD
static BOOL test_switch(xfContext* xfc)
{
	BOOL rc = FALSE;
	CHECK(create_window(xfc, 0x1, 0, normal, 0));
	CHECK(create_window(xfc, 0x2, 0, normal, 0));
	OWN_ACCOUNT(0x1);

	/* Off by default */
	xfc->appActivate = FALSE;
	FOCUS(0x2);
	CLICK(0x2);
	KEY(0x2);
	EXPECT("B+ K");
	xfc->appActivate = TRUE;

	/* No repeat for the active window, and nothing when the focus leaves */
	OWN_ACCOUNT(0x2);
	FOCUS(0x2);
	CHECK(dispatch(xfc, 0x2, FocusOut, NotifyNormal));
	EXPECT("");

	/* A grab is no switch, but the end of a grab can be the only event of one */
	CHECK(dispatch(xfc, 0x1, FocusIn, NotifyGrab));
	EXPECT("");
	CHECK(dispatch(xfc, 0x1, FocusIn, NotifyUngrab));
	EXPECT("A1");
	REPORT(0x1);

	/* No active window, or one that is not known here */
	REPORT(0);
	FOCUS(0x1);
	EXPECT("A1");
	REPORT(UINT32_MAX);
	EXPECT("");
	REPORT(0x1);
	REPORT(UINT32_MAX);
	FOCUS(0x1);
	EXPECT("A1");
	REPORT(0x1);

	/* Not while the window is hidden */
	CHECK(dispatch(xfc, 0x2, UnmapNotify, 0));
	FOCUS(0x2);
	EXPECT("");
	CHECK(dispatch(xfc, 0x2, MapNotify, 0));

	/* A lost connection is left to the main loop */
	failOrder = TRUE;
	FOCUS(0x2);
	KEY(0x2);
	failOrder = FALSE;
	EXPECT("K");
	FOCUS(0x2);
	EXPECT("A2");
	REPORT(0x2);

	/* The id of a deleted window can return */
	CHECK(server_delete(xfc, 0x2));
	CHECK(create_window(xfc, 0x2, 0, normal, 0));
	FOCUS(0x2);
	EXPECT("A2");
	REPORT(0x2);
	rc = TRUE;
out:
	return rc;
}

/* Input waits for the report of the server */
WINPR_ATTR_NODISCARD
static BOOL test_input(xfContext* xfc)
{
	BOOL rc = FALSE;
	OWN_ACCOUNT(0x1);
	CHECK(xf_rail_get_activation_timeout(xfc) == INFINITE);

	/* A key right behind the switch */
	CHECK(send_move(nullptr, nullptr) == CHANNEL_RC_OK);
	CHECK(post(xfc, 0x2, FocusIn, NotifyNormal));
	KEY(0x2);
	EXPECT("M A2");
	CHECK(xfc->railInputHeld);
	WAIT(10);
	CHECK(xf_rail_get_activation_timeout(xfc) == 65);
	REPORT(0x1);
	EXPECT("");
	REPORT(0x2);
	EXPECT("K");
	CHECK(!xfc->railInputHeld);
	WAIT(40);
	CHECK(xf_rail_get_activation_timeout(xfc) == INFINITE);
	KEY(0x2);
	EXPECT("K");

	/* What follows an event that waits is not processed before it */
	CHECK(post(xfc, 0x1, FocusIn, NotifyNormal));
	CHECK(post(xfc, 0x1, KeyPress, 0));
	CHECK(post(xfc, 0x2, FocusIn, NotifyNormal));
	KEY(0x2);
	EXPECT("A1");
	REPORT(0x1);
	EXPECT("K A2");
	REPORT(0x2);
	EXPECT("K");

	/* A click activates as well, release and wheel do not */
	WAIT(40);
	CHECK(dispatch(xfc, 0x1, ButtonPress, Button4));
	EXPECT("W");
	CLICK(0x1);
	CHECK(dispatch(xfc, 0x1, ButtonRelease, Button1));
	EXPECT("A1");
	/* Clicks wait 40 ms longer than keys, and the keys behind them as well */
	REPORT(0x1);
	KEY(0x1);
	WAIT(39);
	EXPECT("");
	CHECK(xf_rail_get_activation_timeout(xfc) == 1);
	WAIT(1);
	EXPECT("B+ B- K");
	CHECK(xf_rail_get_activation_timeout(xfc) == INFINITE);
	CLICK(0x1);
	EXPECT("B+");
	CHECK(dispatch(xfc, 0x2, ButtonRelease, Button1));
	EXPECT("B-");

	/* The click arrives before the focus that it causes: a single order */
	CLICK(0x2);
	FOCUS(0x2);
	EXPECT("A2");
	REPORT(0x2);
	WAIT(40);
	EXPECT("B+");

	/* The wheel and the release of a button wait like the rest */
	FOCUS(0x1);
	CHECK(dispatch(xfc, 0x1, ButtonPress, Button4));
	CLICK(0x1);
	EXPECT("A1");
	REPORT(0x1);
	WAIT(40);
	EXPECT("W B+");
	FOCUS(0x2);
	CHECK(dispatch(xfc, 0x2, ButtonRelease, Button1));
	EXPECT("A2");
	REPORT(0x2);
	WAIT(40);
	EXPECT("B-");

	/* Not without RemoteApp windows, e.g. for a logon message */
	FOCUS(0x1);
	KEY(0x1);
	EXPECT("A1");
	xfc->remote_app = FALSE;
	CHECK(run(xfc));
	xfc->remote_app = TRUE;
	EXPECT("K");
	CHECK(!xfc->railInputHeld);
	REPORT(0x1);
	rc = TRUE;
out:
	return rc;
}

/* An order is dropped, or no report comes */
WINPR_ATTR_NODISCARD
static BOOL test_unanswered(xfContext* xfc)
{
	BOOL rc = FALSE;
	OWN_ACCOUNT(0x2);

	/* It is repeated once, also without input */
	FOCUS(0x1);
	EXPECT("A1");
	WAIT(74);
	EXPECT("");
	WAIT(1);
	EXPECT("A1");
	KEY(0x1);
	EXPECT("");
	REPORT(0x1);
	EXPECT("K");

	/* Then the input goes on. Another event of the window changes nothing. */
	FOCUS(0x2);
	EXPECT("A2");
	WAIT(75);
	FOCUS(0x2);
	KEY(0x2);
	CLICK(0x2);
	EXPECT("A2");
	WAIT(74);
	EXPECT("");
	WAIT(1);
	EXPECT("K A2");
	WAIT(75);
	WAIT(75);
	EXPECT("A2 B+");
	CHECK(xf_rail_get_activation_timeout(xfc) == INFINITE);
	/* Input was sent since the last order, a menu can be open */
	WAIT(1000);
	KEY(0x2);
	EXPECT("K");

	/* The first key after the limit sends the order again, once. Releases and the wheel do not. */
	FOCUS(0x1);
	WAIT(75);
	WAIT(75);
	EXPECT("A1 A1");
	REPORT(0x4);
	FOCUS(0x1);
	WAIT(75);
	WAIT(75);
	EXPECT("A1 A1");
	CHECK(dispatch(xfc, 0x1, KeyRelease, 0));
	EXPECT("");
	KEY(0x1);
	EXPECT("A1");
	WAIT(75);
	KEY(0x1);
	EXPECT("A1");
	WAIT(75);
	EXPECT("K K");
	KEY(0x1);
	EXPECT("K");
	FOCUS(0x1);
	WAIT(75);
	WAIT(75);
	EXPECT("A1 A1");
	CHECK(dispatch(xfc, 0x1, ButtonPress, Button4));
	EXPECT("W");
	FOCUS(0x1);
	WAIT(75);
	WAIT(75);
	EXPECT("A1 A1");
	KEY(0x1);
	EXPECT("A1");
	REPORT(0x1);
	EXPECT("K");
	FOCUS(0x2);
	WAIT(75);
	WAIT(75);
	EXPECT("A2 A2");

	/* The request is still open: the next switch does not trust the last report */
	FOCUS(0x1);
	EXPECT("A1");
	WAIT(75);
	WAIT(75);
	EXPECT("A1");
	/* The first report was right: the window was active all the time */
	FOCUS(0x1);
	EXPECT("");
	CHECK(xf_rail_get_activation_timeout(xfc) == INFINITE);

	/* The report can come after the limit */
	FOCUS(0x2);
	WAIT(75);
	WAIT(75);
	EXPECT("A2 A2");
	WAIT(600);
	REPORT(0x2);
	FOCUS(0x2);
	KEY(0x2);
	EXPECT("K");

	/* The window is deleted while input waits for it */
	CHECK(create_window(xfc, 0x3, 0, normal, 0));
	FOCUS(0x3);
	KEY(0x3);
	EXPECT("A3");
	CHECK(server_delete(xfc, 0x3) && run(xfc));
	EXPECT("K");
	FOCUS(0x2);
	EXPECT("");
	WAIT(75);
	EXPECT("");
	CHECK(xf_rail_get_activation_timeout(xfc) == INFINITE);
	rc = TRUE;
out:
	return rc;
}

/* Several windows are wanted one after the other: the last one wins */
WINPR_ATTR_NODISCARD
static BOOL test_order(xfContext* xfc)
{
	BOOL rc = FALSE;
	CHECK(create_window(xfc, 0x3, 0, normal, 0));
	CHECK(create_window(xfc, 0x4, 0, normal, 0));
	OWN_ACCOUNT(0x1);

	/* There and back: the report of 0x1 is outdated. The second order is dropped. */
	FOCUS(0x2);
	FOCUS(0x1);
	KEY(0x1);
	EXPECT("A2 A1");
	REPORT(0x1);
	EXPECT("");
	REPORT(0x2);
	EXPECT("A1");
	REPORT(0x1);
	EXPECT("K");

	/* The other window can still become active for some time */
	WAIT(999);
	REPORT(0x2);
	EXPECT("A1");
	REPORT(0x1);

	/* The first report ends the wait, the second is corrected */
	WAIT(1000);
	FOCUS(0x2);
	FOCUS(0x3);
	KEY(0x3);
	EXPECT("A2 A3");
	REPORT(0x3);
	EXPECT("K");
	KEY(0x3);
	CLICK(0x3);
	EXPECT("K");
	REPORT(0x2);
	KEY(0x3);
	EXPECT("A3");
	WAIT(75);
	EXPECT("A3");
	REPORT(0x3);
	WAIT(40);
	EXPECT("B+ K");

	/* A few times only */
	for (int i = 0; i < 6; i++)
	{
		REPORT(0x2);
		REPORT(0x3);
	}
	EXPECT("A3 A3 A3");
	WAIT(40);
	CHECK(xf_rail_get_activation_timeout(xfc) == INFINITE);

	/* The last report is repeated with each change of the window list, e.g. for a new menu */
	WAIT(1000);
	FOCUS(0x2);
	REPORT(0x2);
	FOCUS(0x1);
	EXPECT("A2 A1");
	REPORT(0x2);
	EXPECT("");
	WAIT(75);
	WAIT(75);
	EXPECT("A1");
	REPORT(0x2);
	EXPECT("");
	REPORT(0x1);

	/* The server activates a window on its own account: one that was not ordered, or not lately. A
	 * key does not change this. */
	WAIT(1000);
	REPORT(0x4);
	KEY(0x1);
	EXPECT("K");
	REPORT(0x1);
	REPORT(0x4);
	EXPECT("");
	OWN_ACCOUNT(0x2);
	EXPECT("");
	FOCUS(0x4);
	REPORT(0x4);
	EXPECT("A4");
	REPORT(0x3);
	FOCUS(0x3);
	OWN_ACCOUNT(0x4);
	EXPECT("");

	/* The window that was wanted last cannot be activated any more */
	WAIT(1000);
	FOCUS(0x1);
	FOCUS(0x2);
	EXPECT("A1 A2");
	CHECK(dispatch(xfc, 0x2, UnmapNotify, 0));
	KEY(0x2);
	EXPECT("");
	REPORT(0x1);
	EXPECT("K");
	CHECK(xf_rail_get_activation_timeout(xfc) == INFINITE);
	CHECK(dispatch(xfc, 0x2, MapNotify, 0));
	FOCUS(0x1);
	FOCUS(0x2);
	EXPECT("A2");
	CHECK(dispatch(xfc, 0x2, UnmapNotify, 0));
	WAIT(75);
	EXPECT("");
	CHECK(dispatch(xfc, 0x2, MapNotify, 0));

	/* Or is deleted */
	WAIT(1000);
	FOCUS(0x3);
	FOCUS(0x4);
	EXPECT("A3 A4");
	CHECK(server_delete(xfc, 0x4));
	REPORT(0x3);
	EXPECT("");
	rc = TRUE;
out:
	return rc;
}

/* Reports of a real server right after the connection, in milliseconds after the first focus. The
 * order that was given first takes effect last, after an answer ... */
WINPR_ATTR_NODISCARD
static BOOL test_late_answered(xfContext* xfc)
{
	BOOL rc = FALSE;
	CHECK(create_window(xfc, 0x41, 0, normal, 0));
	CHECK(create_window(xfc, 0x42, 0, normal, 0));
	CHECK(create_window(xfc, 0x43, 0x42, dialog, 0));
	OWN_ACCOUNT(0x41);

	FOCUS(0x42);
	WAIT(6);
	FOCUS(0x43);
	WAIT(70);
	WAIT(70);
	REPORT(0x43); /* 146 */
	WAIT(11);
	wire[0] = '\0';
	REPORT(0x42);
	EXPECT("A43");
	KEY(0x43);
	EXPECT("");
	REPORT(0x43);
	EXPECT("K");
	rc = TRUE;
out:
	return rc;
}

/* ... and without one */
WINPR_ATTR_NODISCARD
static BOOL test_late_unanswered(xfContext* xfc)
{
	BOOL rc = FALSE;
	CHECK(create_window(xfc, 0x51, 0, normal, 0));
	CHECK(create_window(xfc, 0x52, 0, normal, 0));
	CHECK(create_window(xfc, 0x53, 0x52, dialog, 0));
	OWN_ACCOUNT(UINT32_MAX);

	FOCUS(0x51);
	WAIT(4);
	FOCUS(0x52);
	WAIT(19);
	REPORT(0x51); /* 23 */
	WAIT(7);
	FOCUS(0x53);
	REPORT(0x51); /* 30 */
	WAIT(75);
	WAIT(31);
	REPORT(0x51); /* 136 */
	WAIT(75);
	WAIT(162);
	REPORT(UINT32_MAX); /* 373 */
	WAIT(12);
	wire[0] = '\0';
	REPORT(0x51);
	EXPECT("A53");
	KEY(0x53);
	EXPECT("");
	REPORT(0x53);
	EXPECT("K");
	rc = TRUE;
out:
	return rc;
}

/* A new connection, all windows are gone */
WINPR_ATTR_NODISCARD
static BOOL reconnect(xfContext* xfc)
{
	RailClientContext* rail = xfc->rail;
	clockMs += 5000;
	xf_rail_uninit(xfc, rail);
	return xf_rail_init(xfc, rail);
}

/* Logged as well: after the connection the server drops all orders for some time */
WINPR_ATTR_NODISCARD
static BOOL test_start_dropped(xfContext* xfc)
{
	BOOL rc = FALSE;
	CHECK(reconnect(xfc));
	CHECK(create_window(xfc, 0x61, 0, normal, 0));
	CHECK(create_window(xfc, 0x62, 0, normal, 0));
	CHECK(create_window(xfc, 0x63, 0x61, dialog, 0));
	REPORT(UINT32_MAX);

	FOCUS(0x62);
	WAIT(4);
	FOCUS(0x63);
	WAIT(19);
	FOCUS(0x61);
	EXPECT("A62 A63 A61");
	WAIT(5);
	REPORT(0x62); /* 28 */
	EXPECT("A61");
	WAIT(15);
	REPORT(0x62); /* 43 */
	EXPECT("");
	WAIT(60);
	EXPECT("A61"); /* 103 */
	/* It is repeated for a second, with and without input */
	for (int i = 0; i < 6; i++)
		WAIT(75);
	EXPECT("A61 A61 A61 A61 A61 A61"); /* 553 */
	KEY(0x61);
	for (int i = 0; i < 3; i++)
		WAIT(75);
	EXPECT("A61 A61 A61"); /* 778 */
	WAIT(146);
	EXPECT("A61"); /* 924 */
	WAIT(76);
	EXPECT("K"); /* 1000 */
	CHECK(xf_rail_get_activation_timeout(xfc) == INFINITE);
	rc = TRUE;
out:
	return rc;
}

/* The key came 6 s after such a start and went to the wrong window */
WINPR_ATTR_NODISCARD
static BOOL test_start_key(xfContext* xfc)
{
	BOOL rc = FALSE;
	CHECK(reconnect(xfc));
	CHECK(create_window(xfc, 0x61, 0, normal, 0));
	CHECK(create_window(xfc, 0x62, 0, normal, 0));
	CHECK(create_window(xfc, 0x63, 0x61, dialog, 0));
	CHECK(set_style(xfc, 0x61, normal | WS_DISABLED));
	OWN_ACCOUNT(0x63);

	FOCUS(0x62);
	WAIT(10);
	FOCUS(0x63);
	WAIT(13);
	FOCUS(0x61);
	EXPECT("A62 A63");
	WAIT(62); /* 85 */
	EXPECT("A63");
	WAIT(7);
	REPORT(0x62); /* 92 */
	EXPECT("A63");
	WAIT(30);
	REPORT(0x62); /* 122 */
	for (int i = 0; i < 80; i++)
		WAIT(75);
	wire[0] = '\0';
	KEY(0x61);
	EXPECT("A63");
	REPORT(0x63);
	EXPECT("K");
	rc = TRUE;
out:
	return rc;
}

/* An early key was sent after 150 ms, but the window became active up to 430 ms after it */
WINPR_ATTR_NODISCARD
static BOOL test_start_early_key(xfContext* xfc)
{
	BOOL rc = FALSE;
	CHECK(reconnect(xfc));
	CHECK(create_window(xfc, 0x61, 0, normal, 0));
	CHECK(create_window(xfc, 0x62, 0, normal, 0));
	REPORT(UINT32_MAX);

	FOCUS(0x61);
	WAIT(8);
	FOCUS(0x62);
	for (int i = 0; i < 4; i++)
		WAIT(68); /* 280 */
	wire[0] = '\0';
	KEY(0x62);
	for (int i = 0; i < 6; i++)
		WAIT(70); /* 700 */
	CHECK(strchr(wire, 'K') == nullptr);
	wire[0] = '\0';
	REPORT(0x62);
	EXPECT("K");

	/* A later switch waits no longer than 150 ms */
	WAIT(300);
	FOCUS(0x61);
	KEY(0x61);
	WAIT(75);
	WAIT(75);
	EXPECT("A61 A61 K");
	rc = TRUE;
out:
	return rc;
}

/* Also then the limit is 150 ms if the window was active before: probably it still is */
WINPR_ATTR_NODISCARD
static BOOL test_start_back(xfContext* xfc)
{
	BOOL rc = FALSE;
	CHECK(reconnect(xfc));
	CHECK(create_window(xfc, 0x61, 0, normal, 0));
	CHECK(create_window(xfc, 0x62, 0, normal, 0));
	REPORT(0x61);

	FOCUS(0x62);
	FOCUS(0x61);
	KEY(0x61);
	EXPECT("A62 A61");
	WAIT(75);
	EXPECT("A61");
	WAIT(75);
	EXPECT("K");
	CHECK(xf_rail_get_activation_timeout(xfc) == INFINITE);
	REPORT(0x62);
	EXPECT("A61");
	REPORT(0x61);
	rc = TRUE;
out:
	return rc;
}

/* Logged as well: a program opens a dialog itself. It is active and needs no order, but then the
 * order for the other program takes effect. */
WINPR_ATTR_NODISCARD
static BOOL test_own_dialog(xfContext* xfc)
{
	BOOL rc = FALSE;
	CHECK(reconnect(xfc));
	CHECK(create_window(xfc, 0x61, 0, normal, 0));
	CHECK(create_window(xfc, 0x62, 0, normal, 0));
	REPORT(UINT32_MAX);

	FOCUS(0x61);
	WAIT(10);
	FOCUS(0x62);
	EXPECT("A61 A62");
	WAIT(21);
	REPORT(0x61); /* 31 */
	EXPECT("A62");
	WAIT(56);
	REPORT(0x61); /* 87 */
	WAIT(20);
	EXPECT("A62"); /* 107 */
	WAIT(20);
	CHECK(set_style(xfc, 0x61, normal | WS_DISABLED)); /* 127 */
	WAIT(28);
	FOCUS(0x61); /* 155 */
	EXPECT("A61");
	CHECK(create_window(xfc, 0x63, 0x61, dialog, 0));
	WAIT(22);
	REPORT(0x63); /* 177 */
	WAIT(1);
	FOCUS(0x63);
	EXPECT("");
	WAIT(34);
	REPORT(0x62); /* 212 */
	EXPECT("A63");
	KEY(0x63);
	EXPECT("");
	REPORT(0x63);
	EXPECT("K");

	/* The user closes it at once: its owner is reported before it is gone */
	CHECK(set_style(xfc, 0x61, normal));
	REPORT(0x61);
	EXPECT("A63");
	CHECK(server_delete(xfc, 0x63) && run(xfc));
	FOCUS(0x61);
	KEY(0x61);
	EXPECT("K");
	WAIT(75);
	EXPECT("");
	CHECK(xf_rail_get_activation_timeout(xfc) == INFINITE);
	rc = TRUE;
out:
	return rc;
}

/* ... or the one for its own main window, which it has disabled */
WINPR_ATTR_NODISCARD
static BOOL test_own_dialog_owner(xfContext* xfc)
{
	BOOL rc = FALSE;
	CHECK(reconnect(xfc));
	CHECK(create_window(xfc, 0x61, 0, normal, 0));
	CHECK(create_window(xfc, 0x62, 0, normal, 0));
	CHECK(create_window(xfc, 0x64, 0, normal, 0));
	REPORT(UINT32_MAX);

	FOCUS(0x61);
	WAIT(6);
	FOCUS(0x62);
	EXPECT("A61 A62");
	WAIT(74);
	REPORT(0x62); /* 80 */
	REPORT(0x61);
	EXPECT("A62");
	WAIT(75);
	EXPECT("A62"); /* 155 */
	WAIT(29);
	CHECK(set_style(xfc, 0x61, normal | WS_DISABLED)); /* 184 */
	WAIT(19);
	FOCUS(0x61); /* 203 */
	EXPECT("A61");
	WAIT(18);
	REPORT(0x62); /* 221 */
	EXPECT("A61");
	CHECK(create_window(xfc, 0x63, 0x61, dialog, 0));
	WAIT(1);
	REPORT(0x63); /* 222 */
	WAIT(3);
	FOCUS(0x63);
	EXPECT("");
	WAIT(40);
	REPORT(0x61); /* 265 */
	EXPECT("A63");
	KEY(0x63);
	EXPECT("");
	REPORT(0x63);
	EXPECT("K");

	/* Leave it alone if the program activates a window that was not ordered, or not lately */
	REPORT(0x64);
	EXPECT("");
	FOCUS(0x64);
	OWN_ACCOUNT(0x61);
	KEY(0x64);
	EXPECT("K");
	CHECK(xf_rail_get_activation_timeout(xfc) == INFINITE);
	rc = TRUE;
out:
	return rc;
}

/* A search window belongs to the main window. If it was wanted before, its report is no answer. */
WINPR_ATTR_NODISCARD
static BOOL test_search_window(xfContext* xfc)
{
	BOOL rc = FALSE;
	CHECK(create_window(xfc, 0x71, 0, normal, 0));
	CHECK(create_window(xfc, 0x72, 0, normal, 0));
	CHECK(create_window(xfc, 0x73, 0x71, dialog, 0));
	OWN_ACCOUNT(0x72);

	/* The second order is dropped */
	FOCUS(0x73);
	WAIT(3);
	FOCUS(0x71);
	KEY(0x71);
	WAIT(25);
	EXPECT("A73 A71");
	REPORT(0x73);
	EXPECT("A71");
	REPORT(0x71);
	EXPECT("K");

	/* The first one takes effect last */
	OWN_ACCOUNT(0x72);
	FOCUS(0x73);
	WAIT(3);
	FOCUS(0x71);
	EXPECT("A73 A71");
	REPORT(0x71);
	WAIT(100);
	REPORT(0x73);
	KEY(0x71);
	EXPECT("A71");
	REPORT(0x71);
	EXPECT("K");

	/* Also after the last correction it is none */
	for (int i = 0; i < 3; i++)
	{
		REPORT(0x73);
		REPORT(0x71);
	}
	EXPECT("A71 A71 A71");
	WAIT(40);
	REPORT(0x73);
	EXPECT("");
	CHECK(xf_rail_get_activation_timeout(xfc) == INFINITE);

	/* The program itself opens it again, long after the order: then it is an answer */
	OWN_ACCOUNT(0x72);
	FOCUS(0x71);
	KEY(0x71);
	EXPECT("A71");
	REPORT(0x73);
	EXPECT("K");
	rc = TRUE;
out:
	return rc;
}

WINPR_ATTR_NODISCARD
static BOOL test_popup(xfContext* xfc)
{
	BOOL rc = FALSE;
	CHECK(create_window(xfc, 0x11, 0, normal, 0));
	CHECK(create_window(xfc, 0x12, 0, normal, 0));
	CHECK(create_window(xfc, 0x13, 0x11, popup, 0));
	CHECK(create_window(xfc, 0x14, 0x13, popup, WS_EX_TOOLWINDOW));
	CHECK(create_window(xfc, 0x15, 0, normal, WS_EX_NOACTIVATE));
	CHECK(create_window(xfc, 0x16, 0x11, dialog, 0));
	OWN_ACCOUNT(0x11);

	/* Menus, tooltips and windows that refuse it are never activated */
	FOCUS(0x13);
	FOCUS(0x14);
	FOCUS(0x15);
	CLICK(0x14);
	EXPECT("B+");

	/* The open menu, or its submenu, of a window is not closed by its owner */
	REPORT(0x13);
	FOCUS(0x11);
	REPORT(0x14);
	FOCUS(0x11);
	EXPECT("");
	FOCUS(0x12);
	EXPECT("A12");
	/* The menu is about to be closed by the switch */
	FOCUS(0x11);
	EXPECT("A11");
	FOCUS(0x13);
	REPORT(0x12);
	EXPECT("A11");

	/* The server can activate a menu or dialog of the window instead */
	KEY(0x11);
	EXPECT("");
	REPORT(0x14);
	EXPECT("K");
	FOCUS(0x12);
	REPORT(0x12);
	FOCUS(0x11);
	EXPECT("A12 A11");
	KEY(0x11);
	REPORT(0x16);
	EXPECT("K");

	/* An owned dialog that is no popup does not keep its owner from being activated, and that it
	 * is still active is no answer */
	FOCUS(0x11);
	KEY(0x11);
	REPORT(0x16);
	EXPECT("A11");
	REPORT(0x11);
	EXPECT("K");

	/* A style can change */
	CHECK(set_style(xfc, 0x13, normal));
	FOCUS(0x13);
	EXPECT("A13");
	REPORT(0x13);

	/* Owner loops, unknown owners */
	CHECK(server_window(xfc, 0x13, WINDOW_ORDER_FIELD_OWNER, 0x14, 0, 0));
	OWN_ACCOUNT(0x14);
	FOCUS(0x11);
	KEY(0x11);
	REPORT(0x13);
	EXPECT("A11");
	REPORT(0x11);
	EXPECT("K");
	CHECK(server_window(xfc, 0x14, WINDOW_ORDER_FIELD_OWNER, 0x14, 0, 0));
	REPORT(0x14);
	FOCUS(0x11);
	EXPECT("A11");
	REPORT(0x11);
	CHECK(server_window(xfc, 0x14, WINDOW_ORDER_FIELD_OWNER, 0x99, 0, 0));
	REPORT(0x14);
	FOCUS(0x11);
	EXPECT("A11");
	REPORT(0x11);
	rc = TRUE;
out:
	return rc;
}

WINPR_ATTR_NODISCARD
static BOOL test_disabled(xfContext* xfc)
{
	BOOL rc = FALSE;
	CHECK(create_window(xfc, 0x21, 0, normal, 0));
	CHECK(create_window(xfc, 0x22, 0, normal, 0));
	CHECK(create_window(xfc, 0x23, 0x21, dialog, 0)); /* search window, stays enabled */
	OWN_ACCOUNT(0x23);
	CHECK(create_window(xfc, 0x24, 0x21, dialog, 0)); /* modal */
	OWN_ACCOUNT(0x24);
	CHECK(create_window(xfc, 0x25, 0x24, popup, 0)); /* drop-down list of it */
	CHECK(set_style(xfc, 0x21, normal | WS_DISABLED));

	/* The dialog has the input of the window it disables */
	FOCUS(0x21);
	EXPECT("");
	OWN_ACCOUNT(0x25);
	FOCUS(0x21);
	EXPECT("");
	REPORT(0x22);
	FOCUS(0x21);
	CLICK(0x21);
	EXPECT("A24");
	REPORT(0x24);
	WAIT(40);
	EXPECT("B+");

	/* A dialog of the dialog */
	CHECK(create_window(xfc, 0x26, 0x24, dialog, 0));
	OWN_ACCOUNT(0x26);
	CHECK(set_style(xfc, 0x24, dialog | WS_DISABLED));
	OWN_ACCOUNT(0x22);
	FOCUS(0x21);
	EXPECT("A26");
	REPORT(0x26);
	OWN_ACCOUNT(0x22);
	FOCUS(0x24);
	EXPECT("A26");
	REPORT(0x26);

	/* Not the disabled one, even if it was the last active one */
	OWN_ACCOUNT(0x24);
	OWN_ACCOUNT(0x22);
	FOCUS(0x21);
	EXPECT("A26");
	REPORT(0x26);

	/* No dialog known: keep the input away from the other application at least */
	CHECK(set_style(xfc, 0x22, normal | WS_DISABLED));
	FOCUS(0x22);
	EXPECT("A22");
	REPORT(0x22);

	/* An owner loop of a window that is not related to it */
	CHECK(create_window(xfc, 0x27, 0x28, dialog, 0));
	CHECK(create_window(xfc, 0x28, 0x27, dialog, 0));
	OWN_ACCOUNT(0x28);
	FOCUS(0x22);
	EXPECT("A22");
	REPORT(0x22);
	rc = TRUE;
out:
	return rc;
}

WINPR_ATTR_NODISCARD
static BOOL test_minimized(xfContext* xfc)
{
	BOOL rc = FALSE;
	CHECK(create_window(xfc, 0x31, 0, normal, 0));
	CHECK(create_window(xfc, 0x32, 0, normal, 0));
	OWN_ACCOUNT(0x31);
	CHECK(wm_state(xfc, 0x31, IconicState));
	EXPECT("CF020");
	CHECK(set_style(xfc, 0x31, normal | WS_MINIMIZE));
	OWN_ACCOUNT(0x32);

	/* The focus arrives first */
	FOCUS(0x31);
	EXPECT("");
	CHECK(wm_state(xfc, 0x31, NormalState));
	EXPECT("CF120 A31");
	REPORT(0x31);

	/* The restored state arrives first */
	OWN_ACCOUNT(0x32);
	FOCUS(0x32);
	CHECK(wm_state(xfc, 0x31, IconicState));
	CHECK(wm_state(xfc, 0x31, NormalState));
	FOCUS(0x31);
	EXPECT("CF020 CF120 A31");
	REPORT(0x31);

	/* Restored while another window is in use */
	OWN_ACCOUNT(0x32);
	FOCUS(0x32);
	CHECK(wm_state(xfc, 0x31, IconicState));
	CHECK(wm_state(xfc, 0x31, NormalState));
	EXPECT("CF020 CF120");
	rc = TRUE;
out:
	return rc;
}

int main(int argc, char* argv[])
{
	WINPR_UNUSED(argc);
	WINPR_UNUSED(argv);
	int result = 1;
	BOOL initialized = FALSE;
	xfContext context = WINPR_C_ARRAY_INIT;
	xfContext* xfc = &context;
	freerdp instance = WINPR_C_ARRAY_INIT;
	rdpInput input = WINPR_C_ARRAY_INIT;
	rdpGdi gdi = WINPR_C_ARRAY_INIT;
	RdpgfxClientContext gfx = WINPR_C_ARRAY_INIT;
	rdpWindowUpdate windows = WINPR_C_ARRAY_INIT;
	rdpUpdate update = { .window = &windows };
	RailClientContext rail = { .ClientActivate = send_activate,
		                       .ClientWindowMove = send_move,
		                       .ClientSystemCommand = send_command };
	Display* display = XOpenDisplay(nullptr);
	if (!display)
		return 77;
	/* Without a window manager some requests and unset atoms are invalid */
	(void)XSetErrorHandler(ignore_error);

	/* The client treats a minimized window differently on GNOME */
	CHECK(SetEnvironmentVariableA("DESKTOP_SESSION", nullptr));
	instance.context = &xfc->common.context;
	gdi.gfx = &gfx;
	xfc->common.context.instance = &instance;
	xfc->common.context.input = &input;
	xfc->common.context.gdi = &gdi;
	xfc->common.context.update = &update;
	xfc->common.context.settings = freerdp_settings_new(0);
	xfc->display = display;
	xfc->screen = DefaultScreenOfDisplay(display);
	xfc->screen_number = DefaultScreen(display);
	xfc->visual = DefaultVisual(display, xfc->screen_number);
	xfc->depth = DefaultDepth(display, xfc->screen_number);
	xfc->drawable = DefaultRootWindow(display);
	xfc->vscreen.area.right = 639;
	xfc->vscreen.area.bottom = 479;
	xfc->modifierMap = XGetModifierMapping(display);
	xfc->X11_KEYCODE_TO_VIRTUAL_SCANCODE[XKeysymToKeycode(display, XK_f)] = RDP_SCANCODE_KEY_F;
	xfc->button_map[0].button = Button1;
	xfc->button_map[0].flags = PTR_FLAGS_BUTTON1;
	xfc->button_map[1].button = Button4;
	xfc->button_map[1].flags = PTR_FLAGS_WHEEL | 120;
	xfc->detectable_autorepeat = TRUE;
	xfc->remote_app = TRUE;
	xfc->appActivate = TRUE;
	xfc->UseXThreads = TRUE;
	xfc->log = WLog_Get("com.freerdp.client.x11.test.activate");
	xfc->NET_WM_STATE = XInternAtom(display, "_NET_WM_STATE", False);
	xfc->WM_STATE = XInternAtom(display, "WM_STATE", False);
	CHECK(xfc->common.context.settings && xfc->modifierMap && xf_rail_init(xfc, &rail));
	initialized = TRUE;

	CHECK(test_switch(xfc));
	CHECK(test_input(xfc));
	CHECK(test_unanswered(xfc));
	CHECK(test_order(xfc));
	CHECK(test_late_answered(xfc));
	CHECK(test_late_unanswered(xfc));
	CHECK(test_start_dropped(xfc));
	CHECK(test_start_key(xfc));
	CHECK(test_start_early_key(xfc));
	CHECK(test_start_back(xfc));
	CHECK(test_own_dialog(xfc));
	CHECK(test_own_dialog_owner(xfc));
	CHECK(test_search_window(xfc));
	CHECK(test_popup(xfc));
	CHECK(test_disabled(xfc));
	CHECK(test_minimized(xfc));
	result = 0;
out:
	if (initialized)
		xf_rail_uninit(xfc, &rail);
	if (xfc->modifierMap)
		XFreeModifiermap(xfc->modifierMap);
	freerdp_settings_free(xfc->common.context.settings);
	XCloseDisplay(display);
	return result;
}
