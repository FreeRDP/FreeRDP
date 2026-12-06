/**
 * FreeRDP: A Remote Desktop Protocol Implementation
 * GCC client monitor data unit test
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

#include <winpr/crt.h>
#include <winpr/stream.h>

#include <freerdp/freerdp.h>
#include <freerdp/settings.h>

#include "../gcc.h"
#include "../mcs.h"
#include "../nego.h"

static void free_mcs(rdpMcs* mcs)
{
	if (!mcs)
		return;

	rdpContext* context = mcs->context;
	mcs_free(mcs);
	if (context)
	{
		freerdp_settings_free(context->settings);
		free(context);
	}
}

static rdpMcs* new_mcs(BOOL serverMode)
{
	rdpSettings* settings = freerdp_settings_new(serverMode ? FREERDP_SETTINGS_SERVER_MODE : 0);
	rdpContext* context = calloc(1, sizeof(rdpContext));
	if (!settings || !context)
		goto fail;

	context->settings = settings;
	rdpMcs* mcs = mcs_new(context);
	if (!mcs)
		goto fail;
	return mcs;

fail:
	freerdp_settings_free(settings);
	free(context);
	return nullptr;
}

static BOOL set_client_monitors(rdpSettings* settings, UINT32 count)
{
	if (!freerdp_settings_set_bool(settings, FreeRDP_UseMultimon, TRUE) ||
	    !freerdp_settings_set_bool(settings, FreeRDP_HasMonitorAttributes, TRUE) ||
	    !freerdp_settings_set_uint32(settings, FreeRDP_NegotiationFlags,
	                                 EXTENDED_CLIENT_DATA_SUPPORTED) ||
	    !freerdp_settings_set_uint32(settings, FreeRDP_MonitorCount, count))
		return FALSE;

	for (UINT32 i = 0; i < count; i++)
	{
		rdpMonitor monitor = WINPR_C_ARRAY_INIT;
		monitor.x = WINPR_ASSERTING_INT_CAST(INT32, i * 1920);
		monitor.width = 1920;
		monitor.height = 1080;
		monitor.is_primary = (i == 0);
		monitor.attributes.desktopScaleFactor = 150;
		monitor.attributes.deviceScaleFactor = 140;
		if (!freerdp_settings_set_pointer_array(settings, FreeRDP_MonitorDefArray, i, &monitor))
			return FALSE;
	}
	return TRUE;
}

/* The server must accept the client data blocks the client writes for its monitors. */
static BOOL test_monitor_count(UINT32 count)
{
	BOOL rc = FALSE;
	wStream* userData = Stream_New(nullptr, 1024);
	wStream* request = Stream_New(nullptr, 1024);
	rdpMcs* client = new_mcs(FALSE);
	rdpMcs* server = new_mcs(TRUE);

	if (!userData || !request || !client || !server)
		goto fail;

	if (!set_client_monitors(client->context->settings, count))
		goto fail;

	if (!gcc_write_client_data_blocks(userData, client) ||
	    !gcc_write_conference_create_request(request, userData))
	{
		(void)fprintf(stderr, "%" PRIu32 " monitors: failed to write the client data\n", count);
		goto fail;
	}

	Stream_SealLength(request);
	Stream_SetPosition(request, 0);
	if (!gcc_read_conference_create_request(request, server))
	{
		(void)fprintf(stderr, "%" PRIu32 " monitors: server rejected the client data\n", count);
		goto fail;
	}

	const rdpSettings* settings = server->context->settings;
	const UINT32 expected = (count > 1) ? count : 0;
	if (freerdp_settings_get_uint32(settings, FreeRDP_MonitorCount) != expected)
	{
		(void)fprintf(stderr,
		              "%" PRIu32 " monitors: server got %" PRIu32 ", expected %" PRIu32 "\n", count,
		              freerdp_settings_get_uint32(settings, FreeRDP_MonitorCount), expected);
		goto fail;
	}

	if (freerdp_settings_get_bool(settings, FreeRDP_HasMonitorAttributes) != (count > 1))
	{
		(void)fprintf(stderr, "%" PRIu32 " monitors: unexpected monitor attributes\n", count);
		goto fail;
	}

	rc = TRUE;
fail:
	free_mcs(server);
	free_mcs(client);
	Stream_Free(request, TRUE);
	Stream_Free(userData, TRUE);
	return rc;
}

int TestGccMonitor(WINPR_ATTR_UNUSED int argc, WINPR_ATTR_UNUSED char* argv[])
{
	for (UINT32 count = 1; count <= 3; count++)
	{
		if (!test_monitor_count(count))
			return -1;
	}
	return 0;
}
