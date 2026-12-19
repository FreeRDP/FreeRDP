/**
 * FreeRDP: A Remote Desktop Protocol Implementation
 * The decoders a client connection opens for itself
 *
 * Copyright 2026 Cong Zhang <congzhangzh@gmail.com>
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

#include <stdio.h>

#include <winpr/crt.h>

#include <freerdp/client.h>
#include <freerdp/codecs.h>
#include <freerdp/freerdp.h>
#include <freerdp/settings.h>

#include "../rdp.h"
#include "../connection.h"

/* A connection prepares only the codecs of legacy GDI, even with H.264 and progressive on: the
 * graphics pipeline has its own, and an idle H.264 decoder holds a GPU device. Without a server
 * name the connection ends right after it prepared its codecs. */
int TestClientCodecs(WINPR_ATTR_UNUSED int argc, WINPR_ATTR_UNUSED char* argv[])
{
	int rc = -1;
	RDP_CLIENT_ENTRY_POINTS ep = WINPR_C_ARRAY_INIT;
	ep.Size = sizeof(RDP_CLIENT_ENTRY_POINTS);
	ep.Version = RDP_CLIENT_INTERFACE_VERSION;
	ep.ContextSize = sizeof(rdpClientContext);
	rdpContext* context = freerdp_client_context_new(&ep);
	if (!context)
		return -1;

	rdpSettings* settings = context->settings;
	if (!freerdp_settings_set_bool(settings, FreeRDP_GfxH264, TRUE) ||
	    !freerdp_settings_set_bool(settings, FreeRDP_GfxAVC444, TRUE) ||
	    !freerdp_settings_set_bool(settings, FreeRDP_GfxProgressive, TRUE) ||
	    !freerdp_settings_set_string(settings, FreeRDP_ServerHostname, nullptr))
		goto fail;

	if (rdp_client_connect(context->rdp))
	{
		(void)fprintf(stderr, "connected without a server name\n");
		goto fail;
	}
	if (!context->codecs || !context->codecs->planar || !context->codecs->interleaved)
	{
		(void)fprintf(stderr, "the connection prepared no codecs\n");
		goto fail;
	}
	if (context->codecs->h264)
	{
		(void)fprintf(stderr, "the connection opened an H.264 decoder of its own\n");
		goto fail;
	}
	if (context->codecs->progressive || context->codecs->clear)
	{
		(void)fprintf(stderr, "the connection prepared a codec of the graphics pipeline\n");
		goto fail;
	}
	rc = 0;
fail:
	freerdp_client_context_free(context);
	return rc;
}
