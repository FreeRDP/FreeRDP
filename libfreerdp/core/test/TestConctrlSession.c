/**
 * FreeRDP: A Remote Desktop Protocol Implementation
 * conctrl on a dynamic channel, and a session that runs on UDP alone (core/conctrl.c)
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 */

#include <winpr/crt.h>
#include <winpr/thread.h>

#include <freerdp/client.h>
#include <freerdp/error.h>
#include <freerdp/svc.h>
#include <freerdp/input.h>
#include <freerdp/update.h>

#include "../rdp.h"
#include "../input.h"
#include "../transport.h"
#include "../conctrl.h"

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

/* conctrl messages from the dynamic channel's thread are handled on the connection's thread;
 * one that cannot be read is skipped, the next still counts. */
static DWORD WINAPI test_conctrl_thread(LPVOID arg)
{
	rdpConctrl* conctrl = arg;
	/* Set Error Info, 0x1C, in two chunks */
	const BYTE pdu[] = { 0x0b, 0x00, 0x00, 0x00, 0x1c, 0x00, 0x00, 0x00 };
	/* Set Error Info without its value */
	const BYTE shortPdu[] = { 0x0b, 0x00, 0x00, 0x00 };
	const BOOL ok =
	    conctrl_recv_bridged(conctrl, shortPdu, sizeof(shortPdu),
	                         CHANNEL_FLAG_FIRST | CHANNEL_FLAG_LAST, sizeof(shortPdu)) &&
	    conctrl_recv_bridged(conctrl, nullptr, 0, CHANNEL_FLAG_FIRST | CHANNEL_FLAG_LAST, 0) &&
	    conctrl_recv_bridged(conctrl, pdu, 5, CHANNEL_FLAG_FIRST, sizeof(pdu)) &&
	    conctrl_recv_bridged(conctrl, &pdu[5], 3, CHANNEL_FLAG_LAST, sizeof(pdu));
	ExitThread(ok ? 0 : 1);
	return 0;
}

static BOOL test_conctrl(rdpContext* context)
{
	rdpRdp* rdp = context->rdp;
	HANDLE thread = CreateThread(nullptr, 0, test_conctrl_thread, rdp->conctrl, 0, nullptr);
	if (!thread)
		return FALSE;
	DWORD exitCode = 1;
	(void)WaitForSingleObject(thread, INFINITE);
	(void)GetExitCodeThread(thread, &exitCode);
	(void)CloseHandle(thread);
	if ((exitCode != 0) || (rdp->errorInfo != 0))
	{
		(void)fprintf(stderr, "conctrl data handled on the channel's thread\n");
		return FALSE;
	}
	rdp_run_deferred(rdp);
	if (rdp->errorInfo != 0x1C)
	{
		(void)fprintf(stderr, "conctrl error info 0x%08" PRIx32 "\n", rdp->errorInfo);
		return FALSE;
	}
	rdp->errorInfo = 0;
	return TRUE;
}

/* conctrl 0x07 (Disconnect Provider Ultimatum) after Set Error Info 0x1C: the connection ends at
 * once and keeps the idle reason. */
static BOOL test_disconnect_ultimatum(rdpContext* context)
{
	rdpRdp* rdp = context->rdp;
	const BYTE errorInfo[] = { 0x0b, 0x00, 0x00, 0x00, 0x1c, 0x00, 0x00, 0x00 };
	const BYTE ultimatum[] = { 0x07, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00 };
	if (freerdp_shall_disconnect_context(context) ||
	    !conctrl_recv_bridged(rdp->conctrl, errorInfo, sizeof(errorInfo),
	                          CHANNEL_FLAG_FIRST | CHANNEL_FLAG_LAST, sizeof(errorInfo)) ||
	    !conctrl_recv_bridged(rdp->conctrl, ultimatum, sizeof(ultimatum),
	                          CHANNEL_FLAG_FIRST | CHANNEL_FLAG_LAST, sizeof(ultimatum)))
		return FALSE;
	rdp_run_deferred(rdp);
	if (!freerdp_shall_disconnect_context(context) || (rdp->errorInfo != 0x1C) ||
	    (context->disconnectUltimatum != Disconnect_Ultimatum_provider_initiated))
	{
		(void)fprintf(stderr,
		              "Disconnect Provider Ultimatum on conctrl: ended %d, 0x%08" PRIx32
		              ", reason %d\n",
		              freerdp_shall_disconnect_context(context), rdp->errorInfo,
		              context->disconnectUltimatum);
		return FALSE;
	}
	return TRUE;
}

/* A released connection drops writes, and the session counts as active. */
static BOOL test_release(rdpContext* context)
{
	rdpTransport* transport = context->rdp->transport;
	if (transport_is_released(transport))
		return FALSE;
	transport_release(transport);
	if (!transport_is_released(transport) || !rdp_is_active_state(context->rdp))
		return FALSE;

	wStream* s = Stream_New(nullptr, 16);
	if (!s)
		return FALSE;
	Stream_Write_UINT32(s, 0x12345678);
	const int rc = transport_write(transport, s);
	Stream_Free(s, TRUE);
	if (rc < 0)
		return FALSE;

	/* input the channel did not take goes on the main channel, here the released one */
	g_state.failSends = TRUE;
	const size_t sends = g_state.sends;
	if (!freerdp_input_set_channel(context, test_send, test_free, &g_state) ||
	    !freerdp_input_send_keyboard_event(context->input, 0, 0x1E) || (g_state.sends != sends + 1))
	{
		(void)fprintf(stderr, "input the channel refused was lost\n");
		return FALSE;
	}
	g_state.failSends = FALSE;

	/* without the Core Input channel nothing would carry the input: the connection ends */
	if (!freerdp_input_set_channel(context, nullptr, nullptr, nullptr))
		return FALSE;
	freerdp_set_last_error(context, FREERDP_ERROR_SUCCESS);
	if ((rdp_check_fds(context->rdp) >= 0) ||
	    (freerdp_get_last_error(context) != FREERDP_ERROR_CONNECT_TRANSPORT_FAILED))
	{
		(void)fprintf(stderr, "a UDP-only session went on without Core Input\n");
		return FALSE;
	}
	return TRUE;
}

/* fast-path input on an active connection, as after the connection sequence */
static BOOL test_setup(rdpContext* context)
{
	if (!freerdp_settings_set_bool(context->settings, FreeRDP_FastPathInput, TRUE) ||
	    !input_register_client_callbacks(context->input))
		return FALSE;
	context->rdp->state = CONNECTION_STATE_ACTIVE;
	return TRUE;
}

int TestConctrlSession(WINPR_ATTR_UNUSED int argc, WINPR_ATTR_UNUSED char* argv[])
{
	int rc = -1;

	RDP_CLIENT_ENTRY_POINTS entry = WINPR_C_ARRAY_INIT;
	entry.Version = RDP_CLIENT_INTERFACE_VERSION;
	entry.Size = sizeof(RDP_CLIENT_ENTRY_POINTS_V1);
	entry.ContextSize = sizeof(rdpClientContext);

	rdpContext* context = freerdp_client_context_new(&entry);
	if (!context || !context->rdp || !context->update || !context->input)
		goto out;

	if (!test_setup(context))
		goto out;
	if (!test_conctrl(context))
		goto out;
	if (!test_release(context))
		goto out;
	if (!test_disconnect_ultimatum(context))
		goto out;
	rc = 0;

out:
	if (context && context->rdp)
		context->rdp->state = CONNECTION_STATE_INITIAL;
	freerdp_client_context_free(context);
	if (rc != 0)
		(void)fprintf(stderr, "TestConctrlSession failed\n");
	return rc;
}
