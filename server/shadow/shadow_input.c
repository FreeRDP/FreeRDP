/**
 * FreeRDP: A Remote Desktop Protocol Implementation
 *
 * Copyright 2014 Marc-Andre Moreau <marcandre.moreau@gmail.com>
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

#include <winpr/assert.h>
#include <freerdp/config.h>

#include <freerdp/log.h>
#include "shadow.h"

#define TAG SERVER_TAG("shadow.input")

/* A key in rdpShadowClient::keysDown: the scan code with its extended flags */
#define KEY_INDEX_EXTENDED 0x100
#define KEY_INDEX_EXTENDED1 0x200
#define KEY_INDEX_COUNT 0x400

WINPR_ATTR_NODISCARD
static size_t shadow_input_key_index(UINT16 flags, UINT8 code)
{
	size_t index = code;
	if (flags & KBD_FLAGS_EXTENDED)
		index |= KEY_INDEX_EXTENDED;
	if (flags & KBD_FLAGS_EXTENDED1)
		index |= KEY_INDEX_EXTENDED1;
	return index;
}

WINPR_ATTR_NODISCARD
static BOOL shadow_input_key_is_down(const rdpShadowClient* client, size_t index)
{
	WINPR_ASSERT(client);
	WINPR_ASSERT(index < KEY_INDEX_COUNT);
	return (client->keysDown[index / 8] & (1u << (index % 8))) != 0;
}

/* rdpShadowServer::keysHeld counts the clients holding each key, so that no client thread needs
 * to walk server->clients: a capture thread may hold that list's lock while it waits for the
 * client thread to take a frame. Guarded by server->lock, which nothing else takes. */

/* Marks the key as pressed or released by this client. */
static void shadow_input_key_mark(rdpShadowClient* client, size_t index, BOOL down)
{
	WINPR_ASSERT(client);
	WINPR_ASSERT(index < KEY_INDEX_COUNT);
	rdpShadowServer* server = client->server;
	WINPR_ASSERT(server);

	const BYTE bit = (BYTE)(1u << (index % 8));

	EnterCriticalSection(&server->lock);
	if (down && !shadow_input_key_is_down(client, index))
	{
		client->keysDown[index / 8] |= bit;
		server->keysHeld[index]++;
	}
	else if (!down && shadow_input_key_is_down(client, index))
	{
		client->keysDown[index / 8] &= (BYTE)~bit;
		WINPR_ASSERT(server->keysHeld[index] > 0);
		server->keysHeld[index]--;
	}
	LeaveCriticalSection(&server->lock);
}

/* Marks the key as released by this client and returns whether another client sharing the
 * desktop still holds it, in one step under the lock. */
WINPR_ATTR_NODISCARD
static BOOL shadow_input_key_release(rdpShadowClient* client, size_t index)
{
	WINPR_ASSERT(client);
	rdpShadowServer* server = client->server;
	WINPR_ASSERT(server);

	EnterCriticalSection(&server->lock);
	shadow_input_key_mark(client, index, FALSE);
	const BOOL held = server->keysHeld[index] > 0;
	LeaveCriticalSection(&server->lock);
	return held;
}

BOOL shadow_input_release_keys(rdpShadowClient* client)
{
	WINPR_ASSERT(client);
	WINPR_ASSERT(client->server);
	rdpShadowSubsystem* subsystem = client->server->subsystem;
	WINPR_ASSERT(subsystem);

	BOOL rc = TRUE;
	for (size_t index = 0; index < KEY_INDEX_COUNT; index++)
	{
		if (!shadow_input_key_is_down(client, index))
			continue;
		/* another client sharing the desktop still holds it: it stays down for that one */
		if (shadow_input_key_release(client, index))
			continue;

		UINT16 flags = KBD_FLAGS_RELEASE;
		if (index & KEY_INDEX_EXTENDED)
			flags |= KBD_FLAGS_EXTENDED;
		if (index & KEY_INDEX_EXTENDED1)
			flags |= KBD_FLAGS_EXTENDED1;
		const UINT8 code = (UINT8)(index & 0xFF);

		WLog_DBG(TAG, "releasing key 0x%02" PRIx8 " flags=0x%04" PRIx16 " the client left down",
		         code, flags);
		/* keep releasing the other keys, but report the failure */
		if (!IFCALLRESULT(TRUE, subsystem->KeyboardEvent, subsystem, client, flags, code))
		{
			WLog_WARN(TAG, "releasing key 0x%02" PRIx8 " flags=0x%04" PRIx16 " failed", code,
			          flags);
			rc = FALSE;
		}
	}
	return rc;
}

#define BUTTON_COUNT 5
#define BUTTON_NONE BUTTON_COUNT

/* the button of a mouse event (0 left, 1 right, 2 middle), BUTTON_NONE for a move or a wheel */
WINPR_ATTR_NODISCARD
static size_t shadow_input_button_index(UINT16 flags)
{
	if (flags & (PTR_FLAGS_WHEEL | PTR_FLAGS_HWHEEL))
		return BUTTON_NONE;
	if (flags & PTR_FLAGS_BUTTON1)
		return 0;
	if (flags & PTR_FLAGS_BUTTON2)
		return 1;
	if (flags & PTR_FLAGS_BUTTON3)
		return 2;
	return BUTTON_NONE;
}

/* the button of an extended mouse event (3 and 4), BUTTON_NONE without one */
WINPR_ATTR_NODISCARD
static size_t shadow_input_xbutton_index(UINT16 flags)
{
	if (flags & PTR_XFLAGS_BUTTON1)
		return 3;
	if (flags & PTR_XFLAGS_BUTTON2)
		return 4;
	return BUTTON_NONE;
}

/* Marks the button as pressed or released by this client, as shadow_input_key_mark does keys. */
static void shadow_input_button_mark(rdpShadowClient* client, size_t index, BOOL down)
{
	WINPR_ASSERT(client);
	rdpShadowServer* server = client->server;
	WINPR_ASSERT(server);

	if (index >= BUTTON_COUNT)
		return;
	const BYTE bit = (BYTE)(1u << index);

	EnterCriticalSection(&server->lock);
	if (down && ((client->buttonsDown & bit) == 0))
	{
		client->buttonsDown |= bit;
		server->buttonsHeld[index]++;
	}
	else if (!down && ((client->buttonsDown & bit) != 0))
	{
		client->buttonsDown &= (BYTE)~bit;
		WINPR_ASSERT(server->buttonsHeld[index] > 0);
		server->buttonsHeld[index]--;
	}
	LeaveCriticalSection(&server->lock);
}

WINPR_ATTR_NODISCARD
static UINT16 clamp(UINT32 val)
{
	if (val > UINT16_MAX)
		return UINT16_MAX;
	return (UINT16)val;
}

BOOL shadow_input_release_buttons(rdpShadowClient* client)
{
	WINPR_ASSERT(client);
	rdpShadowServer* server = client->server;
	WINPR_ASSERT(server);
	rdpShadowSubsystem* subsystem = server->subsystem;
	WINPR_ASSERT(subsystem);

	static const UINT16 buttonFlags[BUTTON_COUNT] = { PTR_FLAGS_BUTTON1, PTR_FLAGS_BUTTON2,
		                                              PTR_FLAGS_BUTTON3, PTR_XFLAGS_BUTTON1,
		                                              PTR_XFLAGS_BUTTON2 };
	BOOL rc = TRUE;
	for (size_t index = 0; index < BUTTON_COUNT; index++)
	{
		const BYTE bit = (BYTE)(1u << index);

		EnterCriticalSection(&server->lock);
		const BOOL mine = (client->buttonsDown & bit) != 0;
		shadow_input_button_mark(client, index, FALSE);
		/* another client sharing the desktop still holds it: it stays down for that one */
		const BOOL held = server->buttonsHeld[index] > 0;
		LeaveCriticalSection(&server->lock);
		if (!mine || held)
			continue;

		/* a button-up at the client's last place: the flags without PTR_FLAGS_DOWN */
		const UINT16 flags = buttonFlags[index];
		WLog_DBG(TAG, "releasing mouse button %" PRIuz " the client left down", index);
		const BOOL released =
		    (index < 3) ? IFCALLRESULT(TRUE, subsystem->MouseEvent, subsystem, client, flags,
		                               clamp(client->pointerX), clamp(client->pointerY))
		                : IFCALLRESULT(TRUE, subsystem->ExtendedMouseEvent, subsystem, client,
		                               flags, clamp(client->pointerX), clamp(client->pointerY));
		if (!released)
		{
			WLog_WARN(TAG, "releasing mouse button %" PRIuz " failed", index);
			rc = FALSE;
		}
	}
	return rc;
}

WINPR_ATTR_NODISCARD
static BOOL shadow_input_synchronize_event(rdpInput* input, UINT32 flags)
{
	WINPR_ASSERT(input);
	rdpShadowClient* client = (rdpShadowClient*)input->context;
	WINPR_ASSERT(client);
	WINPR_ASSERT(client->server);
	rdpShadowSubsystem* subsystem = client->server->subsystem;
	WINPR_ASSERT(subsystem);

	WLog_DBG(TAG, "[%s] flags=0x%04" PRIx16, client->mayInteract ? "use" : "discard", flags);
	if (!client->mayInteract)
		return TRUE;

	/* the client starts its keyboard state over (it sends this when it gets the focus back):
	 * what it held before is up now */
	const BOOL released = shadow_input_release_keys(client);
	const BOOL synced = IFCALLRESULT(TRUE, subsystem->SynchronizeEvent, subsystem, client, flags);
	return released && synced;
}

WINPR_ATTR_NODISCARD
static BOOL shadow_input_keyboard_event(rdpInput* input, UINT16 flags, UINT8 code)
{
	WINPR_ASSERT(input);
	rdpShadowClient* client = (rdpShadowClient*)input->context;
	WINPR_ASSERT(client);
	WINPR_ASSERT(client->server);
	rdpShadowSubsystem* subsystem = client->server->subsystem;
	WINPR_ASSERT(subsystem);

	WLog_DBG(TAG, "[%s] flags=0x%04" PRIx16, client->mayInteract ? "use" : "discard", flags);
	if (!client->mayInteract)
		return TRUE;

	const BOOL rc = IFCALLRESULT(TRUE, subsystem->KeyboardEvent, subsystem, client, flags, code);
	if (rc)
		shadow_input_key_mark(client, shadow_input_key_index(flags, code),
		                      (flags & KBD_FLAGS_RELEASE) == 0);
	return rc;
}

WINPR_ATTR_NODISCARD
static BOOL shadow_input_unicode_keyboard_event(rdpInput* input, UINT16 flags, UINT16 code)
{
	WINPR_ASSERT(input);
	rdpShadowClient* client = (rdpShadowClient*)input->context;
	WINPR_ASSERT(client);
	WINPR_ASSERT(client->server);
	rdpShadowSubsystem* subsystem = client->server->subsystem;
	WINPR_ASSERT(subsystem);

	WLog_DBG(TAG, "[%s] flags=0x%04" PRIx16, client->mayInteract ? "use" : "discard", flags);
	if (!client->mayInteract)
		return TRUE;

	return IFCALLRESULT(TRUE, subsystem->UnicodeKeyboardEvent, subsystem, client, flags, code);
}

WINPR_ATTR_NODISCARD
static BOOL shadow_input_mouse_event(rdpInput* input, UINT16 flags, UINT16 x, UINT16 y)
{
	WINPR_ASSERT(input);
	rdpShadowClient* client = (rdpShadowClient*)input->context;
	WINPR_ASSERT(client);
	WINPR_ASSERT(client->server);
	rdpShadowSubsystem* subsystem = client->server->subsystem;
	WINPR_ASSERT(subsystem);

	if (client->server->shareSubRect)
	{
		x += client->server->subRect.left;
		y += client->server->subRect.top;
	}

	if ((flags & (PTR_FLAGS_WHEEL | PTR_FLAGS_HWHEEL | PTR_FLAGS_WHEEL_NEGATIVE)) == 0)
	{
		client->pointerX = x;
		client->pointerY = y;

		if ((client->pointerX == subsystem->pointerX) && (client->pointerY == subsystem->pointerY))
		{
			flags &= ~PTR_FLAGS_MOVE;

			if (!(flags & (PTR_FLAGS_BUTTON1 | PTR_FLAGS_BUTTON2 | PTR_FLAGS_BUTTON3)))
				return TRUE;
		}
	}

	WLog_DBG(TAG, "[%s] flags=0x%04" PRIx16 ", x=%" PRIu16 ", y=%" PRIu16,
	         client->mayInteract ? "use" : "discard", flags, x, y);
	if (!client->mayInteract)
		return TRUE;

	const BOOL rc = IFCALLRESULT(TRUE, subsystem->MouseEvent, subsystem, client, flags, x, y);
	if (rc)
		shadow_input_button_mark(client, shadow_input_button_index(flags),
		                         (flags & PTR_FLAGS_DOWN) != 0);
	return rc;
}

WINPR_ATTR_NODISCARD
static BOOL shadow_input_rel_mouse_event(rdpInput* input, UINT16 flags, INT16 xDelta, INT16 yDelta)
{
	WINPR_ASSERT(input);

	rdpShadowClient* client = (rdpShadowClient*)input->context;
	WINPR_ASSERT(client);
	WINPR_ASSERT(client->server);

	rdpShadowSubsystem* subsystem = client->server->subsystem;
	WINPR_ASSERT(subsystem);

	WLog_DBG(TAG, "[%s] flags=0x%04" PRIx16 ", x=%" PRId16 ", y=%" PRId16,
	         client->mayInteract ? "use" : "discard", flags, xDelta, yDelta);
	const uint16_t mask = PTR_FLAGS_MOVE | PTR_FLAGS_DOWN | PTR_FLAGS_BUTTON1 | PTR_FLAGS_BUTTON2 |
	                      PTR_FLAGS_BUTTON3 | PTR_XFLAGS_BUTTON1 | PTR_XFLAGS_BUTTON2;
	if ((flags & mask) != 0)
	{
		WLog_WARN(TAG, "Unknown flags 0x%04x", WINPR_CXX_COMPAT_CAST(unsigned, flags & ~mask));
	}
	if (!client->mayInteract)
		return TRUE;

	const BOOL rc =
	    IFCALLRESULT(TRUE, subsystem->RelMouseEvent, subsystem, client, flags, xDelta, yDelta);
	if (rc)
	{
		/* a relative event has both kinds of buttons, and one bit for down */
		const BOOL down = (flags & PTR_FLAGS_DOWN) != 0;
		shadow_input_button_mark(client, shadow_input_button_index(flags), down);
		shadow_input_button_mark(client, shadow_input_xbutton_index(flags), down);
	}
	return rc;
}

WINPR_ATTR_NODISCARD
static BOOL shadow_input_extended_mouse_event(rdpInput* input, UINT16 flags, UINT16 x, UINT16 y)
{
	WINPR_ASSERT(input);
	rdpShadowClient* client = (rdpShadowClient*)input->context;
	WINPR_ASSERT(client);
	WINPR_ASSERT(client->server);
	rdpShadowSubsystem* subsystem = client->server->subsystem;
	WINPR_ASSERT(subsystem);

	if (client->server->shareSubRect)
	{
		x += client->server->subRect.left;
		y += client->server->subRect.top;
	}

	client->pointerX = x;
	client->pointerY = y;

	WLog_DBG(TAG, "[%s] flags=0x%04" PRIx16 ", x=%" PRIu16 ", y=%" PRIu16,
	         client->mayInteract ? "use" : "discard", flags, x, y);
	if (!client->mayInteract)
		return TRUE;

	const BOOL rc =
	    IFCALLRESULT(TRUE, subsystem->ExtendedMouseEvent, subsystem, client, flags, x, y);
	if (rc)
		shadow_input_button_mark(client, shadow_input_xbutton_index(flags),
		                         (flags & PTR_XFLAGS_DOWN) != 0);
	return rc;
}

void shadow_input_register_callbacks(rdpInput* input)
{
	WINPR_ASSERT(input);
	input->SynchronizeEvent = shadow_input_synchronize_event;
	input->KeyboardEvent = shadow_input_keyboard_event;
	input->UnicodeKeyboardEvent = shadow_input_unicode_keyboard_event;
	input->MouseEvent = shadow_input_mouse_event;
	input->ExtendedMouseEvent = shadow_input_extended_mouse_event;
	input->RelMouseEvent = shadow_input_rel_mouse_event;
}
