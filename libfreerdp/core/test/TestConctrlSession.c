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

#include <freerdp/client.h>
#include <freerdp/input.h>
#include <freerdp/update.h>

#include "../rdp.h"
#include "../input.h"
#include "../transport.h"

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
	return rc >= 0;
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
	if (!test_release(context))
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
