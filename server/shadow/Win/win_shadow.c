/**
 * FreeRDP: A Remote Desktop Protocol Implementation
 *
 * Copyright 2011-2014 Marc-Andre Moreau <marcandre.moreau@gmail.com>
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

#include <windows.h>
#include <winuser.h>

#include <winpr/crt.h>
#include <winpr/print.h>
#include <winpr/string.h>
#include <winpr/synch.h>
#include <winpr/sysinfo.h>

#include <freerdp/log.h>
#include <freerdp/codec/color.h>
#include <freerdp/codec/region.h>
#include <freerdp/server/server-common.h>

#include "win_shadow.h"
#include "../shadow_subsystem.h"
#include "win_sas.h"
#include "win_audio.h"
#include "../shadow_input.h"

#if defined(CHANNEL_CLIPRDR_SERVER)
#include "win_shadow_cliprdr.h"
#endif

#define TAG SERVER_TAG("shadow.win")

/* https://docs.microsoft.com/en-us/windows/win32/api/winuser/nf-winuser-mouse_event
 * does not mention this flag is only supported if building for _WIN32_WINNT >= 0x0600
 */
#ifndef MOUSEEVENTF_HWHEEL
#define MOUSEEVENTF_HWHEEL 0x1000
#endif

/* The desktop this thread opened to follow the input desktop, if any */
static WINPR_TLS HDESK win_shadow_thread_desktop = nullptr;

/* Moves the calling thread to the input desktop when that changed: SendInput
 * and DXGI desktop duplication only work there. The input desktop is the
 * user's (Default) or, as SYSTEM on the console session (the service mode),
 * the secure one (Winlogon: the logon and lock screens, UAC prompts). A user
 * process cannot open the secure desktop and stays where it is. Returns TRUE
 * when the thread moved. */
WINPR_ATTR_NODISCARD
static BOOL win_shadow_follow_input_desktop(void)
{
	WCHAR inputName[64] = WINPR_C_ARRAY_INIT;
	WCHAR threadName[64] = WINPR_C_ARRAY_INIT;
	HDESK input = OpenInputDesktop(0, FALSE, GENERIC_ALL);

	if (!input)
		return FALSE;

	if (!GetUserObjectInformationW(input, UOI_NAME, inputName, sizeof(inputName), nullptr))
		WLog_WARN(TAG, "GetUserObjectInformationW(input desktop, UOI_NAME) failed: 0x%08lX",
		          GetLastError());
	if (!GetUserObjectInformationW(GetThreadDesktop(GetCurrentThreadId()), UOI_NAME, threadName,
	                               sizeof(threadName), nullptr))
		WLog_WARN(TAG, "GetUserObjectInformationW(thread desktop, UOI_NAME) failed: 0x%08lX",
		          GetLastError());

	if (_wcsicmp(inputName, threadName) == 0)
	{
		(void)CloseDesktop(input);
		return FALSE;
	}

	if (!SetThreadDesktop(input))
	{
		WLog_WARN(TAG, "SetThreadDesktop(%ls) failed: 0x%08lX", inputName, GetLastError());
		(void)CloseDesktop(input);
		return FALSE;
	}

	/* the desktop GetThreadDesktop() gave first is not ours to close */
	if (win_shadow_thread_desktop)
		(void)CloseDesktop(win_shadow_thread_desktop);
	win_shadow_thread_desktop = input;
	WLog_INFO(TAG, "thread %lu follows the input desktop from %ls to %ls", GetCurrentThreadId(),
	          threadName, inputName);
	return TRUE;
}

/* SendInput, without ending the session when Windows refuses the event: it
 * does while the input desktop switches (the secure desktop comes or goes)
 * and for a window above our integrity level, and FreeRDP drops the client
 * when an input handler fails. The failure log names only the input kind:
 * the key codes themselves must never reach the log. */
static void win_shadow_send_input(const char* what, INPUT* event)
{
	WINPR_ASSERT(what);
	WINPR_ASSERT(event);

	if (SendInput(1, event, sizeof(INPUT)) == 0)
		WLog_WARN(TAG, "%s: SendInput refused the event (0x%08lX), it is dropped", what,
		          GetLastError());
}

/* UIPI: a process below High integrity (a scheduled task defaults to Medium)
 * may not send input to windows of a higher integrity level (an elevated
 * foreground application), and SendInput does not report the refusal: it
 * returns success and does not set the last error. The screen capture is
 * unaffected, so such a shadow serves a perfectly fine picture while every
 * keystroke and mouse click into an elevated window is silently dropped.
 * Say so at startup: this turns a "keyboard and mouse dead while picture is
 * fine" report into a log line readable in seconds.
 * https://learn.microsoft.com/en-us/windows/win32/secauthz/how-uipi-works */
static void win_shadow_check_input_integrity(void)
{
	HANDLE token = nullptr;
	DWORD length = 0;

	if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token))
	{
		WLog_WARN(TAG, "OpenProcessToken failed: cannot read the process integrity level (0x%08lX)",
		          GetLastError());
		return;
	}

	/* the integrity level RID is the last sub-authority of the mandatory
	 * label SID (S-1-16-<rid>) */
	if (!GetTokenInformation(token, TokenIntegrityLevel, nullptr, 0, &length) &&
	    (GetLastError() == ERROR_INSUFFICIENT_BUFFER))
	{
		PTOKEN_MANDATORY_LABEL label = (PTOKEN_MANDATORY_LABEL)malloc(length);

		if (!label)
			WLog_WARN(TAG, "out of memory: cannot read the process integrity level");
		else
		{
			if (GetTokenInformation(token, TokenIntegrityLevel, label, length, &length) &&
			    label->Label.Sid)
			{
				const PSID sid = label->Label.Sid;
				const DWORD rid = *GetSidSubAuthority(sid, *GetSidSubAuthorityCount(sid) - 1);

				if (rid < SECURITY_MANDATORY_HIGH_RID)
					WLog_WARN(TAG,
					          "process is NOT elevated (integrity level 0x%04lX, Medium or lower): "
					          "injected input to elevated windows will be silently dropped by UIPI "
					          "- run the shadow elevated (e.g. scheduled task RunLevel Highest) or "
					          "expect \"keyboard and mouse dead while picture is fine\" reports",
					          rid);
				else
					WLog_DBG(TAG,
					         "process integrity level 0x%04lX: injected input reaches elevated "
					         "windows",
					         rid);
			}
			else
				WLog_WARN(
				    TAG,
				    "GetTokenInformation(TokenIntegrityLevel) failed: cannot read the process "
				    "integrity level (0x%08lX)",
				    GetLastError());

			free(label);
		}
	}

	(void)CloseHandle(token);
}

/* Ctrl+Alt+Del: asks freerdp-shadow-service for the secure attention
 * sequence (win_sas.h) */
static void win_shadow_send_sas(void)
{
	HANDLE event = OpenEventW(EVENT_MODIFY_STATE, FALSE, WIN_SHADOW_SAS_EVENT);

	if (!event)
	{
		WLog_WARN(TAG, "Ctrl+Alt+Del: no freerdp-shadow-service to send it (0x%08lX)",
		          GetLastError());
		return;
	}

	if (SetEvent(event))
		WLog_INFO(TAG,
		          "Ctrl+Alt+Del: asked freerdp-shadow-service for the secure attention sequence");
	else
		WLog_WARN(TAG, "Ctrl+Alt+Del: SetEvent failed (0x%08lX)", GetLastError());
	(void)CloseHandle(event);
}

typedef struct
{
	UINT32 flag;
	UINT16 vk;
} WIN_SHADOW_TOGGLE_KEY;

static const WIN_SHADOW_TOGGLE_KEY win_shadow_toggle_keys[] = {
	{ KBD_SYNC_SCROLL_LOCK, VK_SCROLL },
	{ KBD_SYNC_NUM_LOCK, VK_NUMLOCK },
	{ KBD_SYNC_CAPS_LOCK, VK_CAPITAL },
	{ KBD_SYNC_KANA_LOCK, VK_KANA },
};

/* Toggle keys change state on a key press: inject one full press, never a
 * plain key-down (which would leave the key pressed on the desktop). */
static void win_shadow_input_tap_toggle_key(UINT16 vk)
{
	INPUT events[2] = WINPR_C_ARRAY_INIT;
	const UINT count = (UINT)ARRAYSIZE(events);

	for (UINT x = 0; x < count; x++)
	{
		KEYBDINPUT* ki =
#if defined(NONAMELESSUNION)
		    &events[x].u.ki;
#else
		    &events[x].ki;
#endif

		events[x].type = INPUT_KEYBOARD;
		ki->wVk = vk;
		ki->dwFlags = (x == 0) ? 0 : KEYEVENTF_KEYUP;
	}

	const UINT sent = SendInput(count, events, sizeof(INPUT));
	if (sent != count)
		WLog_WARN(TAG,
		          "keyboard synchronize: SendInput inserted %u of %u events (0x%08lX), "
		          "the rest are dropped",
		          sent, count, GetLastError());
}

static BOOL win_shadow_input_synchronize_event(rdpShadowSubsystem* subsystem,
                                               rdpShadowClient* client, UINT32 flags)
{
	UINT32 localState = 0;

	(void)subsystem;
	(void)client;
	(void)win_shadow_follow_input_desktop();

	for (size_t x = 0; x < ARRAYSIZE(win_shadow_toggle_keys); x++)
	{
		const WIN_SHADOW_TOGGLE_KEY* key = &win_shadow_toggle_keys[x];
		if ((GetKeyState(key->vk) & 1) != 0)
			localState |= key->flag;
	}

	const UINT32 diff = shadow_input_toggle_key_diff(flags, localState);
	if (diff == 0)
		return TRUE;

	WLog_DBG(TAG,
	         "synchronize toggle keys: client 0x%08" PRIx32 ", local 0x%08" PRIx32
	         ", changing 0x%08" PRIx32,
	         flags, localState, diff);
	for (size_t x = 0; x < ARRAYSIZE(win_shadow_toggle_keys); x++)
	{
		const WIN_SHADOW_TOGGLE_KEY* key = &win_shadow_toggle_keys[x];
		if ((diff & key->flag) != 0)
			win_shadow_input_tap_toggle_key(key->vk);
	}
	return TRUE;
}

static BOOL win_shadow_input_keyboard_event(rdpShadowSubsystem* subsystem, rdpShadowClient* client,
                                            UINT16 flags, UINT8 code)
{
	winShadowSubsystem* win = (winShadowSubsystem*)subsystem;
	const BOOL down = (flags & KBD_FLAGS_RELEASE) == 0;

	WINPR_ASSERT(win);
	(void)win_shadow_follow_input_desktop();

	/* scan codes: Ctrl 0x1D, Alt 0x38 (the right ones extended), Delete
	 * 0x53 (the keypad's not extended); Windows takes either Delete */
	if (code == 0x1D)
		win->ctrlDown = down;
	else if (code == 0x38)
		win->altDown = down;
	else if ((code == 0x53) && win->ctrlDown && win->altDown)
	{
		if (down)
			win_shadow_send_sas();
		return TRUE; /* never typed into the desktop */
	}
	INPUT event = WINPR_C_ARRAY_INIT;
	event.type = INPUT_KEYBOARD;
	KEYBDINPUT* ki =
#if defined(NONAMELESSUNION)
	    &event.u.ki;
#else
	    &event.ki;
#endif

	ki->wVk = 0;
	ki->wScan = code;
	ki->dwFlags = KEYEVENTF_SCANCODE;
	ki->dwExtraInfo = 0;
	ki->time = 0;

	if (flags & KBD_FLAGS_RELEASE)
		ki->dwFlags |= KEYEVENTF_KEYUP;

	if (flags & KBD_FLAGS_EXTENDED)
		ki->dwFlags |= KEYEVENTF_EXTENDEDKEY;

	win_shadow_send_input("keyboard", &event);
	return TRUE;
}

static BOOL win_shadow_input_unicode_keyboard_event(rdpShadowSubsystem* subsystem,
                                                    rdpShadowClient* client, UINT16 flags,
                                                    UINT16 code)
{
	(void)win_shadow_follow_input_desktop();
	INPUT event = WINPR_C_ARRAY_INIT;
	event.type = INPUT_KEYBOARD;
	KEYBDINPUT* ki =
#if defined(NONAMELESSUNION)
	    &event.u.ki;
#else
	    &event.ki;
#endif
	ki->wVk = 0;
	ki->wScan = code;
	ki->dwFlags = KEYEVENTF_UNICODE;
	ki->dwExtraInfo = 0;
	ki->time = 0;

	if (flags & KBD_FLAGS_RELEASE)
		ki->dwFlags |= KEYEVENTF_KEYUP;

	win_shadow_send_input("unicode keyboard", &event);
	return TRUE;
}

/* Convert client framebuffer coordinates to the normalized absolute
 * coordinates SendInput expects. Client coordinates have their origin at the
 * bounding rectangle of the shared monitor layout; SendInput only covers a
 * secondary monitor when MOUSEEVENTF_VIRTUALDESK is set. */
static DWORD win_shadow_mouse_position(rdpShadowSubsystem* subsystem, UINT16 x, UINT16 y, LONG* dx,
                                       LONG* dy)
{
	WINPR_ASSERT(subsystem);
	WINPR_ASSERT(dx);
	WINPR_ASSERT(dy);

	const MONITOR_DEF* geometry = &subsystem->virtualScreen;
	if (!subsystem->useVirtualScreen)
	{
		const UINT32 index =
		    (subsystem->selectedMonitor < subsystem->numMonitors) ? subsystem->selectedMonitor : 0;
		if (subsystem->numMonitors > 0)
			geometry = &subsystem->monitors[index];
	}

	const INT64 desktopX = (INT64)geometry->left + x;
	const INT64 desktopY = (INT64)geometry->top + y;
	const INT64 virtualWidth =
	    (INT64)subsystem->virtualScreen.right - subsystem->virtualScreen.left + 1;
	const INT64 virtualHeight =
	    (INT64)subsystem->virtualScreen.bottom - subsystem->virtualScreen.top + 1;
	if ((virtualWidth < 1) || (virtualHeight < 1))
	{
		*dx = 0;
		*dy = 0;
	}
	else
	{
		const INT64 relativeX = desktopX - subsystem->virtualScreen.left;
		const INT64 relativeY = desktopY - subsystem->virtualScreen.top;
		*dx = (LONG)((relativeX * 65535) / virtualWidth);
		*dy = (LONG)((relativeY * 65535) / virtualHeight);
	}

	return MOUSEEVENTF_ABSOLUTE | MOUSEEVENTF_VIRTUALDESK;
}

static BOOL win_shadow_input_mouse_event(rdpShadowSubsystem* subsystem, rdpShadowClient* client,
                                         UINT16 flags, UINT16 x, UINT16 y)
{
	(void)win_shadow_follow_input_desktop();
	INPUT event = WINPR_C_ARRAY_INIT;
	DWORD positionFlags = 0;
	MOUSEINPUT* mi =
#if defined(NONAMELESSUNION)
	    &event.u.mi;
#else
	    &event.mi;
#endif

	event.type = INPUT_MOUSE;

	if (flags & (PTR_FLAGS_WHEEL | PTR_FLAGS_HWHEEL))
	{
		if (flags & PTR_FLAGS_WHEEL)
			mi->dwFlags = MOUSEEVENTF_WHEEL;
		else
			mi->dwFlags = MOUSEEVENTF_HWHEEL;
		/* [MS-RDPBCGR] the rotation is a 9 bit two's complement value */
		INT32 rotation = flags & WheelRotationMask;
		if (flags & PTR_FLAGS_WHEEL_NEGATIVE)
			rotation -= 0x200;
		mi->mouseData = (DWORD)rotation;

		win_shadow_send_input("mouse", &event);
	}
	else
	{
		positionFlags = win_shadow_mouse_position(subsystem, x, y, &mi->dx, &mi->dy);
		mi->dwFlags = positionFlags;

		if (flags & PTR_FLAGS_MOVE)
		{
			mi->dwFlags |= MOUSEEVENTF_MOVE;
			win_shadow_send_input("mouse", &event);
		}

		mi->dwFlags = positionFlags;

		if (flags & PTR_FLAGS_BUTTON1)
		{
			if (flags & PTR_FLAGS_DOWN)
				mi->dwFlags |= MOUSEEVENTF_LEFTDOWN;
			else
				mi->dwFlags |= MOUSEEVENTF_LEFTUP;

			win_shadow_send_input("mouse", &event);
		}
		else if (flags & PTR_FLAGS_BUTTON2)
		{
			if (flags & PTR_FLAGS_DOWN)
				mi->dwFlags |= MOUSEEVENTF_RIGHTDOWN;
			else
				mi->dwFlags |= MOUSEEVENTF_RIGHTUP;

			win_shadow_send_input("mouse", &event);
		}
		else if (flags & PTR_FLAGS_BUTTON3)
		{
			if (flags & PTR_FLAGS_DOWN)
				mi->dwFlags |= MOUSEEVENTF_MIDDLEDOWN;
			else
				mi->dwFlags |= MOUSEEVENTF_MIDDLEUP;

			win_shadow_send_input("mouse", &event);
		}
	}

	return TRUE;
}

static BOOL win_shadow_input_extended_mouse_event(rdpShadowSubsystem* subsystem,
                                                  rdpShadowClient* client, UINT16 flags, UINT16 x,
                                                  UINT16 y)
{
	(void)win_shadow_follow_input_desktop();
	INPUT event = WINPR_C_ARRAY_INIT;
	DWORD positionFlags = 0;
	MOUSEINPUT* mi =
#if defined(NONAMELESSUNION)
	    &event.u.mi;
#else
	    &event.mi;
#endif

	if ((flags & PTR_XFLAGS_BUTTON1) || (flags & PTR_XFLAGS_BUTTON2))
	{
		event.type = INPUT_MOUSE;

		if (flags & PTR_FLAGS_MOVE)
		{
			positionFlags = win_shadow_mouse_position(subsystem, x, y, &mi->dx, &mi->dy);
			mi->dwFlags = positionFlags | MOUSEEVENTF_MOVE;
			win_shadow_send_input("extended mouse", &event);
		}

		mi->dx = mi->dy = mi->dwFlags = 0;

		if (flags & PTR_XFLAGS_DOWN)
			mi->dwFlags |= MOUSEEVENTF_XDOWN;
		else
			mi->dwFlags |= MOUSEEVENTF_XUP;

		if (flags & PTR_XFLAGS_BUTTON1)
			mi->mouseData = XBUTTON1;
		else if (flags & PTR_XFLAGS_BUTTON2)
			mi->mouseData = XBUTTON2;

		win_shadow_send_input("extended mouse", &event);
	}

	return TRUE;
}

static int win_shadow_invalidate_region(winShadowSubsystem* subsystem, int x, int y, int width,
                                        int height)
{
	rdpShadowServer* server = subsystem->base.server;
	rdpShadowSurface* surface = server->surface;
	const RECTANGLE_16 invalidRect = { .left = WINPR_ASSERTING_INT_CAST(UINT16, x),
		                               .top = WINPR_ASSERTING_INT_CAST(UINT16, y),
		                               .right = WINPR_ASSERTING_INT_CAST(UINT16, x + width),
		                               .bottom = WINPR_ASSERTING_INT_CAST(UINT16, y + height) };
	EnterCriticalSection(&(surface->lock));
	region16_union_rect(&(surface->invalidRegion), &(surface->invalidRegion), &invalidRect);
	LeaveCriticalSection(&(surface->lock));
	return 1;
}

static int win_shadow_surface_copy(winShadowSubsystem* subsystem)
{
	int x, y;
	int width;
	int height;
	int status = 1;
	int nDstStep = 0;
	DWORD DstFormat;
	BYTE* pDstData = nullptr;
	rdpShadowServer* server;
	rdpShadowSurface* surface;
	RECTANGLE_16 surfaceRect;
	RECTANGLE_16 invalidRect;
	const RECTANGLE_16* extents;
	server = subsystem->base.server;
	surface = server->surface;

	if (ArrayList_Count(server->clients) < 1)
		return 1;

	surfaceRect.left = surface->x;
	surfaceRect.top = surface->y;
	surfaceRect.right = WINPR_ASSERTING_INT_CAST(UINT16, surface->x + surface->width);
	surfaceRect.bottom = WINPR_ASSERTING_INT_CAST(UINT16, surface->y + surface->height);
	region16_intersect_rect(&(surface->invalidRegion), &(surface->invalidRegion), &surfaceRect);

	if (region16_is_empty(&(surface->invalidRegion)))
		return 1;

	extents = region16_extents(&(surface->invalidRegion));
	CopyMemory(&invalidRect, extents, sizeof(RECTANGLE_16));
	shadow_capture_align_clip_rect(&invalidRect, &surfaceRect);
	x = invalidRect.left;
	y = invalidRect.top;
	width = invalidRect.right - invalidRect.left;
	height = invalidRect.bottom - invalidRect.top;

	/* The alignment to 16 pixels may reach past the captured screen when its
	 * size is not a multiple of 16 (1600x900): copy what was captured only */
	if (x + width > subsystem->width)
		width = subsystem->width - x;
	if (y + height > subsystem->height)
		height = subsystem->height - y;
	if ((width <= 0) || (height <= 0))
	{
		region16_clear(&(surface->invalidRegion));
		return 1;
	}

	if (0)
	{
		x = 0;
		y = 0;
		width = surface->width;
		height = surface->height;
	}

	WLog_INFO(TAG, "SurfaceCopy x: %d y: %d width: %d height: %d right: %d bottom: %d", x, y, width,
	          height, x + width, y + height);
#if defined(WITH_WDS_API)
	{
		rdpGdi* gdi;
		shwContext* shw;
		rdpContext* context;

		WINPR_ASSERT(subsystem);
		shw = subsystem->shw;
		WINPR_ASSERT(shw);

		context = &shw->common.context;
		WINPR_ASSERT(context);

		gdi = context->gdi;

		/* The inner framebuffer is owned by the WDS attendee client. It can be
		 * absent before its first frame, or smaller than the surface while a
		 * desktop resize is in flight: copying past its bounds crashes the
		 * server inside freerdp_image_copy_no_overlap's memcpy. Clamp the copy
		 * to what is actually there and skip the frame when nothing overlaps. */
		if (!gdi || !gdi->primary_buffer || (gdi->width <= 0) || (gdi->height <= 0))
		{
			region16_clear(&(surface->invalidRegion));
			return 0;
		}
		if (x + width > gdi->width)
			width = gdi->width - x;
		if (y + height > gdi->height)
			height = gdi->height - y;
		if ((width <= 0) || (height <= 0))
		{
			region16_clear(&(surface->invalidRegion));
			return 1;
		}

		pDstData = gdi->primary_buffer;
		nDstStep = gdi->width * 4;
		DstFormat = gdi->dstFormat;
	}
#elif defined(WITH_DXGI_1_2)
	DstFormat = PIXEL_FORMAT_BGRX32;
	status = win_shadow_dxgi_fetch_frame_data(subsystem, &pDstData, &nDstStep, x, y, width, height);
#endif

	if (status <= 0)
		return status;

#if defined(WITH_WDS_API)
	/* WDS: the GDI primary buffer spans the whole desktop */
	const int srcX = x;
	const int srcY = y;
#elif defined(WITH_DXGI_1_2)
	/* DXGI: fetch_frame_data() copies the region to the staging texture
	 * origin, so the source offset is always the origin */
	const int srcX = 0;
	const int srcY = 0;
#else
	/* no capture backend compiled in: keep the previous behavior */
	const int srcX = x;
	const int srcY = y;
#endif
	if (!freerdp_image_copy_no_overlap(surface->data, surface->format, surface->scanline, x, y,
	                                   width, height, pDstData, DstFormat, nDstStep, srcX, srcY,
	                                   nullptr, FREERDP_FLIP_NONE))
		return ERROR_INTERNAL_ERROR;

	/* shadow_subsystem_frame_update() publishes the frame to all subscriber
	 * clients and waits until every one of them consumed it. That wait must
	 * not happen while the server clients list is locked: the listener
	 * thread needs this lock in shadow_client_accepted() (ArrayList_Append)
	 * and shadow_server_check_peer_restrictions() (ArrayList Count), so
	 * holding it across an unresponsive subscriber would stop accepting new
	 * connections entirely. The frame publication iterates the update
	 * event's own subscriber list, not the server clients list, so the lock
	 * is not needed here at all. */
	shadow_subsystem_frame_update(&subsystem->base);
	region16_clear(&(surface->invalidRegion));
	return 1;
}

#if defined(WITH_WDS_API)

static DWORD WINAPI win_shadow_subsystem_thread(LPVOID arg)
{
	winShadowSubsystem* subsystem = (winShadowSubsystem*)arg;
	DWORD status;
	DWORD nCount;
	HANDLE events[32];
	HANDLE StopEvent;
	StopEvent = subsystem->base.server->StopEvent;
	wMessagePipe* MsgPipe = subsystem->base.MsgPipe;
	WINPR_ASSERT(MsgPipe);
	nCount = 0;
	events[nCount++] = StopEvent;
	events[nCount++] = subsystem->captureStopEvent;
	events[nCount++] = subsystem->RdpUpdateEnterEvent;
	events[nCount++] = MessageQueue_Event(MsgPipe->In);

	while (1)
	{
		status = WaitForMultipleObjects(nCount, events, FALSE, INFINITE);

		if ((WaitForSingleObject(StopEvent, 0) == WAIT_OBJECT_0) ||
		    (WaitForSingleObject(subsystem->captureStopEvent, 0) == WAIT_OBJECT_0))
		{
			break;
		}

		if (WaitForSingleObject(subsystem->RdpUpdateEnterEvent, 0) == WAIT_OBJECT_0)
		{
			/* the shared desktop can be resized between two updates: keep the
			 * shadow screen in step before the copy, as the DXGI variant does */
			(void)win_shadow_check_resize(subsystem);
			EnterCriticalSection(&subsystem->wdsProducerLock);
			win_shadow_surface_copy(subsystem);
			LeaveCriticalSection(&subsystem->wdsProducerLock);
			(void)ResetEvent(subsystem->RdpUpdateEnterEvent);
			(void)SetEvent(subsystem->RdpUpdateLeaveEvent);
		}

		/* Answer full-frame refresh requests in the WDS backend too.
		 * The embedded rdpencom client only raises EndPaint for desktop
		 * changes; on a static desktop its primary_buffer is still the
		 * authoritative composited frame, so republishing the full
		 * surface implements the refresh semantics of the other
		 * subsystems. Coalesce bursts into one copy. */
		{
			wMessage message = WINPR_C_ARRAY_INIT;
			BOOL quit = FALSE;
			BOOL refresh = FALSE;
			while (!quit && MessageQueue_Peek(MsgPipe->In, &message, TRUE))
			{
				quit = (message.id == WMQ_QUIT);
				if (message.id == SHADOW_MSG_IN_REFRESH_REQUEST_ID)
					refresh = TRUE;
				if (message.Free)
					message.Free(&message);
			}
			if (quit)
				break;
			if (refresh)
			{
				(void)win_shadow_check_resize(subsystem);
				EnterCriticalSection(&subsystem->wdsProducerLock);
				(void)win_shadow_invalidate_region(subsystem, 0, 0, subsystem->width,
				                                   subsystem->height);
				(void)win_shadow_surface_copy(subsystem);
				LeaveCriticalSection(&subsystem->wdsProducerLock);
			}
		}
	}

	ExitThread(0);
	return 0;
}

#elif defined(WITH_DXGI_1_2)

static DWORD WINAPI win_shadow_subsystem_thread(LPVOID arg)
{
	winShadowSubsystem* subsystem = (winShadowSubsystem*)arg;
	DWORD status;
	DWORD nCount;
	UINT64 cTime;
	DWORD dwTimeout;
	DWORD dwInterval;
	UINT64 frameTime;
	HANDLE events[32];
	HANDLE StopEvent;
	StopEvent = subsystem->base.server->StopEvent;
	wMessagePipe* MsgPipe = subsystem->base.MsgPipe;
	WINPR_ASSERT(MsgPipe);
	nCount = 0;
	events[nCount++] = StopEvent;
	events[nCount++] = subsystem->captureStopEvent;
	events[nCount++] = MessageQueue_Event(MsgPipe->In);
	subsystem->base.captureFrameRate = 120;
	dwInterval = 1000 / subsystem->base.captureFrameRate;
	frameTime = GetTickCount64() + dwInterval;
	BOOL refresh = FALSE;

	while (1)
	{
		dwTimeout = INFINITE;
		cTime = GetTickCount64();
		dwTimeout = (DWORD)((cTime > frameTime) ? 0 : frameTime - cTime);
		status = WaitForMultipleObjects(nCount, events, FALSE, dwTimeout);

		if ((WaitForSingleObject(StopEvent, 0) == WAIT_OBJECT_0) ||
		    (WaitForSingleObject(subsystem->captureStopEvent, 0) == WAIT_OBJECT_0))
		{
			break;
		}

		/* a client asks for the whole screen (its graphics channel is
		 * ready, or it asked to refresh), as the X11 subsystem answers */
		wMessage message = WINPR_C_ARRAY_INIT;
		BOOL quit = FALSE;
		while (!quit && MessageQueue_Peek(MsgPipe->In, &message, TRUE))
		{
			quit = (message.id == WMQ_QUIT);
			if (message.id == SHADOW_MSG_IN_REFRESH_REQUEST_ID)
				refresh = TRUE;
			if (message.Free)
				message.Free(&message);
		}
		if (quit)
			break;

		if ((status == WAIT_TIMEOUT) || (GetTickCount64() > frameTime))
		{
			int dxgi_status = win_shadow_check_resize(subsystem);

			/* apply a pending desktop display mode change before the
			 * restart/acquire below; on fatal resize error (<0) skip this
			 * round, the next tick retries */
			if (dxgi_status >= 0)
			{
				/* a desktop switch (logon, lock screen, UAC), a refresh request,
				 * or no duplication yet: duplicate the output again on the input
				 * desktop, and send all of it. DXGI reports changes only: on a
				 * desktop that does not change, a new client would otherwise wait
				 * for its first picture until something moves; a new duplication
				 * starts with the whole desktop image. A missing duplication is
				 * retried from dxgiRetryTime on, not on every pass: every
				 * WIN_SHADOW_DXGI_DENIED_RETRY_MS while a desktop this process
				 * may not capture is active, every WIN_SHADOW_DXGI_INIT_RETRY_MS
				 * after a failure which does not recover by itself (no D3D11
				 * device, no duplicatable output) */
				const BOOL followed = win_shadow_follow_input_desktop();
				const BOOL retry = !subsystem->dxgiOutputDuplication &&
				                   (GetTickCount64() >= subsystem->dxgiRetryTime);
				/* a desktop resize leaves the duplication behind on the old
				 * geometry: win_shadow_check_resize has just resized the shadow
				 * screen, so the next frame would be copied from objects of the
				 * previous size. Duplicate the output again on the new one and
				 * send all of it, as for a desktop switch. */
				const BOOL resized = (dxgi_status > 0);
				if (followed || refresh || retry || resized)
				{
					refresh = FALSE;
					if (win_shadow_dxgi_restart_duplication(subsystem) > 0)
						(void)win_shadow_invalidate_region(subsystem, 0, 0, subsystem->width,
						                                   subsystem->height);
				}

				/* the resize status only gates this block; without a duplication
				 * (capture paused, or a failed restart) there is no frame */
				dxgi_status = subsystem->dxgiOutputDuplication
				                  ? win_shadow_dxgi_get_next_frame(subsystem)
				                  : 0;

				/* a frame without dirty rectangles of its own (the first of a
				 * new duplication) still holds the whole desktop image: copy
				 * what is marked invalid already */
				if (dxgi_status > 0)
				{
					const int changed = win_shadow_dxgi_get_invalid_region(subsystem);
					rdpShadowSurface* surface = subsystem->base.server->surface;
					WINPR_ASSERT(surface);
					EnterCriticalSection(&(surface->lock));
					const BOOL pending = !region16_is_empty(&(surface->invalidRegion));
					LeaveCriticalSection(&(surface->lock));
					dxgi_status = ((changed > 0) || ((changed == 0) && pending)) ? 1 : changed;
				}
			}

			if (dxgi_status > 0)
				win_shadow_surface_copy(subsystem);

			/* Follow the encoder capture rate suggestion, like the X11 and Mac
			 * subsystems do: shadow_encoder_create_frame_id() lowers the
			 * preferred fps while frames are still in flight (not yet
			 * acknowledged by the client). This subsystem hardcoded the
			 * capture rate and never read the suggestion, so a slow client
			 * could not throttle the capture and in-flight frames (latency)
			 * accumulated without bound. Use the lowest suggestion of all
			 * connected clients. */
			UINT32 captureFrameRate = UINT32_MAX;
			ArrayList_Lock(subsystem->base.server->clients);
			const UINT32 clientCount = ArrayList_Count(subsystem->base.server->clients);
			for (UINT32 index = 0; index < clientCount; index++)
			{
				const rdpShadowClient* client =
				    (rdpShadowClient*)ArrayList_GetItem(subsystem->base.server->clients, index);

				if (client && client->encoder)
				{
					const UINT32 suggestion = shadow_encoder_preferred_fps(client->encoder);
					if (suggestion < captureFrameRate)
						captureFrameRate = suggestion;
				}
			}
			ArrayList_Unlock(subsystem->base.server->clients);

			if ((captureFrameRate == UINT32_MAX) || (captureFrameRate < 1))
				captureFrameRate = subsystem->base.captureFrameRate;
			subsystem->base.captureFrameRate = captureFrameRate;

			dwInterval = 1000 / subsystem->base.captureFrameRate;
			frameTime += dwInterval;
		}
	}

	ExitThread(0);
	return 0;
}

#endif

typedef struct
{
	MONITOR_DEF* monitors;
	UINT32 maxMonitors;
	UINT32 count;
} WIN_SHADOW_MONITOR_ENUM;

static BOOL CALLBACK win_shadow_monitor_enum_proc(HMONITOR hmon, HDC hdc, LPRECT rect, LPARAM param)
{
	WINPR_UNUSED(hdc);
	WINPR_UNUSED(rect);

	WIN_SHADOW_MONITOR_ENUM* context = (WIN_SHADOW_MONITOR_ENUM*)param;
	if (!context || (context->count >= context->maxMonitors))
		return TRUE;

	MONITORINFO mi = WINPR_C_ARRAY_INIT;
	mi.cbSize = sizeof(mi);
	if (!GetMonitorInfo(hmon, &mi))
		return TRUE;

	MONITOR_DEF* monitor = &context->monitors[context->count++];
	monitor->left = mi.rcMonitor.left;
	monitor->top = mi.rcMonitor.top;
	/* MONITOR_DEF uses inclusive edges, RECT exclusive ones */
	monitor->right = mi.rcMonitor.right - 1;
	monitor->bottom = mi.rcMonitor.bottom - 1;
	monitor->flags = (mi.dwFlags & MONITORINFOF_PRIMARY) ? MONITOR_PRIMARY : 0;
	return TRUE;
}

static UINT32 win_shadow_enum_monitors(MONITOR_DEF* monitors, UINT32 maxMonitors)
{
	if (!monitors || (maxMonitors == 0))
		return 0;

	WIN_SHADOW_MONITOR_ENUM context = { .monitors = monitors,
		                                .maxMonitors = MIN(maxMonitors, 16),
		                                .count = 0 };

	/* EnumDisplayMonitors enumerates the outputs actually attached to the
	 * desktop, regardless of which display adapter owns them. Unlike the
	 * former EnumDisplayDevices/CreateDC probe this sees every output and
	 * preserves the signed virtual-screen coordinates of monitors left of
	 * or above the primary. */
	if (!EnumDisplayMonitors(nullptr, nullptr, win_shadow_monitor_enum_proc, (LPARAM)&context))
		context.count = 0;

	UINT32 primary = UINT32_MAX;
	for (UINT32 index = 0; index < context.count; index++)
	{
		if (monitors[index].flags & MONITOR_PRIMARY)
		{
			primary = index;
			break;
		}
	}

	/* The rest of the shadow server expects the primary at index 0. */
	if ((primary != UINT32_MAX) && (primary != 0))
	{
		const MONITOR_DEF first = monitors[0];
		monitors[0] = monitors[primary];
		monitors[primary] = first;
	}
	else if ((primary == UINT32_MAX) && (context.count > 0))
	{
		monitors[0].flags = MONITOR_PRIMARY;
	}

	/* Fallback to the primary screen metrics if enumeration did not yield a
	 * usable rectangle, otherwise shadow_screen_new computes a 1x1 surface
	 * and clients are resized to 1x1. */
	BOOL usable = FALSE;
	if (context.count > 0)
	{
		const MONITOR_DEF* monitor = &monitors[0];
		usable = (monitor->right >= monitor->left) && (monitor->bottom >= monitor->top);
	}

	if (!usable)
	{
		MONITOR_DEF* monitor = &monitors[0];
		monitor->left = 0;
		monitor->top = 0;
		monitor->right = GetSystemMetrics(SM_CXSCREEN) - 1;
		monitor->bottom = GetSystemMetrics(SM_CYSCREEN) - 1;
		monitor->flags = MONITOR_PRIMARY;
		context.count = 1;
	}

	return context.count;
}

WINPR_ATTR_NODISCARD
static BOOL win_shadow_update_monitor_geometry(winShadowSubsystem* subsystem, int* width,
                                               int* height)
{
	WINPR_ASSERT(subsystem);
	WINPR_ASSERT(width);
	WINPR_ASSERT(height);

	rdpShadowSubsystem* base = &subsystem->base;
	if ((base->numMonitors == 0) || (base->numMonitors > ARRAYSIZE(base->monitors)))
		return FALSE;
	if (base->selectedMonitor >= base->numMonitors)
		base->selectedMonitor = 0;

	base->useVirtualScreen = FALSE;
	if (shadow_subsystem_update_virtual_screen(base) && base->server &&
	    (base->server->selectedMonitor == UINT32_MAX))
		base->useVirtualScreen = TRUE;

	const MONITOR_DEF* geometry =
	    base->useVirtualScreen ? &base->virtualScreen : &base->monitors[base->selectedMonitor];
	const INT64 newWidth = (INT64)geometry->right - geometry->left + 1;
	const INT64 newHeight = (INT64)geometry->bottom - geometry->top + 1;
	if ((newWidth < 1) || (newWidth > INT32_MAX) || (newHeight < 1) || (newHeight > INT32_MAX))
		return FALSE;

	*width = (int)newWidth;
	*height = (int)newHeight;
	return TRUE;
}

/* Win counterpart of x11_shadow_check_resize: track desktop display mode
 * changes while the server is running. Returns 1 when the geometry
 * changed, 0 when it did not and <0 on fatal error. */
int win_shadow_check_resize(winShadowSubsystem* subsystem)
{
	WINPR_ASSERT(subsystem);

	DEVMODEW dm = WINPR_C_ARRAY_INIT;
	dm.dmSize = (WORD)sizeof(dm);

	if (!EnumDisplaySettingsW(nullptr, ENUM_CURRENT_SETTINGS, &dm))
		return 0;

	/* The primary stays at index 0. Compare it before refreshing the full
	 * topology: subsystem->width/height is the virtual-screen size when the
	 * whole desktop is shared, so comparing the primary mode against it would
	 * report a resize on every capture tick. */
	if (subsystem->base.numMonitors > 0)
	{
		const MONITOR_DEF* primary = &subsystem->base.monitors[0];
		const INT64 primaryWidth = (INT64)primary->right - primary->left + 1;
		const INT64 primaryHeight = (INT64)primary->bottom - primary->top + 1;
		if (((INT64)dm.dmPelsWidth == primaryWidth) && ((INT64)dm.dmPelsHeight == primaryHeight))
			return 0;
	}

	/* refresh the monitor definition; a false alarm from a non-primary
	 * device bails out below to avoid per-tick flapping */
	subsystem->base.numMonitors = win_shadow_enum_monitors(subsystem->base.monitors, 16);

	int newWidth = 0;
	int newHeight = 0;
	if (!win_shadow_update_monitor_geometry(subsystem, &newWidth, &newHeight))
		return 0;

	if ((newWidth == subsystem->width) && (newHeight == subsystem->height))
		return 0;

	/* The screen does not exist yet while the subsystem is initialized;
	 * in that case updating the geometry below is all that is needed. */
	if (subsystem->base.server && subsystem->base.server->screen &&
	    !shadow_screen_resize(subsystem->base.server->screen))
		return -1;

	subsystem->width = newWidth;
	subsystem->height = newHeight;

	WLog_INFO(TAG, "desktop resized to %dx%d", subsystem->width, subsystem->height);
	return 1;
}

static BOOL win_shadow_client_connect(rdpShadowSubsystem* subsystem, rdpShadowClient* client)
{
	WINPR_ASSERT(subsystem);
	WINPR_ASSERT(client);

#if defined(CHANNEL_CLIPRDR_SERVER)
	/* cliprdr is a static channel: the join decision is final by the time
	 * ClientConnect runs (shadow_client_channels_post_connect precedes it). */
	if (WTSVirtualChannelManagerIsChannelJoined(client->vcm, CLIPRDR_SVC_CHANNEL_NAME))
	{
		if (win_shadow_cliprdr_init(client) < 0)
			return FALSE;
	}
#endif
	return TRUE;
}

static void win_shadow_client_disconnect(rdpShadowSubsystem* subsystem, rdpShadowClient* client)
{
	WINPR_ASSERT(subsystem);
	WINPR_ASSERT(client);

#if defined(CHANNEL_CLIPRDR_SERVER)
	win_shadow_cliprdr_uninit(client);
#endif
}

static int win_shadow_subsystem_init(rdpShadowSubsystem* arg)
{
	winShadowSubsystem* subsystem = (winShadowSubsystem*)arg;
#if defined(WITH_WDS_API)
	int status;
#endif

	/* This binary carries no dpiAware manifest, so on a desktop with
	 * display scaling the process is virtualized: geometry APIs
	 * (GetSystemMetrics, display modes, the WDS capture coordinate space)
	 * report scaled-down values while the client and injected input speak
	 * physical pixels. Claim per-monitor awareness so all of them agree,
	 * falling back to system-wide awareness on older Windows. */
#if defined(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2)
	/* SetProcessDpiAwarenessContext is Windows 10 1703+ only and not declared when building
	 * for older targets: resolve it at runtime so the binary still loads there. */
	typedef BOOL(WINAPI * fkt_SetProcessDpiAwarenessContext)(DPI_AWARENESS_CONTEXT);
	fkt_SetProcessDpiAwarenessContext setDpiAwarenessContext = nullptr;
	HMODULE user32 = GetModuleHandleA("user32.dll");
	if (user32)
		setDpiAwarenessContext =
		    WINPR_FUNC_PTR_CAST(GetProcAddress(user32, "SetProcessDpiAwarenessContext"),
		                        fkt_SetProcessDpiAwarenessContext);
	if ((!setDpiAwarenessContext ||
	     !setDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2)) &&
	    !SetProcessDPIAware())
		WLog_WARN(TAG, "DPI awareness setup failed: 0x%08lX", GetLastError());
#else
	if (!SetProcessDPIAware())
		WLog_WARN(TAG, "DPI awareness setup failed: 0x%08lX", GetLastError());
#endif

	win_shadow_check_input_integrity();
	subsystem->base.numMonitors = win_shadow_enum_monitors(subsystem->base.monitors, 16);
	if (!win_shadow_update_monitor_geometry(subsystem, &subsystem->width, &subsystem->height))
	{
		MONITOR_DEF* monitor = &subsystem->base.monitors[0];
		monitor->left = 0;
		monitor->top = 0;
		monitor->right = GetSystemMetrics(SM_CXSCREEN) - 1;
		monitor->bottom = GetSystemMetrics(SM_CYSCREEN) - 1;
		monitor->flags = MONITOR_PRIMARY;
		subsystem->base.numMonitors = 1;
		subsystem->base.selectedMonitor = 0;
		subsystem->base.useVirtualScreen = FALSE;
		subsystem->base.virtualScreen = *monitor;
		subsystem->width = GetSystemMetrics(SM_CXSCREEN);
		subsystem->height = GetSystemMetrics(SM_CYSCREEN);
	}
#if defined(WITH_WDS_API)
	/* The Windows Desktop Sharing API is the low performance capture path:
	 * its throughput degrades with multiple clients and high frame rates.
	 * Which capture backend a binary carries is decided at build time (the
	 * alternative, DXGI desktop duplication, is WITH_SHADOW_WIN_DXGI=ON),
	 * so a binary holding only the slow path would degrade silently: say
	 * what was built in. */
	WLog_WARN(TAG,
	          "capture uses the Windows Desktop Sharing API: the low performance capture path, "
	          "throughput drops with multiple clients or high frame rates - build with "
	          "WITH_SHADOW_WIN_DXGI=ON for DXGI desktop duplication");
	status = win_shadow_wds_init(subsystem);
#elif defined(WITH_DXGI_1_2)
	/* DXGI device and output duplication initialization depends on the display
	 * driver and on the calling thread's desktop. Do not run it here: subsystem
	 * initialization precedes listener creation, so a display stack which is
	 * still coming up during session logon would prevent the server from
	 * binding its socket at all. The capture thread owns this initialization
	 * from its first pass instead: with no device and a zero retry deadline it
	 * calls win_shadow_dxgi_restart_duplication() at once, and failures keep
	 * the DXGI retry policy. */
#endif
	WLog_INFO(TAG, "width: %d height: %d monitors: %" PRIu32 " virtual-screen: %d",
	          subsystem->width, subsystem->height, subsystem->base.numMonitors,
	          subsystem->base.useVirtualScreen);

	if (!win_shadow_audio_init(subsystem))
		WLog_WARN(TAG, "audio: no formats to offer: no sound");
	return 1;
}

static void win_shadow_capture_thread_stop(winShadowSubsystem* subsystem)
{
	if (subsystem->captureStopEvent)
		(void)SetEvent(subsystem->captureStopEvent);

	if (subsystem->captureThread)
	{
		(void)WaitForSingleObject(subsystem->captureThread, INFINITE);
		(void)CloseHandle(subsystem->captureThread);
		subsystem->captureThread = nullptr;
	}

	if (subsystem->captureStopEvent)
	{
		(void)CloseHandle(subsystem->captureStopEvent);
		subsystem->captureStopEvent = nullptr;
	}
}

static int win_shadow_subsystem_uninit(rdpShadowSubsystem* arg)
{
	winShadowSubsystem* subsystem = (winShadowSubsystem*)arg;

	if (!subsystem)
		return -1;

	win_shadow_audio_uninit(subsystem);
	/* Normally the capture thread is joined in Stop, before the server core
	 * releases screen and capture state. Keep this idempotent fallback for
	 * partial init/error lifetimes that never reached Stop. */
	win_shadow_capture_thread_stop(subsystem);
#if defined(WITH_WDS_API)
	win_shadow_wds_uninit(subsystem);
#elif defined(WITH_DXGI_1_2)
	win_shadow_dxgi_uninit(subsystem);
#endif
	return 1;
}

static int win_shadow_subsystem_start(rdpShadowSubsystem* arg)
{
	winShadowSubsystem* subsystem = (winShadowSubsystem*)arg;
	HANDLE thread;

	if (!subsystem)
		return -1;

	subsystem->captureStopEvent = CreateEvent(nullptr, TRUE, FALSE, nullptr);
	if (!subsystem->captureStopEvent)
		return -1;

	thread = CreateThread(nullptr, 0, win_shadow_subsystem_thread, (void*)subsystem, 0, nullptr);
	if (!thread)
	{
		WLog_ERR(TAG, "Failed to create thread");
		(void)CloseHandle(subsystem->captureStopEvent);
		subsystem->captureStopEvent = nullptr;
		return -1;
	}
	subsystem->captureThread = thread;

	/* the picture works without the sound */
	if (!win_shadow_audio_start(subsystem))
		WLog_WARN(TAG, "audio: no capture thread: no sound");
	return 1;
}

static int win_shadow_subsystem_stop(rdpShadowSubsystem* arg)
{
	winShadowSubsystem* subsystem = (winShadowSubsystem*)arg;

	if (!subsystem)
		return -1;

	win_shadow_audio_stop(subsystem);
	win_shadow_capture_thread_stop(subsystem);
	return 1;
}

static void win_shadow_subsystem_free(rdpShadowSubsystem* arg)
{
	winShadowSubsystem* subsystem = (winShadowSubsystem*)arg;

	if (!subsystem)
		return;

	win_shadow_subsystem_uninit(arg);
	free(subsystem);
}

/* Validates the client credentials against the Windows account database,
 * the role the PAM conversation plays for the X11, Mac and Mutter backends:
 * without an Authenticate callback the server core treats every non-NLA
 * client as failed (authStatus stays at its -1 initializer), so a Windows
 * shadow with authentication on (the default) could not be connected to at
 * all over RDP standard security or TLS.
 * LogonUserW with LOGON32_LOGON_NETWORK is credential validation only: no
 * interactive logon right is required of the account, no SE_TCB_NAME
 * privilege is required of the caller (not since Windows XP) and the token
 * is closed right away, nothing is impersonated. Failed attempts are subject
 * to the machine's account lockout policy and security audit log, like any
 * other Windows network logon surface. */
WINPR_ATTR_NODISCARD
static int win_shadow_authenticate(WINPR_ATTR_UNUSED rdpShadowSubsystem* subsystem,
                                   WINPR_ATTR_UNUSED rdpShadowClient* client, const char* user,
                                   const char* domain, const char* password)
{
	if (!user || (*user == '\0') || !password)
		return -1;

	size_t userLen = 0;
	size_t passwordLen = 0;
	WCHAR* userW = ConvertUtf8ToWCharAlloc(user, &userLen);
	WCHAR* passwordW = ConvertUtf8ToWCharAlloc(password, &passwordLen);
	WCHAR* domainW = nullptr;
	size_t domainLen = 0;

	/* A user@domain UPN forbids the domain parameter; without any domain the
	 * local machine database (".") is consulted. */
	if (!strchr(user, '@') && domain && (*domain != '\0'))
		domainW = ConvertUtf8ToWCharAlloc(domain, &domainLen);
	const WCHAR* domainArg = nullptr;
	if (domainW)
		domainArg = domainW;
	else if (!strchr(user, '@'))
		domainArg = L".";

	int rc = -1;
	if (userW && passwordW)
	{
		HANDLE token = nullptr;
		if (LogonUserW(userW, domainArg, passwordW, LOGON32_LOGON_NETWORK, LOGON32_PROVIDER_DEFAULT,
		               &token))
		{
			(void)CloseHandle(token);
			rc = 1;
		}
		else
		{
			WLog_WARN(TAG, "LogonUserW validation failed: 0x%08lX", GetLastError());
		}
	}

	if (passwordW)
		winpr_znfree(passwordW, (passwordLen + 1) * sizeof(WCHAR));
	if (userW)
		winpr_znfree(userW, (userLen + 1) * sizeof(WCHAR));
	if (domainW)
		winpr_znfree(domainW, (domainLen + 1) * sizeof(WCHAR));
	return rc;
}

static rdpShadowSubsystem* win_shadow_subsystem_new(void)
{
	winShadowSubsystem* subsystem;
	subsystem = (winShadowSubsystem*)calloc(1, sizeof(winShadowSubsystem));

	if (!subsystem)
		return nullptr;

	subsystem->base.Authenticate = win_shadow_authenticate;
	subsystem->base.SynchronizeEvent = win_shadow_input_synchronize_event;
	subsystem->base.KeyboardEvent = win_shadow_input_keyboard_event;
	subsystem->base.UnicodeKeyboardEvent = win_shadow_input_unicode_keyboard_event;
	subsystem->base.MouseEvent = win_shadow_input_mouse_event;
	subsystem->base.ExtendedMouseEvent = win_shadow_input_extended_mouse_event;
	subsystem->base.ClientConnect = win_shadow_client_connect;
	subsystem->base.ClientDisconnect = win_shadow_client_disconnect;
	return &subsystem->base;
}

FREERDP_API const char* ShadowSubsystemName(void)
{
	return "Win";
}

FREERDP_API int ShadowSubsystemEntry(RDP_SHADOW_ENTRY_POINTS* pEntryPoints)
{
	char name[] = "windows shadow subsystem";
	char* arg[] = { name };

	freerdp_server_warn_unmaintained(ARRAYSIZE(arg), arg);
	pEntryPoints->New = win_shadow_subsystem_new;
	pEntryPoints->Free = win_shadow_subsystem_free;
	pEntryPoints->Init = win_shadow_subsystem_init;
	pEntryPoints->Uninit = win_shadow_subsystem_uninit;
	pEntryPoints->Start = win_shadow_subsystem_start;
	pEntryPoints->Stop = win_shadow_subsystem_stop;
	pEntryPoints->EnumMonitors = win_shadow_enum_monitors;
	return 1;
}
