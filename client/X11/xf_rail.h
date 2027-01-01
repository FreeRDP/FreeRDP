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

#ifndef FREERDP_CLIENT_X11_RAIL_H
#define FREERDP_CLIENT_X11_RAIL_H

#include <freerdp/client/rail.h>
#include <winpr/collections.h>

#include <X11/X.h>
#include <X11/Xlib.h>
#include <X11/Xutil.h>

#include "xf_types.h"

enum xf_localmove_state
{
	LMS_NOT_ACTIVE,
	LMS_STARTING,
	LMS_ACTIVE,
	LMS_TERMINATING
};

struct xf_localmove
{
	int root_x;
	int root_y;
	int window_x;
	int window_y;
	int window_width;
	int window_height;
	UINT64 positionGeneration;
	UINT64 sizeGeneration;
	BOOL reconcileOnEnd;
	/* Retain a received release while the WM geometry is still changing. */
	BOOL completionPending;
	/* Report the size of a resting resize once. The gesture stays active. */
	BOOL sizeReportPending;
	UINT64 sizeReportDeadline;
	UINT64 completionTime;
	int release_x;
	int release_y;
	enum xf_localmove_state state;
	int direction;
};
typedef struct xf_localmove xfLocalMove;

typedef struct
{
	int x;
	int y;
	int width;
	int height;
} xfWindowGeometry;

typedef struct
{
	BOOL xKnown;
	BOOL yKnown;
	UINT32 left;
	UINT32 top;
	UINT32 right;
	UINT32 bottom;
} xfResizeMargins;

struct xf_app_window
{
	xfContext* xfc;

	int x;
	int y;
	int width;
	int height;
	char* title;

	UINT32 surfaceId;
	UINT64 windowId;
	UINT32 ownerWindowId;

	UINT32 dwStyle;
	UINT32 dwExStyle;
	UINT32 showState;
	BOOL windowStyleKnown;
	BOOL resizeCapabilityKnown;
	BOOL canResize;
	BOOL hasServerFrame;
	BOOL minMaxInfoKnown;
	RAIL_MINMAXINFO_ORDER minMaxInfo;

	INT32 clientOffsetX;
	INT32 clientOffsetY;
	UINT32 clientAreaWidth;
	UINT32 clientAreaHeight;

	INT32 windowOffsetX;
	INT32 windowOffsetY;
	INT32 windowClientDeltaX;
	INT32 windowClientDeltaY;
	UINT32 windowWidth;
	UINT32 windowHeight;
	UINT32 numWindowRects;
	RECTANGLE_16* windowRects;

	INT32 visibleOffsetX;
	INT32 visibleOffsetY;
	UINT32 numVisibilityRects;
	RECTANGLE_16* visibilityRects;

	UINT32 localWindowOffsetCorrX;
	UINT32 localWindowOffsetCorrY;

	UINT32 resizeMarginLeft;
	UINT32 resizeMarginTop;
	UINT32 resizeMarginRight;
	UINT32 resizeMarginBottom;
	/* Omitted fields do not advertise zero margins (notably Server 2016 dialogs). */
	BOOL resizeMarginXKnown;
	BOOL resizeMarginYKnown;
	/* The last visible state the server reported, and the last margins it sent for each state.
	 * They only tell if an omitted value is unchanged, see xf_rail_set_margin_state(). */
	UINT32 marginState;
	xfResizeMargins stateMargins[3];
	BOOL unknownMarginWarning;
	UINT64 lastUnknownMarginReconcile;
	/* Local bounds before the last restore, and attempts not granted by the WM since. */
	xfWindowGeometry restoredGeometry;
	UINT32 restoreAttempts;
	BOOL serverGeometryPending;
	BOOL serverMoveActive;
	UINT64 serverPositionGeneration;
	UINT64 serverSizeGeneration;
	BOOL visibilityShapeDeferred;
	/* Suppress post-release echoes until the drawing channel catches up. */
	UINT64 localMoveGeometryTime;
	BOOL completionGeometryReported;
	BOOL completionGeometryAcknowledged;
	xfWindowGeometry completionGeometry;
	xfWindowGeometry supersededGeometry; /* report replaced by completionGeometry */
	/* A real reparented ConfigureNotify needs a current root/size snapshot. */
	BOOL configureGeometryPending;
	/* Pending work is linked under the connection's X11 lock. */
	BOOL geometryQueued;
	UINT64 geometryDeadline;
	UINT64 geometryGeneration;
	struct xf_app_window* geometryNext;
	/* An asynchronous WM request is not an observed configure snapshot. */
	BOOL windowGeometryPending;
	BOOL serverConfigure;
	UINT64 observedGeometryGeneration;
	xfWindowGeometry requestedGeometry;
	UINT64 lastGeometryRequest;
	unsigned long geometryRequestSerial;
	/* Deduplicate only the last successfully queued, still-unanswered move.
	 * A server geometry update ends this scope, including adjusted replies. */
	BOOL windowMovePending;
	UINT64 lastWindowMoveTime;
	RAIL_WINDOW_MOVE_ORDER lastWindowMove;

	GC gc;
	int shmid;
	Window handle;
	/* Input-only ring for the server's transparent, hit-testable margins. */
	Window inputHandle;
	Window inputAncestors[64];
	size_t inputAncestorCount;
	BOOL inputMapped;
	Window* xfwin;
	BOOL fullscreen;
	BOOL decorations;
	BOOL is_mapped;
	BOOL is_transient;
	BOOL override_redirect;
	xfLocalMove local_move;
	BYTE rail_state;
	BOOL maxVert;
	BOOL maxHorz;
	BOOL minimized;
	/* Do not echo a show-state configure before its server bounds arrive. */
	BOOL stateGeometryPending;
	/* The WM changed the state and chose the bounds, the server did not. */
	BOOL stateGeometryLocal;
	UINT64 stateGeometryDeadline;
	BOOL rail_ignore_configure;
	BOOL rail_fullscreen_normalizing;
	/* Surface updates were skipped while the X window was unmapped, the next
	 * paint has to cover the whole window. */
	BOOL surfaceStale;
	/* Backing allocation failures keep damage pending without a busy retry loop. */
	UINT64 backingRetryTime;
	UINT32 backingRetryDelay;
	Pixmap pixmap;
	UINT32 pixmapWidth;
	UINT32 pixmapHeight;
	XImage* image;
};
typedef struct xf_app_window xfAppWindow;
typedef struct xf_rail_icon_cache xfRailIconCache;

/* X11-owned RAIL resources share the channel lifetime. Per-window geometry
 * remains in xfAppWindow; the channel's public context stays backend-neutral. */
typedef struct
{
	wHashTable* windows;
	XContext windowContext;
	xfRailIconCache* iconCache;
	struct xf_input_watch* inputWatches;
	UINT64 geometryGeneration;
	HANDLE geometryEvent;
	xfAppWindow* geometryPending;
	UINT32 activeWindowId;
	UINT64 localMoveWindowId;
	/* A retired pointer gesture was still held: its later release is not new input. */
	BOOL retiredPointerHeld;
#if defined(WITH_VERBOSE_WINPR_ASSERT)
	BOOL windowsLocked;
	const char* whereFkt;
	const char* whereFile;
	size_t whereLine;
#endif
} xfRailContext;

WINPR_ATTR_NODISCARD
BOOL xf_rail_paint(xfContext* xfc, const RECTANGLE_16* rect);

BOOL xf_rail_paint_surface(xfContext* xfc, UINT64 windowId, const RECTANGLE_16* rect,
                           BOOL haveX11Lock, BOOL haveWindowLock);

WINPR_ATTR_NODISCARD
BOOL xf_rail_send_client_system_command(xfContext* xfc, UINT64 windowId, UINT16 command);

WINPR_ATTR_NODISCARD
BOOL xf_rail_schedule_workarea(xfContext* xfc);

WINPR_ATTR_NODISCARD
BOOL xf_rail_send_activate(xfContext* xfc, Window xwindow, BOOL enabled);

/* Store a deferred repaint request in redraw, if supplied. Repaint only after
 * releasing the window lock; the return value reports geometry handling. */
BOOL xf_rail_adjust_position(xfContext* xfc, xfAppWindow* appWindow, BOOL* redraw);

BOOL xf_rail_has_resize_margins(const xfAppWindow* appWindow);

WINPR_ATTR_NODISCARD
BOOL xf_rail_window_can_resize(const xfAppWindow* appWindow);

void xf_rail_update_window_style(xfAppWindow* appWindow, UINT32 style, UINT32 extendedStyle);

/* Return whether a surface repaint is required after releasing the window lock. */
WINPR_ATTR_NODISCARD
BOOL xf_rail_reconcile_window(xfContext* xfc, xfAppWindow* appWindow);

WINPR_ATTR_NODISCARD
BOOL xf_rail_update_configure_geometry(xfContext* xfc, xfAppWindow* appWindow,
                                       const XConfigureEvent* event);

BOOL xf_rail_sync_configure_geometry(xfContext* xfc, xfAppWindow* appWindow);

/* detail is the X11 button of a button event, or the mode of a focus event. */
WINPR_ATTR_NODISCARD
BOOL xf_rail_handle_local_move(xfContext* xfc, int type, int detail, BOOL positioned, int rootX,
                               int rootY, BOOL* handled);

/* The window's X11 drawable was unmapped or destroyed: finish its pointer
 * gesture once and discard geometry work that needs the drawable. */
void xf_rail_window_withdrawn(xfContext* xfc, xfAppWindow* appWindow, BOOL unmapped);

/* The WM reported geometry while a server-initiated gesture was starting. */
void xf_rail_local_move_configured(xfAppWindow* appWindow);

/* Apply local-move policy to a key press during a gesture. Returns TRUE if the
 * key must not reach the server. */
BOOL xf_rail_local_move_key(xfContext* xfc, xfAppWindow* appWindow, KeySym key);

WINPR_ATTR_NODISCARD
BOOL xf_rail_check_local_move(xfContext* xfc);

HANDLE xf_rail_geometry_event(xfContext* xfc);

WINPR_ATTR_NODISCARD
DWORD xf_rail_geometry_timeout(xfContext* xfc, DWORD timeout);
void xf_rail_begin_state_transition(xfContext* xfc, xfAppWindow* appWindow);
void xf_rail_begin_local_state_transition(xfContext* xfc, xfAppWindow* appWindow);
void xf_rail_schedule_geometry(xfContext* xfc, xfAppWindow* appWindow, UINT32 delayMs);
void xf_rail_cancel_geometry(xfContext* xfc, xfAppWindow* appWindow);
void xf_rail_flush_configure_geometry(xfContext* xfc);

BOOL xf_rail_end_local_move(xfContext* xfc, xfAppWindow* appWindow);

WINPR_ATTR_NODISCARD
BOOL xf_rail_enable_remoteapp_mode(xfContext* xfc);

WINPR_ATTR_NODISCARD
BOOL xf_rail_disable_remoteapp_mode(xfContext* xfc);

WINPR_ATTR_NODISCARD
xfAppWindow* xf_rail_add_window(xfContext* xfc, UINT64 id, INT32 x, INT32 y, UINT32 width,
                                UINT32 height, UINT32 surfaceId);

#define xf_rail_return_window(window, alreadyLocked, keepX11Lock)                           \
	xf_rail_return_windowFrom((window), (alreadyLocked), (keepX11Lock), __FILE__, __func__, \
	                          __LINE__)
void xf_rail_return_windowFrom(xfAppWindow* window, BOOL alreadyLocked, BOOL keepX11Lock,
                               const char* file, const char* fkt, size_t line);

#define xf_rail_get_window(xfc, id, alreadyLocked, haveX11Lock)                             \
	xf_rail_get_windowFrom((xfc), (id), (alreadyLocked), (haveX11Lock), __FILE__, __func__, \
	                       __LINE__)

/* The table owns the returned window; the caller releases only its lock. */
WINPR_ATTR_NODISCARD
xfAppWindow* xf_rail_get_windowFrom(xfContext* xfc, UINT64 id, BOOL alreadyLocked, BOOL haveX11Lock,
                                    const char* file, const char* fkt, size_t line);

WINPR_ATTR_NODISCARD
BOOL xf_rail_del_window(xfContext* xfc, UINT64 id);

WINPR_ATTR_NODISCARD
int xf_rail_init(xfContext* xfc, RailClientContext* rail);

int xf_rail_uninit(xfContext* xfc, RailClientContext* rail);

#endif /* FREERDP_CLIENT_X11_RAIL_H */
