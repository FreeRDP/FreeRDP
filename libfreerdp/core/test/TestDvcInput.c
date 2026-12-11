/**
 * FreeRDP: A Remote Desktop Protocol Implementation
 * Keyboard and mouse input on the Core Input channel ([MS-RDPECI]) instead of the main channel
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 */

#include <winpr/crt.h>

#include <freerdp/client.h>
#include <freerdp/error.h>
#include <freerdp/input.h>

#include "../rdp.h"
#include "../input.h"

typedef struct
{
	size_t sends;
	BYTE events[64];
	size_t length;
	size_t count;
	size_t frees;
	BOOL tooLong;
	BOOL failSends;
} TEST_STATE;

static TEST_STATE g_state;

static BOOL test_send(void* custom, const BYTE* events, size_t length, size_t count)
{
	TEST_STATE* state = custom;
	WINPR_ASSERT(state);
	state->sends++;
	if (length > sizeof(state->events))
	{
		state->tooLong = TRUE;
		return FALSE;
	}
	state->length = length;
	memcpy(state->events, events, length);
	state->count = count;
	return !state->failSends;
}

static void test_free(void* custom)
{
	TEST_STATE* state = custom;
	WINPR_ASSERT(state);
	state->frees++;
}

/* The fast-path events go to the channel, byte for byte, until it is removed. */
static BOOL test_input(rdpContext* context)
{
	if (!freerdp_settings_set_bool(context->settings, FreeRDP_FastPathInput, TRUE) ||
	    !input_register_client_callbacks(context->input))
		return FALSE;
	context->rdp->state = CONNECTION_STATE_ACTIVE;

	if (freerdp_input_has_channel(context) ||
	    !freerdp_input_set_channel(context, test_send, test_free, &g_state) ||
	    !freerdp_input_has_channel(context))
		return FALSE;

	if (!freerdp_input_send_keyboard_event(context->input, KBD_FLAGS_RELEASE, 0x1D))
	{
		(void)fprintf(stderr, "keyboard event not sent\n");
		return FALSE;
	}
	/* [MS-RDPECI] 2.2.2.3: RELEASE, scancode event, key 0x1D */
	const BYTE key[] = { 0x01, 0x1D };
	if ((g_state.sends != 1) || (g_state.count != 1) || (g_state.length != sizeof(key)) ||
	    (memcmp(g_state.events, key, sizeof(key)) != 0))
	{
		(void)fprintf(stderr, "keyboard event: %" PRIuz " sends, %" PRIuz " bytes\n", g_state.sends,
		              g_state.length);
		return FALSE;
	}

	if (!freerdp_input_send_mouse_event(context->input, PTR_FLAGS_MOVE, 0x1234, 0x0567))
		return FALSE;
	const BYTE mouse[] = { 0x20, 0x00, 0x08, 0x34, 0x12, 0x67, 0x05 };
	if ((g_state.sends != 2) || (g_state.length != sizeof(mouse)) ||
	    (memcmp(g_state.events, mouse, sizeof(mouse)) != 0))
	{
		(void)fprintf(stderr, "mouse event not passed as is\n");
		return FALSE;
	}

	if (g_state.tooLong)
		return FALSE;
	if (!freerdp_input_set_channel(context, nullptr, nullptr, nullptr) || (g_state.frees != 1) ||
	    freerdp_input_has_channel(context))
		return FALSE;
	return TRUE;
}

/* Events the channel does not take, for one while it closes, go on the main channel. The test
 * has no connection, so the write there fails: the error it leaves shows it was tried. */
static BOOL test_input_refused(rdpContext* context)
{
	g_state.failSends = TRUE;
	const size_t sends = g_state.sends;
	freerdp_set_last_error(context, FREERDP_ERROR_SUCCESS);
	if (!freerdp_input_set_channel(context, test_send, test_free, &g_state))
		return FALSE;
	(void)freerdp_input_send_keyboard_event(context->input, 0, 0x1E);
	g_state.failSends = FALSE;
	if ((g_state.sends != sends + 1) ||
	    (freerdp_get_last_error(context) != FREERDP_ERROR_CONNECT_TRANSPORT_FAILED))
	{
		(void)fprintf(stderr, "input the channel refused did not go on the main channel\n");
		return FALSE;
	}
	return freerdp_input_set_channel(context, nullptr, nullptr, nullptr) && (g_state.frees == 2);
}

int TestDvcInput(WINPR_ATTR_UNUSED int argc, WINPR_ATTR_UNUSED char* argv[])
{
	int rc = -1;

	RDP_CLIENT_ENTRY_POINTS entry = WINPR_C_ARRAY_INIT;
	entry.Version = RDP_CLIENT_INTERFACE_VERSION;
	entry.Size = sizeof(RDP_CLIENT_ENTRY_POINTS_V1);
	entry.ContextSize = sizeof(rdpClientContext);

	rdpContext* context = freerdp_client_context_new(&entry);
	if (!context || !context->rdp || !context->input)
		goto out;

	if (!test_input(context))
		goto out;
	if (!test_input_refused(context))
		goto out;
	rc = 0;

out:
	if (context && context->rdp)
		context->rdp->state = CONNECTION_STATE_INITIAL;
	freerdp_client_context_free(context);
	if (rc != 0)
		(void)fprintf(stderr, "TestDvcInput failed\n");
	return rc;
}
