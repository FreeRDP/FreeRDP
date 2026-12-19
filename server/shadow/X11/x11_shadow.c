/**
 * FreeRDP: A Remote Desktop Protocol Implementation
 *
 * Copyright 2011-2014 Marc-Andre Moreau <marcandre.moreau@gmail.com>
 * Copyright 2017 Armin Novak <armin.novak@thincast.com>
 * Copyright 2017 Thincast Technologies GmbH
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

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <sys/ipc.h>
#include <sys/shm.h>
#include <sys/select.h>
#include <sys/signal.h>

#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <X11/XKBlib.h>

#include <winpr/endian.h>
#include <winpr/crt.h>
#include <winpr/assert.h>
#include <winpr/cast.h>
#include <winpr/path.h>
#include <winpr/synch.h>
#include <winpr/image.h>
#include <winpr/sysinfo.h>

#include <freerdp/log.h>
#include <freerdp/codec/color.h>
#include <freerdp/codec/region.h>

#include "x11_shadow.h"
#include "../shadow_subsystem.h"

#define TAG SERVER_TAG("shadow.x11")

// #define USE_SHADOW_BLEND_CURSOR
WINPR_ATTR_NODISCARD
static UINT32 x11_shadow_enum_monitors(MONITOR_DEF* monitors, UINT32 maxMonitors);
static int x11_shadow_subsystem_uninit(rdpShadowSubsystem* sub);
static void x11_shadow_xshm_uninit(x11ShadowSubsystem* subsystem);
WINPR_ATTR_NODISCARD
static int x11_shadow_xshm_init(x11ShadowSubsystem* subsystem);

/* The X11 root window spans the virtual screen. Keep subsystem->width/height
 * as the root dimensions for capture and only maintain the monitor topology
 * here; the common shadow code derives the shared surface geometry from it. */
WINPR_ATTR_NODISCARD
static BOOL x11_shadow_update_virtual_screen(x11ShadowSubsystem* subsystem)
{
	WINPR_ASSERT(subsystem);

	rdpShadowSubsystem* common = &subsystem->common;
	common->useVirtualScreen = FALSE;
	if (!shadow_subsystem_update_virtual_screen(common))
		return FALSE;

	if (common->server && (common->server->selectedMonitor == UINT32_MAX))
		common->useVirtualScreen = TRUE;
	return TRUE;
}

#ifdef WITH_PAM

#include <security/pam_appl.h>

typedef struct
{
	const char* user;
	const char* domain;
	const char* password;
} SHADOW_PAM_AUTH_DATA;

typedef struct
{
	char* service_name;
	pam_handle_t* handle;
	struct pam_conv pamc;
	SHADOW_PAM_AUTH_DATA appdata;
} SHADOW_PAM_AUTH_INFO;

WINPR_ATTR_NODISCARD
static int x11_shadow_pam_conv(int num_msg, const struct pam_message** msg,
                               struct pam_response** resp, void* appdata_ptr)
{
	int pam_status = PAM_CONV_ERR;
	SHADOW_PAM_AUTH_DATA* appdata = nullptr;
	struct pam_response* response = nullptr;
	WINPR_ASSERT(num_msg >= 0);
	appdata = (SHADOW_PAM_AUTH_DATA*)appdata_ptr;
	WINPR_ASSERT(appdata);

	if (!(response = (struct pam_response*)calloc((size_t)num_msg, sizeof(struct pam_response))))
		return PAM_BUF_ERR;

	for (int index = 0; index < num_msg; index++)
	{
		switch (msg[index]->msg_style)
		{
			case PAM_PROMPT_ECHO_ON:
				response[index].resp = _strdup(appdata->user);

				if (!response[index].resp)
					goto out_fail;

				response[index].resp_retcode = PAM_SUCCESS;
				break;

			case PAM_PROMPT_ECHO_OFF:
				response[index].resp = _strdup(appdata->password);

				if (!response[index].resp)
					goto out_fail;

				response[index].resp_retcode = PAM_SUCCESS;
				break;

			default:
				pam_status = PAM_CONV_ERR;
				goto out_fail;
		}
	}

	*resp = response;
	return PAM_SUCCESS;
out_fail:

	for (int index = 0; index < num_msg; ++index)
	{
		if (response[index].resp)
		{
			memset(response[index].resp, 0, strlen(response[index].resp));
			free(response[index].resp);
		}
	}

	memset(response, 0, sizeof(struct pam_response) * (size_t)num_msg);
	free(response);
	*resp = nullptr;
	return pam_status;
}

WINPR_ATTR_NODISCARD
static BOOL x11_shadow_pam_get_service_name(SHADOW_PAM_AUTH_INFO* info)
{
	const char* base = "/etc/pam.d";
	const char* hints[] = { "lightdm", "gdm", "xdm", "login", "sshd" };

	for (size_t x = 0; x < ARRAYSIZE(hints); x++)
	{
		char path[MAX_PATH] = WINPR_C_ARRAY_INIT;
		const char* hint = hints[x];

		(void)_snprintf(path, sizeof(path), "%s/%s", base, hint);
		if (winpr_PathFileExists(path))
		{

			info->service_name = _strdup(hint);
			return info->service_name != nullptr;
		}
	}
	WLog_WARN(TAG, "Could not determine PAM service name");
	return FALSE;
}

WINPR_ATTR_NODISCARD
static int x11_shadow_pam_authenticate(rdpShadowSubsystem* subsystem, rdpShadowClient* client,
                                       const char* user, const char* domain, const char* password)
{
	int rc = -1;
	int pam_status = 0;
	SHADOW_PAM_AUTH_INFO info = WINPR_C_ARRAY_INIT;
	WINPR_UNUSED(subsystem);
	WINPR_UNUSED(client);

	if (!x11_shadow_pam_get_service_name(&info))
		return -1;

	info.appdata.user = user;
	info.appdata.domain = domain;
	info.appdata.password = password;
	info.pamc.conv = &x11_shadow_pam_conv;
	info.pamc.appdata_ptr = &info.appdata;
	pam_status = pam_start(info.service_name, nullptr, &info.pamc, &info.handle);

	if (pam_status != PAM_SUCCESS)
	{
		WLog_ERR(TAG, "pam_start failure: %s", pam_strerror(info.handle, pam_status));
		goto fail;
	}

	pam_status = pam_authenticate(info.handle, 0);

	if (pam_status != PAM_SUCCESS)
	{
		WLog_ERR(TAG, "pam_authenticate failure: %s", pam_strerror(info.handle, pam_status));
		goto fail;
	}

	pam_status = pam_acct_mgmt(info.handle, 0);

	if (pam_status != PAM_SUCCESS)
	{
		WLog_ERR(TAG, "pam_acct_mgmt failure: %s", pam_strerror(info.handle, pam_status));
		goto fail;
	}

	rc = 1;
fail:
	if (info.handle)
	{
		const int res = pam_end(info.handle, pam_status);
		if (res != PAM_SUCCESS)
			WLog_WARN(TAG, "pam_end failure: %s", pam_strerror(info.handle, pam_status));
	}
	free(info.service_name);
	return rc;
}

#endif

#if defined(WITH_XTEST)
WINPR_ATTR_NODISCARD
static BOOL isKeyPressed(Display* display, KeyCode code)
{
	char keys[32] = WINPR_C_ARRAY_INIT;
	if (XQueryKeymap(display, keys) != 1)
		return FALSE;

	return (keys[code >> 3] >> (code & 7)) & 1;
}

static BOOL pressKey(Display* display, KeySym sym)
{
	WINPR_ASSERT(display);

	KeyCode key = XKeysymToKeycode(display, sym);
	if (key == AnyKey)
	{
		WLog_WARN(TAG, "No KeyCode mapped for KeySym=%lu", sym);
		return FALSE;
	}

	Sleep(5);
	const int rc1 = XTestFakeKeyEvent(display, key, True, CurrentTime);
	Sleep(5);
	const int rc2 = XTestFakeKeyEvent(display, key, False, CurrentTime);

	if ((rc1 == 0) || (rc2 == 0))
	{
		WLog_WARN(TAG, "Failed to synghesize KeyCode=%u event", key);
		return FALSE;
	}
	return TRUE;
}

WINPR_ATTR_MALLOC(XFree, 1)
static char* nameForIndicator(Display* display, unsigned int pos)
{
	WINPR_ASSERT(display);

	XkbDescPtr xkb = XkbAllocKeyboard();
	if (!xkb)
	{
		WLog_WARN(TAG, "Failed to allocate XkbDescPtr");
		return nullptr;
	}

	if (XkbGetNames(display, XkbIndicatorNamesMask, xkb) != Success)
	{
		WLog_WARN(TAG, "Failed to get XkbGetNames");
		XkbFreeKeyboard(xkb, 0, True);
		return nullptr;
	}

	char* name = nullptr;
	if (pos >= XkbNumIndicators)
		WLog_WARN(TAG, "invalid indicator bit position %u", pos);
	else
	{
		Atom atom = xkb->names->indicators[pos];
		if (atom != None)
			name = XGetAtomName(display, atom);
		else
			WLog_WARN(TAG, "Failed to map indicator position %u to atom", pos);
	}
	XkbFreeKeyboard(xkb, 0, True);
	return name;
}

WINPR_ATTR_NODISCARD
static unsigned int utf16_to_utf32(WCHAR lehigh, WCHAR lelow)
{
	const WCHAR high = winpr_Data_Get_UINT16(&lehigh);
	const WCHAR low = winpr_Data_Get_UINT16(&lelow);
	unsigned int u32 = high;
	if ((high >= 0xD800u) && (high <= 0xDBFFu) && (low >= 0xDC00u) && (low <= 0xDFFFu))
		u32 = ((high - 0xD800u) << 10u) + (low - 0xDC00u) + 0x10000u;
	return u32;
}
#endif

WINPR_ATTR_NODISCARD
static BOOL x11_shadow_input_synchronize_event(WINPR_ATTR_UNUSED rdpShadowSubsystem* subsystem,
                                               WINPR_ATTR_UNUSED rdpShadowClient* client,
                                               WINPR_ATTR_UNUSED UINT32 flags)
{
#ifdef WITH_XTEST
	x11ShadowSubsystem* x11 = (x11ShadowSubsystem*)subsystem;

	if (!client || !subsystem)
		return FALSE;

	XLockDisplay(x11->display);
	XTestGrabControl(x11->display, True);

	/* Ensure every key is released */
	for (KeyCode x = 0; x < 255; x++)
	{
		if (!isKeyPressed(x11->display, x))
			continue;
		Sleep(5);
		XTestFakeKeyEvent(x11->display, x, False, CurrentTime);
	}

	/* Set all modifiers to off */
	unsigned int state = WINPR_C_ARRAY_INIT;
	const Status rc = XkbGetIndicatorState(x11->display, XkbUseCoreKbd, &state);
	if (rc != Success)
	{
		WLog_WARN(TAG, "XkbGetIndicatorState failed, not syncing modifiers");
	}
	else
	{
		/* Reset all indicators currently set */
		for (unsigned x = 0; x < XkbNumIndicators; x++)
		{
			const unsigned bit = 1u << x;
			if ((state & bit) == 0)
				continue;
			char* name = nameForIndicator(x11->display, x);
			if (!name)
				continue;

			if (_stricmp(name, "Scroll Lock") == 0)
			{
				pressKey(x11->display, XK_Scroll_Lock);
			}
			else if (_stricmp(name, "Num Lock") == 0)
			{
				pressKey(x11->display, XK_Num_Lock);
			}
			else if (_stricmp(name, "Caps Lock") == 0)
			{
				pressKey(x11->display, XK_Caps_Lock);
			}
			else if (_stricmp(name, "Kana Lock") == 0)
			{
				pressKey(x11->display, XK_Kana_Lock);
			}
			XFree(name);
		}

		unsigned state2 = 0;
		const Status rc2 = XkbGetIndicatorState(x11->display, XkbUseCoreKbd, &state2);
		if (rc2 != Success)
		{
			WLog_WARN(TAG, "XkbGetIndicatorState failed, can not check modifiers were cleared");
		}
		else if (state2 != 0)
		{
			WLog_WARN(TAG, "XkbGetIndicatorState clear check returned 0x%08u, should be 0x00000000",
			          state2);
		}

		/* Set requested modifiers on */
		if ((flags & KBD_SYNC_SCROLL_LOCK) != 0)
		{
			pressKey(x11->display, XK_Scroll_Lock);
		}
		if ((flags & KBD_SYNC_NUM_LOCK) != 0)
		{
			pressKey(x11->display, XK_Num_Lock);
		}
		if ((flags & KBD_SYNC_CAPS_LOCK) != 0)
		{
			pressKey(x11->display, XK_Caps_Lock);
		}
		if ((flags & KBD_SYNC_KANA_LOCK) != 0)
		{
			pressKey(x11->display, XK_Kana_Lock);
		}

		unsigned state3 = 0;
		const Status rc3 = XkbGetIndicatorState(x11->display, XkbUseCoreKbd, &state2);
		if (rc3 != Success)
		{
			WLog_WARN(TAG, "XkbGetIndicatorState failed, can not check modifiers were applied");
		}
		else if (state3 != 0)
		{
			WLog_DBG(TAG, "XkbGetIndicatorState apply check returned 0x%08u", state3);
		}
	}

	XTestGrabControl(x11->display, False);
	XFlush(x11->display);
	XUnlockDisplay(x11->display);
#else
	WLog_WARN(TAG, "SynchronizeEvent not supported by backend, ignoring");
#endif
	return TRUE;
}

WINPR_ATTR_NODISCARD
static BOOL x11_shadow_input_keyboard_event(rdpShadowSubsystem* subsystem, rdpShadowClient* client,
                                            UINT16 flags, UINT8 code)
{
#ifdef WITH_XTEST
	x11ShadowSubsystem* x11 = (x11ShadowSubsystem*)subsystem;
	BOOL extended = FALSE;

	if (!client || !subsystem)
		return FALSE;

	if (flags & KBD_FLAGS_EXTENDED)
		extended = TRUE;

	DWORD scancode = code;
	if (extended)
		scancode |= KBDEXT;

	DWORD vkcode = GetVirtualKeyCodeFromVirtualScanCode(scancode, WINPR_KBD_TYPE_IBM_ENHANCED);

	if (extended)
		vkcode |= KBDEXT;

	const DWORD keycode = GetKeycodeFromVirtualKeyCode(vkcode, WINPR_KEYCODE_TYPE_XKB);

	if (keycode != 0)
	{
		XLockDisplay(x11->display);
		XTestGrabControl(x11->display, True);

		Sleep(5);

		const Bool down = ((flags & KBD_FLAGS_RELEASE) == 0);
		XTestFakeKeyEvent(x11->display, keycode, down, CurrentTime);

		XTestGrabControl(x11->display, False);
		XFlush(x11->display);
		XUnlockDisplay(x11->display);
	}
#else
	WLog_WARN(TAG, "KeyboardEvent not supported by backend, ignoring");
#endif
	return TRUE;
}

WINPR_ATTR_NODISCARD
static BOOL x11_shadow_input_unicode_keyboard_event(WINPR_ATTR_UNUSED rdpShadowSubsystem* subsystem,
                                                    WINPR_ATTR_UNUSED rdpShadowClient* client,
                                                    WINPR_ATTR_UNUSED UINT16 flags,
                                                    WINPR_ATTR_UNUSED UINT16 lecode)
{
#ifdef WITH_XTEST
	x11ShadowSubsystem* x11 = (x11ShadowSubsystem*)subsystem;
	BOOL down = FALSE;

	if (!client || !subsystem)
		return FALSE;

	if ((flags & KBD_FLAGS_RELEASE) == 0)
		down = TRUE;

	// Ensure native endianness
	const WCHAR becode = winpr_Data_Get_UINT16(&lecode);
	const WCHAR surrogate = x11->surrogate;
	if ((becode >= 0xD800) && (becode <= 0xDBFF))
	{
		if (!down)
		{
			if (surrogate != becode)
				WLog_WARN(TAG,
				          "Invalid high surrogate: mismatch between key down and key up, ignoring");
			return TRUE;
		}
		x11->surrogate = lecode;
		return TRUE;
	}
	else if (!down)
		x11->surrogate = 0;

	BOOL isSurrogate = FALSE;
	if (surrogate != 0)
	{
		if ((becode >= 0xDC00) && (becode <= 0xDFFF))
			isSurrogate = TRUE;
		else
			WLog_WARN(TAG, "Received invalid surrogate sequence, discarding.");
	}

	XLockDisplay(x11->display);
	/* Unicode keysym encoding: 0x01000000 | code point. */
	KeySym unicode_keysym = NoSymbol;
	KeyCode keycode = AnyKey;

	if (!isSurrogate && ((becode < 0x20) || (becode == 0x7f)))
	{
		switch (becode)
		{
			case 0x7f:
				unicode_keysym = XK_Delete;
				break;
			case 0x08:
				unicode_keysym = XK_BackSpace;
				break;
			case 0x09:
				unicode_keysym = XK_Tab;
				break;
			case 0x0a:
				unicode_keysym = XK_Linefeed;
				break;
			case 0x0d:
				unicode_keysym = XK_Return;
				break;
			case 0x18:
				unicode_keysym = XK_Cancel;
				break;
			case 0x1e:
				unicode_keysym = XK_Escape;
				break;

			default:
				WLog_WARN(TAG, "ASCII control 0x%02x unmapped, ignoring", becode);
				break;
				/*
				0x00	NUL		Null character
				0x01	SOH		Start of Heading
				0x02	STX		Start of Text
				0x03	ETX		End of Text
				0x04	EOT		End of Transmission
				0x05	ENQ		Enquiry
				0x06	ACK		Acknowledge
				0x07	BEL		Bell, Alert
				0x09	HT		Horizontal Tab
				0x0B	VT		Vertical Tabulation
				0x0C	FF		Form Feed
				0x0E	SO		Shift Out
				0x0F	SI		Shift In
				0x10	DLE		Data Link Escape
				0x11	DC1		Device Control One (XON)
				0x12	DC2		Device Control Two
				0x13	DC3		Device Control Three (XOFF)
				0x14	DC4		Device Control Four
				0x15	NAK		Negative Acknowledge
				0x16	SYN		Synchronous Idle
				0x17	ETB		End of Transmission Block
				0x19	EM		End of medium
				0x1A	SUB		Substitute
				0x1C	FS		File Separator
				0x1D	GS		Group Separator
				0x1E	RS		Record Separator
				0x1F	US		Unit Separator
				*/
		}
		if (unicode_keysym != NoSymbol)
		{
			keycode = XKeysymToKeycode(x11->display, unicode_keysym);
			if (keycode == AnyKey)
			{
				keycode = 255;
				XChangeKeyboardMapping(x11->display, keycode, 1, &unicode_keysym, 1);
				XSync(x11->display, False);
			}
		}
	}
	else
	{
		if (isSurrogate)
			unicode_keysym = utf16_to_utf32(surrogate, lecode) | 0x01000000u;
		else
		{
			char buffer[32] = WINPR_C_ARRAY_INIT;
			(void)ConvertWCharNToUtf8(&lecode, 1, buffer, sizeof(buffer));
			unicode_keysym = XStringToKeysym(buffer);
		}

		if (unicode_keysym != NoSymbol)
			keycode = XKeysymToKeycode(x11->display, unicode_keysym);

		if (keycode == AnyKey)
		{
			/* Map this keycode to the Unicode keysym. */
			keycode = 255;
			XChangeKeyboardMapping(x11->display, keycode, 1, &unicode_keysym, 1);
			XSync(x11->display, False);
		}
	}

	if (keycode != AnyKey)
	{
		XTestGrabControl(x11->display, True);
		Sleep(5);
		XTestFakeKeyEvent(x11->display, keycode, down, CurrentTime);
		XTestGrabControl(x11->display, False);
		XSync(x11->display, False);
		XFlush(x11->display);
	}
	XUnlockDisplay(x11->display);
#else
	WLog_WARN(TAG, "UnicodeKeyboardEvent not supported by backend, ignoring");
#endif
	return TRUE;
}

WINPR_ATTR_NODISCARD
static BOOL x11_shadow_input_mouse_event(rdpShadowSubsystem* subsystem, rdpShadowClient* client,
                                         UINT16 flags, UINT16 x, UINT16 y)
{
#ifdef WITH_XTEST
	x11ShadowSubsystem* x11 = (x11ShadowSubsystem*)subsystem;
	unsigned int button = 0;
	BOOL down = FALSE;

	if (!subsystem || !client)
		return FALSE;

	rdpShadowServer* server = subsystem->server;

	if (!server)
		return FALSE;

	rdpShadowSurface* surface = server->surface;

	if (!surface)
		return FALSE;

	XLockDisplay(x11->display);
	EnterCriticalSection(&surface->lock);
	x11->lastMouseClient = client;
	x += surface->x;
	y += surface->y;
	XTestGrabControl(x11->display, True);

	if (flags & PTR_FLAGS_WHEEL)
	{
		BOOL negative = FALSE;

		if (flags & PTR_FLAGS_WHEEL_NEGATIVE)
			negative = TRUE;

		button = (negative) ? 5 : 4;
		XTestFakeButtonEvent(x11->display, button, True, (unsigned long)CurrentTime);
		XTestFakeButtonEvent(x11->display, button, False, (unsigned long)CurrentTime);
	}
	else if (flags & PTR_FLAGS_HWHEEL)
	{
		BOOL negative = FALSE;

		if (flags & PTR_FLAGS_WHEEL_NEGATIVE)
			negative = TRUE;

		button = (negative) ? 6 : 7;
		XTestFakeButtonEvent(x11->display, button, True, (unsigned long)CurrentTime);
		XTestFakeButtonEvent(x11->display, button, False, (unsigned long)CurrentTime);
	}
	else
	{
		if (flags & PTR_FLAGS_MOVE)
			XTestFakeMotionEvent(x11->display, 0, x, y, CurrentTime);

		if (flags & PTR_FLAGS_BUTTON1)
			button = 1;
		else if (flags & PTR_FLAGS_BUTTON2)
			button = 3;
		else if (flags & PTR_FLAGS_BUTTON3)
			button = 2;

		if (flags & PTR_FLAGS_DOWN)
			down = TRUE;

		if (button)
			XTestFakeButtonEvent(x11->display, button, down, CurrentTime);
	}

	XTestGrabControl(x11->display, False);
	XFlush(x11->display);
	LeaveCriticalSection(&surface->lock);
	XUnlockDisplay(x11->display);
#else
	WLog_WARN(TAG, "MouseEvent not supported by backend, ignoring");
#endif
	return TRUE;
}

WINPR_ATTR_NODISCARD
static BOOL x11_shadow_input_rel_mouse_event(rdpShadowSubsystem* subsystem, rdpShadowClient* client,
                                             UINT16 flags, INT16 xDelta, INT16 yDelta)
{
#ifdef WITH_XTEST
	x11ShadowSubsystem* x11 = (x11ShadowSubsystem*)subsystem;
	WINPR_ASSERT(x11);

	unsigned int button = 0;
	BOOL down = FALSE;

	if (!subsystem || !client)
		return FALSE;

	rdpShadowServer* server = subsystem->server;

	if (!server)
		return FALSE;

	rdpShadowSurface* surface = server->surface;

	if (!surface)
		return FALSE;

	XLockDisplay(x11->display);
	EnterCriticalSection(&surface->lock);
	x11->lastMouseClient = client;

	XTestGrabControl(x11->display, True);

	if (flags & PTR_FLAGS_MOVE)
		XTestFakeRelativeMotionEvent(x11->display, xDelta, yDelta, 0);

	if (flags & PTR_FLAGS_BUTTON1)
		button = 1;
	else if (flags & PTR_FLAGS_BUTTON2)
		button = 3;
	else if (flags & PTR_FLAGS_BUTTON3)
		button = 2;
	else if (flags & PTR_XFLAGS_BUTTON1)
		button = 4;
	else if (flags & PTR_XFLAGS_BUTTON2)
		button = 5;

	if (flags & PTR_FLAGS_DOWN)
		down = TRUE;

	if (button)
		XTestFakeButtonEvent(x11->display, button, down, CurrentTime);

	XTestGrabControl(x11->display, False);
	XFlush(x11->display);
	LeaveCriticalSection(&surface->lock);
	XUnlockDisplay(x11->display);
#else
	WLog_WARN(TAG, "RelMouseEvent not supported by backend, ignoring");
#endif
	return TRUE;
}

WINPR_ATTR_NODISCARD
static BOOL x11_shadow_input_extended_mouse_event(rdpShadowSubsystem* subsystem,
                                                  rdpShadowClient* client, UINT16 flags, UINT16 x,
                                                  UINT16 y)
{
#ifdef WITH_XTEST
	x11ShadowSubsystem* x11 = (x11ShadowSubsystem*)subsystem;
	UINT button = 0;
	BOOL down = FALSE;

	if (!subsystem || !client)
		return FALSE;

	rdpShadowServer* server = subsystem->server;

	if (!server)
		return FALSE;

	rdpShadowSurface* surface = server->surface;

	if (!surface)
		return FALSE;

	XLockDisplay(x11->display);
	EnterCriticalSection(&surface->lock);
	x11->lastMouseClient = client;
	x += surface->x;
	y += surface->y;
	XTestGrabControl(x11->display, True);
	XTestFakeMotionEvent(x11->display, 0, x, y, CurrentTime);

	if (flags & PTR_XFLAGS_BUTTON1)
		button = 8;
	else if (flags & PTR_XFLAGS_BUTTON2)
		button = 9;

	if (flags & PTR_XFLAGS_DOWN)
		down = TRUE;

	if (button)
		XTestFakeButtonEvent(x11->display, button, down, CurrentTime);

	XTestGrabControl(x11->display, False);
	XFlush(x11->display);
	LeaveCriticalSection(&surface->lock);
	XUnlockDisplay(x11->display);
#else
	WLog_WARN(TAG, "ExtendedMouseEvent not supported by backend, ignoring");
#endif
	return TRUE;
}

static void x11_shadow_message_free(UINT32 id, SHADOW_MSG_OUT* msg)
{
	switch (id)
	{
		case SHADOW_MSG_OUT_POINTER_POSITION_UPDATE_ID:
			free(msg);
			break;

		case SHADOW_MSG_OUT_POINTER_ALPHA_UPDATE_ID:
			free(((SHADOW_MSG_OUT_POINTER_ALPHA_UPDATE*)msg)->xorMaskData);
			free(((SHADOW_MSG_OUT_POINTER_ALPHA_UPDATE*)msg)->andMaskData);
			free(msg);
			break;

		default:
			WLog_ERR(TAG, "Unknown message id: %" PRIu32 "", id);
			free(msg);
			break;
	}
}

WINPR_ATTR_NODISCARD
static int x11_shadow_pointer_position_update(x11ShadowSubsystem* subsystem)
{
	UINT32 msgId = SHADOW_MSG_OUT_POINTER_POSITION_UPDATE_ID;
	rdpShadowServer* server = nullptr;
	SHADOW_MSG_OUT_POINTER_POSITION_UPDATE templateMsg = WINPR_C_ARRAY_INIT;
	int count = 0;

	if (!subsystem || !subsystem->common.server || !subsystem->common.server->clients)
		return -1;

	templateMsg.xPos = subsystem->common.pointerX;
	templateMsg.yPos = subsystem->common.pointerY;
	templateMsg.common.Free = x11_shadow_message_free;
	server = subsystem->common.server;
	ArrayList_Lock(server->clients);

	for (size_t index = 0; index < ArrayList_Count(server->clients); index++)
	{
		SHADOW_MSG_OUT_POINTER_POSITION_UPDATE* msg = nullptr;
		rdpShadowClient* client = (rdpShadowClient*)ArrayList_GetItem(server->clients, index);

		/* Skip the client which send us the latest mouse event */
		if (client == subsystem->lastMouseClient)
			continue;

		msg = malloc(sizeof(templateMsg));

		if (!msg)
		{
			count = -1;
			break;
		}

		memcpy(msg, &templateMsg, sizeof(templateMsg));

		if (shadow_client_post_msg(client, nullptr, msgId, (SHADOW_MSG_OUT*)msg, nullptr))
			count++;
	}

	ArrayList_Unlock(server->clients);
	return count;
}

WINPR_ATTR_NODISCARD
static int x11_shadow_pointer_alpha_update(x11ShadowSubsystem* subsystem)
{
	UINT32 msgId = SHADOW_MSG_OUT_POINTER_ALPHA_UPDATE_ID;
	SHADOW_MSG_OUT_POINTER_ALPHA_UPDATE* msg = (SHADOW_MSG_OUT_POINTER_ALPHA_UPDATE*)calloc(
	    1, sizeof(SHADOW_MSG_OUT_POINTER_ALPHA_UPDATE));

	if (!msg)
		return -1;

	msg->xHot = subsystem->cursorHotX;
	msg->yHot = subsystem->cursorHotY;
	msg->width = subsystem->cursorWidth;
	msg->height = subsystem->cursorHeight;

	if (shadow_subsystem_pointer_convert_alpha_pointer_data_to_format(
	        subsystem->cursorPixels, subsystem->format, TRUE, msg->width, msg->height, msg) < 0)
	{
		free(msg);
		return -1;
	}

	msg->common.Free = x11_shadow_message_free;
	const int count = shadow_client_boardcast_msg(subsystem->common.server, nullptr, msgId,
	                                              (SHADOW_MSG_OUT*)msg, nullptr);
	if (count < 0)
		return -1;
	return 1;
}

WINPR_ATTR_NODISCARD
static int x11_shadow_query_cursor(x11ShadowSubsystem* subsystem, BOOL getImage)
{
	int x = 0;
	int y = 0;
	int n = 0;
	rdpShadowServer* server = subsystem->common.server;
	rdpShadowSurface* surface = server->surface;

	if (getImage)
	{
#ifdef WITH_XFIXES
		UINT32* pDstPixel = nullptr;
		XFixesCursorImage* ci = nullptr;
		XLockDisplay(subsystem->display);
		ci = XFixesGetCursorImage(subsystem->display);
		XUnlockDisplay(subsystem->display);

		if (!ci)
			return -1;

		x = ci->x;
		y = ci->y;

		if ((ci->width > subsystem->cursorMaxWidth) || (ci->height > subsystem->cursorMaxHeight))
		{
			XFree(ci);
			return -1;
		}

		subsystem->cursorHotX = ci->xhot;
		subsystem->cursorHotY = ci->yhot;
		subsystem->cursorWidth = ci->width;
		subsystem->cursorHeight = ci->height;
		subsystem->cursorId = ci->cursor_serial;
		n = ci->width * ci->height;
		pDstPixel = WINPR_PACKED_ALIGN_CAST(UINT32*, subsystem->cursorPixels);

		for (int k = 0; k < n; k++)
		{
			/* XFixesCursorImage.pixels is in *unsigned long*, which may be 8 bytes */
			*pDstPixel++ = (UINT32)ci->pixels[k];
		}

		XFree(ci);
		const int rc = x11_shadow_pointer_alpha_update(subsystem);
		if (rc < 0)
			return rc;
#endif
	}
	else
	{
		UINT32 mask = 0;
		int win_x = 0;
		int win_y = 0;
		int root_x = 0;
		int root_y = 0;
		Window root = 0;
		Window child = 0;
		XLockDisplay(subsystem->display);

		if (!XQueryPointer(subsystem->display, subsystem->root_window, &root, &child, &root_x,
		                   &root_y, &win_x, &win_y, &mask))
		{
			XUnlockDisplay(subsystem->display);
			return -1;
		}

		XUnlockDisplay(subsystem->display);
		x = root_x;
		y = root_y;
	}

	/* Convert to offset based on current surface */
	if (surface)
	{
		EnterCriticalSection(&surface->lock);
		x -= surface->x;
		y -= surface->y;
		LeaveCriticalSection(&surface->lock);
	}

	if ((x != (INT64)subsystem->common.pointerX) || (y != (INT64)subsystem->common.pointerY))
	{
		subsystem->common.pointerX = (UINT32)MAX(0, x);
		subsystem->common.pointerY = (UINT32)MAX(0, y);
		return x11_shadow_pointer_position_update(subsystem);
	}

	return 1;
}

WINPR_ATTR_NODISCARD
static int x11_shadow_handle_xevent(x11ShadowSubsystem* subsystem, XEvent* xevent)
{
	if (xevent->type == MotionNotify)
	{
	}

#ifdef WITH_XFIXES
	else if (xevent->type == subsystem->xfixes_cursor_notify_event)
	{
		return x11_shadow_query_cursor(subsystem, TRUE);
	}

#endif
	else
	{
	}

	return 1;
}

#if defined(USE_SHADOW_BLEND_CURSOR)
WINPR_ATTR_NODISCARD
static int x11_shadow_blend_cursor(x11ShadowSubsystem* subsystem)
{
	if (!subsystem)
		return -1;

	rdpShadowSurface* surface = subsystem->common.server->surface;
	UINT32 nXSrc = 0;
	UINT32 nYSrc = 0;
	UINT32 nWidth = subsystem->cursorWidth;
	UINT32 nHeight = subsystem->cursorHeight;
	INT64 nXDst = subsystem->common.pointerX - subsystem->cursorHotX;
	INT64 nYDst = subsystem->common.pointerY - subsystem->cursorHotY;

	if (nXDst >= surface->width)
		return 1;

	if (nXDst < 0)
	{
		nXDst *= -1;

		if (nXDst >= nWidth)
			return 1;

		nXSrc = (UINT32)nXDst;
		nWidth -= nXDst;
		nXDst = 0;
	}

	if (nYDst >= surface->height)
		return 1;

	if (nYDst < 0)
	{
		nYDst *= -1;

		if (nYDst >= nHeight)
			return 1;

		nYSrc = (UINT32)nYDst;
		nHeight -= nYDst;
		nYDst = 0;
	}

	if ((nXDst + nWidth) > surface->width)
		nWidth = (nXDst > surface->width) ? 0 : (UINT32)(surface->width - nXDst);

	if ((nYDst + nHeight) > surface->height)
		nHeight = (nYDst > surface->height) ? 0 : (UINT32)(surface->height - nYDst);

	const BYTE* pSrcData = subsystem->cursorPixels;
	const UINT32 nSrcStep = subsystem->cursorWidth * 4;
	BYTE* pDstData = surface->data;
	const UINT32 nDstStep = surface->scanline;

	for (size_t y = 0; y < nHeight; y++)
	{
		const BYTE* pSrcPixel = &pSrcData[((nYSrc + y) * nSrcStep) + (4ULL * nXSrc)];
		BYTE* pDstPixel = &pDstData[((WINPR_ASSERTING_INT_CAST(uint32_t, nYDst) + y) * nDstStep) +
		                            (4ULL * WINPR_ASSERTING_INT_CAST(uint32_t, nXDst))];

		for (size_t x = 0; x < nWidth; x++)
		{
			const BYTE B = *pSrcPixel++;
			const BYTE G = *pSrcPixel++;
			const BYTE R = *pSrcPixel++;
			const BYTE A = *pSrcPixel++;

			if (A == 0xFF)
			{
				pDstPixel[0] = B;
				pDstPixel[1] = G;
				pDstPixel[2] = R;
			}
			else
			{
				pDstPixel[0] = B + (pDstPixel[0] * (0xFF - A) + (0xFF / 2)) / 0xFF;
				pDstPixel[1] = G + (pDstPixel[1] * (0xFF - A) + (0xFF / 2)) / 0xFF;
				pDstPixel[2] = R + (pDstPixel[2] * (0xFF - A) + (0xFF / 2)) / 0xFF;
			}

			pDstPixel[3] = 0xFF;
			pDstPixel += 4;
		}
	}

	return 1;
}
#endif

WINPR_ATTR_NODISCARD
static int x11_shadow_check_resize(x11ShadowSubsystem* subsystem)
{
	XWindowAttributes attr = WINPR_C_ARRAY_INIT;
	XLockDisplay(subsystem->display);
	const Status rc = XGetWindowAttributes(subsystem->display, subsystem->root_window, &attr);
	XUnlockDisplay(subsystem->display);

	if (rc == 0)
		return -1;

	if (attr.width != (INT64)subsystem->width || attr.height != (INT64)subsystem->height)
	{
		/* Screen size changed. Refresh monitor definitions and trigger screen resize */
		subsystem->common.numMonitors = x11_shadow_enum_monitors(subsystem->common.monitors, 16);
		if (!x11_shadow_update_virtual_screen(subsystem))
			return -1;
		if (!shadow_screen_resize(subsystem->common.server->screen))
			return -1;

		WINPR_ASSERT(attr.width > 0);
		WINPR_ASSERT(attr.height > 0);

		subsystem->width = (UINT32)attr.width;
		subsystem->height = (UINT32)attr.height;

		/* The shared-memory pixmap and image are sized for the old root
		 * window. Recreate them before the next capture; if that fails the
		 * capture loop can still use the XGetImage fallback. */
		if (subsystem->use_xshm)
		{
			x11_shadow_xshm_uninit(subsystem);
			if (x11_shadow_xshm_init(subsystem) < 0)
				subsystem->use_xshm = FALSE;
		}
		return 1;
	}

	return 0;
}

WINPR_ATTR_NODISCARD
static int x11_shadow_error_handler_for_capture(Display* display, XErrorEvent* event)
{
	char msg[256];
	XGetErrorText(display, event->error_code, (char*)&msg, sizeof(msg));
	WLog_ERR(TAG, "X11 error: %s Error code: %x, request code: %x, minor code: %x", msg,
	         event->error_code, event->request_code, event->minor_code);

	/* Ignore BAD MATCH error during image capture. Abort in other case */
	if (event->error_code != BadMatch)
	{
		abort();
	}

	return 0;
}

WINPR_ATTR_NODISCARD
static int x11_shadow_screen_grab_disp_locked(x11ShadowSubsystem* subsystem, XImage** ppimage,
                                              RECTANGLE_16* invalidRect)
{
	WINPR_ASSERT(subsystem);
	WINPR_ASSERT(ppimage);
	WINPR_ASSERT(invalidRect);

	rdpShadowServer* server = subsystem->common.server;
	WINPR_ASSERT(server);

	rdpShadowSurface* surface = server->surface;
	WINPR_ASSERT(surface);

	int status = -1;

#if defined(WITH_XDAMAGE)
	if (subsystem->use_xshm)
	{
		XImage* image = subsystem->fb_image;
		*ppimage = image;

		XCopyArea(subsystem->display, subsystem->root_window, subsystem->fb_pixmap,
		          subsystem->xshm_gc, 0, 0, subsystem->width, subsystem->height, 0, 0);

		EnterCriticalSection(&surface->lock);
		status = shadow_capture_compare_with_format(
		    surface->data, surface->format, surface->scanline, surface->width, surface->height,
		    (BYTE*)&(image->data[surface->width * 4ull]), subsystem->format,
		    WINPR_ASSERTING_INT_CAST(UINT32, image->bytes_per_line), invalidRect);
		LeaveCriticalSection(&surface->lock);
	}
	else
#endif
	{
		EnterCriticalSection(&surface->lock);
		XImage* image = XGetImage(subsystem->display, subsystem->root_window, surface->x,
		                          surface->y, surface->width, surface->height, AllPlanes, ZPixmap);

		if (image)
		{
			status = shadow_capture_compare_with_format(
			    surface->data, surface->format, surface->scanline, surface->width, surface->height,
			    (BYTE*)image->data, subsystem->format,
			    WINPR_ASSERTING_INT_CAST(UINT32, image->bytes_per_line), invalidRect);
		}
		*ppimage = image;
		LeaveCriticalSection(&surface->lock);
	}

	return status;
}

WINPR_ATTR_NODISCARD
static BOOL x11_shadow_surface_update_invalid(rdpShadowSurface* surface,
                                              const RECTANGLE_16* invalidRect,
                                              const RECTANGLE_16* surfaceRect)
{
	WINPR_ASSERT(surface);
	WINPR_ASSERT(invalidRect);
	WINPR_ASSERT(surfaceRect);

	EnterCriticalSection(&surface->lock);
	const BOOL rc1 =
	    region16_union_rect(&(surface->invalidRegion), &(surface->invalidRegion), invalidRect);
	const BOOL rc2 =
	    region16_intersect_rect(&(surface->invalidRegion), &(surface->invalidRegion), surfaceRect);
	const BOOL empty = region16_is_empty(&(surface->invalidRegion));
	LeaveCriticalSection(&surface->lock);
	return !rc1 || !rc2 || empty;
}

WINPR_ATTR_NODISCARD
static BOOL x11_shadow_surface_update_contents(rdpShadowSurface* surface, UINT32 format,
                                               const XImage* image)
{
	WINPR_ASSERT(surface);
	WINPR_ASSERT(image);

	EnterCriticalSection(&surface->lock);
	const RECTANGLE_16* extents = region16_extents(&(surface->invalidRegion));
	const UINT16 x = extents->left;
	const UINT16 y = extents->top;
	const UINT16 width = extents->right - extents->left;
	const UINT16 height = extents->bottom - extents->top;
	WINPR_ASSERT(image);
	WINPR_ASSERT(image->bytes_per_line >= 0);
	WINPR_ASSERT(width >= 0);
	WINPR_ASSERT(height >= 0);
	const BOOL success = freerdp_image_copy_no_overlap(
	    surface->data, surface->format, surface->scanline, WINPR_ASSERTING_INT_CAST(uint32_t, x),
	    WINPR_ASSERTING_INT_CAST(uint32_t, y), WINPR_ASSERTING_INT_CAST(uint32_t, width),
	    WINPR_ASSERTING_INT_CAST(uint32_t, height), (BYTE*)image->data, format,
	    WINPR_ASSERTING_INT_CAST(uint32_t, image->bytes_per_line),
	    WINPR_ASSERTING_INT_CAST(UINT32, x), WINPR_ASSERTING_INT_CAST(UINT32, y), nullptr,
	    FREERDP_FLIP_NONE);
	LeaveCriticalSection(&surface->lock);
	return success;
}

WINPR_ATTR_NODISCARD
static int x11_shadow_screen_grab(x11ShadowSubsystem* subsystem)
{
	int rc = 0;

	WINPR_ASSERT(subsystem);

	RECTANGLE_16 surfaceRect = WINPR_C_ARRAY_INIT;
	rdpShadowServer* server = subsystem->common.server;
	WINPR_ASSERT(server);

	rdpShadowSurface* surface = server->surface;
	WINPR_ASSERT(surface);

	size_t count = ArrayList_Count(server->clients);

	if (count < 1)
		return 1;

	{
		EnterCriticalSection(&surface->lock);
		surfaceRect.right = WINPR_ASSERTING_INT_CAST(UINT16, surface->width);
		surfaceRect.bottom = WINPR_ASSERTING_INT_CAST(UINT16, surface->height);
		LeaveCriticalSection(&surface->lock);
	}

	XImage* image = nullptr;
	RECTANGLE_16 invalidRect = WINPR_C_ARRAY_INIT;
	int status = -1;
	{
		XLockDisplay(subsystem->display);
		/*
		 * Ignore BadMatch error during image capture. The screen size may be
		 * changed outside. We will resize to correct resolution at next frame
		 */
		XSetErrorHandler(x11_shadow_error_handler_for_capture);

		status = x11_shadow_screen_grab_disp_locked(subsystem, &image, &invalidRect);

		/* Complete the capture requests while the temporary error handler is
		 * still installed, then restore the default handler and release the
		 * display lock on every outcome. */
		XSync(subsystem->display, False);
		XSetErrorHandler(nullptr);
		XUnlockDisplay(subsystem->display);
		if (status < 0)
			goto fail_capture;
	}

	if (status)
	{
		const BOOL empty = x11_shadow_surface_update_invalid(surface, &invalidRect, &surfaceRect);

		if (!empty)
		{
			const BOOL success =
			    x11_shadow_surface_update_contents(surface, subsystem->format, image);
			if (!success)
				goto fail_capture;

#if defined(USE_SHADOW_BLEND_CURSOR)
			if (x11_shadow_blend_cursor(subsystem) < 0)
				goto fail_capture;
#endif
			count = ArrayList_Count(server->clients);
			shadow_subsystem_frame_update(&subsystem->common);

			if (count == 1)
			{
				rdpShadowClient* client = nullptr;
				client = (rdpShadowClient*)ArrayList_GetItem(server->clients, 0);

				if (client)
					subsystem->common.captureFrameRate =
					    shadow_encoder_preferred_fps(client->encoder);
			}

			{
				EnterCriticalSection(&surface->lock);
				region16_clear(&(surface->invalidRegion));
				LeaveCriticalSection(&surface->lock);
			}
		}
	}

	rc = 1;
fail_capture:
	if (!subsystem->use_xshm && image)
		XDestroyImage(image);

	return rc;
}

WINPR_ATTR_NODISCARD
static int x11_shadow_subsystem_process_message(x11ShadowSubsystem* subsystem, wMessage* message)
{
	switch (message->id)
	{
		case SHADOW_MSG_IN_REFRESH_REQUEST_ID:
			shadow_subsystem_frame_update((rdpShadowSubsystem*)subsystem);
			break;

		default:
			WLog_ERR(TAG, "Unknown message id: %" PRIu32 "", message->id);
			break;
	}

	if (message->Free)
		message->Free(message);

	return 1;
}

WINPR_ATTR_NODISCARD
static DWORD WINAPI x11_shadow_subsystem_thread(LPVOID arg)
{
	x11ShadowSubsystem* subsystem = (x11ShadowSubsystem*)arg;
	XEvent xevent;
	DWORD status = 0;
	DWORD nCount = 0;
	DWORD dwInterval = 0;
	UINT64 frameTime = 0;
	HANDLE events[32];
	wMessage message;
	wMessagePipe* MsgPipe = nullptr;
	MsgPipe = subsystem->common.MsgPipe;
	nCount = 0;
	events[nCount++] = subsystem->stopEvent;
	events[nCount++] = subsystem->common.event;
	events[nCount++] = MessageQueue_Event(MsgPipe->In);
	subsystem->common.captureFrameRate = 16;
	dwInterval = 1000 / subsystem->common.captureFrameRate;
	frameTime = GetTickCount64() + dwInterval;

	while (1)
	{
		const UINT64 cTime = GetTickCount64();
		const DWORD dwTimeout =
		    (DWORD)((cTime > frameTime) ? 0 : MIN(UINT32_MAX, frameTime - cTime));
		status = WaitForMultipleObjects(nCount, events, FALSE, dwTimeout);

		if (WaitForSingleObject(subsystem->stopEvent, 0) == WAIT_OBJECT_0)
			break;

		if (WaitForSingleObject(MessageQueue_Event(MsgPipe->In), 0) == WAIT_OBJECT_0)
		{
			if (MessageQueue_Peek(MsgPipe->In, &message, TRUE))
			{
				if (message.id == WMQ_QUIT)
					break;

				const int rc = x11_shadow_subsystem_process_message(subsystem, &message);
				if (rc < 0)
					break;
			}
		}

		if (WaitForSingleObject(subsystem->common.event, 0) == WAIT_OBJECT_0)
		{
			int rc = 0;
			XLockDisplay(subsystem->display);

			if (XEventsQueued(subsystem->display, QueuedAlready))
			{
				XNextEvent(subsystem->display, &xevent);
				rc = x11_shadow_handle_xevent(subsystem, &xevent);
			}

			XUnlockDisplay(subsystem->display);
			if (rc < 0)
				break;
		}

		if ((status == WAIT_TIMEOUT) || (GetTickCount64() > frameTime))
		{
			const int rc1 = x11_shadow_check_resize(subsystem);
			if (rc1 < 0)
				break;
			const int rc2 = x11_shadow_screen_grab(subsystem);
			if (rc2 < 0)
				break;
			const int rc3 = x11_shadow_query_cursor(subsystem, FALSE);
			if (rc3 < 0)
				break;
			dwInterval = 1000 / subsystem->common.captureFrameRate;
			frameTime += dwInterval;
		}
	}

	ExitThread(0);
	return 0;
}

WINPR_ATTR_NODISCARD
static int x11_shadow_subsystem_base_init(x11ShadowSubsystem* subsystem)
{
	if (subsystem->display)
		return 1; /* initialize once */

	// NOLINTNEXTLINE(concurrency-mt-unsafe)
	if (!getenv("DISPLAY"))
	{
		// NOLINTNEXTLINE(concurrency-mt-unsafe)
		setenv("DISPLAY", ":0", 1);
	}

	if (!XInitThreads())
		return -1;

	subsystem->display = XOpenDisplay(nullptr);

	if (!subsystem->display)
	{
		WLog_ERR(TAG, "failed to open display: %s", XDisplayName(nullptr));
		return -1;
	}

	subsystem->xfds = ConnectionNumber(subsystem->display);
	subsystem->number = DefaultScreen(subsystem->display);
	subsystem->screen = ScreenOfDisplay(subsystem->display, subsystem->number);
	subsystem->depth = WINPR_ASSERTING_INT_CAST(UINT32, DefaultDepthOfScreen(subsystem->screen));
	subsystem->width = WINPR_ASSERTING_INT_CAST(UINT32, WidthOfScreen(subsystem->screen));
	subsystem->height = WINPR_ASSERTING_INT_CAST(UINT32, HeightOfScreen(subsystem->screen));
	subsystem->root_window = RootWindow(subsystem->display, subsystem->number);
	return 1;
}

WINPR_ATTR_NODISCARD
static int x11_shadow_xfixes_init(x11ShadowSubsystem* subsystem)
{
#ifdef WITH_XFIXES
	int xfixes_event = 0;
	int xfixes_error = 0;
	int major = 0;
	int minor = 0;

	if (!XFixesQueryExtension(subsystem->display, &xfixes_event, &xfixes_error))
		return -1;

	if (!XFixesQueryVersion(subsystem->display, &major, &minor))
		return -1;

	subsystem->xfixes_cursor_notify_event = xfixes_event + XFixesCursorNotify;
	XFixesSelectCursorInput(subsystem->display, subsystem->root_window,
	                        XFixesDisplayCursorNotifyMask);
	return 1;
#else
	return -1;
#endif
}

WINPR_ATTR_NODISCARD
static int x11_shadow_xinerama_init(x11ShadowSubsystem* subsystem)
{
#ifdef WITH_XINERAMA
	int xinerama_event = 0;
	int xinerama_error = 0;

	const int rc = x11_shadow_subsystem_base_init(subsystem);
	if (rc < 0)
		return rc;

	if (!XineramaQueryExtension(subsystem->display, &xinerama_event, &xinerama_error))
		return -1;

#if defined(WITH_XDAMAGE)
	int major = 0;
	int minor = 0;
	if (!XDamageQueryVersion(subsystem->display, &major, &minor))
		return -1;
#endif

	if (!XineramaIsActive(subsystem->display))
		return -1;

	return 1;
#else
	return -1;
#endif
}

#ifdef WITH_XDAMAGE
static void x11_shadow_xdamage_uninit(x11ShadowSubsystem* subsystem)
{
	if (!subsystem || !subsystem->display)
		return;

#ifdef WITH_XFIXES
	if (subsystem->xdamage_region)
	{
		XFixesDestroyRegion(subsystem->display, subsystem->xdamage_region);
		subsystem->xdamage_region = None;
	}
#endif

	if (subsystem->xdamage)
	{
		XDamageDestroy(subsystem->display, subsystem->xdamage);
		subsystem->xdamage = None;
	}
}
#endif

WINPR_ATTR_NODISCARD
static int x11_shadow_xdamage_init(x11ShadowSubsystem* subsystem)
{
#ifdef WITH_XDAMAGE
	int major = 0;
	int minor = 0;
	int damage_event = 0;
	int damage_error = 0;

	if (!subsystem->use_xfixes)
		return -1;

	if (!XDamageQueryExtension(subsystem->display, &damage_event, &damage_error))
		return -1;

	if (!XDamageQueryVersion(subsystem->display, &major, &minor))
		return -1;

	if (major < 1)
		return -1;

	subsystem->xdamage_notify_event = damage_event + XDamageNotify;
	subsystem->xdamage =
	    XDamageCreate(subsystem->display, subsystem->root_window, XDamageReportDeltaRectangles);

	if (!subsystem->xdamage)
		return -1;

#ifdef WITH_XFIXES
	subsystem->xdamage_region = XFixesCreateRegion(subsystem->display, nullptr, 0);

	if (!subsystem->xdamage_region)
	{
		x11_shadow_xdamage_uninit(subsystem);
		return -1;
	}

#endif
	return 1;
#else
	return -1;
#endif
}

static void x11_shadow_xshm_uninit(x11ShadowSubsystem* subsystem)
{
	if (!subsystem)
		return;

	if (subsystem->display)
	{
#if defined(WITH_XDAMAGE)
		if (subsystem->xshm_gc)
		{
			XFreeGC(subsystem->display, subsystem->xshm_gc);
			subsystem->xshm_gc = nullptr;
		}
#endif

		if (subsystem->fb_pixmap)
		{
			XFreePixmap(subsystem->display, subsystem->fb_pixmap);
			subsystem->fb_pixmap = None;
		}

		if (subsystem->fb_image && subsystem->fb_shm_attached)
		{
			XShmDetach(subsystem->display, &(subsystem->fb_shm_info));
			subsystem->fb_shm_attached = FALSE;
		}
	}

	if (subsystem->fb_image)
	{
		XDestroyImage(subsystem->fb_image);
		subsystem->fb_image = nullptr;
	}

	if ((subsystem->fb_shm_info.shmaddr != nullptr) &&
	    (subsystem->fb_shm_info.shmaddr != (char*)-1))
	{
		(void)shmdt(subsystem->fb_shm_info.shmaddr);
		subsystem->fb_shm_info.shmaddr = (char*)-1;
	}

	if ((subsystem->fb_shm_info.shmid >= 0) && !subsystem->fb_shm_removed)
		(void)shmctl(subsystem->fb_shm_info.shmid, IPC_RMID, nullptr);
	subsystem->fb_shm_info.shmid = -1;
	subsystem->fb_shm_removed = FALSE;
}

WINPR_ATTR_NODISCARD
static int x11_shadow_xshm_init(x11ShadowSubsystem* subsystem)
{
	Bool pixmaps = 0;
	int major = 0;
	int minor = 0;
	XGCValues values;

	if (!XShmQueryExtension(subsystem->display))
		return -1;

	if (!XShmQueryVersion(subsystem->display, &major, &minor, &pixmaps))
		return -1;

	if (!pixmaps)
		return -1;

	subsystem->fb_shm_info.shmid = -1;
	subsystem->fb_shm_info.shmaddr = (char*)-1;
	subsystem->fb_shm_info.readOnly = False;
	subsystem->fb_image =
	    XShmCreateImage(subsystem->display, subsystem->visual, subsystem->depth, ZPixmap, nullptr,
	                    &(subsystem->fb_shm_info), subsystem->width, subsystem->height);

	if (!subsystem->fb_image)
	{
		WLog_ERR(TAG, "XShmCreateImage failed");
		return -1;
	}

	subsystem->fb_shm_info.shmid =
	    shmget(IPC_PRIVATE,
	           1ull * WINPR_ASSERTING_INT_CAST(uint32_t, subsystem->fb_image->bytes_per_line) *
	               WINPR_ASSERTING_INT_CAST(uint32_t, subsystem->fb_image->height),
	           IPC_CREAT | 0600);

	if (subsystem->fb_shm_info.shmid == -1)
	{
		WLog_ERR(TAG, "shmget failed");
		x11_shadow_xshm_uninit(subsystem);
		return -1;
	}

	subsystem->fb_shm_info.shmaddr = shmat(subsystem->fb_shm_info.shmid, nullptr, 0);
	subsystem->fb_image->data = subsystem->fb_shm_info.shmaddr;

	if (subsystem->fb_shm_info.shmaddr == ((char*)-1))
	{
		WLog_ERR(TAG, "shmat failed");
		x11_shadow_xshm_uninit(subsystem);
		return -1;
	}

	if (!XShmAttach(subsystem->display, &(subsystem->fb_shm_info)))
	{
		x11_shadow_xshm_uninit(subsystem);
		return -1;
	}
	subsystem->fb_shm_attached = TRUE;

	XSync(subsystem->display, False);
	if (shmctl(subsystem->fb_shm_info.shmid, IPC_RMID, nullptr) == 0)
		subsystem->fb_shm_removed = TRUE;
	subsystem->fb_pixmap = XShmCreatePixmap(
	    subsystem->display, subsystem->root_window, subsystem->fb_image->data,
	    &(subsystem->fb_shm_info), WINPR_ASSERTING_INT_CAST(uint32_t, subsystem->fb_image->width),
	    WINPR_ASSERTING_INT_CAST(uint32_t, subsystem->fb_image->height),
	    WINPR_ASSERTING_INT_CAST(uint32_t, subsystem->fb_image->depth));
	XSync(subsystem->display, False);

	if (!subsystem->fb_pixmap)
	{
		x11_shadow_xshm_uninit(subsystem);
		return -1;
	}

	values.subwindow_mode = IncludeInferiors;
	values.graphics_exposures = False;
#if defined(WITH_XDAMAGE)
	subsystem->xshm_gc = XCreateGC(subsystem->display, subsystem->root_window,
	                               GCSubwindowMode | GCGraphicsExposures, &values);
	if (!subsystem->xshm_gc)
	{
		x11_shadow_xshm_uninit(subsystem);
		return -1;
	}
	XSetFunction(subsystem->display, subsystem->xshm_gc, GXcopy);
#endif
	XSync(subsystem->display, False);
	return 1;
}

UINT32 x11_shadow_enum_monitors(MONITOR_DEF* monitors, UINT32 maxMonitors)
{
	Display* display = nullptr;
	int displayWidth = 0;
	int displayHeight = 0;
	int numMonitors = 0;

	// NOLINTNEXTLINE(concurrency-mt-unsafe)
	if (!getenv("DISPLAY"))
	{
		// NOLINTNEXTLINE(concurrency-mt-unsafe)
		setenv("DISPLAY", ":0", 1);
	}

	display = XOpenDisplay(nullptr);

	if (!display)
	{
		WLog_ERR(TAG, "failed to open display: %s", XDisplayName(nullptr));
		return 0;
	}

	displayWidth = WidthOfScreen(DefaultScreenOfDisplay(display));
	displayHeight = HeightOfScreen(DefaultScreenOfDisplay(display));
#ifdef WITH_XINERAMA
	{
#if defined(WITH_XDAMAGE)
		int major = 0;
		int minor = 0;
#endif
		int xinerama_event = 0;
		int xinerama_error = 0;
		XineramaScreenInfo* screens = nullptr;

		const Bool xinerama = XineramaQueryExtension(display, &xinerama_event, &xinerama_error);
		const Bool damage =
#if defined(WITH_XDAMAGE)
		    XDamageQueryVersion(display, &major, &minor);
#else
		    False;
#endif

		if (xinerama && damage && XineramaIsActive(display))
		{
			screens = XineramaQueryScreens(display, &numMonitors);

			if (numMonitors > (INT64)maxMonitors)
				numMonitors = (int)maxMonitors;

			if (screens && (numMonitors > 0))
			{
				for (int index = 0; index < numMonitors; index++)
				{
					MONITOR_DEF* monitor = &monitors[index];
					const XineramaScreenInfo* screen = &screens[index];

					monitor->left = screen->x_org;
					monitor->top = screen->y_org;
					monitor->right = monitor->left + screen->width - 1;
					monitor->bottom = monitor->top + screen->height - 1;
					monitor->flags = (index == 0) ? 1 : 0;
				}
			}

			XFree(screens);
		}
	}
#endif
	XCloseDisplay(display);

	if (numMonitors < 1)
	{
		MONITOR_DEF* monitor = &monitors[0];
		numMonitors = 1;

		monitor->left = 0;
		monitor->top = 0;
		monitor->right = displayWidth - 1;
		monitor->bottom = displayHeight - 1;
		monitor->flags = 1;
	}

	errno = 0;
	return WINPR_ASSERTING_INT_CAST(uint32_t, numMonitors);
}

WINPR_ATTR_NODISCARD
static int x11_shadow_subsystem_init(rdpShadowSubsystem* sub)
{
	int pf_count = 0;
	int vi_count = 0;
	int nextensions = 0;
	int status = -1;
	XVisualInfo xtemplate = WINPR_C_ARRAY_INIT;
	XPixmapFormatValues* pf = nullptr;

	x11ShadowSubsystem* subsystem = (x11ShadowSubsystem*)sub;

	if (!subsystem)
		return -1;

	subsystem->common.numMonitors = x11_shadow_enum_monitors(subsystem->common.monitors, 16);
	const int rc = x11_shadow_subsystem_base_init(subsystem);
	if (rc < 0)
	{
		status = rc;
		goto fail;
	}

	subsystem->format = (ImageByteOrder(subsystem->display) == LSBFirst) ? PIXEL_FORMAT_BGRA32
	                                                                     : PIXEL_FORMAT_ARGB32;

	if ((subsystem->depth != 24) && (subsystem->depth != 32))
	{
		WLog_ERR(TAG, "unsupported X11 server color depth: %" PRIu32, subsystem->depth);
		goto fail;
	}

	{
		char** extensions = XListExtensions(subsystem->display, &nextensions);

		if (!extensions || (nextensions < 0))
			goto fail;

		for (int i = 0; i < nextensions; i++)
		{
			if (strcmp(extensions[i], "Composite") == 0)
				subsystem->composite = TRUE;
		}

		XFreeExtensionList(extensions);
	}

	if (subsystem->composite)
		subsystem->use_xdamage = FALSE;

	{
		XPixmapFormatValues* pfs = XListPixmapFormats(subsystem->display, &pf_count);

		if (!pfs)
		{
			WLog_ERR(TAG, "XListPixmapFormats failed");
			goto fail;
		}

		for (int i = 0; i < pf_count; i++)
		{
			pf = pfs + i;

			if (pf->depth == (INT64)subsystem->depth)
			{
				subsystem->bpp = WINPR_ASSERTING_INT_CAST(uint32_t, pf->bits_per_pixel);
				subsystem->scanline_pad = WINPR_ASSERTING_INT_CAST(uint32_t, pf->scanline_pad);
				break;
			}
		}

		XFree(pfs);
	}

	xtemplate.class = TrueColor;
	xtemplate.screen = subsystem->number;

	{
		XVisualInfo* vis = XGetVisualInfo(subsystem->display, VisualClassMask | VisualScreenMask,
		                                  &xtemplate, &vi_count);

		if (!vis)
		{
			WLog_ERR(TAG, "XGetVisualInfo failed");
			goto fail;
		}

		for (int i = 0; i < vi_count; i++)
		{
			XVisualInfo* vi = vis + i;

			if (vi->depth == (INT64)subsystem->depth)
			{
				subsystem->visual = vi->visual;
				break;
			}
		}

		XFree(vis);
	}

	XSelectInput(subsystem->display, subsystem->root_window, SubstructureNotifyMask);
	subsystem->cursorMaxWidth = 256;
	subsystem->cursorMaxHeight = 256;
	subsystem->cursorPixels =
	    winpr_aligned_calloc(4ULL * subsystem->cursorMaxWidth, subsystem->cursorMaxHeight, 16);

	if (!subsystem->cursorPixels)
		goto fail;

	/* an X server can have no cursor image for now, the next cursor change brings one */
	if (x11_shadow_query_cursor(subsystem, TRUE) < 0)
		WLog_WARN(TAG, "the X server has no cursor image, starting without one");

	if (subsystem->use_xfixes)
	{
		if (x11_shadow_xfixes_init(subsystem) < 0)
			subsystem->use_xfixes = FALSE;
	}

	if (subsystem->use_xinerama)
	{
		if (x11_shadow_xinerama_init(subsystem) < 0)
			subsystem->use_xinerama = FALSE;
	}

	if (subsystem->use_xshm)
	{
		if (x11_shadow_xshm_init(subsystem) < 0)
			subsystem->use_xshm = FALSE;
	}

	if (subsystem->use_xdamage)
	{
		if (x11_shadow_xdamage_init(subsystem) < 0)
			subsystem->use_xdamage = FALSE;
	}

	if (!(subsystem->common.event =
	          CreateFileDescriptorEvent(nullptr, FALSE, FALSE, subsystem->xfds, WINPR_FD_READ)))
		goto fail;

	if (!x11_shadow_update_virtual_screen(subsystem))
		goto fail;

	WLog_INFO(TAG,
	          "X11 Extensions: XFixes: %" PRId32 " Xinerama: %" PRId32 " XDamage: %" PRId32
	          " XShm: %" PRId32 "",
	          subsystem->use_xfixes, subsystem->use_xinerama, subsystem->use_xdamage,
	          subsystem->use_xshm);

	return 1;

fail:
	/* The subsystem entry points have no partial-init state. Reuse the
	 * idempotent teardown so a failure here cannot depend on the caller
	 * remembering to destroy half-initialized X11 resources. */
	(void)x11_shadow_subsystem_uninit(sub);
	return status;
}

static void x11_shadow_capture_thread_stop(x11ShadowSubsystem* subsystem)
{
	WINPR_ASSERT(subsystem);
	if (subsystem->stopEvent)
		(void)SetEvent(subsystem->stopEvent);

	if (subsystem->thread)
	{
		(void)WaitForSingleObject(subsystem->thread, INFINITE);
		(void)CloseHandle(subsystem->thread);
		subsystem->thread = nullptr;
	}

	if (subsystem->stopEvent)
	{
		(void)CloseHandle(subsystem->stopEvent);
		subsystem->stopEvent = nullptr;
	}
}

static int x11_shadow_subsystem_uninit(rdpShadowSubsystem* sub)
{
	x11ShadowSubsystem* subsystem = (x11ShadowSubsystem*)sub;

	if (!subsystem)
		return -1;

	/* Normally the capture thread is joined in Stop, before the server core
	 * releases screen and capture state. Keep this idempotent fallback for
	 * partial init/error lifetimes that never reached Stop. */
	x11_shadow_capture_thread_stop(subsystem);

	if (subsystem->common.event)
	{
		(void)CloseHandle(subsystem->common.event);
		subsystem->common.event = nullptr;
	}

	if (subsystem->display)
	{
#if defined(WITH_XDAMAGE)
		x11_shadow_xdamage_uninit(subsystem);
#endif
		x11_shadow_xshm_uninit(subsystem);
		XCloseDisplay(subsystem->display);
		subsystem->display = nullptr;
	}

	if (subsystem->cursorPixels)
	{
		winpr_aligned_free(subsystem->cursorPixels);
		subsystem->cursorPixels = nullptr;
	}

	return 1;
}

WINPR_ATTR_NODISCARD
static int x11_shadow_subsystem_start(rdpShadowSubsystem* sub)
{
	x11ShadowSubsystem* subsystem = (x11ShadowSubsystem*)sub;

	if (!subsystem)
		return -1;

	if (subsystem->thread)
		return 1; /* already started */

	subsystem->stopEvent = CreateEvent(nullptr, TRUE, FALSE, nullptr);
	if (!subsystem->stopEvent)
		return -1;

	subsystem->thread =
	    CreateThread(nullptr, 0, x11_shadow_subsystem_thread, (void*)subsystem, 0, nullptr);
	if (!subsystem->thread)
	{
		WLog_ERR(TAG, "Failed to create thread");
		(void)CloseHandle(subsystem->stopEvent);
		subsystem->stopEvent = nullptr;
		return -1;
	}

	return 1;
}

WINPR_ATTR_NODISCARD
static int x11_shadow_subsystem_stop(rdpShadowSubsystem* sub)
{
	x11ShadowSubsystem* subsystem = (x11ShadowSubsystem*)sub;

	if (!subsystem)
		return -1;

	x11_shadow_capture_thread_stop(subsystem);
	return 1;
}

WINPR_ATTR_NODISCARD
static rdpShadowSubsystem* x11_shadow_subsystem_new(void)
{
	x11ShadowSubsystem* subsystem = (x11ShadowSubsystem*)calloc(1, sizeof(x11ShadowSubsystem));

	if (!subsystem)
		return nullptr;

#ifdef WITH_PAM
	subsystem->common.Authenticate = x11_shadow_pam_authenticate;
#endif
	subsystem->common.SynchronizeEvent = x11_shadow_input_synchronize_event;
	subsystem->common.KeyboardEvent = x11_shadow_input_keyboard_event;
	subsystem->common.UnicodeKeyboardEvent = x11_shadow_input_unicode_keyboard_event;
	subsystem->common.MouseEvent = x11_shadow_input_mouse_event;
	subsystem->common.RelMouseEvent = x11_shadow_input_rel_mouse_event;
	subsystem->common.ExtendedMouseEvent = x11_shadow_input_extended_mouse_event;
	subsystem->composite = FALSE;
	subsystem->fb_shm_info.shmid = -1;
	subsystem->fb_shm_info.shmaddr = (char*)-1;
	subsystem->use_xshm = FALSE; /* temporarily disabled */
	subsystem->use_xfixes = TRUE;
	subsystem->use_xdamage = FALSE;
	subsystem->use_xinerama = TRUE;
	return &subsystem->common;
}

static void x11_shadow_subsystem_free(rdpShadowSubsystem* subsystem)
{
	if (!subsystem)
		return;

	x11_shadow_subsystem_uninit(subsystem);
	free(subsystem);
}

FREERDP_ENTRY_POINT(FREERDP_API WINPR_ATTR_NODISCARD const char* ShadowSubsystemName(void))
{
	return "X11";
}

FREERDP_ENTRY_POINT(FREERDP_API WINPR_ATTR_NODISCARD int ShadowSubsystemEntry(
    RDP_SHADOW_ENTRY_POINTS* pEntryPoints))
{
	if (!pEntryPoints)
		return -1;

	pEntryPoints->New = x11_shadow_subsystem_new;
	pEntryPoints->Free = x11_shadow_subsystem_free;
	pEntryPoints->Init = x11_shadow_subsystem_init;
	pEntryPoints->Uninit = x11_shadow_subsystem_uninit;
	pEntryPoints->Start = x11_shadow_subsystem_start;
	pEntryPoints->Stop = x11_shadow_subsystem_stop;
	pEntryPoints->EnumMonitors = x11_shadow_enum_monitors;
	return 1;
}
