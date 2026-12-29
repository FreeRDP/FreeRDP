/* FreeRDP: Licensed under the Apache License, Version 2.0. */
#include <freerdp/config.h>
#include <stdio.h>
#if defined(__linux__)
#include <sys/resource.h>
#endif
#include <X11/keysym.h>
#include <X11/Xutil.h>
#ifdef WITH_XEXT
#include <X11/extensions/shape.h>
#endif
#include <freerdp/window.h>
#include <winpr/collections.h>
#include <winpr/sysinfo.h>
#include "../xfreerdp.h"
#include "../xf_rail.h"
#include "../xf_window.h"
#include "../xf_event.h"

static xfAppWindow appWindow;
static unsigned translations;
static unsigned moves;
static unsigned xMoves;
static unsigned queuedWidth;
static unsigned queuedHeight;
static XConfigureEvent queuedGeometry;
static BOOL queuedGeometryValid;
static BOOL pixmapFailure;
static unsigned pixmapFrees;
static unsigned pixmapAllocations;
static UINT moveResult = CHANNEL_RC_OK;
static int rootX = 700;
static int rootY = 245;

/* Window ids are 32 bit on the wire, the client stores them in 64 bit. */
static UINT32 wire_id(const xfAppWindow* window)
{
	return WINPR_ASSERTING_INT_CAST(UINT32, window->windowId);
}

static Status querySuccess = 1;
static Window windowParent = 1;
static RAIL_WINDOW_MOVE_ORDER lastMove;
static unsigned releases;
static int releaseX;
static int releaseY;
static Bool pointerSuccess = True;
static unsigned int pointerMask;
static BOOL inputSuccess = TRUE;
static KeySym lookupKey = XK_Return;
static Status attributesSuccess = 1;
static Bool translateSuccess = True;
static unsigned attributeQueries;
static BOOL changingAttributes;
static int currentWidth = 500;
static int currentHeight = 420;
static BOOL explicitPointerPosition;
static int pointerX;
static int pointerY;
static XSizeHints sizeHints;
static unsigned activations;
static UINT activateResult = CHANNEL_RC_OK;
static unsigned inputSequence;
static unsigned activationSequence;
static unsigned channelFlushSequence;
static unsigned buttonSequence;
static unsigned aborts;
static unsigned keyReleases;
static unsigned clientMessages;
static long lastClientDirection;
static unsigned shapeRectangles;
static int shapeX;
static int shapeY;
static int shapeCount;

BOOL freerdp_abort_connect_context(rdpContext* context)
{
	WINPR_UNUSED(context);
	aborts++;
	return TRUE;
}

int freerdp_channels_process_pending_messages(freerdp* instance)
{
	WINPR_UNUSED(instance);
	channelFlushSequence = ++inputSequence;
	return 1;
}

/* There is no display: keep the handle mapping of the Xlib context in a small table. */
static struct
{
	XID handle;
	XContext context;
	XPointer data;
} handleContexts[4];

int XSaveContext(Display* display, XID rid, XContext context, const char* data)
{
	WINPR_UNUSED(display);
	size_t slot = ARRAYSIZE(handleContexts);
	for (size_t i = 0; i < ARRAYSIZE(handleContexts); i++)
	{
		if (handleContexts[i].data && (handleContexts[i].handle == rid) &&
		    (handleContexts[i].context == context))
		{
			slot = i;
			break;
		}
		if (!handleContexts[i].data && (slot == ARRAYSIZE(handleContexts)))
			slot = i;
	}
	if (slot == ARRAYSIZE(handleContexts))
		return XCNOMEM;
	handleContexts[slot].handle = rid;
	handleContexts[slot].context = context;
	handleContexts[slot].data = WINPR_CAST_CONST_PTR_AWAY(data, XPointer);
	return 0;
}

int XFindContext(Display* display, XID rid, XContext context, XPointer* data)
{
	WINPR_UNUSED(display);
	for (size_t i = 0; i < ARRAYSIZE(handleContexts); i++)
	{
		if (handleContexts[i].data && (handleContexts[i].handle == rid) &&
		    (handleContexts[i].context == context))
		{
			*data = handleContexts[i].data;
			return 0;
		}
	}
	return XCNOENT;
}

int XDeleteContext(Display* display, XID rid, XContext context)
{
	WINPR_UNUSED(display);
	for (size_t i = 0; i < ARRAYSIZE(handleContexts); i++)
	{
		if (handleContexts[i].data && (handleContexts[i].handle == rid) &&
		    (handleContexts[i].context == context))
		{
			handleContexts[i].handle = 0;
			handleContexts[i].context = 0;
			handleContexts[i].data = nullptr;
			return 0;
		}
	}
	return XCNOENT;
}

/* Fixture windows are mapped like xf_AppWindowCreate maps its managed handles. */
static BOOL map_window_handle(xfContext* xfc, xfAppWindow* window)
{
	return XSaveContext(xfc->display, window->handle, xfc->xfRail->windowContext,
	                    (const char*)window) == 0;
}

void XSetWMNormalHints(Display* display, Window window, XSizeHints* hints)
{
	WINPR_UNUSED(display);
	WINPR_UNUSED(window);
	sizeHints = *hints;
}

Status XGetWindowAttributes(Display* display, Window window, XWindowAttributes* attributes)
{
	WINPR_UNUSED(display);
	WINPR_UNUSED(window);
	attributeQueries++;
	*attributes = (XWindowAttributes){ .root = 1, .width = currentWidth, .height = currentHeight };
	if (changingAttributes)
		attributes->width += (int)(attributeQueries % 2);
	return attributesSuccess;
}

Bool XQueryPointer(Display* display, Window window, Window* root, Window* child, int* rx, int* ry,
                   int* cx, int* cy, unsigned int* mask)
{
	WINPR_UNUSED(display);
	WINPR_UNUSED(window);
	*root = *child = None;
	*rx = explicitPointerPosition ? pointerX : rootX;
	*ry = explicitPointerPosition ? pointerY : rootY;
	*cx = *cy = 0;
	*mask = pointerMask;
	return pointerSuccess;
}

KeySym XLookupKeysym(XKeyEvent* event, int index)
{
	WINPR_UNUSED(event);
	WINPR_UNUSED(index);
	return lookupKey;
}

BOOL freerdp_client_send_button_event(rdpClientContext* context, BOOL relative, UINT16 flags,
                                      INT32 x, INT32 y)
{
	WINPR_UNUSED(context);
	WINPR_UNUSED(relative);
	buttonSequence = ++inputSequence;
	if (flags == PTR_FLAGS_BUTTON1)
	{
		releases++;
		releaseX = x;
		releaseY = y;
	}
	return inputSuccess;
}

#define CHECK(condition)                                                          \
	do                                                                            \
	{                                                                             \
		if (!(condition))                                                         \
		{                                                                         \
			(void)fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #condition); \
			goto out;                                                             \
		}                                                                         \
	} while (0)

/* Exercise the actual configure/RAIL logic without an X server or RDP server. */
Status XQueryTree(Display* display, Window window, Window* root, Window* parent, Window** children,
                  unsigned int* count)
{
	WINPR_UNUSED(display);
	WINPR_UNUSED(window);
	*root = None;
	*parent = windowParent;
	*children = nullptr;
	*count = 0;
	return querySuccess;
}

Bool XTranslateCoordinates(Display* display, Window src, Window dst, int sx, int sy, int* x, int* y,
                           Window* child)
{
	WINPR_UNUSED(display);
	WINPR_UNUSED(src);
	WINPR_UNUSED(dst);
	WINPR_UNUSED(sx);
	WINPR_UNUSED(sy);
	translations++;
	*x = rootX;
	*y = rootY;
	*child = None;
	return translateSuccess;
}

Pixmap XCreatePixmap(Display* display, Drawable drawable, unsigned int width, unsigned int height,
                     unsigned int depth)
{
	pixmapAllocations++;
	WINPR_UNUSED(display);
	WINPR_UNUSED(drawable);
	WINPR_UNUSED(width);
	WINPR_UNUSED(height);
	WINPR_UNUSED(depth);
	return pixmapFailure ? 0 : 1;
}

int XFreePixmap(Display* display, Pixmap pixmap)
{
	pixmapFrees++;
	WINPR_UNUSED(display);
	WINPR_UNUSED(pixmap);
	return 1;
}

int XUngrabKeyboard(Display* display, Time time)
{
	WINPR_UNUSED(display);
	WINPR_UNUSED(time);
	return 1;
}

int XUngrabPointer(Display* display, Time time)
{
	WINPR_UNUSED(display);
	WINPR_UNUSED(time);
	return 1;
}

Status XSendEvent(Display* display, Window window, Bool propagate, long mask, XEvent* event)
{
	WINPR_UNUSED(display);
	WINPR_UNUSED(window);
	WINPR_UNUSED(propagate);
	WINPR_UNUSED(mask);
	clientMessages++;
	lastClientDirection = event->xclient.data.l[2];
	return 1;
}

BOOL freerdp_input_send_keyboard_event_ex(rdpInput* input, BOOL down, BOOL repeat,
                                          UINT32 rdp_scancode)
{
	WINPR_UNUSED(input);
	WINPR_UNUSED(repeat);
	WINPR_UNUSED(rdp_scancode);
	if (!down)
		keyReleases++;
	return TRUE;
}

#ifdef WITH_XEXT
void XShapeCombineRectangles(Display* display, Window window, int kind, int x, int y,
                             XRectangle* rectangles, int count, int operation, int ordering)
{
	WINPR_UNUSED(display);
	WINPR_UNUSED(window);
	WINPR_UNUSED(kind);
	WINPR_UNUSED(rectangles);
	WINPR_UNUSED(operation);
	WINPR_UNUSED(ordering);
	shapeRectangles++;
	shapeX = x;
	shapeY = y;
	shapeCount = count;
}

void XShapeCombineMask(Display* display, Window window, int kind, int x, int y, Pixmap pixmap,
                       int operation)
{
	WINPR_UNUSED(display);
	WINPR_UNUSED(window);
	WINPR_UNUSED(kind);
	WINPR_UNUSED(x);
	WINPR_UNUSED(y);
	WINPR_UNUSED(pixmap);
	WINPR_UNUSED(operation);
}
#endif

void XLockDisplay(Display* display)
{
	WINPR_UNUSED(display);
}

void XUnlockDisplay(Display* display)
{
	WINPR_UNUSED(display);
}

Bool XGetEventData(Display* display, XGenericEventCookie* cookie)
{
	WINPR_UNUSED(display);
	WINPR_UNUSED(cookie);
	return False;
}

void XFreeEventData(Display* display, XGenericEventCookie* cookie)
{
	WINPR_UNUSED(display);
	WINPR_UNUSED(cookie);
}

unsigned long XNextRequest(Display* display)
{
	WINPR_UNUSED(display);
	return 100;
}

int XSync(Display* display, Bool discard)
{
	WINPR_UNUSED(display);
	WINPR_UNUSED(discard);
	return 1;
}

int XMoveWindow(Display* display, Window window, int x, int y)
{
	xMoves++;
	if (!queuedGeometryValid)
	{
		queuedGeometry.width = appWindow.width;
		queuedGeometry.height = appWindow.height;
	}
	queuedGeometry.x = x;
	queuedGeometry.y = y;
	queuedGeometry.send_event = True;
	queuedGeometryValid = TRUE;
	WINPR_UNUSED(display);
	WINPR_UNUSED(window);
	return 1;
}

int XMoveResizeWindow(Display* display, Window window, int x, int y, unsigned int width,
                      unsigned int height)
{
	xMoves++;
	queuedWidth = width;
	queuedHeight = height;
	queuedGeometry = (XConfigureEvent){
		.send_event = True, .x = x, .y = y, .width = (int)width, .height = (int)height
	};
	queuedGeometryValid = TRUE;
	WINPR_UNUSED(display);
	WINPR_UNUSED(window);
	WINPR_UNUSED(width);
	WINPR_UNUSED(height);
	return 1;
}

static UINT sendMove(RailClientContext* rail, const RAIL_WINDOW_MOVE_ORDER* order)
{
	WINPR_UNUSED(rail);
	moves++;
	lastMove = *order;
	return moveResult;
}

static UINT sendActivate(RailClientContext* rail, const RAIL_ACTIVATE_ORDER* order)
{
	WINPR_UNUSED(rail);
	WINPR_ASSERT(order->enabled);
	WINPR_ASSERT(order->windowId == appWindow.windowId);
	activations++;
	activationSequence = ++inputSequence;
	return activateResult;
}

/* Legacy scenarios explicitly dispatch their manually staged batch now.
 * Deadline tests below use the production wait handle and flush directly. */
static void flush_fixture_geometry(xfContext* xfc)
{
	xf_rail_schedule_geometry(xfc, &appWindow, 0);
	xf_rail_flush_configure_geometry(xfc);
}

static BOOL acknowledge_window_request(xfContext* xfc)
{
	/* Coalesce the actual ordered X requests, never the client's desired tuple.
	 * XMoveWindow preserves the preceding size, including a queued resize.
	 * Clamping and refusal are modeled independently by the query fixtures. */
	if (!appWindow.windowGeometryPending)
	{
		queuedGeometryValid = FALSE;
		return TRUE;
	}
	if (!queuedGeometryValid)
		return FALSE;
	const XConfigureEvent accepted = queuedGeometry;
	queuedGeometryValid = FALSE;
	return xf_rail_update_configure_geometry(xfc, &appWindow, &accepted);
}

/* The WM has not answered a request of this order yet. */
static BOOL send_server_update(xfContext* xfc, const WINDOW_ORDER_INFO* info,
                               const WINDOW_STATE_ORDER* state)
{
	return xfc->common.context.update->window->WindowUpdate(&xfc->common.context, info, state);
}

static BOOL is_requested(int x, int y, int width, int height)
{
	const xfWindowGeometry* requested = &appWindow.requestedGeometry;
	return appWindow.windowGeometryPending && requested->x == x && requested->y == y &&
	       requested->width == width && requested->height == height;
}

static BOOL apply_server_update(rdpContext* context, const WINDOW_ORDER_INFO* info,
                                const WINDOW_STATE_ORDER* state)
{
	return context->update->window->WindowUpdate(context, info, state) &&
	       acknowledge_window_request((xfContext*)context);
}

static UINT complete_server_move(xfContext* xfc, const RAIL_LOCALMOVESIZE_ORDER* end)
{
	const UINT status = xfc->rail->ServerLocalMoveSize(xfc->rail, end);
	if ((status == CHANNEL_RC_OK) && !acknowledge_window_request(xfc))
		return ERROR_INTERNAL_ERROR;
	return status;
}

static BOOL adjust_local_geometry(xfContext* xfc, xfAppWindow* window, BOOL* redraw)
{
	/* Direct fixture assignments describe an independent local WM operation. */
	window->serverConfigure = FALSE;
	const BOOL result = xf_rail_adjust_position(xfc, window, redraw);
	const BOOL pending = window->windowGeometryPending;
	if (!acknowledge_window_request(xfc))
		return FALSE;
	if (pending)
		(void)xf_rail_adjust_position(xfc, window, redraw);
	if (redraw)
		*redraw |= window->surfaceStale;
	return result || pending;
}

static BOOL test_configure_snapshots(xfContext* xfc, XConfigureEvent* event)
{
	/* A queued server echo must use its snapshot, not a newer XTranslate result. */
	CHECK(xf_rail_update_configure_geometry(xfc, &appWindow, event));
	CHECK(translations == 0);
	CHECK(appWindow.x == 48 && appWindow.y == 0);
	CHECK(adjust_local_geometry(xfc, &appWindow, nullptr));
	CHECK(moves == 0);

	/* A parent-relative server echo must not query a transient root position
	 * between the WM's client/frame moves. Its synthetic notification follows. */
	event->send_event = False;
	event->x = 27;
	event->y = 6;
	CHECK(!xf_rail_update_configure_geometry(xfc, &appWindow, event));
	CHECK(translations == 0 && moves == 0);
	CHECK(appWindow.x == 48 && appWindow.y == 0);

	/* Active moves must not capture the transient doubled root coordinate. */
	appWindow.local_move.state = LMS_ACTIVE;
	rootX = 2597;
	rootY = 369;
	CHECK(!xf_rail_update_configure_geometry(xfc, &appWindow, event));
	CHECK(translations == 0 && appWindow.x == 48 && appWindow.y == 0);
	event->send_event = True;
	event->x = 1295;
	event->y = 186;
	CHECK(xf_rail_update_configure_geometry(xfc, &appWindow, event));
	CHECK(translations == 0 && appWindow.x == 1295 && appWindow.y == 186);
	CHECK(appWindow.windowOffsetX == 48 && appWindow.windowOffsetY == 0);
	CHECK(!adjust_local_geometry(xfc, &appWindow, nullptr));
	CHECK(moves == 0);
	/* A real child resize cannot be combined with the older root position. */
	event->send_event = False;
	event->x = 27;
	event->y = 6;
	event->width = 409;
	event->height = 382;
	CHECK(!xf_rail_update_configure_geometry(xfc, &appWindow, event));
	CHECK(appWindow.x == 1295 && appWindow.y == 186);
	CHECK(appWindow.width == 395 && appWindow.height == 375 && translations == 0);
	event->send_event = True;
	event->x = 1295;
	event->y = 186;
	CHECK(xf_rail_update_configure_geometry(xfc, &appWindow, event));
	CHECK(appWindow.width == 409 && appWindow.height == 382);
	event->width = 395;
	event->height = 375;
	CHECK(xf_rail_update_configure_geometry(xfc, &appWindow, event));
	appWindow.local_move.state = LMS_NOT_ACTIVE;

	/* A non-reparenting WM's real root-space move must not be deferred. */
	windowParent = None;
	event->send_event = False;
	event->x = 700;
	event->y = 245;
	CHECK(xf_rail_update_configure_geometry(xfc, &appWindow, event));
	CHECK(translations == 0 && appWindow.x == 700 && appWindow.y == 245);
	windowParent = 1;
	translations = 0;

	/* Wait for a complete synthetic root-space resize snapshot. */
	event->send_event = False;
	event->x = 0;
	event->width = 450;
	event->height = 400;
	appWindow.resizeMarginLeft = appWindow.resizeMarginRight = 7;
	appWindow.resizeMarginBottom = 7;
	appWindow.resizeMarginXKnown = appWindow.resizeMarginYKnown = TRUE;
	CHECK(!xf_rail_update_configure_geometry(xfc, &appWindow, event));
	CHECK(moves == 0);
	event->send_event = True;
	event->x = 700;
	event->y = 245;
	CHECK(xf_rail_update_configure_geometry(xfc, &appWindow, event));
	CHECK(translations == 0 && appWindow.x == 700 && appWindow.y == 245);
	CHECK(adjust_local_geometry(xfc, &appWindow, nullptr));
	CHECK(moves == 1);
	CHECK(lastMove.left == 693 && lastMove.top == 245);
	CHECK(lastMove.right == 1157 && lastMove.bottom == 652);
	CHECK(appWindow.windowMovePending);
	CHECK(adjust_local_geometry(xfc, &appWindow, nullptr));
	CHECK(moves == 1);

	/* The synthetic partner of a real resize must not enqueue the same move. */
	event->send_event = True;
	event->x = 700;
	event->y = 245;
	CHECK(xf_rail_update_configure_geometry(xfc, &appWindow, event));
	CHECK(adjust_local_geometry(xfc, &appWindow, nullptr));
	CHECK(moves == 1);

	/* A failed parent query must not overwrite the last known local geometry. */
	event->send_event = False;
	querySuccess = 0;
	rootX = 9999;
	CHECK(!xf_rail_update_configure_geometry(xfc, &appWindow, event));
	CHECK(appWindow.x == 700 && appWindow.y == 245);
	querySuccess = 1;

	/* Resizing back to the last server size is still a real size change when
	 * a previous local resize has not been acknowledged by Windows yet. */
	rootX = 700;
	event->send_event = True;
	event->x = 700;
	event->y = 245;
	event->width = 395;
	event->height = 375;
	CHECK(xf_rail_update_configure_geometry(xfc, &appWindow, event));
	CHECK(appWindow.width == 395 && appWindow.height == 375);
	event->width = 450;
	event->height = 400;
	CHECK(xf_rail_update_configure_geometry(xfc, &appWindow, event));

	/* Prevent the signed-16-bit wrap observed during the runaway position loop. */
	appWindow.x = 32760;
	CHECK(!adjust_local_geometry(xfc, &appWindow, nullptr));
	CHECK(moves == 1);
	appWindow.x = -32000;
	CHECK(adjust_local_geometry(xfc, &appWindow, nullptr));
	CHECK(moves == 2 && lastMove.left == -32007);
	return TRUE;
out:
	return FALSE;
}

static BOOL test_server_reconciliation(xfContext* xfc, XConfigureEvent* event)
{
	/* Execute the registered server callback: successive surface sizes must all
	 * apply, including the initial title strip and its immediate expansion. A
	 * server size is not reported back as a client move. */
	const unsigned movesBefore = moves;
	const WINDOW_ORDER_INFO info = { .windowId = wire_id(&appWindow),
		                             .fieldFlags = WINDOW_ORDER_FIELD_WND_SIZE };
	const UINT32 sizes[][2] = { { 395, 375 }, { 381, 368 }, { 122, 32 }, { 409, 382 } };
	for (size_t i = 0; i < ARRAYSIZE(sizes); i++)
	{
		const WINDOW_STATE_ORDER state = { .windowWidth = sizes[i][0],
			                               .windowHeight = sizes[i][1] };
		CHECK(apply_server_update(&xfc->common.context, &info, &state));
		CHECK(appWindow.windowWidth == sizes[i][0] && appWindow.windowHeight == sizes[i][1]);
		CHECK(appWindow.width == (int)sizes[i][0] && appWindow.height == (int)sizes[i][1]);
	}
	CHECK(moves == movesBefore);

	/* The local-move final report must use the confirmed synthetic snapshot.
	 * Keyboard completion needs no pointer query (and this test has no X server). */
	appWindow.local_move.state = LMS_ACTIVE;
	appWindow.local_move.direction = NET_WM_MOVERESIZE_MOVE_KEYBOARD;
	event->send_event = True;
	event->x = 1295;
	event->y = 186;
	event->width = 409;
	event->height = 382;
	CHECK(xf_rail_update_configure_geometry(xfc, &appWindow, event));
	CHECK(xf_rail_end_local_move(xfc, &appWindow));
	CHECK(appWindow.local_move.state == LMS_TERMINATING);
	CHECK(lastMove.left == 1288 && lastMove.top == 186);
	CHECK(appWindow.windowOffsetX == 48 && appWindow.windowOffsetY == 0);
	CHECK(translations == 0);

	/* A normalized server reply retires the pending request without requiring
	 * equal visible and outer bounds. Metadata alone does not retire it. */
	const unsigned before = moves;
	appWindow.local_move.state = LMS_NOT_ACTIVE;
	/* A no-op end without Window Information must not block a later WM request. */
	appWindow.localMoveGeometryTime = winpr_GetTickCount64NS() - 1001ULL * 1000000ULL;
	appWindow.x = 700;
	appWindow.y = 245;
	appWindow.width = 450;
	appWindow.height = 400;
	CHECK(adjust_local_geometry(xfc, &appWindow, nullptr));
	CHECK(moves == before + 1);
	const WINDOW_ORDER_INFO unchanged = { .windowId = wire_id(&appWindow) };
	const WINDOW_STATE_ORDER empty = { 0 };
	CHECK(apply_server_update(&xfc->common.context, &unchanged, &empty));
	CHECK(appWindow.windowMovePending);
	CHECK(adjust_local_geometry(xfc, &appWindow, nullptr));
	CHECK(moves == before + 1);

	const WINDOW_ORDER_INFO adjusted = { .windowId = wire_id(&appWindow),
		                                 .fieldFlags = WINDOW_ORDER_FIELD_WND_OFFSET |
		                                               WINDOW_ORDER_FIELD_WND_SIZE };
	const WINDOW_STATE_ORDER normalized = {
		.windowOffsetX = 707, .windowOffsetY = 245, .windowWidth = 436, .windowHeight = 393
	};
	CHECK(apply_server_update(&xfc->common.context, &adjusted, &normalized));
	CHECK(!appWindow.windowMovePending);
	CHECK(appWindow.x == 707 && appWindow.width == 436 && appWindow.height == 393);
	CHECK(adjust_local_geometry(xfc, &appWindow, nullptr));
	CHECK(moves == before + 1);

	/* A later gesture may request the same rectangle again. A -> B -> A must
	 * also remain valid; this is not a permanent rectangle blacklist. */
	appWindow.x = 700;
	appWindow.width = 450;
	appWindow.height = 400;
	CHECK(adjust_local_geometry(xfc, &appWindow, nullptr));
	CHECK(adjust_local_geometry(xfc, &appWindow, nullptr));
	CHECK(moves == before + 2);
	appWindow.x = 701;
	CHECK(adjust_local_geometry(xfc, &appWindow, nullptr));
	appWindow.x = 700;
	CHECK(adjust_local_geometry(xfc, &appWindow, nullptr));
	CHECK(moves == before + 4);

	/* Failed sends are never cached as successful or suppressed on retry. */
	appWindow.windowMovePending = FALSE;
	moveResult = ERROR_INTERNAL_ERROR;
	CHECK(!adjust_local_geometry(xfc, &appWindow, nullptr));
	CHECK(!adjust_local_geometry(xfc, &appWindow, nullptr));
	CHECK(!appWindow.windowMovePending && moves == before + 6);
	moveResult = CHANNEL_RC_OK;
	CHECK(adjust_local_geometry(xfc, &appWindow, nullptr));
	CHECK(appWindow.windowMovePending && moves == before + 7);
	CHECK(adjust_local_geometry(xfc, &appWindow, nullptr));
	CHECK(moves == before + 7);
	appWindow.lastWindowMoveTime = winpr_GetTickCount64NS() - 501ULL * 1000000ULL;
	CHECK(adjust_local_geometry(xfc, &appWindow, nullptr));
	CHECK(moves == before + 8);
	return TRUE;
out:
	return FALSE;
}

static BOOL test_native_moves(xfContext* xfc, XConfigureEvent* event)
{
	RailClientContext* rail = xfc->rail;
	const WINDOW_ORDER_INFO unchanged = { .windowId = wire_id(&appWindow) };
	const WINDOW_STATE_ORDER empty = WINPR_C_ARRAY_INIT;
	const WINDOW_ORDER_INFO adjusted = { .windowId = wire_id(&appWindow),
		                                 .fieldFlags = WINDOW_ORDER_FIELD_WND_OFFSET |
		                                               WINDOW_ORDER_FIELD_WND_SIZE };

	/* Missing margins are not zero, and are not inherited from an owner. */
	const unsigned checkpoint = moves;
	appWindow.resizeMarginXKnown = appWindow.resizeMarginYKnown = FALSE;
	appWindow.ownerWindowId = 0x40118;
	const WINDOW_ORDER_INFO marginX = { .windowId = wire_id(&appWindow),
		                                .fieldFlags = WINDOW_ORDER_FIELD_RESIZE_MARGIN_X };
	CHECK(apply_server_update(&xfc->common.context, &marginX, &empty));
	CHECK(appWindow.resizeMarginXKnown && !appWindow.resizeMarginYKnown);
	CHECK(!xf_rail_has_resize_margins(&appWindow));
	CHECK(apply_server_update(&xfc->common.context, &unchanged, &empty));
	CHECK(appWindow.resizeMarginXKnown && !appWindow.resizeMarginYKnown);
	appWindow.windowOffsetX = appWindow.x = 481;
	appWindow.windowOffsetY = appWindow.y = 114;
	appWindow.windowWidth = appWindow.width = 413;
	appWindow.windowHeight = appWindow.height = 229;
	appWindow.x = 228;
	appWindow.y = 239;
	CHECK(adjust_local_geometry(xfc, &appWindow, nullptr));
	CHECK(moves == checkpoint);
	CHECK(appWindow.x == 481 && appWindow.y == 114 && appWindow.width == 413);
	const unsigned restored = xMoves;
	appWindow.y = 0;
	CHECK(adjust_local_geometry(xfc, &appWindow, nullptr));
	CHECK(xMoves == restored && moves == checkpoint);
	appWindow.lastUnknownMarginReconcile = winpr_GetTickCount64NS() - 501ULL * 1000000ULL;
	appWindow.lastGeometryRequest = 0;
	CHECK(adjust_local_geometry(xfc, &appWindow, nullptr));
	CHECK(appWindow.x == 481 && appWindow.y == 114 && xMoves == restored + 1);

	/* Server-initiated native mouse moves need no outer rectangle, even on
	 * a Server 2016 dialog. Motion, focus and grab events must not end them. */
	xfc->remote_app = TRUE;
	appWindow.local_move.state = LMS_STARTING;
	appWindow.local_move.direction = NET_WM_MOVERESIZE_MOVE;
	XEvent input = { 0 };
	const int incidental[] = { MotionNotify, EnterNotify, LeaveNotify, ButtonPress, ClientMessage };
	for (size_t i = 0; i < ARRAYSIZE(incidental); i++)
	{
		input.type = incidental[i];
		CHECK(xf_event_suppress_events(xfc, &appWindow, &input));
		CHECK(appWindow.local_move.state == LMS_STARTING && releases == 0);
	}
	const int grabModes[] = { NotifyGrab, NotifyUngrab };
	for (size_t i = 0; i < ARRAYSIZE(grabModes); i++)
	{
		XEvent grab = { .xfocus = { .type = FocusOut, .mode = grabModes[i] } };
		CHECK(xf_event_suppress_events(xfc, &appWindow, &grab));
		grab.xfocus.type = FocusIn;
		CHECK(xf_event_suppress_events(xfc, &appWindow, &grab));
		CHECK(appWindow.local_move.state == LMS_STARTING && releases == 0);
	}
	input.type = 0;
	input.type = ConfigureNotify;
	CHECK(!xf_event_suppress_events(xfc, &appWindow, &input));
	CHECK(appWindow.local_move.state == LMS_ACTIVE);
	event->send_event = True;
	event->x = 228;
	event->y = 239;
	event->width = 413;
	event->height = 229;
	CHECK(xf_rail_update_configure_geometry(xfc, &appWindow, event));
	input.type = MotionNotify;
	CHECK(xf_event_suppress_events(xfc, &appWindow, &input));
	CHECK(appWindow.local_move.state == LMS_ACTIVE && releases == 0);
	rootX = 300;
	rootY = 250;
	input.type = ButtonRelease;
	input.xbutton.button = Button1;
	CHECK(xf_event_suppress_events(xfc, &appWindow, &input));
	CHECK(releases == 1 && releaseX == 300 && releaseY == 250);
	CHECK(moves == checkpoint && appWindow.local_move.state == LMS_TERMINATING);
	CHECK(appWindow.windowOffsetX == 481 && appWindow.windowOffsetY == 114);
	CHECK(xf_rail_end_local_move(xfc, &appWindow));
	CHECK(releases == 1);
	CHECK(!adjust_local_geometry(xfc, &appWindow, nullptr));

	const RAIL_LOCALMOVESIZE_ORDER end = { .windowId = (UINT32)appWindow.windowId,
		                                   .moveSizeType = RAIL_WMSZ_MOVE };
	const WINDOW_STATE_ORDER movedDialog = {
		.windowOffsetX = 228, .windowOffsetY = 239, .windowWidth = 413, .windowHeight = 229
	};
	CHECK(apply_server_update(&xfc->common.context, &adjusted, &movedDialog));
	CHECK(appWindow.serverGeometryPending);
	CHECK(complete_server_move(xfc, &end) == CHANNEL_RC_OK);
	CHECK(appWindow.local_move.state == LMS_NOT_ACTIVE && !appWindow.serverGeometryPending);
	/* Without usable margins a differing server move result wins when the
	 * bounded completion interval expires, rather than during the WM batch. */
	if (appWindow.localMoveGeometryTime)
		appWindow.localMoveGeometryTime -= 1001ULL * 1000000ULL;
	CHECK(adjust_local_geometry(xfc, &appWindow, nullptr));
	CHECK(moves == checkpoint && appWindow.width == 413 && appWindow.height == 229);

	/* Regression: twenty completed native moves do not progressively shrink. */
	for (int i = 0; i < 20; i++)
	{
		appWindow.local_move.state = LMS_ACTIVE;
		event->x = 250 + i;
		event->y = 200 + i;
		CHECK(xf_rail_update_configure_geometry(xfc, &appWindow, event));
		CHECK(xf_rail_end_local_move(xfc, &appWindow));
		const WINDOW_STATE_ORDER reply = { .windowOffsetX = event->x,
			                               .windowOffsetY = event->y,
			                               .windowWidth = 413,
			                               .windowHeight = 229 };
		CHECK(apply_server_update(&xfc->common.context, &adjusted, &reply));
		CHECK(complete_server_move(xfc, &end) == CHANNEL_RC_OK);
		if (appWindow.localMoveGeometryTime)
			appWindow.localMoveGeometryTime -= 1001ULL * 1000000ULL;
		CHECK(adjust_local_geometry(xfc, &appWindow, nullptr));
		CHECK(appWindow.width == 413 && appWindow.height == 229 && moves == checkpoint);
	}

	/* XI2 uses the generic pointer handlers, not core X event suppression. */
	const unsigned releasesBeforeXI = releases;
	const unsigned translationsBeforeXI = translations;
	appWindow.local_move.state = LMS_ACTIVE;
	CHECK(xf_generic_MotionNotify(xfc, 10, 10, appWindow.handle, TRUE));
	CHECK(xf_generic_ButtonEvent(xfc, 10, 10, Button1, appWindow.handle, TRUE, TRUE));
	CHECK(releases == releasesBeforeXI && translations == translationsBeforeXI);
	CHECK(appWindow.local_move.state == LMS_ACTIVE);
	xfc->xi_event = TRUE;
	input.type = ButtonRelease;
	input.xbutton.button = Button1;
	CHECK(xf_event_suppress_events(xfc, &appWindow, &input));
	CHECK(releases == releasesBeforeXI && appWindow.local_move.state == LMS_ACTIVE);
	CHECK(xf_generic_ButtonEvent(xfc, 10, 10, Button1, appWindow.handle, TRUE, FALSE));
	xfc->xi_event = FALSE;
	CHECK(releases == releasesBeforeXI + 1 && moves == checkpoint);
	CHECK(appWindow.local_move.state == LMS_TERMINATING);
	RAIL_LOCALMOVESIZE_ORDER endWithoutType = end;
	endWithoutType.moveSizeType = 0;
	CHECK(rail->ServerLocalMoveSize(rail, &endWithoutType) == CHANNEL_RC_OK);
	CHECK(translations == translationsBeforeXI && appWindow.local_move.state == LMS_NOT_ACTIVE);

	/* Failed pointer reads or input sends do not falsely finish a gesture. */
	appWindow.local_move.state = LMS_STARTING;
	pointerSuccess = False;
	CHECK(!xf_rail_end_local_move(xfc, &appWindow));
	CHECK(appWindow.local_move.state == LMS_STARTING);
	pointerSuccess = True;
	inputSuccess = FALSE;
	CHECK(!xf_rail_end_local_move(xfc, &appWindow));
	CHECK(appWindow.local_move.state == LMS_STARTING);
	inputSuccess = TRUE;
	CHECK(xf_rail_end_local_move(xfc, &appWindow));
	CHECK(complete_server_move(xfc, &end) == CHANNEL_RC_OK);

	/* Unknown-margin keyboard moves and resizes stay server-driven instead of
	 * requesting an unsafe local interaction or emitting a zero-margin PDU. */
	const RAIL_LOCALMOVESIZE_ORDER start = { .windowId = (UINT32)appWindow.windowId,
		                                     .isMoveSizeStart = 1,
		                                     .moveSizeType = RAIL_WMSZ_RIGHT };
	CHECK(rail->ServerLocalMoveSize(rail, &start) == CHANNEL_RC_OK);
	CHECK(appWindow.local_move.state == LMS_NOT_ACTIVE && moves == checkpoint);
	input.type = MotionNotify;
	CHECK(!xf_event_suppress_events(xfc, &appWindow, &input));
	RAIL_LOCALMOVESIZE_ORDER keyboardStart = start;
	keyboardStart.moveSizeType = RAIL_WMSZ_KEYMOVE;
	CHECK(rail->ServerLocalMoveSize(rail, &keyboardStart) == CHANNEL_RC_OK);
	CHECK(appWindow.local_move.state == LMS_NOT_ACTIVE && moves == checkpoint);

	return TRUE;
out:
	return FALSE;
}

static BOOL test_resize_and_keyboard_completion(xfContext* xfc, XConfigureEvent* event)
{
	const unsigned checkpoint = moves;
	const WINDOW_ORDER_INFO marginY = { .windowId = wire_id(&appWindow),
		                                .fieldFlags = WINDOW_ORDER_FIELD_RESIZE_MARGIN_Y };
	const WINDOW_ORDER_INFO unchanged = { .windowId = wire_id(&appWindow) };
	const WINDOW_STATE_ORDER empty = WINPR_C_ARRAY_INIT;
	const RAIL_LOCALMOVESIZE_ORDER end = { .windowId = (UINT32)appWindow.windowId,
		                                   .moveSizeType = RAIL_WMSZ_MOVE };
	XEvent input = WINPR_C_ARRAY_INIT;

	/* Explicit zero margins ARE usable, and survive later omitted fields. */
	CHECK(apply_server_update(&xfc->common.context, &marginY, &empty));
	CHECK(xf_rail_has_resize_margins(&appWindow));
	CHECK(apply_server_update(&xfc->common.context, &unchanged, &empty));
	CHECK(xf_rail_has_resize_margins(&appWindow));
	appWindow.windowMovePending = FALSE;
	appWindow.local_move.state = LMS_ACTIVE;
	appWindow.local_move.direction = NET_WM_MOVERESIZE_SIZE_RIGHT;
	appWindow.width = 530;
	appWindow.height = 269;
	CHECK(xf_rail_end_local_move(xfc, &appWindow));
	CHECK(moves == checkpoint + 1);
	CHECK(lastMove.right - lastMove.left == 530 && lastMove.bottom - lastMove.top == 269);
	CHECK(appWindow.windowWidth == 413 && appWindow.windowHeight == 229);
	CHECK(complete_server_move(xfc, &end) == CHANNEL_RC_OK);

	input.type = KeyRelease;
	CHECK(!xf_event_suppress_events(xfc, &appWindow, &input));

	/* Keyboard completion is explicit, not triggered by an arbitrary key. */
	appWindow.local_move.state = LMS_ACTIVE;
	appWindow.local_move.direction = NET_WM_MOVERESIZE_MOVE_KEYBOARD;
	appWindow.windowMovePending = FALSE;
	input.type = KeyPress;
	lookupKey = XK_Left;
	CHECK(!xf_event_suppress_events(xfc, &appWindow, &input));
	CHECK(appWindow.local_move.state == LMS_ACTIVE);
	lookupKey = XK_Return;
	CHECK(!xf_event_suppress_events(xfc, &appWindow, &input));
	CHECK(appWindow.local_move.state == LMS_TERMINATING && moves == checkpoint + 2);
	appWindow.local_move.state = LMS_ACTIVE;
	lookupKey = XK_Escape;
	CHECK(!xf_event_suppress_events(xfc, &appWindow, &input));
	CHECK(appWindow.local_move.state == LMS_TERMINATING && moves == checkpoint + 2);
	CHECK(complete_server_move(xfc, &end) == CHANNEL_RC_OK);
	appWindow.width = 450;
	appWindow.height = 400;

	/* Invalid event sizes must not replace an otherwise valid snapshot. */
	event->width = 0;
	CHECK(!xf_rail_update_configure_geometry(xfc, &appWindow, event));
	CHECK(appWindow.width == 450 && appWindow.height == 400);

	return TRUE;
out:
	return FALSE;
}

static BOOL test_real_configure_snapshots(xfContext* xfc, XConfigureEvent* event)
{
	const RAIL_LOCALMOVESIZE_ORDER end = { .windowId = (UINT32)appWindow.windowId,
		                                   .moveSizeType = RAIL_WMSZ_MOVE };

	/* Real-only reparented resizes must converge without a synthetic event.
	 * Query dimensions as well as position: this queued event is older than X11. */
	const unsigned movesBeforeRealOnly = moves;
	appWindow.local_move.state = LMS_NOT_ACTIVE;
	event->send_event = False;
	event->x = event->y = 0;
	event->width = 460;
	event->height = 410;
	rootX = 620;
	rootY = 170;
	currentWidth = 500;
	currentHeight = 420;
	CHECK(!xf_rail_update_configure_geometry(xfc, &appWindow, event));
	CHECK(appWindow.configureGeometryPending);
	CHECK(appWindow.width == 450 && appWindow.height == 400);
	CHECK(xf_rail_sync_configure_geometry(xfc, &appWindow));
	CHECK(!appWindow.configureGeometryPending);
	CHECK(appWindow.x == 620 && appWindow.y == 170);
	CHECK(appWindow.width == 500 && appWindow.height == 420);
	CHECK(moves == movesBeforeRealOnly);

	/* A synthetic snapshot cancels the queued query and keeps its own tuple. */
	CHECK(!xf_rail_update_configure_geometry(xfc, &appWindow, event));
	const unsigned queriesBeforeSynthetic = attributeQueries;
	event->send_event = True;
	event->x = 650;
	event->y = 190;
	event->width = 510;
	CHECK(xf_rail_update_configure_geometry(xfc, &appWindow, event));
	CHECK(xf_rail_sync_configure_geometry(xfc, &appWindow));
	CHECK(attributeQueries == queriesBeforeSynthetic && appWindow.x == 650);
	CHECK(appWindow.width == 510 && !appWindow.configureGeometryPending);

	/* Failures and unstable reads preserve the previous complete snapshot;
	 * a later flush can retry, without spinning or accepting mixed geometry. */
	event->send_event = False;
	CHECK(!xf_rail_update_configure_geometry(xfc, &appWindow, event));
	attributesSuccess = 0;
	CHECK(!xf_rail_sync_configure_geometry(xfc, &appWindow));
	attributesSuccess = 1;
	translateSuccess = False;
	CHECK(!xf_rail_sync_configure_geometry(xfc, &appWindow));
	translateSuccess = True;
	changingAttributes = TRUE;
	const unsigned queriesBeforeUnstable = attributeQueries;
	CHECK(!xf_rail_sync_configure_geometry(xfc, &appWindow));
	CHECK(attributeQueries == queriesBeforeUnstable + 4);
	CHECK(appWindow.x == 650 && appWindow.width == 510 && appWindow.configureGeometryPending);
	changingAttributes = FALSE;
	flush_fixture_geometry(xfc);
	CHECK(!appWindow.configureGeometryPending && appWindow.x == 620 && appWindow.width == 500);
	CHECK(moves == movesBeforeRealOnly);

	/* Native resize completion flushes pending geometry before WINDOWMOVE,
	 * even if pointer release precedes the batch flush. */
	appWindow.local_move.state = LMS_ACTIVE;
	appWindow.local_move.direction = NET_WM_MOVERESIZE_SIZE_RIGHT;
	appWindow.windowMovePending = FALSE;
	currentWidth = 550;
	CHECK(!xf_rail_update_configure_geometry(xfc, &appWindow, event));
	const unsigned beforeDeferredRelease = releases;
	explicitPointerPosition = TRUE;
	pointerX = 700;
	pointerY = 250;
	changingAttributes = TRUE;
	CHECK(xf_rail_end_local_move(xfc, &appWindow));
	CHECK(appWindow.local_move.completionPending && appWindow.local_move.state == LMS_ACTIVE);
	CHECK(releases == beforeDeferredRelease && moves == movesBeforeRealOnly);
	/* A retry uses the release position, even if the pointer has moved. */
	pointerX = 950;
	pointerY = 400;
	changingAttributes = FALSE;
	flush_fixture_geometry(xfc);
	explicitPointerPosition = FALSE;
	CHECK(!appWindow.local_move.completionPending && releases == beforeDeferredRelease + 1);
	CHECK(releaseX == 700 && releaseY == 250);
	CHECK(moves == movesBeforeRealOnly + 1 && appWindow.width == 550);
	CHECK(!appWindow.configureGeometryPending && appWindow.local_move.state == LMS_TERMINATING);
	flush_fixture_geometry(xfc);
	CHECK(releases == beforeDeferredRelease + 1 && moves == movesBeforeRealOnly + 1);
	CHECK(lastMove.right - lastMove.left == 550);
	CHECK(complete_server_move(xfc, &end) == CHANNEL_RC_OK);
	const WINDOW_ORDER_INFO completed = { .windowId = wire_id(&appWindow),
		                                  .fieldFlags = WINDOW_ORDER_FIELD_WND_SIZE };
	const WINDOW_STATE_ORDER finalSize = { .windowWidth = 550,
		                                   .windowHeight =
		                                       WINPR_ASSERTING_INT_CAST(UINT32, appWindow.height) };
	CHECK(apply_server_update(&xfc->common.context, &completed, &finalSize));
	/* At a normal event-batch boundary, a focused idle window reports the
	 * single checked current snapshot; another flush does not resend it. */
	xfc->focused = TRUE;
	rootX = 625;
	currentWidth = 560;
	CHECK(!xf_rail_update_configure_geometry(xfc, &appWindow, event));
	/* The prior matching reply still owns its short WM settling interval. */
	if (appWindow.localMoveGeometryTime)
		appWindow.localMoveGeometryTime -= 60ULL * 1000000ULL;
	flush_fixture_geometry(xfc);
	CHECK(appWindow.x == 625 && appWindow.width == 560 && !appWindow.configureGeometryPending);
	CHECK(moves == movesBeforeRealOnly + 2);
	flush_fixture_geometry(xfc);
	CHECK(moves == movesBeforeRealOnly + 2);
	xfc->focused = FALSE;
	/* Unmapping cancels a queued query rather than probing a vanished window. */
	appWindow.configureGeometryPending = TRUE;
	appWindow.is_mapped = FALSE;
	const unsigned queriesBeforeUnmap = attributeQueries;
	flush_fixture_geometry(xfc);
	CHECK(!appWindow.configureGeometryPending && attributeQueries == queriesBeforeUnmap);
	return TRUE;
out:
	return FALSE;
}

static BOOL test_move_end_ordering(xfContext* xfc)
{
	const WINDOW_ORDER_INFO info = { .windowId = wire_id(&appWindow),
		                             .fieldFlags = WINDOW_ORDER_FIELD_WND_OFFSET |
		                                           WINDOW_ORDER_FIELD_WND_SIZE };
	const int directions[] = { NET_WM_MOVERESIZE_MOVE, NET_WM_MOVERESIZE_SIZE_RIGHT,
		                       NET_WM_MOVERESIZE_MOVE_KEYBOARD, NET_WM_MOVERESIZE_MOVE };
	for (size_t direction = 0; direction < ARRAYSIZE(directions); direction++)
	{
		for (unsigned beforeEnd = 0; beforeEnd < 2; beforeEnd++)
		{
			const unsigned sentBefore = moves;
			appWindow.is_mapped = TRUE;
			appWindow.rail_state = WINDOW_SHOW;
			appWindow.showState = WINDOW_SHOW;
			appWindow.dwStyle = 0;
			appWindow.localMoveGeometryTime = 0;
			appWindow.windowMovePending = FALSE;
			/* Mouse moves must work even when a dialog omits its margins. */
			appWindow.resizeMarginXKnown = appWindow.resizeMarginYKnown = direction != 0;
			appWindow.resizeMarginLeft = appWindow.resizeMarginRight = 7;
			appWindow.resizeMarginTop = 0;
			appWindow.resizeMarginBottom = 7;
			appWindow.local_move.state = LMS_ACTIVE;
			appWindow.local_move.direction = directions[direction];
			appWindow.local_move.positionGeneration = appWindow.serverPositionGeneration;
			appWindow.local_move.sizeGeneration = appWindow.serverSizeGeneration;
			const WINDOW_STATE_ORDER initial = {
				.windowOffsetX = 145, .windowOffsetY = 129, .windowWidth = 413, .windowHeight = 229
			};
			CHECK(apply_server_update(&xfc->common.context, &info, &initial));
			const XConfigureEvent local = {
				.send_event = True, .x = -40, .y = 118, .width = 430, .height = 240
			};
			CHECK(xf_rail_update_configure_geometry(xfc, &appWindow, &local));
			CHECK(xf_rail_end_local_move(xfc, &appWindow));
			const unsigned completedMoves = moves;
			CHECK(completedMoves == sentBefore + (directions[direction] != NET_WM_MOVERESIZE_MOVE));
			/* The final visible bounds may differ from the local rectangle. */
			const WINDOW_STATE_ORDER final = {
				.windowOffsetX = -35, .windowOffsetY = 118, .windowWidth = 423, .windowHeight = 233
			};
			if (beforeEnd)
				CHECK(apply_server_update(&xfc->common.context, &info, &final));
			const unsigned appliedBeforeEnd = xMoves;
			const RAIL_LOCALMOVESIZE_ORDER end = { .windowId = (UINT32)appWindow.windowId,
				                                   .moveSizeType = RAIL_WMSZ_MOVE,
				                                   .posX = -42,
				                                   .posY = 118 };
			CHECK(complete_server_move(xfc, &end) == CHANNEL_RC_OK);
			/* End-before-update must not queue the old cached X11 position. */
			CHECK(xMoves == appliedBeforeEnd);
			CHECK(appWindow.x == (beforeEnd ? -35 : -40));
			if (!beforeEnd)
			{
				CHECK(!adjust_local_geometry(xfc, &appWindow, nullptr));
				CHECK(xMoves == appliedBeforeEnd && moves == completedMoves);
				CHECK(apply_server_update(&xfc->common.context, &info, &final));
			}
			CHECK(appWindow.x == -35 && appWindow.y == 118);
			CHECK(appWindow.width == 423 && appWindow.height == 233);
			/* A matching reply alone cannot retire completion ownership. */
			appWindow.localMoveGeometryTime -= 1001ULL * 1000000ULL;
			CHECK(adjust_local_geometry(xfc, &appWindow, nullptr));
			CHECK(moves == completedMoves && !appWindow.serverGeometryPending);
		}
	}
	/* Focusing a local restore must not send its old visible bounds while
	 * the server still reports the minimized rectangle. */
	const unsigned beforeRestore = moves;
	appWindow.dwStyle = WS_MINIMIZE;
	appWindow.windowOffsetX = -32000;
	appWindow.windowOffsetY = -32000;
	CHECK(!adjust_local_geometry(xfc, &appWindow, nullptr));
	CHECK(moves == beforeRestore);
	appWindow.dwStyle = 0;
	/* The show/style order may arrive before the restored geometry order. */
	appWindow.stateGeometryPending = TRUE;
	CHECK(!adjust_local_geometry(xfc, &appWindow, nullptr));
	const WINDOW_STATE_ORDER restored = {
		.windowOffsetX = -35, .windowOffsetY = 118, .windowWidth = 423, .windowHeight = 233
	};
	CHECK(apply_server_update(&xfc->common.context, &info, &restored));
	CHECK(!appWindow.stateGeometryPending);
	CHECK(adjust_local_geometry(xfc, &appWindow, nullptr));
	CHECK(moves == beforeRestore);
	return TRUE;
out:
	return FALSE;
}

static BOOL test_cancel_pending_completion(xfContext* xfc)
{
	const unsigned before = releases;
	const unsigned beforeMoves = moves;
	const int events[] = { UnmapNotify, DestroyNotify };
	for (size_t i = 0; i < ARRAYSIZE(events); i++)
	{
		appWindow.local_move.state = LMS_ACTIVE;
		appWindow.local_move.direction = NET_WM_MOVERESIZE_MOVE;
		appWindow.local_move.completionPending = TRUE;
		appWindow.configureGeometryPending = TRUE;
		appWindow.visibilityShapeDeferred = TRUE;
		/* Child structure notifications must not abort the parent's gesture. */
		XEvent event = { .xunmap = { .type = events[i], .window = appWindow.handle + 1 } };
		CHECK(xf_event_suppress_events(xfc, &appWindow, &event));
		CHECK(appWindow.local_move.state == LMS_ACTIVE && appWindow.local_move.completionPending);
		event.xunmap.window = appWindow.handle;
		CHECK(!xf_event_suppress_events(xfc, &appWindow, &event));
		CHECK(appWindow.local_move.state == LMS_NOT_ACTIVE);
		CHECK(!appWindow.local_move.completionPending && !appWindow.configureGeometryPending);
		CHECK(!appWindow.visibilityShapeDeferred);
		/* The received release is forwarded once; no geometry is reported. */
		flush_fixture_geometry(xfc);
		CHECK(releases == before + i + 1 && moves == beforeMoves);
	}
	return TRUE;
out:
	return FALSE;
}

static BOOL test_fixed_size_hints(xfContext* xfc)
{
	appWindow.windowStyleKnown = TRUE;
	xf_rail_update_window_style(&appWindow, WS_CAPTION | WS_SYSMENU, 0);
	appWindow.windowWidth = 413;
	appWindow.windowHeight = 229;
	xf_SetWindowMinMaxInfo(xfc, &appWindow, 0, 0, 0, 0, 136, 39, 1670, 932);
	CHECK(!xf_rail_window_can_resize(&appWindow));
	CHECK(sizeHints.min_width == 413 && sizeHints.max_width == 413);
	CHECK(sizeHints.min_height == 229 && sizeHints.max_height == 229);
	appWindow.windowWidth = 450;
	appWindow.windowHeight = 250;
	xf_UpdateWindowSizeHints(xfc, &appWindow);
	CHECK(sizeHints.min_width == 450 && sizeHints.max_width == 450);
	xf_rail_update_window_style(&appWindow, appWindow.dwStyle | WS_SIZEBOX, 0);
	xf_UpdateWindowSizeHints(xfc, &appWindow);
	CHECK(xf_rail_window_can_resize(&appWindow));
	CHECK(sizeHints.min_width == 136 && sizeHints.max_width == 1670);
	CHECK(sizeHints.min_height == 39 && sizeHints.max_height == 932);
	xf_rail_update_window_style(&appWindow, appWindow.dwStyle & ~(UINT32)WS_SIZEBOX, 0);
	appWindow.local_move.state = LMS_NOT_ACTIVE;
	appWindow.localMoveGeometryTime = 0;
	appWindow.windowMovePending = FALSE;
	appWindow.windowOffsetX = 20;
	appWindow.windowOffsetY = 30;
	appWindow.x = 80;
	appWindow.y = 90;
	appWindow.width = 600;
	appWindow.height = 500;
	appWindow.resizeMarginXKnown = appWindow.resizeMarginYKnown = TRUE;
	appWindow.resizeMarginLeft = appWindow.resizeMarginRight = 7;
	appWindow.resizeMarginTop = 0;
	appWindow.resizeMarginBottom = 7;
	CHECK(adjust_local_geometry(xfc, &appWindow, nullptr));
	CHECK(appWindow.x == 80 && appWindow.y == 90);
	CHECK(appWindow.width == 450 && appWindow.height == 250);
	CHECK(lastMove.left == 73 && lastMove.top == 90);
	CHECK(lastMove.right - lastMove.left == 464 && lastMove.bottom - lastMove.top == 257);
	appWindow.windowStyleKnown = FALSE;
	appWindow.resizeCapabilityKnown = FALSE;
	CHECK(xf_rail_window_can_resize(&appWindow));
	return TRUE;
out:
	return FALSE;
}

static BOOL test_pointer_activation(xfContext* xfc)
{
	xfc->remote_app = TRUE;
	xfc->rail->ClientActivate = sendActivate;
	xfc->button_map[0].button = Button1;
	xfc->button_map[0].flags = PTR_FLAGS_BUTTON1;
	appWindow.is_mapped = TRUE;
	appWindow.is_transient = FALSE;
	appWindow.dwStyle = WS_CAPTION | WS_SYSMENU;
	appWindow.dwExStyle = 0;
	const WINDOW_ORDER_INFO info = { .fieldFlags = WINDOW_ORDER_TYPE_DESKTOP |
		                                           WINDOW_ORDER_FIELD_DESKTOP_ACTIVE_WND };
	MONITORED_DESKTOP_ORDER desktop = { .activeWindowId = (UINT32)appWindow.windowId };
	CHECK(xfc->common.context.update->window->MonitoredDesktop(&xfc->common.context, &info,
	                                                           &desktop));
	CHECK(xf_generic_ButtonEvent(xfc, 10, 10, Button1, appWindow.handle, TRUE, TRUE));
	CHECK(activations == 0);
	desktop.activeWindowId++;
	CHECK(xfc->common.context.update->window->MonitoredDesktop(&xfc->common.context, &info,
	                                                           &desktop));
	CHECK(xf_generic_ButtonEvent(xfc, 10, 10, Button1, appWindow.handle, TRUE, TRUE));
	CHECK(activations == 1 && activationSequence < channelFlushSequence &&
	      channelFlushSequence < buttonSequence);
	CHECK(xf_generic_ButtonEvent(xfc, 10, 10, Button1, appWindow.handle, TRUE, FALSE));
	CHECK(activations == 1);
	/* No optimistic acknowledgement: a rejected/unanswered switch can retry. */
	CHECK(xf_generic_ButtonEvent(xfc, 10, 10, Button1, appWindow.handle, TRUE, TRUE));
	CHECK(activations == 2);
	desktop.activeWindowId = (UINT32)appWindow.windowId;
	CHECK(xfc->common.context.update->window->MonitoredDesktop(&xfc->common.context, &info,
	                                                           &desktop));
	CHECK(xf_generic_ButtonEvent(xfc, 10, 10, Button1, appWindow.handle, TRUE, TRUE));
	CHECK(activations == 2);
	xfc->xfRail->activeWindowId = 0;
	appWindow.is_transient = TRUE;
	CHECK(xf_generic_ButtonEvent(xfc, 10, 10, Button1, appWindow.handle, TRUE, TRUE));
	CHECK(activations == 2);
	appWindow.is_transient = FALSE;
	appWindow.dwExStyle = WS_EX_NOACTIVATE;
	CHECK(xf_generic_ButtonEvent(xfc, 10, 10, Button1, appWindow.handle, TRUE, TRUE));
	CHECK(activations == 2);
	appWindow.dwExStyle = 0;
	appWindow.ownerWindowId = 0x100;
	appWindow.dwStyle |= WS_POPUP;
	CHECK(xf_generic_ButtonEvent(xfc, 10, 10, Button1, appWindow.handle, TRUE, TRUE));
	CHECK(activations == 3); /* A real owned dialog can be activated. */
	activateResult = ERROR_INTERNAL_ERROR;
	const unsigned beforeFailure = buttonSequence;
	CHECK(!xf_generic_ButtonEvent(xfc, 10, 10, Button1, appWindow.handle, TRUE, TRUE));
	CHECK(buttonSequence == beforeFailure);
	return TRUE;
out:
	return FALSE;
}

static xfContext* repaintContext;
static unsigned repaintRequests;
static BOOL repaintWhileLocked;

static void* inspect_repaint_lock(RdpgfxClientContext* gfx, UINT16 surfaceId)
{
	WINPR_UNUSED(gfx);
	WINPR_UNUSED(surfaceId);
	repaintRequests++;
#if defined(WITH_VERBOSE_WINPR_ASSERT)
	repaintWhileLocked |= repaintContext->xfRail->windowsLocked;
#endif
	return nullptr;
}

static BOOL test_deferred_repaint(xfContext* xfc)
{
	BOOL redraw = FALSE;
	appWindow.local_move.state = LMS_NOT_ACTIVE;
	appWindow.localMoveGeometryTime = 0;
	appWindow.stateGeometryPending = FALSE;
	appWindow.dwStyle = WS_CAPTION | WS_SYSMENU;
	appWindow.windowStyleKnown = TRUE;
	appWindow.is_mapped = TRUE;
	appWindow.surfaceId = 1;
	appWindow.x = appWindow.windowOffsetX = 20;
	appWindow.y = appWindow.windowOffsetY = 30;
	appWindow.windowWidth = 450;
	appWindow.windowHeight = 250;
	appWindow.width = 600;
	appWindow.height = 500;
	appWindow.pixmapWidth = 600;
	appWindow.pixmapHeight = 500;
	CHECK(adjust_local_geometry(xfc, &appWindow, &redraw));
	CHECK(redraw && appWindow.surfaceStale);
	CHECK(appWindow.width == 450 && appWindow.height == 250);

	appWindow.local_move.state = LMS_ACTIVE;
	appWindow.serverGeometryPending = TRUE;
	appWindow.windowWidth = 470;
	CHECK(!xf_EndLocalMoveSize(xfc, &appWindow));
	CHECK(appWindow.windowGeometryPending && appWindow.width == 450);
	CHECK(acknowledge_window_request(xfc));
	CHECK(appWindow.local_move.state == LMS_NOT_ACTIVE && appWindow.width == 470);

	/* Expose must release the window before looking up the GFX surface. */
	RdpgfxClientContext gfx = { .GetSurfaceData = inspect_repaint_lock };
	InitializeCriticalSection(&gfx.mux);
	rdpGdi* gdi = xfc->common.context.gdi;
	RdpgfxClientContext* previous = gdi->gfx;
	gdi->gfx = &gfx;
	repaintContext = xfc;
	xfc->exposeRequested = TRUE;
	xfc->exposedWindow = appWindow.handle;
	xfc->exposedArea.w = appWindow.width;
	xfc->exposedArea.h = appWindow.height;
	freerdp instance = { .context = &xfc->common.context };
	const BOOL repainted = xf_event_update_screen(&instance);
	CHECK(repainted && repaintRequests == 1 && !repaintWhileLocked);
	/* A fixed-size correction allocates/repaints only after the asynchronous
	 * WM response. Both batch and server-completion paths release the lock. */
	appWindow.surfaceStale = FALSE;
	appWindow.configureGeometryPending = TRUE;
	appWindow.decorations = TRUE;
	currentWidth = 600;
	currentHeight = 500;
	rootX = appWindow.windowOffsetX;
	rootY = appWindow.windowOffsetY;
	flush_fixture_geometry(xfc);
	CHECK(appWindow.windowGeometryPending && repaintRequests == 2);
	CHECK(acknowledge_window_request(xfc));
	flush_fixture_geometry(xfc);
	const unsigned afterBatch = repaintRequests;
	appWindow.surfaceStale = FALSE;
	appWindow.local_move.state = LMS_ACTIVE;
	appWindow.serverGeometryPending = TRUE;
	appWindow.windowWidth = 490;
	appWindow.serverSizeGeneration++;
	const RAIL_LOCALMOVESIZE_ORDER end = { .windowId = (UINT32)appWindow.windowId,
		                                   .posX = 20,
		                                   .posY = 30 };
	const UINT ended = xfc->rail->ServerLocalMoveSize(xfc->rail, &end);
	CHECK(appWindow.windowGeometryPending);
	CHECK(acknowledge_window_request(xfc));
	flush_fixture_geometry(xfc);
	gdi->gfx = previous;
	DeleteCriticalSection(&gfx.mux);
	CHECK(afterBatch == 3 && ended == CHANNEL_RC_OK);
	CHECK(repaintRequests == 4 && !repaintWhileLocked);
	return TRUE;
out:
	return FALSE;
}

static BOOL test_connection_move_owner(xfContext* xfc)
{
	BOOL inserted = FALSE;
	xfAppWindow other = { .xfc = xfc,
		                  .windowId = 0x300d1,
		                  .handle = 0x100,
		                  .is_mapped = TRUE,
		                  .dwStyle = WS_CAPTION | WS_SYSMENU };
	freerdp instance = { .context = &xfc->common.context };
	const RAIL_LOCALMOVESIZE_ORDER end = { .windowId = (UINT32)appWindow.windowId };
	appWindow.surfaceId = UINT32_MAX;
	appWindow.is_mapped = TRUE;
	appWindow.windowStyleKnown = TRUE;
	appWindow.dwStyle = WS_CAPTION | WS_SYSMENU | WS_SIZEBOX;
	appWindow.resizeMarginXKnown = appWindow.resizeMarginYKnown = TRUE;
	appWindow.resizeMarginLeft = appWindow.resizeMarginRight = 7;
	appWindow.resizeMarginTop = 0;
	appWindow.resizeMarginBottom = 7;
	appWindow.local_move =
	    (xfLocalMove){ .state = LMS_ACTIVE, .direction = NET_WM_MOVERESIZE_MOVE };
	appWindow.configureGeometryPending = FALSE;
	appWindow.serverGeometryPending = FALSE;
	appWindow.x = appWindow.windowOffsetX = rootX = 80;
	appWindow.y = appWindow.windowOffsetY = rootY = 90;
	appWindow.width = currentWidth = 400;
	appWindow.windowWidth = 400;
	appWindow.height = currentHeight = 300;
	appWindow.windowHeight = 300;
	xfc->xfRail->localMoveWindowId = appWindow.windowId;
	pointerMask = Button1Mask;
	CHECK(HashTable_Insert(xfc->xfRail->windows, &other.windowId, &other));
	inserted = TRUE;
	CHECK(map_window_handle(xfc, &other));
	const unsigned inputsBefore = inputSequence;
	const unsigned before = releases;
	const unsigned movesBefore = moves;
	CHECK(xf_generic_MotionNotify(xfc, 10, 10, other.handle, TRUE));
	CHECK(xf_generic_ButtonEvent(xfc, 10, 10, Button1, other.handle, TRUE, TRUE));
	const XEvent focus = { .xfocus = {
		                       .type = FocusIn, .window = other.handle, .mode = NotifyNormal } };
	CHECK(xf_event_process(&instance, &focus));
	CHECK(inputSequence == inputsBefore && releases == before);
	XEvent ungrab = { .xcrossing = { .type = EnterNotify,
		                             .window = appWindow.handle,
		                             .mode = NotifyUngrab,
		                             .x_root = 700,
		                             .y_root = 250 } };
	CHECK(xf_event_process(&instance, &ungrab));
	CHECK(appWindow.local_move.state == LMS_ACTIVE && releases == before);
	pointerMask = 0;
	CHECK(xf_event_process(&instance, &ungrab));
	CHECK(appWindow.local_move.state == LMS_TERMINATING && releases == before + 1);
	CHECK(releaseX == 700 && releaseY == 250 && moves == movesBefore);
	const XEvent up = { .xbutton = { .type = ButtonRelease,
		                             .window = other.handle,
		                             .button = Button1,
		                             .x_root = 999,
		                             .y_root = 999 } };
	CHECK(xf_event_process(&instance, &up));
	CHECK(releases == before + 1);
	CHECK(complete_server_move(xfc, &end) == CHANNEL_RC_OK);
	CHECK(!xfc->xfRail->localMoveWindowId);

	/* A release on another window retains its event coordinates while a
	 * changing geometry snapshot is retried, including a tiled mouse move. */
	appWindow.local_move = (xfLocalMove){ .state = LMS_ACTIVE,
		                                  .direction = NET_WM_MOVERESIZE_MOVE,
		                                  .window_width = 400,
		                                  .window_height = 300 };
	appWindow.windowMovePending = FALSE;
	xfc->xfRail->localMoveWindowId = appWindow.windowId;
	currentWidth = 500;
	changingAttributes = TRUE;
	XEvent deferred = up;
	deferred.xbutton.x_root = 740;
	deferred.xbutton.y_root = 310;
	CHECK(xf_event_process(&instance, &deferred));
	CHECK(releases == before + 1 && appWindow.local_move.completionPending);
	changingAttributes = FALSE;
	rootX = 900;
	rootY = 450;
	flush_fixture_geometry(xfc);
	CHECK(releases == before + 2 && releaseX == 740 && releaseY == 310);
	CHECK(moves == movesBefore + 1 && lastMove.right - lastMove.left == 514);
	CHECK(complete_server_move(xfc, &end) == CHANNEL_RC_OK);

	/* The WM never resized locally, but Windows has newer bounds. Do not
	 * overwrite those bounds with the stale local size at completion. */
	appWindow.x = rootX = 80;
	appWindow.y = rootY = 90;
	appWindow.width = currentWidth = 400;
	appWindow.height = currentHeight = 300;
	appWindow.windowOffsetX = 80;
	appWindow.windowOffsetY = 90;
	appWindow.windowWidth = 700;
	appWindow.windowHeight = 500;
	appWindow.serverGeometryPending = TRUE;
	appWindow.local_move = (xfLocalMove){ .state = LMS_STARTING,
		                                  .direction = NET_WM_MOVERESIZE_SIZE_BOTTOMRIGHT,
		                                  .window_x = 80,
		                                  .window_y = 90,
		                                  .window_width = 400,
		                                  .window_height = 300 };
	xfc->xfRail->localMoveWindowId = appWindow.windowId;
	CHECK(xf_rail_check_local_move(xfc));
	CHECK(appWindow.local_move.reconcileOnEnd && moves == movesBefore + 1);
	CHECK(complete_server_move(xfc, &end) == CHANNEL_RC_OK);
	CHECK(appWindow.width == 700 && appWindow.height == 500);
	CHECK(!xfc->xfRail->localMoveWindowId);

	/* XI2's common button path resolves the connection owner too. */
	appWindow.local_move =
	    (xfLocalMove){ .state = LMS_ACTIVE, .direction = NET_WM_MOVERESIZE_MOVE };
	currentWidth = 700;
	currentHeight = 500;
	xfc->xfRail->localMoveWindowId = appWindow.windowId;
	CHECK(xf_generic_ButtonEvent(xfc, 10, 10, Button1, other.handle, TRUE, FALSE));
	CHECK(releases == before + 4 && appWindow.local_move.state == LMS_TERMINATING);
	CHECK(complete_server_move(xfc, &end) == CHANNEL_RC_OK);

	/* A queued motion predates a WM-consumed release. Infer completion from
	 * the current pointer, not the older coordinates in that motion event. */
	appWindow.local_move =
	    (xfLocalMove){ .state = LMS_ACTIVE, .direction = NET_WM_MOVERESIZE_MOVE };
	xfc->xfRail->localMoveWindowId = appWindow.windowId;
	const XEvent motion = {
		.xmotion = { .type = MotionNotify, .window = other.handle, .x_root = 1, .y_root = 2 }
	};
	CHECK(xf_event_process(&instance, &motion));
	CHECK(releases == before + 5 && releaseX == rootX && releaseY == rootY);
	CHECK(complete_server_move(xfc, &end) == CHANNEL_RC_OK);

	/* A changed size alone never authorizes guessing margins or resizing a
	 * fixed window. Keep the existing mouse-move-only completion in both cases. */
	for (size_t fixed = 0; fixed < 2; fixed++)
	{
		appWindow.resizeMarginXKnown = fixed != 0;
		appWindow.dwStyle = WS_CAPTION | WS_SYSMENU | (fixed ? 0 : WS_SIZEBOX);
		appWindow.local_move = (xfLocalMove){ .state = LMS_ACTIVE,
			                                  .direction = NET_WM_MOVERESIZE_MOVE,
			                                  .window_width = 400,
			                                  .window_height = 300 };
		xfc->xfRail->localMoveWindowId = appWindow.windowId;
		CHECK(xf_event_process(&instance, &up));
		CHECK(moves == movesBefore + 1);
		CHECK(complete_server_move(xfc, &end) == CHANNEL_RC_OK);
	}
	HashTable_ValueObject(xfc->xfRail->windows)->fnObjectFree = nullptr;
	HashTable_Remove(xfc->xfRail->windows, &other.windowId);
	(void)XDeleteContext(xfc->display, other.handle, xfc->xfRail->windowContext);
	return TRUE;
out:
	changingAttributes = FALSE;
	pointerMask = 0;
	if (inserted)
	{
		HashTable_ValueObject(xfc->xfRail->windows)->fnObjectFree = nullptr;
		HashTable_Remove(xfc->xfRail->windows, &other.windowId);
		(void)XDeleteContext(xfc->display, other.handle, xfc->xfRail->windowContext);
	}
	return FALSE;
}

static BOOL test_resize_style_transitions(xfContext* xfc)
{
	const UINT32 normal = WS_VISIBLE | WS_CAPTION | WS_SYSMENU | WS_SIZEBOX;
	const UINT32 stripped = WS_SYSMENU | WS_MINIMIZEBOX | WS_MAXIMIZEBOX;
	appWindow.resizeCapabilityKnown = FALSE;
	appWindow.rail_state = WINDOW_SHOW;
	appWindow.showState = WINDOW_SHOW;
	xf_rail_update_window_style(&appWindow, normal, 0);
	xf_SetWindowMinMaxInfo(xfc, &appWindow, 0, 0, 0, 0, 136, 39, 1940, 1220);
	xf_rail_update_window_style(&appWindow, stripped, 0);
	xf_UpdateWindowSizeHints(xfc, &appWindow);
	CHECK(xf_rail_window_can_resize(&appWindow));
	CHECK(sizeHints.min_width == 136 && sizeHints.max_width == 1940);
	CHECK(sizeHints.min_height == 39 && sizeHints.max_height == 1220);
	/* Popup is a window category, not evidence that its frame survived. */
	xf_rail_update_window_style(&appWindow, normal | WS_POPUP, 0);
	xf_rail_update_window_style(&appWindow, stripped | WS_POPUP, 0);
	CHECK(xf_rail_window_can_resize(&appWindow));
	/* A complete style update can legitimately remove resize permission. */
	xf_rail_update_window_style(&appWindow, normal & ~(UINT32)WS_SIZEBOX, 0);
	xf_rail_update_window_style(&appWindow, stripped, 0);
	xf_UpdateWindowSizeHints(xfc, &appWindow);
	CHECK(!xf_rail_window_can_resize(&appWindow));
	CHECK(sizeHints.min_width == (int)appWindow.windowWidth);
	CHECK(sizeHints.max_width == (int)appWindow.windowWidth);
	xf_rail_update_window_style(&appWindow, normal, 0);
	xf_UpdateWindowSizeHints(xfc, &appWindow);
	CHECK(sizeHints.min_width == 136 && sizeHints.max_width == 1940);

	/* Windows can restore during a mouse move. Those known server bounds
	 * need no second resize request; subsequent genuinely local tiling does. */
	const unsigned before = moves;
	const unsigned beforeRelease = releases;
	appWindow.local_move = (xfLocalMove){ .state = LMS_ACTIVE,
		                                  .direction = NET_WM_MOVERESIZE_MOVE,
		                                  .window_width = 1854,
		                                  .window_height = 1168 };
	appWindow.width = 863;
	appWindow.windowWidth = 863;
	appWindow.height = 884;
	appWindow.windowHeight = 884;
	appWindow.serverGeometryPending = TRUE;
	appWindow.configureGeometryPending = FALSE;
	CHECK(xf_rail_end_local_move(xfc, &appWindow));
	CHECK(moves == before && releases == beforeRelease + 1);
	appWindow.local_move = (xfLocalMove){ .state = LMS_ACTIVE,
		                                  .direction = NET_WM_MOVERESIZE_MOVE,
		                                  .window_width = 863,
		                                  .window_height = 884 };
	appWindow.width = 927;
	appWindow.height = 1168;
	appWindow.windowMovePending = FALSE;
	CHECK(xf_rail_end_local_move(xfc, &appWindow));
	CHECK(moves == before + 1 && releases == beforeRelease + 2);
	return TRUE;
out:
	return FALSE;
}

static BOOL test_requested_observed_geometry(xfContext* xfc)
{
	appWindow.local_move.state = LMS_NOT_ACTIVE;
	appWindow.localMoveGeometryTime = 0;
	appWindow.stateGeometryPending = FALSE;
	appWindow.windowGeometryPending = FALSE;
	appWindow.serverConfigure = FALSE;
	appWindow.dwStyle = WS_VISIBLE | WS_CAPTION | WS_SIZEBOX;
	xf_rail_update_window_style(&appWindow, appWindow.dwStyle, 0);
	appWindow.resizeMarginXKnown = appWindow.resizeMarginYKnown = TRUE;
	appWindow.resizeMarginLeft = appWindow.resizeMarginRight = 0;
	appWindow.resizeMarginTop = appWindow.resizeMarginBottom = 0;
	appWindow.windowMovePending = FALSE;
	appWindow.x = rootX = 120;
	appWindow.y = rootY = 90;
	appWindow.width = currentWidth = 400;
	appWindow.height = currentHeight = 300;
	const unsigned beforeMoves = moves;
	const unsigned beforeRequests = xMoves;
	CHECK(!xf_MoveWindow(xfc, &appWindow, 220, 140, 800, 600));
	CHECK(appWindow.windowGeometryPending && appWindow.serverConfigure);
	CHECK(appWindow.x == 120 && appWindow.width == 400);
	const XConfigureEvent stale = {
		.send_event = True, .serial = 99, .x = 100, .y = 80, .width = 350, .height = 250
	};
	CHECK(!xf_rail_update_configure_geometry(xfc, &appWindow, &stale));
	CHECK(appWindow.windowGeometryPending && appWindow.x == 120 && appWindow.width == 400);
	CHECK(!xf_rail_sync_configure_geometry(xfc, &appWindow));
	CHECK(appWindow.windowGeometryPending && appWindow.configureGeometryPending);
	CHECK(!xf_MoveWindow(xfc, &appWindow, 220, 140, 800, 600));
	CHECK(xMoves == beforeRequests + 1);
	/* The WM clamps the target: report its accepted tuple once, otherwise
	 * Windows would route input using the rejected server position. */
	rootX = 210;
	rootY = 130;
	currentWidth = 780;
	currentHeight = 580;
	CHECK(xf_rail_sync_configure_geometry(xfc, &appWindow));
	CHECK(appWindow.windowGeometryPending && appWindow.configureGeometryPending);
	CHECK(!xf_rail_adjust_position(xfc, &appWindow, nullptr));
	CHECK(moves == beforeMoves);
	/* A different intermediate snapshot must not undo the target. Report
	 * only the still-clamped current tuple after the WM response deadline. */
	appWindow.lastGeometryRequest = 1;
	CHECK(xf_rail_sync_configure_geometry(xfc, &appWindow));
	CHECK(!appWindow.windowGeometryPending && !appWindow.serverConfigure);
	CHECK(appWindow.x == 210 && appWindow.width == 780);
	CHECK(xf_rail_adjust_position(xfc, &appWindow, nullptr));
	CHECK(xf_rail_adjust_position(xfc, &appWindow, nullptr));
	CHECK(moves == beforeMoves + 1);
	/* A subsequent independent local configure must still be reported. */
	const XConfigureEvent local = {
		.send_event = True, .x = 230, .y = 150, .width = 790, .height = 590
	};
	CHECK(xf_rail_update_configure_geometry(xfc, &appWindow, &local));
	CHECK(!appWindow.serverConfigure && xf_rail_adjust_position(xfc, &appWindow, nullptr));
	CHECK(moves == beforeMoves + 2);
	/* A denied/no-op request expires without inventing observed success. */
	CHECK(!xf_MoveWindow(xfc, &appWindow, 800, 700, 1200, 900));
	appWindow.lastGeometryRequest = 1;
	rootX = 230;
	rootY = 150;
	currentWidth = 790;
	currentHeight = 590;
	CHECK(xf_rail_sync_configure_geometry(xfc, &appWindow));
	CHECK(!appWindow.windowGeometryPending && appWindow.x == 230 && appWindow.width == 790);
	CHECK(xf_rail_adjust_position(xfc, &appWindow, nullptr));
	CHECK(moves == beforeMoves + 2);
	/* Keep the previous backing store if replacement allocation fails,
	 * retain the observed bounds and retry allocation at a later flush. */
	const Pixmap oldPixmap = appWindow.pixmap;
	const UINT32 oldWidth = appWindow.pixmapWidth;
	const unsigned oldFrees = pixmapFrees;
	pixmapFailure = TRUE;
	XConfigureEvent enlarged = local;
	enlarged.width = 900;
	CHECK(!xf_rail_update_configure_geometry(xfc, &appWindow, &enlarged));
	CHECK(appWindow.width == 900 && appWindow.configureGeometryPending);
	CHECK(appWindow.pixmap == oldPixmap && appWindow.pixmapWidth == oldWidth);
	CHECK(pixmapFrees == oldFrees);
	pixmapFailure = FALSE;
	appWindow.backingRetryTime = 0;
	currentWidth = 900;
	CHECK(xf_rail_sync_configure_geometry(xfc, &appWindow));
	CHECK(appWindow.pixmapWidth == 900 && !appWindow.configureGeometryPending);
	/* Temporary and final startup sizes are never filtered by arrival time.
	 * Delay WM acknowledgement until the final server target is queued. */
	const WINDOW_ORDER_INFO info = { .windowId = wire_id(&appWindow),
		                             .fieldFlags = WINDOW_ORDER_FIELD_WND_OFFSET |
		                                           WINDOW_ORDER_FIELD_WND_SIZE };
	WINDOW_STATE_ORDER state = {
		.windowOffsetX = 80, .windowOffsetY = 70, .windowWidth = 200, .windowHeight = 100
	};
	CHECK(xfc->common.context.update->window->WindowUpdate(&xfc->common.context, &info, &state));
	state.windowWidth = 1000;
	state.windowHeight = 700;
	CHECK(xfc->common.context.update->window->WindowUpdate(&xfc->common.context, &info, &state));
	CHECK(appWindow.windowWidth == 1000 && appWindow.requestedGeometry.width == 1000);
	CHECK(appWindow.width == 900);
	CHECK(acknowledge_window_request(xfc));
	CHECK(appWindow.width == 1000 && appWindow.height == 700);
	return TRUE;
out:
	pixmapFailure = FALSE;
	return FALSE;
}

static BOOL test_move_end_position(xfContext* xfc)
{
	/* This scenario starts without ownership from an earlier fixture gesture. */
	appWindow.localMoveGeometryTime = 0;
	const RAIL_LOCALMOVESIZE_ORDER end = { .windowId = (UINT32)appWindow.windowId,
		                                   .moveSizeType = RAIL_WMSZ_MOVE,
		                                   .posX = -40,
		                                   .posY = 180 };
	const unsigned beforeMoves = moves;
	appWindow.local_move.state = LMS_NOT_ACTIVE;
	appWindow.serverMoveActive = TRUE;
	appWindow.local_move.positionGeneration = appWindow.serverPositionGeneration;
	appWindow.local_move.sizeGeneration = appWindow.serverSizeGeneration;
	const int width = appWindow.width;
	const int height = appWindow.height;
	CHECK(xfc->rail->ServerLocalMoveSize(xfc->rail, &end) == CHANNEL_RC_OK);
	CHECK(appWindow.windowGeometryPending && appWindow.x != -40);
	CHECK(appWindow.requestedGeometry.x == -40 && appWindow.requestedGeometry.y == 180);
	CHECK(appWindow.requestedGeometry.width == width &&
	      appWindow.requestedGeometry.height == height);
	CHECK(acknowledge_window_request(xfc));
	CHECK(appWindow.x == -40 && appWindow.y == 180 && appWindow.width == width);
	const unsigned requests = xMoves;
	CHECK(xfc->rail->ServerLocalMoveSize(xfc->rail, &end) == CHANNEL_RC_OK);
	CHECK(xMoves == requests && moves == beforeMoves);
	/* A newer Window Information position wins over a delayed end PDU. */
	appWindow.serverMoveActive = TRUE;
	appWindow.local_move.positionGeneration = appWindow.serverPositionGeneration;
	const WINDOW_ORDER_INFO info = { .windowId = wire_id(&appWindow),
		                             .fieldFlags = WINDOW_ORDER_FIELD_WND_OFFSET };
	const WINDOW_STATE_ORDER state = { .windowOffsetX = 60, .windowOffsetY = 80 };
	CHECK(apply_server_update(&xfc->common.context, &info, &state));
	CHECK(xfc->rail->ServerLocalMoveSize(xfc->rail, &end) == CHANNEL_RC_OK);
	CHECK(appWindow.x == 60 && appWindow.y == 80 && moves == beforeMoves);
	return TRUE;
out:
	return FALSE;
}

static BOOL test_tiled_position_before_size(xfContext* xfc)
{
	const unsigned beforeRequests = xMoves;
	const unsigned beforeMoves = moves;
	appWindow.local_move.state = LMS_TERMINATING;
	appWindow.localMoveGeometryTime = winpr_GetTickCount64NS();
	appWindow.local_move.positionGeneration = appWindow.serverPositionGeneration;
	appWindow.local_move.sizeGeneration = appWindow.serverSizeGeneration;
	appWindow.serverMoveActive = TRUE;
	appWindow.windowGeometryPending = FALSE;
	appWindow.configureGeometryPending = FALSE;
	appWindow.serverConfigure = FALSE;
	appWindow.stateGeometryPending = FALSE;
	appWindow.x = 993;
	appWindow.y = 32;
	appWindow.width = 927;
	appWindow.height = 1168;
	appWindow.windowWidth = 1224;
	appWindow.windowHeight = 656;
	/* End and position-only orders can describe the pre-tile drag. Neither
	 * may reapply the cached normal dimensions over the final native tile. */
	const RAIL_LOCALMOVESIZE_ORDER end = { .windowId = (UINT32)appWindow.windowId,
		                                   .moveSizeType = RAIL_WMSZ_MOVE,
		                                   .posX = 1668,
		                                   .posY = 389 };
	CHECK(xfc->rail->ServerLocalMoveSize(xfc->rail, &end) == CHANNEL_RC_OK);
	CHECK(xMoves == beforeRequests && appWindow.width == 927 && appWindow.height == 1168);
	WINDOW_ORDER_INFO info = { .windowId = wire_id(&appWindow),
		                       .fieldFlags = WINDOW_ORDER_FIELD_WND_OFFSET };
	WINDOW_STATE_ORDER state = { .windowOffsetX = 1668, .windowOffsetY = 389 };
	CHECK(apply_server_update(&xfc->common.context, &info, &state));
	CHECK(xMoves == beforeRequests && appWindow.localMoveGeometryTime != 0);
	CHECK(appWindow.x == 993 && appWindow.y == 32 && appWindow.height == 1168);
	info.fieldFlags |= WINDOW_ORDER_FIELD_WND_SIZE;
	state.windowOffsetX = 993;
	state.windowOffsetY = 32;
	state.windowWidth = 927;
	state.windowHeight = 1168;
	CHECK(apply_server_update(&xfc->common.context, &info, &state));
	CHECK(appWindow.localMoveGeometryTime && xMoves == beforeRequests);
	appWindow.localMoveGeometryTime -= 1001ULL * 1000000ULL;
	(void)xf_rail_adjust_position(xfc, &appWindow, nullptr);
	CHECK(appWindow.localMoveGeometryTime == 0 && xMoves == beforeRequests);
	CHECK(appWindow.windowOffsetX == 993 && appWindow.windowHeight == 1168);
	CHECK(moves == beforeMoves);
	return TRUE;
out:
	return FALSE;
}

static BOOL test_same_size_tile(xfContext* xfc)
{
	const unsigned before = moves;
	const unsigned requests = xMoves;
	appWindow.local_move.state = LMS_TERMINATING;
	appWindow.local_move.positionGeneration = appWindow.serverPositionGeneration;
	appWindow.local_move.sizeGeneration = appWindow.serverSizeGeneration;
	appWindow.serverMoveActive = TRUE;
	appWindow.localMoveGeometryTime = winpr_GetTickCount64NS() - 60ULL * 1000000ULL;
	appWindow.completionGeometryReported = FALSE;
	appWindow.windowGeometryPending = appWindow.configureGeometryPending = FALSE;
	appWindow.serverConfigure = appWindow.stateGeometryPending = FALSE;
	appWindow.resizeCapabilityKnown = appWindow.canResize = TRUE;
	appWindow.resizeMarginXKnown = appWindow.resizeMarginYKnown = TRUE;
	appWindow.x = 993;
	appWindow.y = 32;
	appWindow.width = 927;
	appWindow.windowWidth = 927;
	appWindow.height = 1168;
	appWindow.windowHeight = 1168;
	const RAIL_LOCALMOVESIZE_ORDER end = { .windowId = (UINT32)appWindow.windowId,
		                                   .moveSizeType = RAIL_WMSZ_MOVE,
		                                   .posX = 1668,
		                                   .posY = 389 };
	CHECK(xfc->rail->ServerLocalMoveSize(xfc->rail, &end) == CHANNEL_RC_OK);
	CHECK(xMoves == requests);
	const WINDOW_ORDER_INFO info = { .windowId = wire_id(&appWindow),
		                             .fieldFlags = WINDOW_ORDER_FIELD_WND_OFFSET };
	WINDOW_STATE_ORDER state = { .windowOffsetX = 1668, .windowOffsetY = 389 };
	CHECK(apply_server_update(&xfc->common.context, &info, &state));
	CHECK(xMoves == requests && appWindow.localMoveGeometryTime);
	(void)xf_rail_adjust_position(xfc, &appWindow, nullptr);
	CHECK(moves == before + 1 && xMoves == requests);
	CHECK(lastMove.left == appWindow.x - (int)appWindow.resizeMarginLeft);
	appWindow.windowMovePending = FALSE;
	(void)xf_rail_adjust_position(xfc, &appWindow, nullptr);
	CHECK(moves == before + 1);
	state.windowOffsetX = 993;
	state.windowOffsetY = 32;
	CHECK(apply_server_update(&xfc->common.context, &info, &state));
	CHECK(appWindow.localMoveGeometryTime && xMoves == requests);
	appWindow.localMoveGeometryTime -= 1001ULL * 1000000ULL;
	(void)xf_rail_adjust_position(xfc, &appWindow, nullptr);
	CHECK(!appWindow.localMoveGeometryTime && moves == before + 1);
	return TRUE;
out:
	return FALSE;
}

static BOOL test_fixed_frame_zero_margins(xfContext* xfc)
{
	const unsigned before = moves;
	appWindow.local_move.state = LMS_NOT_ACTIVE;
	appWindow.localMoveGeometryTime = 0;
	appWindow.windowGeometryPending = FALSE;
	appWindow.serverConfigure = FALSE;
	appWindow.stateGeometryPending = FALSE;
	appWindow.windowWidth = 399;
	appWindow.windowHeight = 222;
	appWindow.windowOffsetX = 430;
	appWindow.windowOffsetY = 354;
	appWindow.x = 300;
	appWindow.y = 180;
	appWindow.width = 650;
	appWindow.height = 500;
	appWindow.resizeMarginXKnown = appWindow.resizeMarginYKnown = TRUE;
	appWindow.resizeMarginLeft = appWindow.resizeMarginRight = 0;
	appWindow.resizeMarginTop = appWindow.resizeMarginBottom = 0;
	appWindow.lastUnknownMarginReconcile = 0;
	xf_rail_update_window_style(&appWindow, WS_VISIBLE | WS_CAPTION | WS_SYSMENU, 0);
	xf_rail_update_window_style(&appWindow, WS_SYSMENU, 0);
	CHECK(appWindow.hasServerFrame && !xf_rail_window_can_resize(&appWindow));
	CHECK(xf_rail_adjust_position(xfc, &appWindow, nullptr));
	CHECK(appWindow.windowGeometryPending && moves == before);
	CHECK(appWindow.requestedGeometry.x == 430 && appWindow.requestedGeometry.width == 399);
	CHECK(acknowledge_window_request(xfc));
	CHECK(appWindow.x == 430 && appWindow.width == 399 && appWindow.height == 222);
	/* Keyboard movement also remains server-driven for this frame. */
	const RAIL_LOCALMOVESIZE_ORDER start = { .windowId = (UINT32)appWindow.windowId,
		                                     .isMoveSizeStart = TRUE,
		                                     .moveSizeType = RAIL_WMSZ_KEYMOVE };
	CHECK(xfc->rail->ServerLocalMoveSize(xfc->rail, &start) == CHANNEL_RC_OK);
	CHECK(appWindow.local_move.state == LMS_NOT_ACTIVE && appWindow.serverMoveActive);
	const RAIL_LOCALMOVESIZE_ORDER end = { .windowId = (UINT32)appWindow.windowId,
		                                   .posX = 430,
		                                   .posY = 354 };
	CHECK(xfc->rail->ServerLocalMoveSize(xfc->rail, &end) == CHANNEL_RC_OK);
	CHECK(!appWindow.serverMoveActive && moves == before);
	/* An explicit borderless style with zero margins remains convertible. */
	xf_rail_update_window_style(&appWindow, WS_VISIBLE | WS_POPUP, 0);
	appWindow.serverConfigure = FALSE;
	appWindow.x = 450;
	CHECK(!appWindow.hasServerFrame && xf_rail_adjust_position(xfc, &appWindow, nullptr));
	CHECK(moves == before + 1 && lastMove.left == 450);
	return TRUE;
out:
	return FALSE;
}

static BOOL test_refused_move_release(xfContext* xfc)
{
	appWindow.width = 400;
	appWindow.height = 300;
	const unsigned before = releases;
	appWindow.local_move.state = LMS_ACTIVE;
	appWindow.local_move.direction = NET_WM_MOVERESIZE_SIZE_RIGHT;
	appWindow.local_move.completionPending = FALSE;
	appWindow.configureGeometryPending = FALSE;
	appWindow.resizeMarginXKnown = appWindow.resizeMarginYKnown = TRUE;
	appWindow.x = INT16_MAX;
	CHECK(xf_rail_end_local_move(xfc, &appWindow));
	CHECK(releases == before + 1 && appWindow.local_move.state == LMS_TERMINATING);
	CHECK(xf_rail_end_local_move(xfc, &appWindow));
	CHECK(releases == before + 1);
	appWindow.local_move.state = LMS_ACTIVE;
	appWindow.local_move.completionPending = FALSE;
	appWindow.resizeMarginYKnown = FALSE;
	CHECK(xf_rail_end_local_move(xfc, &appWindow));
	CHECK(releases == before + 2 && appWindow.local_move.state == LMS_TERMINATING);
	appWindow.local_move.state = LMS_ACTIVE;
	appWindow.local_move.completionPending = FALSE;
	appWindow.x = 10;
	appWindow.resizeMarginYKnown = TRUE;
	appWindow.hasServerFrame = FALSE;
	appWindow.windowMovePending = FALSE;
	moveResult = ERROR_INTERNAL_ERROR;
	CHECK(!xf_rail_end_local_move(xfc, &appWindow));
	CHECK(releases == before + 3 && appWindow.local_move.state == LMS_TERMINATING);
	moveResult = CHANNEL_RC_OK;
	appWindow.local_move.state = LMS_ACTIVE;
	appWindow.local_move.completionPending = TRUE;
	appWindow.local_move.completionTime = winpr_GetTickCount64NS() - 501ULL * 1000000ULL;
	appWindow.configureGeometryPending = TRUE;
	changingAttributes = TRUE;
	CHECK(xf_rail_end_local_move(xfc, &appWindow));
	changingAttributes = FALSE;
	CHECK(releases == before + 4 && appWindow.local_move.state == LMS_TERMINATING);
	CHECK(appWindow.local_move.reconcileOnEnd);
	moveResult = CHANNEL_RC_OK;
	return TRUE;
out:
	changingAttributes = FALSE;
	moveResult = CHANNEL_RC_OK;
	return FALSE;
}

static BOOL test_replace_pending_size(xfContext* xfc)
{
	appWindow.local_move.state = LMS_NOT_ACTIVE;
	appWindow.windowGeometryPending = FALSE;
	appWindow.width = 500;
	appWindow.height = 420;
	CHECK(!xf_MoveWindow(xfc, &appWindow, 10, 20, 122, 32));
	CHECK(queuedWidth == 122 && queuedHeight == 32);
	CHECK(!xf_MoveWindow(xfc, &appWindow, 10, 20, 500, 420));
	CHECK(queuedWidth == 500 && queuedHeight == 420);
	CHECK(appWindow.width == 500 && appWindow.height == 420);
	CHECK(acknowledge_window_request(xfc));
	return TRUE;
out:
	return FALSE;
}

/* Use the same event/timeout protocol as the client loop. A queue notification
 * is not itself a deadline: an early wake must recompute the remaining wait. */
static BOOL wait_geometry_deadline(xfContext* xfc, DWORD limit)
{
	const UINT64 start = GetTickCount64();
	for (;;)
	{
		const UINT64 elapsed = GetTickCount64() - start;
		if (elapsed >= limit)
			return FALSE;
		const DWORD remaining = limit - (DWORD)elapsed;
		const DWORD timeout = xf_rail_geometry_timeout(xfc, remaining);
		if (timeout == 0)
			return TRUE;
		const HANDLE event = xf_rail_geometry_event(xfc);
		if (!event || WaitForSingleObject(event, timeout) == WAIT_FAILED)
			return FALSE;
	}
}

/* A fixed framed window cannot report a local move, the server bounds are restored. */
static BOOL prepare_fixed_frame(xfContext* xfc)
{
	xf_rail_cancel_geometry(xfc, &appWindow);
	appWindow.rail_state = WINDOW_SHOW;
	appWindow.showState = WINDOW_SHOW;
	appWindow.local_move.state = LMS_NOT_ACTIVE;
	appWindow.resizeMarginLeft = appWindow.resizeMarginRight = 0;
	appWindow.resizeMarginTop = appWindow.resizeMarginBottom = 0;
	appWindow.x = appWindow.windowOffsetX;
	appWindow.y = appWindow.windowOffsetY;
	appWindow.lastUnknownMarginReconcile = 0;
	xf_rail_update_window_style(&appWindow, WS_VISIBLE | WS_CAPTION | WS_SYSMENU, 0);
	return appWindow.hasServerFrame && !xf_rail_window_can_resize(&appWindow);
}

static BOOL move_locally(xfContext* xfc, int x)
{
	const XConfigureEvent event = { .send_event = True,
		                            .x = x,
		                            .y = appWindow.windowOffsetY,
		                            .width = appWindow.width,
		                            .height = appWindow.height };
	if (!xf_rail_update_configure_geometry(xfc, &appWindow, &event))
		return FALSE;
	(void)xf_rail_adjust_position(xfc, &appWindow, nullptr);
	return TRUE;
}

static BOOL test_fixed_move_burst(xfContext* xfc)
{
	CHECK(prepare_fixed_frame(xfc));
	const int server = appWindow.windowOffsetX;
	const unsigned reported = moves;
	const unsigned restored = xMoves;
	CHECK(move_locally(xfc, server + 120));
	CHECK(xMoves == restored + 1 && acknowledge_window_request(xfc));
	CHECK(appWindow.x == server);
	/* The second move is too early for another restore, but must not be forgotten. */
	CHECK(move_locally(xfc, server + 200));
	CHECK(xMoves == restored + 1 && appWindow.x == server + 200);
	for (size_t i = 0; (i < 20) && (xMoves == restored + 1); i++)
	{
		CHECK(wait_geometry_deadline(xfc, 1000));
		xf_rail_flush_configure_geometry(xfc);
	}
	CHECK(xMoves == restored + 2 && acknowledge_window_request(xfc));
	CHECK(appWindow.x == server && moves == reported);
	return TRUE;
out:
	return FALSE;
}

/* Let time pass for the restore logic without waiting for it. */
static void pass_time(UINT64 ms)
{
	const UINT64 ns = ms * 1000000ULL;
	if (appWindow.lastUnknownMarginReconcile != 0)
		appWindow.lastUnknownMarginReconcile -= ns;
	if (appWindow.lastGeometryRequest != 0)
		appWindow.lastGeometryRequest -= ns;
	if (appWindow.geometryQueued)
		appWindow.geometryDeadline -= ns;
}

/* Process queued work until nothing is left. The WM grants or refuses every request. */
static BOOL settle_geometry(xfContext* xfc, BOOL grant)
{
	if (grant && !acknowledge_window_request(xfc))
		return FALSE;
	for (size_t i = 0; (i < 100) && appWindow.geometryQueued; i++)
	{
		pass_time(50);
		xf_rail_flush_configure_geometry(xfc);
		if (grant && !acknowledge_window_request(xfc))
			return FALSE;
	}
	return !appWindow.geometryQueued && !appWindow.windowGeometryPending &&
	       (xf_rail_geometry_timeout(xfc, INFINITE) == INFINITE);
}

static BOOL test_fixed_move_refused(xfContext* xfc)
{
	CHECK(prepare_fixed_frame(xfc));
	const int server = appWindow.windowOffsetX;
	const unsigned reported = moves;
	const unsigned restored = xMoves;
	/* This WM keeps the window where it is. The queries report the current bounds. */
	rootX = server + 120;
	rootY = appWindow.windowOffsetY;
	currentWidth = appWindow.width;
	currentHeight = appWindow.height;
	CHECK(move_locally(xfc, rootX));
	CHECK(settle_geometry(xfc, FALSE));
	CHECK(xMoves == restored + 3 && appWindow.x == rootX);
	/* The same bounds are tried again only if they are reported after a second. */
	CHECK(appWindow.lastUnknownMarginReconcile != 0);
	appWindow.lastUnknownMarginReconcile = winpr_GetTickCount64NS();
	pass_time(900);
	CHECK(move_locally(xfc, rootX));
	CHECK(xMoves == restored + 3 && !appWindow.geometryQueued);
	pass_time(100);
	CHECK(move_locally(xfc, rootX));
	CHECK(settle_geometry(xfc, FALSE));
	CHECK(xMoves == restored + 6 && appWindow.x == rootX);
	/* Other bounds are restored at once, then the refused ones as well. */
	CHECK(move_locally(xfc, server + 60));
	CHECK(settle_geometry(xfc, TRUE));
	CHECK(xMoves == restored + 7 && appWindow.x == server);
	CHECK(move_locally(xfc, server + 120));
	CHECK(settle_geometry(xfc, TRUE));
	CHECK(xMoves == restored + 8 && appWindow.x == server && moves == reported);
	return TRUE;
out:
	return FALSE;
}

/* Granted restores must not use up the attempts for a later move to the same place. */
static BOOL test_fixed_move_repeated(xfContext* xfc)
{
	const UINT64 intervals[] = { 0, 400, 500, 550, 1000, 1100 };
	for (size_t i = 0; i < ARRAYSIZE(intervals); i++)
	{
		CHECK(prepare_fixed_frame(xfc));
		const int server = appWindow.windowOffsetX;
		const unsigned reported = moves;
		const unsigned restored = xMoves;
		for (unsigned move = 1; move <= 5; move++)
		{
			CHECK(move_locally(xfc, server + 120));
			/* Only a move within 500 ms of the last restore has to wait. */
			const BOOL waits = (move > 1) && (intervals[i] < 500);
			CHECK(xMoves == restored + move - (waits ? 1 : 0));
			if (waits)
				CHECK(settle_geometry(xfc, TRUE));
			else
				CHECK(acknowledge_window_request(xfc));
			CHECK(xMoves == restored + move && appWindow.x == server);
			pass_time(intervals[i]);
		}
		CHECK(settle_geometry(xfc, TRUE));
		CHECK(xMoves == restored + 5 && appWindow.x == server && moves == reported);
	}
	return TRUE;
out:
	return FALSE;
}

/* A WM which grants the position and then returns to its own cannot be told from repeated
 * local moves. Every return is answered once, 500 ms apart, and nothing runs on its own. */
static BOOL test_fixed_move_returned(xfContext* xfc)
{
	CHECK(prepare_fixed_frame(xfc));
	const int server = appWindow.windowOffsetX;
	const unsigned reported = moves;
	const unsigned restored = xMoves;
	CHECK(move_locally(xfc, server + 120));
	for (unsigned i = 1; i <= 8; i++)
	{
		CHECK(xMoves == restored + i && acknowledge_window_request(xfc));
		CHECK(move_locally(xfc, server + 120));
		CHECK(move_locally(xfc, server + 120));
		pass_time(400);
		xf_rail_flush_configure_geometry(xfc);
		CHECK(xMoves == restored + i && appWindow.geometryQueued);
		pass_time(101);
		xf_rail_flush_configure_geometry(xfc);
	}
	CHECK(settle_geometry(xfc, TRUE));
	CHECK(xMoves == restored + 9 && appWindow.x == server);
	pass_time(5000);
	xf_rail_flush_configure_geometry(xfc);
	CHECK(xMoves == restored + 9 && !appWindow.geometryQueued && moves == reported);
	return TRUE;
out:
	return FALSE;
}

/* New server bounds or hiding the window replace a restore which is still waiting. */
static BOOL test_fixed_move_superseded(xfContext* xfc)
{
	CHECK(prepare_fixed_frame(xfc));
	const int server = appWindow.windowOffsetX;
	const unsigned reported = moves;
	const unsigned restored = xMoves;
	CHECK(move_locally(xfc, server + 120));
	CHECK(acknowledge_window_request(xfc));
	CHECK(move_locally(xfc, server + 120));
	CHECK(xMoves == restored + 1 && appWindow.geometryQueued);
	const WINDOW_ORDER_INFO info = { .windowId = wire_id(&appWindow),
		                             .fieldFlags = WINDOW_ORDER_FIELD_WND_OFFSET };
	const WINDOW_STATE_ORDER state = { .windowOffsetX = server + 30,
		                               .windowOffsetY = appWindow.windowOffsetY };
	CHECK(apply_server_update(&xfc->common.context, &info, &state));
	CHECK(settle_geometry(xfc, TRUE));
	CHECK(xMoves == restored + 2 && appWindow.x == server + 30);

	CHECK(move_locally(xfc, server + 120));
	CHECK(settle_geometry(xfc, TRUE));
	CHECK(xMoves == restored + 3 && appWindow.x == server + 30);
	CHECK(move_locally(xfc, server + 120));
	CHECK(xMoves == restored + 3 && appWindow.geometryQueued);
	appWindow.is_mapped = FALSE;
	CHECK(settle_geometry(xfc, TRUE));
	CHECK(xMoves == restored + 3 && moves == reported);
	return TRUE;
out:
	return FALSE;
}

static BOOL test_state_transition_deadline(xfContext* xfc)
{
	appWindow.local_move.state = LMS_NOT_ACTIVE;
	appWindow.localMoveGeometryTime = 0;
	appWindow.windowGeometryPending = FALSE;
	appWindow.serverConfigure = FALSE;
	appWindow.rail_state = WINDOW_SHOW;
	appWindow.showState = WINDOW_SHOW;
	appWindow.dwStyle = WS_VISIBLE;
	appWindow.is_mapped = TRUE;
	appWindow.resizeCapabilityKnown = appWindow.canResize = TRUE;
	appWindow.resizeMarginXKnown = appWindow.resizeMarginYKnown = TRUE;
	appWindow.hasServerFrame = FALSE;
	appWindow.windowOffsetX = 0;
	appWindow.windowOffsetY = rootY;
	appWindow.windowWidth = WINPR_ASSERTING_INT_CAST(UINT32, currentWidth);
	appWindow.windowHeight = WINPR_ASSERTING_INT_CAST(UINT32, currentHeight);
	xfc->focused = TRUE;
	const unsigned before = moves;
	xf_rail_cancel_geometry(xfc, &appWindow);
	xf_rail_begin_state_transition(xfc, &appWindow);
	CHECK(appWindow.stateGeometryPending);
	CHECK(wait_geometry_deadline(xfc, 1000));
	xf_rail_flush_configure_geometry(xfc);
	CHECK(!appWindow.stateGeometryPending && moves == before + 1);
	CHECK(appWindow.x == rootX && appWindow.width == currentWidth);
	return TRUE;
out:
	return FALSE;
}

static BOOL test_mouse_modifier_balance(xfContext* xfc)
{
	appWindow.local_move.state = LMS_ACTIVE;
	appWindow.local_move.direction = NET_WM_MOVERESIZE_MOVE;
	XEvent key = { .xkey = { .type = KeyPress } };
	lookupKey = XK_Shift_L;
	CHECK(!xf_event_suppress_events(xfc, &appWindow, &key));
	key.type = KeyRelease;
	CHECK(!xf_event_suppress_events(xfc, &appWindow, &key));
	CHECK(appWindow.local_move.state == LMS_ACTIVE);
	appWindow.local_move.state = LMS_NOT_ACTIVE;
	return TRUE;
out:
	return FALSE;
}

static BOOL test_unknown_move_type(xfContext* xfc)
{
	appWindow.local_move.state = LMS_NOT_ACTIVE;
	appWindow.serverMoveActive = FALSE;
	const RAIL_LOCALMOVESIZE_ORDER invalid = { .windowId = (UINT32)appWindow.windowId,
		                                       .isMoveSizeStart = TRUE,
		                                       .moveSizeType = UINT16_MAX };
	CHECK(xfc->rail->ServerLocalMoveSize(xfc->rail, &invalid) == ERROR_INVALID_DATA);
	CHECK(!appWindow.serverMoveActive && appWindow.local_move.state == LMS_NOT_ACTIVE);
	return TRUE;
out:
	return FALSE;
}

static BOOL test_reply_before_tile(xfContext* xfc)
{
	const unsigned before = moves;
	/* A WM grab may leave the global focus flag clear until another click.
	 * Completing an owned move must not wait for that unrelated input. */
	xfc->focused = FALSE;
	appWindow.local_move.state = LMS_TERMINATING;
	appWindow.localMoveGeometryTime = winpr_GetTickCount64NS();
	appWindow.windowGeometryPending = appWindow.configureGeometryPending = FALSE;
	appWindow.serverConfigure = appWindow.stateGeometryPending = FALSE;
	appWindow.x = appWindow.windowOffsetX = 1668;
	appWindow.y = appWindow.windowOffsetY = 389;
	appWindow.width = 927;
	appWindow.windowWidth = 927;
	appWindow.height = 1168;
	appWindow.windowHeight = 1168;
	const WINDOW_ORDER_INFO info = { .windowId = wire_id(&appWindow),
		                             .fieldFlags = WINDOW_ORDER_FIELD_WND_OFFSET |
		                                           WINDOW_ORDER_FIELD_WND_SIZE };
	const WINDOW_STATE_ORDER reply = {
		.windowOffsetX = 1668, .windowOffsetY = 389, .windowWidth = 927, .windowHeight = 1168
	};
	CHECK(apply_server_update(&xfc->common.context, &info, &reply));
	CHECK(appWindow.localMoveGeometryTime);
	(void)xf_rail_adjust_position(xfc, &appWindow, nullptr);
	CHECK(appWindow.localMoveGeometryTime && moves == before);
	const XConfigureEvent tile = {
		.send_event = True, .x = 993, .y = 32, .width = 927, .height = 1168
	};
	CHECK(xf_rail_update_configure_geometry(xfc, &appWindow, &tile));
	CHECK(apply_server_update(&xfc->common.context, &info, &reply));
	CHECK(appWindow.x == 993 && appWindow.y == 32);
	CHECK(wait_geometry_deadline(xfc, 1000));
	xf_rail_flush_configure_geometry(xfc);
	CHECK(moves == before + 1);
	return TRUE;
out:
	return FALSE;
}

static BOOL test_late_reply_before_tile(xfContext* xfc)
{
	const UINT64 ages[] = { 0, 49, 50, 60, 150, 900 };
	for (size_t age = 0; age < ARRAYSIZE(ages); age++)
	{
		for (unsigned order = 0; order < 2; order++)
		{
			for (unsigned focused = 0; focused < 2; focused++)
			{
				const unsigned before = moves;
				xf_rail_cancel_geometry(xfc, &appWindow);
				xfc->focused = focused != 0;
				appWindow.local_move.state = LMS_TERMINATING;
				appWindow.localMoveGeometryTime = winpr_GetTickCount64NS() - ages[age] * 1000000ULL;
				appWindow.completionGeometryReported = FALSE;
				appWindow.completionGeometryAcknowledged = FALSE;
				appWindow.windowMovePending = FALSE;
				appWindow.windowGeometryPending = appWindow.configureGeometryPending = FALSE;
				appWindow.serverConfigure = appWindow.stateGeometryPending = FALSE;
				appWindow.surfaceStale = FALSE;
				appWindow.x = appWindow.windowOffsetX = 1668;
				appWindow.y = appWindow.windowOffsetY = 389;
				appWindow.width = 927;
				appWindow.windowWidth = 927;
				appWindow.height = 1168;
				appWindow.windowHeight = 1168;
				const WINDOW_ORDER_INFO info = { .windowId = wire_id(&appWindow),
					                             .fieldFlags = WINDOW_ORDER_FIELD_WND_OFFSET |
					                                           WINDOW_ORDER_FIELD_WND_SIZE };
				WINDOW_STATE_ORDER reply = { .windowOffsetX = 1668,
					                         .windowOffsetY = 389,
					                         .windowWidth = 927,
					                         .windowHeight = 1168 };
				const XConfigureEvent tile = {
					.send_event = True, .x = 993, .y = 32, .width = 927, .height = 1168
				};
				xf_rail_schedule_geometry(xfc, &appWindow, 0);
				if (order)
					CHECK(xf_rail_update_configure_geometry(xfc, &appWindow, &tile));
				CHECK(apply_server_update(&xfc->common.context, &info, &reply));
				CHECK(appWindow.localMoveGeometryTime);
				(void)xf_rail_adjust_position(xfc, &appWindow, nullptr);
				CHECK(appWindow.localMoveGeometryTime);
				if (!order)
					CHECK(xf_rail_update_configure_geometry(xfc, &appWindow, &tile));
				/* No second server reply or input can rescue the completion. */
				for (unsigned i = 0; i < 4 && moves == before; i++)
				{
					CHECK(wait_geometry_deadline(xfc, 1000));
					xf_rail_flush_configure_geometry(xfc);
				}
				CHECK(moves == before + 1);
				CHECK(lastMove.left == 993 && lastMove.top == 32);
				CHECK(appWindow.x == 993 && appWindow.y == 32);
				/* Duplicate replies must not produce duplicate WINDOWMOVEs. */
				reply.windowOffsetX = 993;
				reply.windowOffsetY = 32;
				CHECK(apply_server_update(&xfc->common.context, &info, &reply));
				CHECK(apply_server_update(&xfc->common.context, &info, &reply));
				(void)xf_rail_adjust_position(xfc, &appWindow, nullptr);
				CHECK(moves == before + 1 && appWindow.localMoveGeometryTime);
				appWindow.localMoveGeometryTime = winpr_GetTickCount64NS() - 1001ULL * 1000000ULL;
				(void)xf_rail_adjust_position(xfc, &appWindow, nullptr);
				CHECK(!appWindow.localMoveGeometryTime && moves == before + 1);
			}
		}
	}
	return TRUE;
out:
	return FALSE;
}

static void reset_completion_fixture(xfContext* xfc, UINT64 age)
{
	xf_rail_cancel_geometry(xfc, &appWindow);
	appWindow.local_move.state = LMS_NOT_ACTIVE;
	appWindow.local_move.completionPending = FALSE;
	appWindow.localMoveGeometryTime = winpr_GetTickCount64NS() - age * 1000000ULL;
	appWindow.completionGeometryReported = FALSE;
	appWindow.completionGeometryAcknowledged = FALSE;
	appWindow.windowMovePending = FALSE;
	appWindow.windowGeometryPending = appWindow.configureGeometryPending = FALSE;
	appWindow.serverConfigure = appWindow.stateGeometryPending = FALSE;
	appWindow.surfaceStale = FALSE;
	appWindow.is_mapped = TRUE;
	appWindow.dwStyle = WS_VISIBLE | WS_SIZEBOX;
	appWindow.resizeCapabilityKnown = appWindow.canResize = TRUE;
	appWindow.hasServerFrame = FALSE;
	appWindow.resizeMarginXKnown = appWindow.resizeMarginYKnown = TRUE;
	appWindow.resizeMarginLeft = appWindow.resizeMarginRight = 0;
	appWindow.resizeMarginTop = appWindow.resizeMarginBottom = 0;
	appWindow.x = appWindow.windowOffsetX = 1668;
	appWindow.y = appWindow.windowOffsetY = 389;
	appWindow.width = currentWidth = 927;
	appWindow.windowWidth = 927;
	appWindow.height = currentHeight = 1168;
	appWindow.windowHeight = 1168;
	appWindow.completionGeometry =
	    (xfWindowGeometry){ .x = 1668, .y = 389, .width = 927, .height = 1168 };
	appWindow.supersededGeometry = appWindow.completionGeometry;
}

static BOOL test_completed_server_move(xfContext* xfc)
{
	for (unsigned reported = 0; reported < 2; reported++)
	{
		for (unsigned full = 0; full < 2; full++)
		{
			for (unsigned focused = 0; focused < 2; focused++)
			{
				reset_completion_fixture(xfc, 30);
				xfc->focused = focused != 0;
				appWindow.completionGeometryReported = reported != 0;
				const unsigned before = moves;
				const WINDOW_ORDER_INFO matchInfo = { .windowId = wire_id(&appWindow),
					                                  .fieldFlags = WINDOW_ORDER_FIELD_WND_OFFSET |
					                                                WINDOW_ORDER_FIELD_WND_SIZE };
				const WINDOW_STATE_ORDER match = { .windowOffsetX = 1668,
					                               .windowOffsetY = 389,
					                               .windowWidth = 927,
					                               .windowHeight = 1168 };
				CHECK(apply_server_update(&xfc->common.context, &matchInfo, &match));
				CHECK(apply_server_update(&xfc->common.context, &matchInfo, &match));
				CHECK(appWindow.localMoveGeometryTime && appWindow.completionGeometryAcknowledged);
				appWindow.localMoveGeometryTime = winpr_GetTickCount64NS() - 200ULL * 1000000ULL;
				const WINDOW_ORDER_INFO moveInfo = { .windowId = wire_id(&appWindow),
					                                 .fieldFlags =
					                                     WINDOW_ORDER_FIELD_WND_OFFSET |
					                                     (full ? WINDOW_ORDER_FIELD_WND_SIZE : 0) };
				const WINDOW_STATE_ORDER moved = { .windowOffsetX = 400,
					                               .windowOffsetY = 300,
					                               .windowWidth = 927,
					                               .windowHeight = 1168 };
				CHECK(apply_server_update(&xfc->common.context, &moveInfo, &moved));
				const BOOL serverMoveWon =
				    appWindow.x == 400 && appWindow.y == 300 && !appWindow.localMoveGeometryTime;
				CHECK(serverMoveWon);
				CHECK(apply_server_update(&xfc->common.context, &moveInfo, &moved));
				(void)xf_rail_adjust_position(xfc, &appWindow, nullptr);
				xf_rail_schedule_geometry(xfc, &appWindow, 0);
				xf_rail_flush_configure_geometry(xfc);
				CHECK(moves == before && appWindow.x == 400 && appWindow.y == 300);
			}
		}
	}
	/* A newly reported WM tile starts its own acknowledgement scope. An old
	 * matching reply must not retire that scope or replay the pre-tile position. */
	reset_completion_fixture(xfc, 60);
	xfc->focused = FALSE;
	const WINDOW_ORDER_INFO info = { .windowId = wire_id(&appWindow),
		                             .fieldFlags = WINDOW_ORDER_FIELD_WND_OFFSET |
		                                           WINDOW_ORDER_FIELD_WND_SIZE };
	WINDOW_STATE_ORDER reply = {
		.windowOffsetX = 1668, .windowOffsetY = 389, .windowWidth = 927, .windowHeight = 1168
	};
	CHECK(apply_server_update(&xfc->common.context, &info, &reply));
	CHECK(appWindow.completionGeometryAcknowledged);
	const XConfigureEvent tile = {
		.send_event = True, .x = 993, .y = 32, .width = 927, .height = 1168
	};
	CHECK(xf_rail_update_configure_geometry(xfc, &appWindow, &tile));
	const unsigned before = moves;
	(void)xf_rail_adjust_position(xfc, &appWindow, nullptr);
	CHECK(moves == before + 1 && !appWindow.completionGeometryAcknowledged);
	CHECK(apply_server_update(&xfc->common.context, &info, &reply));
	CHECK(appWindow.localMoveGeometryTime && appWindow.x == 993 && appWindow.y == 32);
	reply.windowOffsetX = 993;
	reply.windowOffsetY = 32;
	CHECK(apply_server_update(&xfc->common.context, &info, &reply));
	CHECK(appWindow.completionGeometryAcknowledged);
	reply.windowOffsetX = 400;
	reply.windowOffsetY = 300;
	CHECK(apply_server_update(&xfc->common.context, &info, &reply));
	CHECK(!appWindow.localMoveGeometryTime && appWindow.x == 400 && appWindow.y == 300);
	CHECK(moves == before + 1);
	return TRUE;
out:
	return FALSE;
}

static BOOL test_late_tile_delivery(xfContext* xfc)
{
	const UINT64 ages[] = { 60, 150, 900 };
	for (size_t i = 0; i < ARRAYSIZE(ages); i++)
	{
		reset_completion_fixture(xfc, ages[i]);
		xfc->focused = FALSE;
		const unsigned before = moves;
		const WINDOW_ORDER_INFO info = { .windowId = wire_id(&appWindow),
			                             .fieldFlags = WINDOW_ORDER_FIELD_WND_OFFSET |
			                                           WINDOW_ORDER_FIELD_WND_SIZE };
		const WINDOW_STATE_ORDER reply = {
			.windowOffsetX = 1668, .windowOffsetY = 389, .windowWidth = 927, .windowHeight = 1168
		};
		xf_rail_schedule_geometry(xfc, &appWindow, 0);
		CHECK(apply_server_update(&xfc->common.context, &info, &reply));
		(void)xf_rail_adjust_position(xfc, &appWindow, nullptr);
		const XConfigureEvent tile = {
			.send_event = True, .x = 993, .y = 32, .width = 927, .height = 1168
		};
		CHECK(xf_rail_update_configure_geometry(xfc, &appWindow, &tile));
		/* Judge the late tile itself, not an earlier ownership/duplicate check. */
		for (unsigned wait = 0; wait < 4 && moves == before; wait++)
		{
			if (wait_geometry_deadline(xfc, 80))
				xf_rail_flush_configure_geometry(xfc);
		}
		const BOOL deliveredLateTile =
		    moves == before + 1 && lastMove.left == 993 && lastMove.top == 32;
		CHECK(deliveredLateTile);
	}
	return TRUE;
out:
	return FALSE;
}

static BOOL test_resized_tile_late_reply(xfContext* xfc)
{
	/* The WM restores a tiled window while it is dragged, then tiles it again
	 * after the release. The reply to the reported drag bounds arrives last. */
	for (unsigned mode = 0; mode < 3; mode++)
	{
		const BOOL adjusted = mode == 1;
		const BOOL tileReported = mode == 2;
		reset_completion_fixture(xfc, 10);
		xfc->focused = FALSE;
		appWindow.local_move.state = LMS_TERMINATING;
		appWindow.windowOffsetX = -339;
		appWindow.windowOffsetY = 585;
		appWindow.x = -251;
		appWindow.y = 576;
		appWindow.width = 774;
		appWindow.height = 624;
		appWindow.completionGeometry =
		    (xfWindowGeometry){ .x = -251, .y = 576, .width = 774, .height = 624 };
		appWindow.supersededGeometry = appWindow.completionGeometry;
		appWindow.completionGeometryReported = TRUE;
		xf_rail_schedule_geometry(xfc, &appWindow, 0);
		const XConfigureEvent tile = {
			.send_event = True, .x = 66, .y = 32, .width = 927, .height = 1168
		};
		CHECK(xf_rail_update_configure_geometry(xfc, &appWindow, &tile));
		const unsigned before = moves;
		const unsigned beforeRequests = xMoves;
		if (tileReported)
		{
			/* A slow server: the tile is reported before the reply arrives. */
			appWindow.localMoveGeometryTime -= 50ULL * 1000000ULL;
			(void)xf_rail_adjust_position(xfc, &appWindow, nullptr);
			CHECK(moves == before + 1);
		}
		const WINDOW_ORDER_INFO info = { .windowId = wire_id(&appWindow),
			                             .fieldFlags = WINDOW_ORDER_FIELD_WND_OFFSET |
			                                           WINDOW_ORDER_FIELD_WND_SIZE };
		WINDOW_STATE_ORDER reply = { .windowOffsetX = -251,
			                         .windowOffsetY = 576,
			                         .windowWidth = adjusted ? 780 : 774,
			                         .windowHeight = 624 };
		CHECK(apply_server_update(&xfc->common.context, &info, &reply));
		CHECK(appWindow.windowWidth == reply.windowWidth && appWindow.windowHeight == 624);
		if (adjusted)
		{
			/* Not an echo of the report: the server size stays authoritative. */
			CHECK(xMoves == beforeRequests + 1 && appWindow.width == 780);
			continue;
		}
		const BOOL keptTile = xMoves == beforeRequests && appWindow.x == 66 && appWindow.y == 32 &&
		                      appWindow.width == 927 && appWindow.height == 1168;
		CHECK(keptTile);
		for (unsigned wait = 0; wait < 4 && moves == before; wait++)
		{
			CHECK(wait_geometry_deadline(xfc, 1000));
			xf_rail_flush_configure_geometry(xfc);
		}
		CHECK(moves == before + 1 && lastMove.left == 66 && lastMove.top == 32);
		CHECK(lastMove.right == 66 + 927 && lastMove.bottom == 32 + 1168);
		reply.windowOffsetX = 66;
		reply.windowOffsetY = 32;
		reply.windowWidth = 927;
		reply.windowHeight = 1168;
		CHECK(apply_server_update(&xfc->common.context, &info, &reply));
		appWindow.localMoveGeometryTime = winpr_GetTickCount64NS() - 1001ULL * 1000000ULL;
		(void)xf_rail_adjust_position(xfc, &appWindow, nullptr);
		CHECK(!appWindow.localMoveGeometryTime && moves == before + 1);
		CHECK(xMoves == beforeRequests && appWindow.width == 927 && appWindow.height == 1168);
	}
	return TRUE;
out:
	return FALSE;
}

static BOOL reply_during_request(xfContext* xfc, BOOL settling)
{
	/* A WM can tile in two steps without a gesture: move first, then resize.
	 * Both are reported; the reply to the first still has the old size. */
	reset_completion_fixture(xfc, 0);
	appWindow.localMoveGeometryTime = settling ? winpr_GetTickCount64NS() : 0;
	appWindow.x = 66;
	appWindow.y = 32;
	appWindow.windowOffsetX = 307;
	appWindow.windowOffsetY = 266;
	appWindow.windowWidth = 979;
	appWindow.windowHeight = 512;
	const unsigned before = moves;
	const WINDOW_ORDER_INFO info = { .windowId = wire_id(&appWindow),
		                             .fieldFlags = WINDOW_ORDER_FIELD_WND_OFFSET |
		                                           WINDOW_ORDER_FIELD_WND_SIZE };
	WINDOW_STATE_ORDER reply = {
		.windowOffsetX = 66, .windowOffsetY = 32, .windowWidth = 979, .windowHeight = 512
	};
	rdpContext* context = &xfc->common.context;
	CHECK(context->update->window->WindowUpdate(context, &info, &reply));
	CHECK(appWindow.windowGeometryPending && appWindow.requestedGeometry.width == 979);
	/* The current bounds already match, but the request in flight does not. */
	reply.windowWidth = 927;
	reply.windowHeight = 1168;
	CHECK(context->update->window->WindowUpdate(context, &info, &reply));
	const BOOL replaced =
	    appWindow.requestedGeometry.width == 927 && appWindow.requestedGeometry.height == 1168;
	CHECK(replaced);
	CHECK(acknowledge_window_request(xfc));
	CHECK(!appWindow.windowGeometryPending && appWindow.x == 66 && appWindow.y == 32);
	CHECK(appWindow.width == (INT64)appWindow.windowWidth &&
	      appWindow.height == (INT64)appWindow.windowHeight);
	(void)xf_rail_adjust_position(xfc, &appWindow, nullptr);
	CHECK(moves == before);
	return TRUE;
out:
	return FALSE;
}

static BOOL test_reply_during_request(xfContext* xfc)
{
	/* The same replies can also follow a gesture which is still settling. */
	return reply_during_request(xfc, FALSE) && reply_during_request(xfc, TRUE);
}

static BOOL test_keyboard_completion_error(xfContext* xfc)
{
	void* savedRdp = xfc->common.context.rdp;
	xfc->common.context.rdp = (void*)xfc;
	const KeySym keys[] = { XK_Return, XK_KP_Enter };
	for (size_t key = 0; key < ARRAYSIZE(keys); key++)
	{
		for (unsigned fail = 0; fail < 2; fail++)
		{
			reset_completion_fixture(xfc, 0);
			appWindow.localMoveGeometryTime = 0;
			appWindow.local_move.state = LMS_ACTIVE;
			appWindow.local_move.direction = NET_WM_MOVERESIZE_SIZE_KEYBOARD;
			appWindow.local_move.window_x = appWindow.x;
			appWindow.local_move.window_y = appWindow.y;
			appWindow.local_move.window_width = appWindow.width - 10;
			appWindow.local_move.window_height = appWindow.height;
			moveResult = fail ? ERROR_INTERNAL_ERROR : CHANNEL_RC_OK;
			lookupKey = keys[key];
			const unsigned before = aborts;
			const unsigned beforeMoves = moves;
			const XEvent event = { .xkey = { .type = KeyPress } };
			const BOOL consumed = xf_event_suppress_events(xfc, &appWindow, &event);
			const BOOL keyboardFailureHandled =
			    fail ? consumed && aborts == before + 1 : !consumed && aborts == before;
			CHECK(keyboardFailureHandled);
			CHECK(moves == beforeMoves + 1 && appWindow.local_move.state == LMS_TERMINATING);
			CHECK(!appWindow.local_move.completionPending);
			if (fail)
				CHECK(!appWindow.localMoveGeometryTime && !appWindow.geometryQueued);
			(void)xf_event_suppress_events(xfc, &appWindow, &event);
			CHECK(aborts == before + fail && moves == beforeMoves + 1);
		}
	}
	/* A changing snapshot is deferred, not a terminal channel failure. */
	moveResult = CHANNEL_RC_OK;
	reset_completion_fixture(xfc, 0);
	appWindow.localMoveGeometryTime = 0;
	appWindow.local_move.state = LMS_ACTIVE;
	appWindow.local_move.direction = NET_WM_MOVERESIZE_SIZE_KEYBOARD;
	appWindow.local_move.window_width = appWindow.width - 10;
	appWindow.local_move.window_height = appWindow.height;
	appWindow.configureGeometryPending = TRUE;
	changingAttributes = TRUE;
	lookupKey = XK_Return;
	const unsigned before = aborts;
	const unsigned beforeMoves = moves;
	const XEvent event = { .xkey = { .type = KeyPress } };
	CHECK(!xf_event_suppress_events(xfc, &appWindow, &event));
	CHECK(aborts == before && moves == beforeMoves && appWindow.local_move.completionPending);
	changingAttributes = FALSE;
	xf_rail_schedule_geometry(xfc, &appWindow, 0);
	xf_rail_flush_configure_geometry(xfc);
	CHECK(aborts == before && moves == beforeMoves + 1);
	CHECK(!appWindow.local_move.completionPending && appWindow.local_move.state == LMS_TERMINATING);
	reset_completion_fixture(xfc, 0);
	appWindow.local_move.state = LMS_ACTIVE;
	appWindow.local_move.direction = NET_WM_MOVERESIZE_MOVE_KEYBOARD;
	lookupKey = XK_Escape;
	CHECK(!xf_event_suppress_events(xfc, &appWindow, &event));
	CHECK(aborts == before && moves == beforeMoves + 1);
	CHECK(!appWindow.local_move.completionPending && appWindow.local_move.state == LMS_TERMINATING);
	xfc->common.context.rdp = savedRdp;
	moveResult = CHANNEL_RC_OK;
	return TRUE;
out:
	changingAttributes = FALSE;
	xfc->common.context.rdp = savedRdp;
	moveResult = CHANNEL_RC_OK;
	return FALSE;
}

static BOOL test_retry_recovery(xfContext* xfc)
{
	xf_rail_cancel_geometry(xfc, &appWindow);
	appWindow.localMoveGeometryTime = 0;
	appWindow.surfaceStale = TRUE;
	appWindow.surfaceId = UINT32_MAX;
	xf_rail_schedule_geometry(xfc, &appWindow, 0);
	xf_rail_flush_configure_geometry(xfc);
	CHECK(appWindow.surfaceStale && !appWindow.geometryQueued);
	/* Retain damage when no surface exists, without polling a missing mapping. */
	appWindow.surfaceStale = FALSE;
	CHECK(xf_AppWindowResize(xfc, &appWindow));
	const Pixmap oldPixmap = appWindow.pixmap;
	const unsigned oldFrees = pixmapFrees;
	appWindow.width = currentWidth = 600;
	appWindow.height = currentHeight = 420;
	pixmapFailure = TRUE;
	UINT32 previousDelay = 0;
	for (unsigned i = 0; i < 8; i++)
	{
		xf_rail_cancel_geometry(xfc, &appWindow);
		appWindow.backingRetryTime = 0;
		CHECK(!xf_AppWindowResize(xfc, &appWindow));
		CHECK(appWindow.backingRetryDelay >= previousDelay && appWindow.backingRetryDelay <= 1000);
		previousDelay = appWindow.backingRetryDelay;
		const unsigned attempts = pixmapAllocations;
		CHECK(!xf_AppWindowResize(xfc, &appWindow));
		CHECK(pixmapAllocations == attempts);
		CHECK(appWindow.pixmap == oldPixmap && pixmapFrees == oldFrees);
	}
	CHECK(previousDelay == 1000);
	pixmapFailure = FALSE;
	appWindow.backingRetryTime = 0;
	CHECK(xf_rail_sync_configure_geometry(xfc, &appWindow));
	CHECK(appWindow.pixmapWidth == 600 && !appWindow.backingRetryDelay);
	CHECK(!appWindow.configureGeometryPending && pixmapFrees == oldFrees + 1);
	/* A failed deferred send terminates once, rather than replaying release. */
	xf_rail_cancel_geometry(xfc, &appWindow);
	appWindow.local_move.state = LMS_ACTIVE;
	appWindow.local_move.direction = NET_WM_MOVERESIZE_MOVE;
	appWindow.local_move.completionPending = TRUE;
	appWindow.local_move.completionTime = winpr_GetTickCount64NS();
	const unsigned before = releases;
	inputSuccess = FALSE;
	xf_rail_schedule_geometry(xfc, &appWindow, 0);
	xf_rail_flush_configure_geometry(xfc);
	CHECK(!appWindow.local_move.completionPending && appWindow.local_move.state == LMS_TERMINATING);
	xf_rail_flush_configure_geometry(xfc);
	CHECK(releases == before + 1);
	inputSuccess = TRUE;
	return TRUE;
out:
	inputSuccess = TRUE;
	pixmapFailure = FALSE;
	return FALSE;
}

static DWORD WINAPI enqueue_idle_geometry(LPVOID arg)
{
	xfContext* xfc = arg;
	Sleep(20);
	xf_rail_schedule_geometry(xfc, &appWindow, 20);
	return 0;
}

static BOOL test_owned_geometry_deadline(xfContext* xfc)
{
	BOOL result = FALSE;
	HANDLE thread = nullptr;
	HANDLE idle = CreateEvent(nullptr, TRUE, FALSE, nullptr);
	CHECK(idle);
	xf_rail_cancel_geometry(xfc, &appWindow);
	appWindow.local_move.state = LMS_NOT_ACTIVE;
	appWindow.stateGeometryPending = FALSE;
	appWindow.configureGeometryPending = FALSE;
	appWindow.windowGeometryPending = FALSE;
	appWindow.serverConfigure = FALSE;
	appWindow.surfaceStale = FALSE;
	appWindow.is_mapped = TRUE;
	appWindow.resizeCapabilityKnown = appWindow.canResize = TRUE;
	appWindow.hasServerFrame = FALSE;
	appWindow.resizeMarginXKnown = appWindow.resizeMarginYKnown = TRUE;
	appWindow.width = 500;
	appWindow.windowWidth = 500;
	appWindow.height = 420;
	appWindow.windowHeight = 420;
	appWindow.windowOffsetX = 10;
	appWindow.windowOffsetY = appWindow.y = 20;
	appWindow.x = 300;
	appWindow.completionGeometryReported = FALSE;
	appWindow.localMoveGeometryTime = winpr_GetTickCount64NS() - 1100ULL * 1000000ULL;
	const unsigned before = moves;
	xfc->focused = TRUE;
	/* Construct the wait set BEFORE another thread queues any geometry. The
	 * idle event must already be watched; no X or network event will wake us. */
	HANDLE handles[] = { idle, xf_rail_geometry_event(xfc) };
	const DWORD count = handles[1] ? 2 : 1;
	CHECK(count == 2 && xf_rail_geometry_timeout(xfc, INFINITE) == INFINITE);
	thread = CreateThread(nullptr, 0, enqueue_idle_geometry, xfc, 0, nullptr);
	CHECK(thread);
	CHECK(WaitForMultipleObjects(count, handles, FALSE, 1000) == WAIT_OBJECT_0 + 1);
	CHECK(WaitForSingleObject(thread, 1000) == WAIT_OBJECT_0);
	CHECK(wait_geometry_deadline(xfc, 1000));
	xf_rail_flush_configure_geometry(xfc);
	CHECK(moves == before + 1 && appWindow.localMoveGeometryTime == 0);
	xf_rail_schedule_geometry(xfc, &appWindow, 20);
	xf_rail_cancel_geometry(xfc, &appWindow);
	CHECK(xf_rail_geometry_event(xfc) == xfc->xfRail->geometryEvent);
	/* A cancelled notification is consumed by the next deadline snapshot.
	 * Neither the stale wake nor a flush may resurrect work or spin. */
	CHECK(xf_rail_geometry_timeout(xfc, INFINITE) == INFINITE);
	CHECK(WaitForSingleObject(handles[1], 60) == WAIT_TIMEOUT);
	xf_rail_flush_configure_geometry(xfc);
	CHECK(moves == before + 1);
	CHECK(!xfc->xfRail->geometryPending && !appWindow.geometryQueued);
	result = TRUE;
out:
	if (thread)
	{
		(void)WaitForSingleObject(thread, INFINITE);
		CloseHandle(thread);
	}
	if (idle)
		CloseHandle(idle);
	return result;
}

static BOOL test_geometry_wait_timeout(xfContext* xfc)
{
	xf_rail_cancel_geometry(xfc, &appWindow);
	const HANDLE event = xf_rail_geometry_event(xfc);
	CHECK(event);
	CHECK(xf_rail_geometry_timeout(xfc, INFINITE) == INFINITE);
	CHECK(xf_rail_geometry_timeout(xfc, 17) == 17);
	CHECK(WaitForSingleObject(event, 0) == WAIT_TIMEOUT);
	xf_rail_schedule_geometry(xfc, &appWindow, 1000);
	CHECK(WaitForSingleObject(event, 0) == WAIT_OBJECT_0);
	CHECK(xf_rail_geometry_timeout(xfc, 17) == 17);
	/* Merely observing future work, or flushing before it is due, must not
	 * keep the wake event readable and turn the client loop into a poller. */
	for (unsigned i = 0; i < 20; i++)
	{
		xf_rail_flush_configure_geometry(xfc);
		CHECK(WaitForSingleObject(event, 0) == WAIT_TIMEOUT);
	}
	/* The caller's floatbar timeout, including a due-now frame, wins. */
	CHECK(xf_rail_geometry_timeout(xfc, 0) == 0);
	CHECK(xf_rail_geometry_timeout(xfc, 17) == 17);
	appWindow.geometryDeadline = winpr_GetTickCount64NS() + 123456789ULL;
	const UINT64 before = winpr_GetTickCount64NS();
	const DWORD timeout = xf_rail_geometry_timeout(xfc, INFINITE);
	const UINT64 after = winpr_GetTickCount64NS();
	const UINT64 minRemaining =
	    appWindow.geometryDeadline > after ? appWindow.geometryDeadline - after : 0;
	const UINT64 maxRemaining = appWindow.geometryDeadline - before;
	CHECK(timeout >= minRemaining / 1000000ULL + (minRemaining % 1000000ULL != 0));
	CHECK(timeout <= maxRemaining / 1000000ULL + (maxRemaining % 1000000ULL != 0));
	appWindow.geometryDeadline = UINT64_MAX;
	CHECK(xf_rail_geometry_timeout(xfc, INFINITE) == INFINITE - 1);
	appWindow.geometryDeadline = 0;
	CHECK(xf_rail_geometry_timeout(xfc, INFINITE) == 0);
	xf_rail_cancel_geometry(xfc, &appWindow);
	CHECK(xf_rail_geometry_timeout(xfc, INFINITE) == INFINITE);
	CHECK(WaitForSingleObject(event, 10) == WAIT_TIMEOUT);
	return TRUE;
out:
	xf_rail_cancel_geometry(xfc, &appWindow);
	return FALSE;
}

static BOOL test_geometry_desktop_mode_wait(xfContext* xfc)
{
	/* A server can leave RemoteApp mode (non-monitored desktop, logon error info)
	 * while window geometry is queued. The client loop services that work only
	 * in RemoteApp mode, so a due deadline must not keep its wait at zero. */
	xf_rail_cancel_geometry(xfc, &appWindow);
	xf_rail_schedule_geometry(xfc, &appWindow, 0);
	xfc->remote_app = FALSE;
	CHECK(xf_rail_geometry_timeout(xfc, INFINITE) == INFINITE);
	CHECK(xf_rail_geometry_timeout(xfc, 17) == 17);
	/* The work is kept and is due as soon as RemoteApp mode resumes. */
	CHECK(appWindow.geometryQueued);
	xfc->remote_app = TRUE;
	CHECK(xf_rail_geometry_timeout(xfc, INFINITE) == 0);
	xf_rail_cancel_geometry(xfc, &appWindow);
	return TRUE;
out:
	xfc->remote_app = TRUE;
	xf_rail_cancel_geometry(xfc, &appWindow);
	return FALSE;
}

static BOOL test_geometry_earlier_deadline(xfContext* xfc)
{
	BOOL result = FALSE;
	HANDLE thread = nullptr;
	xf_rail_cancel_geometry(xfc, &appWindow);
	const HANDLE event = xf_rail_geometry_event(xfc);
	CHECK(event);
	xf_rail_schedule_geometry(xfc, &appWindow, 1000);
	const DWORD original = xf_rail_geometry_timeout(xfc, INFINITE);
	CHECK(original > 20 && original <= 1000);
	/* Queue an earlier deadline AFTER the wait set and timeout snapshot.
	 * A wake is required; a cached timeout alone would wait the full second. */
	thread = CreateThread(nullptr, 0, enqueue_idle_geometry, xfc, 0, nullptr);
	CHECK(thread);
	CHECK(WaitForSingleObject(event, 500) == WAIT_OBJECT_0);
	CHECK(WaitForSingleObject(thread, 1000) == WAIT_OBJECT_0);
	CHECK(xf_rail_geometry_timeout(xfc, INFINITE) <= 20);
	CHECK(wait_geometry_deadline(xfc, 1000));
	xf_rail_cancel_geometry(xfc, &appWindow);
	CHECK(xf_rail_geometry_timeout(xfc, INFINITE) == INFINITE);
	CHECK(WaitForSingleObject(event, 10) == WAIT_TIMEOUT);
	result = TRUE;
out:
	if (thread)
	{
		(void)WaitForSingleObject(thread, INFINITE);
		CloseHandle(thread);
	}
	xf_rail_cancel_geometry(xfc, &appWindow);
	return result;
}

static BOOL test_focus_during_move(xfContext* xfc)
{
	BOOL result = FALSE;
	freerdp instance = { .context = &xfc->common.context };
	rdpInput input = WINPR_C_ARRAY_INIT;
	rdpInput* savedInput = xfc->common.context.input;
	const RAIL_LOCALMOVESIZE_ORDER end = { .windowId = (UINT32)appWindow.windowId };
	const KeyCode shift = 50;
	xfc->common.context.input = &input;
	xfc->X11_KEYCODE_TO_VIRTUAL_SCANCODE[shift] = RDP_SCANCODE_LSHIFT;
	xfc->KeyboardState[shift] = TRUE;
	xfc->focused = TRUE;
	appWindow.local_move =
	    (xfLocalMove){ .state = LMS_ACTIVE, .direction = NET_WM_MOVERESIZE_MOVE };
	xfc->xfRail->localMoveWindowId = appWindow.windowId;
	pointerMask = Button1Mask;
	const unsigned before = releases;

	/* The WM's own move grab belongs to the gesture: held keys stay down. */
	XEvent focus = { .xfocus = {
		                 .type = FocusOut, .window = appWindow.handle, .mode = NotifyGrab } };
	CHECK(xf_event_process(&instance, &focus));
	focus.xfocus.type = FocusIn;
	focus.xfocus.mode = NotifyUngrab;
	CHECK(xf_event_process(&instance, &focus));
	CHECK(xfc->focused && xfc->KeyboardState[shift] && keyReleases == 0);
	CHECK(appWindow.local_move.state == LMS_ACTIVE && releases == before);

	/* A genuine focus change reaches the normal focus and keyboard handling. */
	focus.xfocus.type = FocusOut;
	focus.xfocus.mode = NotifyNormal;
	CHECK(xf_event_process(&instance, &focus));
	CHECK(!xfc->focused && !xfc->KeyboardState[shift] && keyReleases == 1);
	CHECK(appWindow.local_move.state == LMS_ACTIVE && releases == before);
	focus.xfocus.type = FocusIn;
	CHECK(xf_event_process(&instance, &focus));
	CHECK(xfc->focused && appWindow.local_move.state == LMS_ACTIVE && releases == before);

	/* It still detects a release consumed by the WM, exactly once. */
	pointerMask = 0;
	focus.xfocus.type = FocusOut;
	focus.xfocus.mode = NotifyWhileGrabbed;
	CHECK(xf_event_process(&instance, &focus));
	CHECK(!xfc->focused && releases == before + 1);
	CHECK(appWindow.local_move.state == LMS_TERMINATING);
	focus.xfocus.type = FocusIn;
	focus.xfocus.mode = NotifyNormal;
	CHECK(xf_event_process(&instance, &focus));
	CHECK(xfc->focused && releases == before + 1 && keyReleases == 1);
	CHECK(complete_server_move(xfc, &end) == CHANNEL_RC_OK);
	CHECK(appWindow.local_move.state == LMS_NOT_ACTIVE);
	result = TRUE;
out:
	xfc->common.context.input = savedInput;
	xfc->KeyboardState[shift] = FALSE;
	xfc->X11_KEYCODE_TO_VIRTUAL_SCANCODE[shift] = 0;
	pointerMask = 0;
	return result;
}

static BOOL test_hidden_move_release(xfContext* xfc)
{
	BOOL result = FALSE;
	freerdp instance = { .context = &xfc->common.context };
	void* savedRdp = xfc->common.context.rdp;
	const button_map savedMap = xfc->button_map[0];
	xfc->common.context.rdp = (void*)xfc;
	xfc->button_map[0] = (button_map){ .button = Button1, .flags = PTR_FLAGS_BUTTON1 };
	const XEvent unmap = { .xunmap = { .type = UnmapNotify, .window = appWindow.handle } };
	const XEvent destroy = { .xdestroywindow = { .type = DestroyNotify,
		                                         .window = appWindow.handle } };
	const XEvent up = {
		.xbutton = { .type = ButtonRelease, .window = appWindow.handle, .button = Button1 }
	};
	appWindow.is_mapped = TRUE;

	/* The WM consumed the release before the window disappeared: forward it once. */
	appWindow.local_move = (xfLocalMove){
		.state = LMS_ACTIVE, .direction = NET_WM_MOVERESIZE_MOVE, .root_x = 10, .root_y = 20
	};
	xfc->xfRail->localMoveWindowId = appWindow.windowId;
	pointerMask = 0;
	rootX = 640;
	rootY = 360;
	unsigned before = releases;
	CHECK(!xf_event_suppress_events(xfc, &appWindow, &unmap));
	CHECK(releases == before + 1 && releaseX == 640 && releaseY == 360);
	CHECK(appWindow.local_move.state == LMS_NOT_ACTIVE && !xfc->xfRail->localMoveWindowId);
	CHECK(!xfc->xfRail->retiredPointerHeld);
	CHECK(!xf_event_suppress_events(xfc, &appWindow, &unmap));
	CHECK(releases == before + 1);

	/* A held button is released now; its later physical release is not repeated. */
	appWindow.local_move =
	    (xfLocalMove){ .state = LMS_STARTING, .direction = NET_WM_MOVERESIZE_SIZE_BOTTOMRIGHT };
	xfc->xfRail->localMoveWindowId = appWindow.windowId;
	pointerMask = Button1Mask;
	before = releases;
	CHECK(!xf_event_suppress_events(xfc, &appWindow, &destroy));
	CHECK(releases == before + 1 && xfc->xfRail->retiredPointerHeld);
	CHECK(xf_event_process(&instance, &up));
	CHECK(releases == before + 1 && !xfc->xfRail->retiredPointerHeld);
	CHECK(xf_event_process(&instance, &up));
	CHECK(releases == before + 2);

	/* A new press starts another gesture even if the old release was never seen. */
	appWindow.local_move =
	    (xfLocalMove){ .state = LMS_ACTIVE, .direction = NET_WM_MOVERESIZE_MOVE };
	xfc->xfRail->localMoveWindowId = appWindow.windowId;
	CHECK(!xf_event_suppress_events(xfc, &appWindow, &unmap));
	CHECK(xfc->xfRail->retiredPointerHeld);
	BOOL handled = TRUE;
	CHECK(xf_rail_handle_local_move(xfc, ButtonPress, Button3, TRUE, 0, 0, &handled));
	CHECK(!handled && xfc->xfRail->retiredPointerHeld);
	CHECK(xf_rail_handle_local_move(xfc, ButtonPress, Button1, TRUE, 0, 0, &handled));
	CHECK(!handled && !xfc->xfRail->retiredPointerHeld);

	/* A deferred physical release keeps its own coordinates. */
	appWindow.local_move = (xfLocalMove){ .state = LMS_ACTIVE,
		                                  .direction = NET_WM_MOVERESIZE_MOVE,
		                                  .completionPending = TRUE,
		                                  .release_x = 71,
		                                  .release_y = 72 };
	xfc->xfRail->localMoveWindowId = appWindow.windowId;
	before = releases;
	CHECK(!xf_event_suppress_events(xfc, &appWindow, &unmap));
	CHECK(releases == before + 1 && releaseX == 71 && releaseY == 72);
	CHECK(!xfc->xfRail->retiredPointerHeld);

	/* Forwarded releases, keyboard gestures and idle windows send nothing. */
	const xfLocalMove quiet[] = {
		{ .state = LMS_TERMINATING, .direction = NET_WM_MOVERESIZE_MOVE },
		{ .state = LMS_ACTIVE, .direction = NET_WM_MOVERESIZE_MOVE_KEYBOARD },
		{ .state = LMS_STARTING, .direction = NET_WM_MOVERESIZE_SIZE_KEYBOARD },
		{ .state = LMS_NOT_ACTIVE, .direction = NET_WM_MOVERESIZE_MOVE },
	};
	for (size_t i = 0; i < ARRAYSIZE(quiet); i++)
	{
		appWindow.local_move = quiet[i];
		xfc->xfRail->localMoveWindowId = appWindow.windowId;
		before = releases;
		CHECK(!xf_event_suppress_events(xfc, &appWindow, &unmap));
		CHECK(releases == before && appWindow.local_move.state == LMS_NOT_ACTIVE);
		CHECK(!xfc->xfRail->localMoveWindowId && !xfc->xfRail->retiredPointerHeld);
	}

	/* Another window disappearing does not retire the owner's gesture. */
	appWindow.local_move =
	    (xfLocalMove){ .state = LMS_ACTIVE, .direction = NET_WM_MOVERESIZE_MOVE };
	xfc->xfRail->localMoveWindowId = appWindow.windowId;
	XEvent other = unmap;
	other.xunmap.window = appWindow.handle + 1;
	before = releases;
	CHECK(xf_event_suppress_events(xfc, &appWindow, &other));
	CHECK(releases == before && appWindow.local_move.state == LMS_ACTIVE);
	CHECK(xfc->xfRail->localMoveWindowId == appWindow.windowId);

	/* A failed send is terminal, and the gesture is still forgotten. */
	pointerMask = 0;
	inputSuccess = FALSE;
	const unsigned abortsBefore = aborts;
	CHECK(!xf_event_suppress_events(xfc, &appWindow, &unmap));
	inputSuccess = TRUE;
	CHECK(aborts == abortsBefore + 1 && appWindow.local_move.state == LMS_NOT_ACTIVE);
	CHECK(!xfc->xfRail->localMoveWindowId);

	/* Deferred geometry work for an unmapped window retires its gesture the same way. */
	appWindow.local_move = (xfLocalMove){ .state = LMS_ACTIVE,
		                                  .direction = NET_WM_MOVERESIZE_MOVE,
		                                  .completionPending = TRUE,
		                                  .release_x = 81,
		                                  .release_y = 82 };
	xfc->xfRail->localMoveWindowId = appWindow.windowId;
	appWindow.is_mapped = FALSE;
	before = releases;
	flush_fixture_geometry(xfc);
	CHECK(releases == before + 1 && releaseX == 81 && releaseY == 82);
	CHECK(appWindow.local_move.state == LMS_NOT_ACTIVE && !xfc->xfRail->localMoveWindowId);
	result = TRUE;
out:
	appWindow.is_mapped = TRUE;
	inputSuccess = TRUE;
	pointerMask = 0;
	xfc->xfRail->retiredPointerHeld = FALSE;
	xfc->button_map[0] = savedMap;
	xfc->common.context.rdp = savedRdp;
	return result;
}

static BOOL test_signed_visibility_offsets(xfContext* xfc)
{
	BOOL result = FALSE;
#ifdef WITH_XEXT
	RECTANGLE_16 rect = { .left = 0, .top = 0, .right = 300, .bottom = 200 };
	appWindow.local_move.state = LMS_NOT_ACTIVE;
	appWindow.localMoveGeometryTime = 0;
	appWindow.visibilityShapeDeferred = FALSE;
	appWindow.rail_state = WINDOW_SHOW;
	appWindow.showState = WINDOW_SHOW;
	appWindow.dwStyle = WS_VISIBLE | WS_SIZEBOX;
	appWindow.windowWidth = (UINT32)appWindow.width;
	appWindow.windowHeight = (UINT32)appWindow.height;
	appWindow.visibilityRects = &rect;
	appWindow.numVisibilityRects = 1;
	/* Shape offsets are relative to the window origin and may be negative. */
	const struct
	{
		INT32 visibleX;
		INT32 visibleY;
		INT32 clientX;
		INT32 clientY;
		INT32 deltaX;
		INT32 deltaY;
		int x;
		int y;
	} cases[] = { { 100, 50, 108, 81, 0, 0, -8, -31 },
		          { 100, 50, 92, 81, 0, 0, 8, -31 },
		          { 100, 50, 100, 50, 0, 0, 0, 0 },
		          { -20, -10, -12, -2, 0, 0, -8, -8 },
		          { 100, 50, 120, 60, 7, 3, -13, -7 } };
	for (size_t i = 0; i < ARRAYSIZE(cases); i++)
	{
		appWindow.visibleOffsetX = cases[i].visibleX;
		appWindow.visibleOffsetY = cases[i].visibleY;
		appWindow.clientOffsetX = cases[i].clientX;
		appWindow.clientOffsetY = cases[i].clientY;
		appWindow.windowClientDeltaX = cases[i].deltaX;
		appWindow.windowClientDeltaY = cases[i].deltaY;
		const unsigned calls = shapeRectangles;
		xf_UpdateWindowVisibilityRects(xfc, &appWindow);
		CHECK(shapeRectangles == calls + 1 && shapeCount == 1);
		CHECK(shapeX == cases[i].x && shapeY == cases[i].y);
	}

	/* A gesture defers the shape; it is applied with its signed offset afterwards. */
	appWindow.local_move.state = LMS_ACTIVE;
	unsigned calls = shapeRectangles;
	xf_UpdateWindowVisibilityRects(xfc, &appWindow);
	CHECK(shapeRectangles == calls && appWindow.visibilityShapeDeferred);
	appWindow.local_move.state = LMS_NOT_ACTIVE;
	xf_UpdateWindowVisibilityRects(xfc, &appWindow);
	CHECK(shapeRectangles == calls + 1 && !appWindow.visibilityShapeDeferred);
	CHECK(shapeX == -13 && shapeY == -7);

	/* Maximized windows publish their full bounds without frame offsets. */
	appWindow.dwStyle |= WS_MAXIMIZE;
	calls = shapeRectangles;
	xf_UpdateWindowVisibilityRects(xfc, &appWindow);
	CHECK(shapeRectangles == calls + 1 && shapeX == 0 && shapeY == 0 && shapeCount == 1);
#endif
	result = TRUE;
#ifdef WITH_XEXT
out:
	appWindow.visibilityRects = nullptr;
	appWindow.numVisibilityRects = 0;
	appWindow.dwStyle = WS_VISIBLE | WS_SIZEBOX;
#endif
	return result;
}

/* A mouse move has just ended at 725,343. The server sized the window to 624x473 during the
 * move, its last position of the window is an older one. */
static BOOL drop_server_sized(xfContext* xfc)
{
	reset_completion_fixture(xfc, 0);
	appWindow.localMoveGeometryTime = 0;
	appWindow.rail_state = appWindow.showState = WINDOW_SHOW;
	appWindow.resizeMarginLeft = appWindow.resizeMarginRight = 10;
	appWindow.resizeMarginBottom = 10;
	appWindow.x = appWindow.windowOffsetX = 645;
	appWindow.y = appWindow.windowOffsetY = 275;
	appWindow.width = appWindow.windowWidth = 415;
	appWindow.height = appWindow.windowHeight = 315;
	appWindow.local_move = (xfLocalMove){ .state = LMS_ACTIVE,
		                                  .direction = NET_WM_MOVERESIZE_MOVE,
		                                  .window_x = 645,
		                                  .window_y = 275,
		                                  .window_width = 415,
		                                  .window_height = 315,
		                                  .positionGeneration = appWindow.serverPositionGeneration,
		                                  .sizeGeneration = appWindow.serverSizeGeneration };
	queuedGeometryValid = FALSE;
	const WINDOW_ORDER_INFO info = { .windowId = wire_id(&appWindow),
		                             .fieldFlags = WINDOW_ORDER_FIELD_WND_OFFSET |
		                                           WINDOW_ORDER_FIELD_WND_SIZE };
	const WINDOW_STATE_ORDER state = {
		.windowOffsetX = 652, .windowOffsetY = 278, .windowWidth = 624, .windowHeight = 473
	};
	CHECK(send_server_update(xfc, &info, &state));
	const XConfigureEvent local = {
		.send_event = True, .x = 725, .y = 343, .width = 415, .height = 315
	};
	CHECK(xf_rail_update_configure_geometry(xfc, &appWindow, &local));
	CHECK(xf_rail_end_local_move(xfc, &appWindow));
	CHECK(appWindow.windowGeometryPending && appWindow.width == 415);
	return is_requested(725, 343, 624, 473);
out:
	return FALSE;
}

/* Orders of the server arrive before the WM has answered the request at the end of a move. A
 * field which is not in the order is not a new decision of the server. */
static BOOL test_server_size_before_ack(xfContext* xfc)
{
	const UINT32 offset = WINDOW_ORDER_FIELD_WND_OFFSET;
	const UINT32 size = WINDOW_ORDER_FIELD_WND_SIZE;
	const struct
	{
		UINT32 fields;
		int order[4];
		int expected[4];
	} cases[] = {
		{ size, { 0, 0, 624, 473 }, { 725, 343, 624, 473 } },
		{ size, { 0, 0, 640, 480 }, { 725, 343, 640, 480 } },
		{ offset, { 729, 346, 0, 0 }, { 729, 346, 624, 473 } },
		{ offset | size, { 700, 300, 600, 400 }, { 700, 300, 600, 400 } },
		{ WINDOW_ORDER_FIELD_VIS_OFFSET, { 0 }, { 725, 343, 624, 473 } },
	};
	for (size_t i = 0; i < ARRAYSIZE(cases); i++)
	{
		const int* order = cases[i].order;
		const int* expected = cases[i].expected;
		CHECK(drop_server_sized(xfc));
		const unsigned before = moves;
		const WINDOW_ORDER_INFO info = { .windowId = wire_id(&appWindow),
			                             .fieldFlags = cases[i].fields };
		const WINDOW_STATE_ORDER state = { .windowOffsetX = order[0],
			                               .windowOffsetY = order[1],
			                               .windowWidth = (UINT32)order[2],
			                               .windowHeight = (UINT32)order[3],
			                               .visibleOffsetX = appWindow.visibleOffsetX,
			                               .visibleOffsetY = appWindow.visibleOffsetY };
		CHECK(send_server_update(xfc, &info, &state));
		CHECK(is_requested(expected[0], expected[1], expected[2], expected[3]));
		CHECK(acknowledge_window_request(xfc) && moves == before);
		CHECK(appWindow.x == expected[0] && appWindow.y == expected[1]);
		CHECK(appWindow.width == expected[2] && appWindow.height == expected[3]);
	}

	/* The same for the size: a request with the local size is still in flight. */
	reset_completion_fixture(xfc, 0);
	appWindow.localMoveGeometryTime = 0;
	queuedGeometryValid = FALSE;
	CHECK(!xf_MoveWindow(xfc, &appWindow, 100, 90, 500, 400));
	CHECK(is_requested(100, 90, 500, 400));
	const WINDOW_ORDER_INFO moved = { .windowId = wire_id(&appWindow), .fieldFlags = offset };
	const WINDOW_STATE_ORDER position = { .windowOffsetX = 110, .windowOffsetY = 95 };
	CHECK(send_server_update(xfc, &moved, &position));
	CHECK(is_requested(110, 95, 500, 400));

	/* The WM refuses the size, or tiles the window before it answers. Its bounds are reported
	 * after the bounded wait, the older position of the server does not come back. */
	const int finals[][4] = { { 725, 343, 415, 315 }, { 0, 0, 960, 1040 } };
	for (size_t i = 0; i < ARRAYSIZE(finals); i++)
	{
		const int* last = finals[i];
		CHECK(drop_server_sized(xfc));
		const unsigned before = moves;
		const WINDOW_ORDER_INFO info = { .windowId = wire_id(&appWindow), .fieldFlags = size };
		const WINDOW_STATE_ORDER state = { .windowWidth = 624, .windowHeight = 473 };
		CHECK(send_server_update(xfc, &info, &state));
		rootX = last[0];
		rootY = last[1];
		currentWidth = last[2];
		currentHeight = last[3];
		const UINT64 start = winpr_GetTickCount64NS();
		while ((moves == before) && (winpr_GetTickCount64NS() - start < 1500ULL * 1000000ULL))
		{
			CHECK(wait_geometry_deadline(xfc, 1500));
			xf_rail_flush_configure_geometry(xfc);
		}
		CHECK(moves == before + 1 && appWindow.x == last[0] && appWindow.y == last[1]);
		CHECK(lastMove.left == last[0] - 10 && lastMove.top == last[1]);
		CHECK(lastMove.right == last[0] + last[2] + 10);
		CHECK(lastMove.bottom == last[1] + last[3] + 10);
	}
	rootX = 700;
	rootY = 245;
	return TRUE;
out:
	rootX = 700;
	rootY = 245;
	return FALSE;
}

/* A release outside of all X11 windows can stay invisible: the pointer query keeps
 * returning the pressed button. The server must get the new size nevertheless, without
 * an invented release, because a resting user looks the same. */
static BOOL test_resting_resize(xfContext* xfc)
{
	reset_completion_fixture(xfc, 0);
	appWindow.localMoveGeometryTime = 0;
	appWindow.resizeMarginLeft = appWindow.resizeMarginRight = appWindow.resizeMarginBottom = 7;
	appWindow.windowOffsetX = 100;
	appWindow.windowOffsetY = 80;
	appWindow.windowWidth = 400;
	appWindow.windowHeight = 300;
	const int savedX = rootX;
	const int savedY = rootY;
	rootX = 100;
	rootY = 80;
	pointerSuccess = True;
	pointerMask = Button1Mask;
	const int directions[] = { NET_WM_MOVERESIZE_MOVE, NET_WM_MOVERESIZE_SIZE_BOTTOMRIGHT };
	for (size_t i = 0; i < ARRAYSIZE(directions); i++)
	{
		const BOOL resize = directions[i] != NET_WM_MOVERESIZE_MOVE;
		appWindow.width = 400;
		appWindow.height = 300;
		appWindow.local_move = (xfLocalMove){ .state = LMS_ACTIVE, .direction = directions[i] };
		xfc->xfRail->localMoveWindowId = appWindow.windowId;
		const unsigned before = moves;
		const unsigned released = releases;
		const XConfigureEvent grown = {
			.send_event = True, .x = 100, .y = 80, .width = 460, .height = 340
		};
		currentWidth = grown.width;
		currentHeight = grown.height;
		CHECK(xf_rail_update_configure_geometry(xfc, &appWindow, &grown));
		/* The size is still changing, nothing is reported yet. */
		xf_rail_flush_configure_geometry(xfc);
		CHECK(moves == before && appWindow.local_move.sizeReportPending == resize);
		CHECK(wait_geometry_deadline(xfc, 1000) == resize);
		xf_rail_flush_configure_geometry(xfc);
		CHECK(moves == before + (resize ? 1 : 0));
		CHECK(appWindow.local_move.state == LMS_ACTIVE && releases == released);
		CHECK(xfc->xfRail->localMoveWindowId == appWindow.windowId);
		/* Resting on does not repeat the report. */
		CHECK(!appWindow.local_move.sizeReportPending && !wait_geometry_deadline(xfc, 700));
		CHECK(moves == before + (resize ? 1 : 0));
	}
	CHECK(lastMove.left == 93 && lastMove.top == 80 && lastMove.right == 567 &&
	      lastMove.bottom == 427);

	/* The user continues and then releases: the final size and one release follow. */
	const unsigned before = moves;
	const unsigned released = releases;
	const XConfigureEvent last = {
		.send_event = True, .x = 100, .y = 80, .width = 500, .height = 360
	};
	currentWidth = last.width;
	currentHeight = last.height;
	CHECK(xf_rail_update_configure_geometry(xfc, &appWindow, &last));
	pointerMask = 0;
	BOOL handled = FALSE;
	CHECK(xf_rail_handle_local_move(xfc, ButtonRelease, Button1, TRUE, 599, 439, &handled));
	CHECK(handled && releases == released + 1 && moves == before + 1);
	CHECK(lastMove.right == 607 && lastMove.bottom == 447);
	CHECK(appWindow.local_move.state == LMS_TERMINATING);
	xf_rail_cancel_geometry(xfc, &appWindow);
	appWindow.local_move.state = LMS_NOT_ACTIVE;
	appWindow.localMoveGeometryTime = 0;
	xfc->xfRail->localMoveWindowId = 0;
	rootX = savedX;
	rootY = savedY;
	return TRUE;
out:
	return FALSE;
}

/* A local resize to 460x340 which rests long enough to be reported. */
static BOOL rest_resize(xfContext* xfc)
{
	reset_completion_fixture(xfc, 0);
	appWindow.localMoveGeometryTime = 0;
	appWindow.windowOffsetX = 100;
	appWindow.windowOffsetY = 80;
	appWindow.windowWidth = 400;
	appWindow.windowHeight = 300;
	appWindow.rail_state = WINDOW_SHOW;
	appWindow.showState = WINDOW_SHOW;
	appWindow.local_move =
	    (xfLocalMove){ .state = LMS_ACTIVE, .direction = NET_WM_MOVERESIZE_SIZE_BOTTOMRIGHT };
	xfc->xfRail->localMoveWindowId = appWindow.windowId;
	pointerMask = Button1Mask;
	const XConfigureEvent grown = {
		.send_event = True, .x = rootX, .y = rootY, .width = 460, .height = 340
	};
	currentWidth = grown.width;
	currentHeight = grown.height;
	CHECK(xf_rail_update_configure_geometry(xfc, &appWindow, &grown));
	CHECK(appWindow.local_move.sizeReportPending);
	return TRUE;
out:
	return FALSE;
}

static BOOL test_resting_resize_failures(xfContext* xfc)
{
	BOOL result = FALSE;
	freerdp instance = { .context = &xfc->common.context };
	void* savedRdp = xfc->common.context.rdp;
	const int savedX = rootX;
	const int savedY = rootY;
	xfc->common.context.rdp = (void*)xfc;
	pointerSuccess = True;
	rootY = 80;
	/* 0: the channel fails, 1: unknown margins, 2: a state without confirmation, 3: a rectangle
	 * outside of the protocol range. Only the first one is an error, none is repeated. */
	for (unsigned i = 0; i < 4; i++)
	{
		rootX = i == 3 ? INT16_MAX - 10 : 100;
		CHECK(rest_resize(xfc));
		moveResult = i == 0 ? ERROR_INTERNAL_ERROR : CHANNEL_RC_OK;
		if (i == 1)
			appWindow.resizeMarginYKnown = FALSE;
		if (i == 2)
			appWindow.showState = WINDOW_SHOW_MAXIMIZED;
		const unsigned before = moves;
		const unsigned aborted = aborts;
		const unsigned released = releases;
		CHECK(wait_geometry_deadline(xfc, 1000));
		xf_rail_flush_configure_geometry(xfc);
		CHECK(moves == before + (i == 0) && aborts == aborted + (i == 0));
		CHECK(!appWindow.local_move.sizeReportPending && !wait_geometry_deadline(xfc, 600));
		CHECK(appWindow.local_move.state == LMS_ACTIVE && releases == released);
		CHECK(moves == before + (i == 0) && aborts == aborted + (i == 0));
	}
	moveResult = CHANNEL_RC_OK;
	rootX = 100;

	/* The window disappears before and after the report: one release, no later report. */
	for (unsigned reported = 0; reported < 2; reported++)
	{
		CHECK(rest_resize(xfc));
		const unsigned before = moves;
		const unsigned released = releases;
		if (reported)
		{
			CHECK(wait_geometry_deadline(xfc, 1000));
			xf_rail_flush_configure_geometry(xfc);
		}
		CHECK(moves == before + reported && releases == released);
		const XEvent unmap = { .xunmap = { .type = UnmapNotify, .window = appWindow.handle } };
		CHECK(xf_event_process(&instance, &unmap) && !appWindow.is_mapped);
		CHECK(releases == released + 1 && appWindow.local_move.state == LMS_NOT_ACTIVE);
		if (wait_geometry_deadline(xfc, 700))
			xf_rail_flush_configure_geometry(xfc);
		CHECK(moves == before + reported && releases == released + 1);
	}
	result = TRUE;
out:
	xf_rail_cancel_geometry(xfc, &appWindow);
	moveResult = CHANNEL_RC_OK;
	xfc->common.context.rdp = savedRdp;
	xfc->xfRail->localMoveWindowId = 0;
	xfc->xfRail->retiredPointerHeld = FALSE;
	appWindow.is_mapped = TRUE;
	appWindow.showState = WINDOW_SHOW;
	appWindow.local_move.state = LMS_NOT_ACTIVE;
	appWindow.localMoveGeometryTime = 0;
	pointerMask = 0;
	rootX = savedX;
	rootY = savedY;
	return result;
}

/* The server sends another size during a mouse move, for example the scaled one after a
 * reconnect. Requests wait until the move ends, then the old X11 size must not win. */
static BOOL test_server_size_during_move(xfContext* xfc)
{
	const struct
	{
		int direction;
		int width; /* of the X11 window at the end */
		DWORD style;
		BOOL serverSize;
	} cases[] = {
		{ NET_WM_MOVERESIZE_MOVE, 415, 0, TRUE },
		{ NET_WM_MOVERESIZE_MOVE, 960, 0, FALSE }, /* tiled by the WM */
		{ NET_WM_MOVERESIZE_MOVE, 415, WS_MAXIMIZE, FALSE },
		{ NET_WM_MOVERESIZE_SIZE_RIGHT, 415, 0, FALSE },
	};
	const WINDOW_ORDER_INFO info = { .windowId = wire_id(&appWindow),
		                             .fieldFlags = WINDOW_ORDER_FIELD_WND_OFFSET |
		                                           WINDOW_ORDER_FIELD_WND_SIZE };
	for (size_t i = 0; i < ARRAYSIZE(cases); i++)
	{
		reset_completion_fixture(xfc, 0);
		appWindow.localMoveGeometryTime = 0;
		appWindow.rail_state = appWindow.showState = WINDOW_SHOW;
		appWindow.dwStyle |= cases[i].style;
		appWindow.resizeMarginLeft = appWindow.resizeMarginRight = 10;
		appWindow.resizeMarginBottom = 10;
		appWindow.x = appWindow.windowOffsetX = 645;
		appWindow.y = appWindow.windowOffsetY = 275;
		appWindow.width = appWindow.windowWidth = 415;
		appWindow.height = appWindow.windowHeight = 315;
		appWindow.local_move =
		    (xfLocalMove){ .state = LMS_ACTIVE,
			               .direction = cases[i].direction,
			               .window_x = 645,
			               .window_y = 275,
			               .window_width = 415,
			               .window_height = 315,
			               .positionGeneration = appWindow.serverPositionGeneration,
			               .sizeGeneration = appWindow.serverSizeGeneration };
		const unsigned before = moves;
		const unsigned requests = xMoves;
		WINDOW_STATE_ORDER state = {
			.windowOffsetX = 652, .windowOffsetY = 278, .windowWidth = 624, .windowHeight = 473
		};
		CHECK(apply_server_update(&xfc->common.context, &info, &state));
		CHECK(xMoves == requests && appWindow.width == 415);
		const XConfigureEvent local = {
			.send_event = True, .x = 725, .y = 343, .width = cases[i].width, .height = 315
		};
		CHECK(xf_rail_update_configure_geometry(xfc, &appWindow, &local));
		CHECK(xf_rail_end_local_move(xfc, &appWindow));
		CHECK(xMoves == requests + cases[i].serverSize);
		if (!cases[i].serverSize)
			continue;
		CHECK(moves == before && acknowledge_window_request(xfc));
		CHECK(appWindow.x == 725 && appWindow.y == 343);
		CHECK(appWindow.width == 624 && appWindow.height == 473);
		const RAIL_LOCALMOVESIZE_ORDER end = { .windowId = (UINT32)appWindow.windowId,
			                                   .moveSizeType = RAIL_WMSZ_MOVE,
			                                   .posX = 729,
			                                   .posY = 346 };
		CHECK(complete_server_move(xfc, &end) == CHANNEL_RC_OK);
		CHECK(xMoves == requests + 1 && moves == before);
		/* The position still differs. The report has the size of the server. */
		appWindow.localMoveGeometryTime -= 60ULL * 1000000ULL;
		(void)xf_rail_adjust_position(xfc, &appWindow, nullptr);
		CHECK(moves == before + 1);
		CHECK(lastMove.left == 715 && lastMove.top == 343);
		CHECK(lastMove.right == 1359 && lastMove.bottom == 826);
	}
	return TRUE;
out:
	return FALSE;
}

/* The backing of a resting resize cannot be allocated. Its retries see the same bounds again,
 * that is no new resize: the size is reported once, in time, and the allocation keeps its
 * backoff. */
static BOOL test_resting_resize_backing(xfContext* xfc)
{
	BOOL result = FALSE;
	const int savedX = rootX;
	const int savedY = rootY;
	rootX = 100;
	rootY = 80;
	pointerSuccess = True;
	CHECK(rest_resize(xfc));
	appWindow.backingRetryTime = 0;
	appWindow.backingRetryDelay = 0;
	pixmapFailure = TRUE;
	const XConfigureEvent grown = {
		.send_event = True, .x = 100, .y = 80, .width = 500, .height = 360
	};
	currentWidth = grown.width;
	currentHeight = grown.height;
	unsigned before = moves;
	const unsigned released = releases;
	const UINT64 start = winpr_GetTickCount64NS();
	CHECK(!xf_rail_update_configure_geometry(xfc, &appWindow, &grown));
	CHECK(appWindow.local_move.sizeReportPending && appWindow.configureGeometryPending);
	UINT64 reported = 0;
	while (winpr_GetTickCount64NS() - start < 2500ULL * 1000000ULL)
	{
		const UINT32 delay = appWindow.backingRetryDelay;
		CHECK(wait_geometry_deadline(xfc, 1500));
		xf_rail_flush_configure_geometry(xfc);
		CHECK(appWindow.configureGeometryPending && appWindow.backingRetryDelay >= delay);
		if (!reported && (moves != before))
			reported = winpr_GetTickCount64NS() - start;
	}
	CHECK(moves == before + 1 && reported && reported < 1500ULL * 1000000ULL);
	CHECK(lastMove.left == 100 && lastMove.top == 80);
	CHECK(lastMove.right == 600 && lastMove.bottom == 440);
	CHECK(!appWindow.local_move.sizeReportPending && releases == released);
	CHECK(appWindow.local_move.state == LMS_ACTIVE && appWindow.backingRetryDelay > 0);

	/* The allocation succeeds again: no other report. */
	pixmapFailure = FALSE;
	while (appWindow.configureGeometryPending)
	{
		CHECK(wait_geometry_deadline(xfc, 1500));
		xf_rail_flush_configure_geometry(xfc);
	}
	CHECK(moves == before + 1 && appWindow.width == 500 && appWindow.height == 360);
	CHECK(!wait_geometry_deadline(xfc, 600) && moves == before + 1 && releases == released);

	/* The user goes on. That is a new size with a report of its own. */
	XConfigureEvent next = grown;
	next.width = currentWidth = 520;
	CHECK(xf_rail_update_configure_geometry(xfc, &appWindow, &next));
	CHECK(appWindow.local_move.sizeReportPending && wait_geometry_deadline(xfc, 1000));
	xf_rail_flush_configure_geometry(xfc);
	CHECK(moves == before + 2 && lastMove.right == 620 && releases == released);
	result = TRUE;
out:
	pixmapFailure = FALSE;
	xf_rail_cancel_geometry(xfc, &appWindow);
	appWindow.configureGeometryPending = FALSE;
	appWindow.backingRetryTime = 0;
	appWindow.backingRetryDelay = 0;
	xfc->xfRail->localMoveWindowId = 0;
	appWindow.local_move.state = LMS_NOT_ACTIVE;
	appWindow.localMoveGeometryTime = 0;
	pointerMask = 0;
	rootX = savedX;
	rootY = savedY;
	return result;
}

/* The end of a keyboard resize is a key press, which cannot get lost like the release of a
 * button. A pause is not reported, Enter and Escape finish it as before. */
static BOOL test_resting_keyboard_resize(xfContext* xfc)
{
	BOOL result = FALSE;
	const int savedX = rootX;
	const int savedY = rootY;
	rootX = 100;
	rootY = 80;
	for (unsigned enter = 0; enter < 2; enter++)
	{
		CHECK(rest_resize(xfc));
		xf_rail_cancel_geometry(xfc, &appWindow);
		appWindow.local_move.sizeReportPending = FALSE;
		appWindow.local_move.direction = NET_WM_MOVERESIZE_SIZE_KEYBOARD;
		const XConfigureEvent grown = {
			.send_event = True, .x = 100, .y = 80, .width = 480, .height = 350
		};
		currentWidth = grown.width;
		currentHeight = grown.height;
		const unsigned before = moves;
		const unsigned released = releases;
		CHECK(xf_rail_update_configure_geometry(xfc, &appWindow, &grown));
		CHECK(!appWindow.local_move.sizeReportPending && !wait_geometry_deadline(xfc, 700));
		CHECK(moves == before && appWindow.local_move.state == LMS_ACTIVE);
		CHECK(!xf_rail_local_move_key(xfc, &appWindow, enter ? XK_Return : XK_Escape));
		CHECK(appWindow.local_move.state == LMS_TERMINATING);
		CHECK(moves == before + enter && releases == released);
		if (enter)
			CHECK(lastMove.right == 580 && lastMove.bottom == 430);
	}
	result = TRUE;
out:
	xf_rail_cancel_geometry(xfc, &appWindow);
	xfc->xfRail->localMoveWindowId = 0;
	appWindow.local_move.state = LMS_NOT_ACTIVE;
	appWindow.localMoveGeometryTime = 0;
	pointerMask = 0;
	rootX = savedX;
	rootY = savedY;
	return result;
}

static BOOL test_missing_move_end(xfContext* xfc)
{
	const RAIL_LOCALMOVESIZE_ORDER start = { .windowId = (UINT32)appWindow.windowId,
		                                     .isMoveSizeStart = 1,
		                                     .moveSizeType = RAIL_WMSZ_MOVE };
	const RAIL_LOCALMOVESIZE_ORDER end = { .windowId = (UINT32)appWindow.windowId,
		                                   .moveSizeType = RAIL_WMSZ_MOVE };

	/* The server's end for a locally completed move is lost. Its next start
	 * implies that the old move finished and must begin a new gesture. */
	reset_completion_fixture(xfc, 0);
	appWindow.local_move =
	    (xfLocalMove){ .state = LMS_TERMINATING, .direction = NET_WM_MOVERESIZE_MOVE };
	appWindow.serverMoveActive = TRUE;
	xfc->xfRail->localMoveWindowId = 0;
	unsigned messages = clientMessages;
	CHECK(xfc->rail->ServerLocalMoveSize(xfc->rail, &start) == CHANNEL_RC_OK);
	CHECK(appWindow.local_move.state == LMS_STARTING);
	CHECK(xfc->xfRail->localMoveWindowId == appWindow.windowId);
	CHECK(clientMessages == messages + 1 && lastClientDirection == NET_WM_MOVERESIZE_MOVE);
	CHECK(complete_server_move(xfc, &end) == CHANNEL_RC_OK);
	CHECK(appWindow.local_move.state == LMS_NOT_ACTIVE && !xfc->xfRail->localMoveWindowId);

	/* Without another gesture, local ownership ends with the completion deadline. */
	reset_completion_fixture(xfc, 1001);
	appWindow.local_move =
	    (xfLocalMove){ .state = LMS_TERMINATING, .direction = NET_WM_MOVERESIZE_MOVE };
	appWindow.serverMoveActive = TRUE;
	appWindow.visibilityShapeDeferred = TRUE;
	xfc->xfRail->localMoveWindowId = appWindow.windowId;
	BOOL redraw = FALSE;
	(void)xf_rail_adjust_position(xfc, &appWindow, &redraw);
	CHECK(appWindow.local_move.state == LMS_NOT_ACTIVE && !appWindow.localMoveGeometryTime);
	CHECK(!xfc->xfRail->localMoveWindowId && !appWindow.visibilityShapeDeferred);

	/* A late end cannot cancel anything; the next gesture still starts and ends. */
	messages = clientMessages;
	CHECK(complete_server_move(xfc, &end) == CHANNEL_RC_OK);
	CHECK(appWindow.local_move.state == LMS_NOT_ACTIVE && clientMessages == messages);
	CHECK(!appWindow.serverMoveActive);
	CHECK(xfc->rail->ServerLocalMoveSize(xfc->rail, &start) == CHANNEL_RC_OK);
	CHECK(appWindow.local_move.state == LMS_STARTING && clientMessages == messages + 1);
	CHECK(complete_server_move(xfc, &end) == CHANNEL_RC_OK);
	CHECK(appWindow.local_move.state == LMS_NOT_ACTIVE && !xfc->xfRail->localMoveWindowId);
	return TRUE;
out:
	return FALSE;
}

static BOOL test_backing_failure_guard(xfContext* xfc)
{
	BOOL result = FALSE;
	/* A completed move observes a new WM size whose backing cannot be allocated. */
	reset_completion_fixture(xfc, 1001);
	appWindow.configureGeometryPending = TRUE;
	appWindow.backingRetryTime = 0;
	appWindow.backingRetryDelay = 400;
	currentWidth = 940;
	pixmapFailure = TRUE;
	xfc->focused = FALSE;
	const unsigned allocations = pixmapAllocations;
	flush_fixture_geometry(xfc);
	/* The observed geometry is kept and the guard expires despite the failure. */
	CHECK(appWindow.width == 940 && appWindow.configureGeometryPending);
	CHECK(!appWindow.localMoveGeometryTime && pixmapAllocations == allocations + 1);
	/* Retries follow the allocation backoff instead of the 50 ms gesture cadence. */
	CHECK(appWindow.backingRetryDelay == 800 && appWindow.geometryQueued);
	const UINT64 now = winpr_GetTickCount64NS();
	CHECK(appWindow.geometryDeadline > now + 700ULL * 1000000ULL);
	result = TRUE;
out:
	pixmapFailure = FALSE;
	currentWidth = 500;
	xfc->focused = TRUE;
	xf_rail_cancel_geometry(xfc, &appWindow);
	return result;
}

static BOOL test_show_backing_failure(xfContext* xfc)
{
	BOOL result = FALSE;
	/* An expired show transition overlaps a completed move, and the WM's new
	 * size cannot get a backing pixmap. Failed or unstable X11 queries are not
	 * a snapshot and must keep the show guard. */
	const struct
	{
		Status attributes;
		BOOL changing;
	} unusable[] = { { 0, FALSE }, { 1, TRUE } };
	for (size_t i = 0; i < ARRAYSIZE(unusable); i++)
	{
		reset_completion_fixture(xfc, 1001);
		appWindow.stateGeometryPending = TRUE;
		appWindow.stateGeometryDeadline = winpr_GetTickCount64NS() - 1000000ULL;
		appWindow.configureGeometryPending = TRUE;
		attributesSuccess = unusable[i].attributes;
		changingAttributes = unusable[i].changing;
		flush_fixture_geometry(xfc);
		attributesSuccess = 1;
		changingAttributes = FALSE;
		CHECK(appWindow.stateGeometryPending && appWindow.geometryQueued);
	}

	/* A recorded stable snapshot retires both guards despite the failure. */
	reset_completion_fixture(xfc, 1001);
	appWindow.stateGeometryPending = TRUE;
	appWindow.stateGeometryDeadline = winpr_GetTickCount64NS() - 1000000ULL;
	appWindow.configureGeometryPending = TRUE;
	appWindow.backingRetryTime = 0;
	appWindow.backingRetryDelay = 400;
	currentWidth = 940;
	pixmapFailure = TRUE;
	xfc->focused = FALSE;
	const unsigned allocations = pixmapAllocations;
	flush_fixture_geometry(xfc);
	CHECK(!appWindow.stateGeometryPending && !appWindow.localMoveGeometryTime);
	CHECK(appWindow.width == 940 && appWindow.configureGeometryPending);
	CHECK(pixmapAllocations == allocations + 1 && appWindow.backingRetryDelay == 800);
	/* Retries follow the allocation backoff, not the 50 ms guard cadence. */
	const UINT64 now = winpr_GetTickCount64NS();
	CHECK(appWindow.geometryQueued && appWindow.geometryDeadline > now + 700ULL * 1000000ULL);

	/* Recovery: the next due retry replaces the backing and ends the retries. */
	pixmapFailure = FALSE;
	appWindow.backingRetryTime = 0;
	flush_fixture_geometry(xfc);
	CHECK(!appWindow.configureGeometryPending && !appWindow.backingRetryDelay);
	CHECK(pixmapAllocations == allocations + 2);
	result = TRUE;
out:
	attributesSuccess = 1;
	changingAttributes = FALSE;
	pixmapFailure = FALSE;
	currentWidth = 500;
	xfc->focused = TRUE;
	appWindow.stateGeometryPending = FALSE;
	xf_rail_cancel_geometry(xfc, &appWindow);
	return result;
}

static BOOL test_local_move_key_dispatch(xfContext* xfc)
{
	BOOL result = FALSE;
	freerdp instance = { .context = &xfc->common.context };
	void* savedRdp = xfc->common.context.rdp;
	xfc->common.context.rdp = (void*)xfc;
	const XEvent press = { .xkey = { .type = KeyPress, .window = appWindow.handle } };

	/* Through the real dispatcher, a key during a pointer gesture belongs to
	 * the WM unless it is a modifier. */
	reset_completion_fixture(xfc, 0);
	appWindow.localMoveGeometryTime = 0;
	appWindow.local_move =
	    (xfLocalMove){ .state = LMS_ACTIVE, .direction = NET_WM_MOVERESIZE_MOVE };
	const unsigned moveBefore = moves;
	lookupKey = XK_f;
	CHECK(xf_event_process(&instance, &press));
	CHECK(appWindow.local_move.state == LMS_ACTIVE && moves == moveBefore);

	/* A failed keyboard completion is consumed and ends the connection. */
	appWindow.local_move = (xfLocalMove){ .state = LMS_ACTIVE,
		                                  .direction = NET_WM_MOVERESIZE_SIZE_KEYBOARD,
		                                  .window_x = appWindow.x,
		                                  .window_y = appWindow.y,
		                                  .window_width = appWindow.width - 10,
		                                  .window_height = appWindow.height };
	moveResult = ERROR_INTERNAL_ERROR;
	lookupKey = XK_Return;
	const unsigned abortsBefore = aborts;
	CHECK(xf_event_process(&instance, &press));
	CHECK(aborts == abortsBefore + 1 && moves == moveBefore + 1);
	CHECK(appWindow.local_move.state == LMS_TERMINATING && !appWindow.geometryQueued);
	result = TRUE;
out:
	moveResult = CHANNEL_RC_OK;
	lookupKey = XK_Return;
	appWindow.local_move.state = LMS_NOT_ACTIVE;
	xfc->common.context.rdp = savedRdp;
	return result;
}

static BOOL test_context_lifecycle(xfContext* xfc)
{
	BOOL result = FALSE;
	BOOL handled = TRUE;
	xfContext other = WINPR_C_ARRAY_INIT;
	rdpWindowUpdate windows = WINPR_C_ARRAY_INIT;
	rdpUpdate update = { .window = &windows };
	RailClientContext rail = WINPR_C_ARRAY_INIT;
	RailClientContext duplicate = WINPR_C_ARRAY_INIT;
	xfAppWindow pending = WINPR_C_ARRAY_INIT;
	other.log = xfc->log;
	other.UseXThreads = TRUE;
	other.remote_app = TRUE;
	other.common.context.update = &update;
	other.common.context.settings = xfc->common.context.settings;
	CHECK(xf_rail_init(nullptr, &rail) == 0);
	CHECK(xf_rail_init(&other, nullptr) == 0);
	CHECK(!other.xfRail && !other.rail && !rail.custom);
	CHECK(xf_rail_geometry_event(&other) == nullptr);
	CHECK(xf_rail_handle_local_move(&other, ButtonRelease, Button1, TRUE, 0, 0, &handled));
	CHECK(!handled && xf_rail_check_local_move(&other));
#if defined(__linux__)
	/* The wake event needs a descriptor. Exhaust descriptors only for
	 * initialization, then restore the limit before checking failure cleanup. */
	struct rlimit original = WINPR_C_ARRAY_INIT;
	CHECK(getrlimit(RLIMIT_NOFILE, &original) == 0);
	struct rlimit exhausted = original;
	exhausted.rlim_cur = 0;
	CHECK(setrlimit(RLIMIT_NOFILE, &exhausted) == 0);
	const int initialized = xf_rail_init(&other, &rail);
	const int restored = setrlimit(RLIMIT_NOFILE, &original);
	CHECK(restored == 0);
	CHECK(!initialized && !other.xfRail && !other.rail && !rail.custom);
#endif
	/* The icon cache is the last resource acquired before publication. Rejecting its
	 * size releases everything acquired before and binds neither the channel nor updates. */
	rdpSettings* settings = other.common.context.settings;
	const UINT32 iconCaches = freerdp_settings_get_uint32(settings, FreeRDP_RemoteAppNumIconCaches);
	const UINT32 iconEntries =
	    freerdp_settings_get_uint32(settings, FreeRDP_RemoteAppNumIconCacheEntries);
	const struct
	{
		UINT32 caches;
		UINT32 entries;
		BOOL valid;
	} iconSizes[] = { { UINT8_MAX + 1, 1, FALSE },
		              { 1, UINT16_MAX + 1, FALSE },
		              { UINT32_MAX, UINT32_MAX, FALSE },
		              { 1, 1, TRUE } };
	for (size_t i = 0; i < ARRAYSIZE(iconSizes); i++)
	{
		const BOOL configured =
		    freerdp_settings_set_uint32(settings, FreeRDP_RemoteAppNumIconCaches,
		                                iconSizes[i].caches) &&
		    freerdp_settings_set_uint32(settings, FreeRDP_RemoteAppNumIconCacheEntries,
		                                iconSizes[i].entries);
		const BOOL created = configured && xf_rail_init(&other, &rail);
		/* Later scenarios share these settings, restore them before any check. */
		const BOOL reset =
		    freerdp_settings_set_uint32(settings, FreeRDP_RemoteAppNumIconCaches, iconCaches) &&
		    freerdp_settings_set_uint32(settings, FreeRDP_RemoteAppNumIconCacheEntries,
		                                iconEntries);
		CHECK(configured && reset);
		CHECK(created == iconSizes[i].valid);
		if (iconSizes[i].valid)
		{
			CHECK(other.xfRail && other.xfRail->iconCache);
			CHECK(xf_rail_uninit(&other, &rail));
		}
		else
			CHECK(!windows.MonitoredDesktop && !rail.ServerLocalMoveSize);
		CHECK(!other.xfRail && !other.rail && !rail.custom);
	}
	for (size_t attempt = 0; attempt < 2; attempt++)
	{
		CHECK(xf_rail_init(&other, &rail));
		CHECK(other.xfRail && other.xfRail != xfc->xfRail);
		CHECK(other.rail == &rail && rail.custom == &other);
		CHECK(other.xfRail->windows && other.xfRail->iconCache);
		CHECK(!other.xfRail->inputWatches && !other.xfRail->geometryPending);
		CHECK(!other.xfRail->activeWindowId && !other.xfRail->localMoveWindowId);
		CHECK(!other.xfRail->geometryGeneration);
		xfRailContext* context = other.xfRail;
		CHECK(!xf_rail_init(&other, &duplicate));
		CHECK(other.xfRail == context && other.rail == &rail && !duplicate.custom);
		pending.xfc = &other;
		xf_rail_schedule_geometry(&other, &pending, 1000);
		CHECK(other.xfRail->geometryPending == &pending && pending.geometryQueued);
		CHECK(xfc->xfRail->geometryPending != &pending);
		xf_rail_cancel_geometry(&other, &pending);
		CHECK(!other.xfRail->geometryPending && !pending.geometryQueued);
		const WINDOW_ORDER_INFO desktopInfo = {
			.fieldFlags = WINDOW_ORDER_TYPE_DESKTOP | WINDOW_ORDER_FIELD_DESKTOP_ACTIVE_WND
		};
		const MONITORED_DESKTOP_ORDER desktop = { .activeWindowId = 0x300d0 };
		CHECK(windows.MonitoredDesktop(&other.common.context, &desktopInfo, &desktop));
		CHECK(other.xfRail->activeWindowId == 0x300d0);
		CHECK(xf_rail_uninit(&other, &rail));
		CHECK(!other.xfRail && !other.rail && !rail.custom && !other.appWindow);
		/* Update callbacks outlive the channel; a late order must not use its context. */
		CHECK(windows.MonitoredDesktop(&other.common.context, &desktopInfo, &desktop));
		CHECK(xf_rail_geometry_event(&other) == nullptr);
		CHECK(xf_rail_geometry_timeout(&other, 17) == 17);
		CHECK(xf_rail_check_local_move(&other));
		xf_rail_flush_configure_geometry(&other);
		CHECK(xf_rail_uninit(&other, &rail));
	}
	result = TRUE;
out:
	xf_rail_uninit(&other, &rail);
	return result;
}

int main(int argc, char* argv[])
{
	int result = 1;
	BOOL railInitialized = FALSE;
	xfContext xfc = WINPR_C_ARRAY_INIT;
	Screen screen = WINPR_C_ARRAY_INIT;
	rdpWindowUpdate windows = WINPR_C_ARRAY_INIT;
	rdpUpdate update = { .window = &windows };
	RailClientContext rail = { .ClientWindowMove = sendMove };
	rdpGdi gdi = { .gfx = (RdpgfxClientContext*)1 };
	xfc.log = WLog_Get("com.freerdp.client.x11");
	xfc.screen = &screen;
	xfc.depth = 24;
	/* The worker and client deadline snapshot must share a real recursive lock. */
	xfc.UseXThreads = FALSE;
	xfc.mutex = CreateMutex(nullptr, FALSE, nullptr);
	CHECK(xfc.mutex);
	xfc.common.context.update = &update;
	xfc.common.context.gdi = &gdi;
	xfc.common.context.settings = freerdp_settings_new(0);
	CHECK(xfc.common.context.settings);
	CHECK(xf_rail_init(&xfc, &rail));
	railInitialized = TRUE;
	CHECK(xf_rail_geometry_event(&xfc));
	CHECK(xf_rail_geometry_timeout(&xfc, INFINITE) == INFINITE);
	CHECK(WaitForSingleObject(xf_rail_geometry_event(&xfc), 0) == WAIT_TIMEOUT);
	appWindow.windowId = 0x300d0;
	appWindow.xfc = &xfc;
	appWindow.surfaceId = UINT32_MAX;
	CHECK(HashTable_Insert(xfc.xfRail->windows, &appWindow.windowId, &appWindow));
	CHECK(map_window_handle(&xfc, &appWindow));
	appWindow.is_mapped = TRUE;
	appWindow.windowOffsetX = 48;
	appWindow.windowWidth = 395;
	appWindow.windowHeight = 375;
	XConfigureEvent event = { .send_event = True, .x = 48, .width = 395, .height = 375 };

	if (argc == 2)
	{
		const struct
		{
			const char* name;
			BOOL (*run)(xfContext*);
		} cases[] = {
			{ "context-lifecycle", test_context_lifecycle },
			{ "pending-size", test_replace_pending_size },
			{ "same-size-snap", test_same_size_tile },
			{ "reply-before-tile", test_reply_before_tile },
			{ "late-reply-before-tile", test_late_reply_before_tile },
			{ "late-tile-delivery", test_late_tile_delivery },
			{ "completed-server-move", test_completed_server_move },
			{ "resized-tile-late-reply", test_resized_tile_late_reply },
			{ "reply-during-request", test_reply_during_request },
			{ "keyboard-completion-error", test_keyboard_completion_error },
			{ "retry-recovery", test_retry_recovery },
			{ "refused-release", test_refused_move_release },
			{ "show-transition", test_state_transition_deadline },
			{ "idle-deadline", test_owned_geometry_deadline },
			{ "wait-timeout", test_geometry_wait_timeout },
			{ "earlier-deadline", test_geometry_earlier_deadline },
			{ "desktop-mode-wait", test_geometry_desktop_mode_wait },
			{ "mouse-modifiers", test_mouse_modifier_balance },
			{ "invalid-mode", test_unknown_move_type },
			{ "focus-during-move", test_focus_during_move },
			{ "hidden-move-release", test_hidden_move_release },
			{ "signed-visibility", test_signed_visibility_offsets },
			{ "server-size-during-move", test_server_size_during_move },
			{ "server-size-before-ack", test_server_size_before_ack },
			{ "missing-move-end", test_missing_move_end },
			{ "resting-resize", test_resting_resize },
			{ "resting-resize-failures", test_resting_resize_failures },
			{ "resting-resize-backing", test_resting_resize_backing },
			{ "resting-keyboard-resize", test_resting_keyboard_resize },
			{ "backing-failure-guard", test_backing_failure_guard },
			{ "show-backing-failure", test_show_backing_failure },
			{ "key-dispatch", test_local_move_key_dispatch },
			{ "fixed-move-burst", test_fixed_move_burst },
			{ "fixed-move-refused", test_fixed_move_refused },
			{ "fixed-move-repeated", test_fixed_move_repeated },
			{ "fixed-move-returned", test_fixed_move_returned },
			{ "fixed-move-superseded", test_fixed_move_superseded },
		};
		/* Each isolated case gets a fresh process and complete base state.
		 * The legacy combined scenario below intentionally retains its replies. */
		xfc.remote_app = TRUE;
		xfc.focused = TRUE;
		appWindow.resizeCapabilityKnown = appWindow.canResize = TRUE;
		appWindow.resizeMarginXKnown = appWindow.resizeMarginYKnown = TRUE;
		appWindow.width = 500;
		appWindow.windowWidth = 500;
		appWindow.height = 420;
		appWindow.windowHeight = 420;
		for (size_t i = 0; i < ARRAYSIZE(cases); i++)
		{
			if (strcmp(argv[1], cases[i].name) != 0)
				continue;
			CHECK(cases[i].run(&xfc));
			result = 0;
			goto out;
		}
		CHECK(FALSE);
	}

	/* Keep the fixture and event across scenarios to exercise consecutive
	 * gestures and pending server replies in their original order. */
	CHECK(test_configure_snapshots(&xfc, &event));
	CHECK(test_server_reconciliation(&xfc, &event));
	CHECK(test_native_moves(&xfc, &event));
	CHECK(test_resize_and_keyboard_completion(&xfc, &event));
	CHECK(test_real_configure_snapshots(&xfc, &event));
	CHECK(test_move_end_ordering(&xfc));
	CHECK(test_cancel_pending_completion(&xfc));
	CHECK(test_fixed_size_hints(&xfc));
	CHECK(test_pointer_activation(&xfc));
	CHECK(test_deferred_repaint(&xfc));
	CHECK(test_connection_move_owner(&xfc));
	CHECK(test_resize_style_transitions(&xfc));
	CHECK(test_requested_observed_geometry(&xfc));
	CHECK(test_move_end_position(&xfc));
	CHECK(test_tiled_position_before_size(&xfc));
	CHECK(test_same_size_tile(&xfc));
	CHECK(test_fixed_frame_zero_margins(&xfc));
	CHECK(test_refused_move_release(&xfc));
	CHECK(test_replace_pending_size(&xfc));
	CHECK(test_state_transition_deadline(&xfc));
	CHECK(test_owned_geometry_deadline(&xfc));
	CHECK(test_geometry_wait_timeout(&xfc));
	CHECK(test_geometry_earlier_deadline(&xfc));
	CHECK(test_geometry_desktop_mode_wait(&xfc));
	CHECK(test_unknown_move_type(&xfc));
	CHECK(test_mouse_modifier_balance(&xfc));
	CHECK(test_context_lifecycle(&xfc));
	result = 0;
out:
	if (railInitialized)
	{
		/* The window is owned by the test, not by the RAIL window table. */
		HashTable_ValueObject(xfc.xfRail->windows)->fnObjectFree = nullptr;
		xf_rail_uninit(&xfc, &rail);
	}
	appWindow.xfc = nullptr;
	rail.custom = nullptr;
	freerdp_settings_free(xfc.common.context.settings);
	if (xfc.mutex)
		CloseHandle(xfc.mutex);
	return result;
}
