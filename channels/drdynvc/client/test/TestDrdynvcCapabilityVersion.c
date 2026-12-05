/**
 * FreeRDP: A Remote Desktop Protocol Implementation
 * Dynamic Virtual Channel
 *
 * Regression test: a Capabilities Response must name a version this client
 * supports, never echo a newer server version.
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
#include <winpr/stream.h>
#include <winpr/wlog.h>
#include <winpr/wtsapi.h>

#include <freerdp/addin.h>
#include <freerdp/client.h>
#include <freerdp/client/channels.h>
#include <freerdp/channels/drdynvc.h>
#include <freerdp/dvc.h>
#include <freerdp/svc.h>

#define TEST_OPEN_HANDLE 1

typedef struct
{
	PCHANNEL_INIT_EVENT_EX_FN initEvent;
	PCHANNEL_OPEN_EVENT_EX_FN openEvent;
	LPVOID userParam;
	UINT16 capsVersion;
	BOOL haveCapsResponse;
} test_vc;

static test_vc g_vc = WINPR_C_ARRAY_INIT;
static int g_initHandle = 0;

static UINT VCAPITYPE test_init_ex(LPVOID lpUserParam, WINPR_ATTR_UNUSED LPVOID clientContext,
                                   WINPR_ATTR_UNUSED LPVOID pInitHandle,
                                   WINPR_ATTR_UNUSED PCHANNEL_DEF pChannel,
                                   WINPR_ATTR_UNUSED INT channelCount,
                                   WINPR_ATTR_UNUSED ULONG versionRequested,
                                   PCHANNEL_INIT_EVENT_EX_FN pChannelInitEventProcEx)
{
	g_vc.userParam = lpUserParam;
	g_vc.initEvent = pChannelInitEventProcEx;
	return CHANNEL_RC_OK;
}

static UINT VCAPITYPE test_open_ex(WINPR_ATTR_UNUSED LPVOID pInitHandle, LPDWORD pOpenHandle,
                                   WINPR_ATTR_UNUSED PCHAR pChannelName,
                                   PCHANNEL_OPEN_EVENT_EX_FN pChannelOpenEventProcEx)
{
	*pOpenHandle = TEST_OPEN_HANDLE;
	g_vc.openEvent = pChannelOpenEventProcEx;
	return CHANNEL_RC_OK;
}

static UINT VCAPITYPE test_close_ex(WINPR_ATTR_UNUSED LPVOID pInitHandle,
                                    WINPR_ATTR_UNUSED DWORD openHandle)
{
	return CHANNEL_RC_OK;
}

static UINT VCAPITYPE test_write_ex(WINPR_ATTR_UNUSED LPVOID pInitHandle, DWORD openHandle,
                                    LPVOID pData, ULONG dataLength, LPVOID pUserData)
{
	const BYTE* data = pData;
	if (data && (dataLength == 4) && ((data[0] >> 4) == CAPABILITY_REQUEST_PDU))
	{
		wStream sbuffer = WINPR_C_ARRAY_INIT;
		Stream_StaticConstInit(&sbuffer, data, dataLength);
		Stream_Seek(&sbuffer, 2); /* cmd and pad */
		g_vc.capsVersion = Stream_Get_UINT16(&sbuffer);
		g_vc.haveCapsResponse = TRUE;
	}

	/* the channel releases the written stream on CHANNEL_EVENT_WRITE_COMPLETE */
	if (g_vc.openEvent)
		g_vc.openEvent(g_vc.userParam, openHandle, CHANNEL_EVENT_WRITE_COMPLETE, pUserData, 0, 0,
		               0);
	else
		Stream_Release((wStream*)pUserData);
	return CHANNEL_RC_OK;
}

/* Sends one Capabilities Request in a fresh client instance and returns the
 * response version, or UINT16_MAX if no response was written. */
static UINT16 capability_response_for(UINT16 serverVersion)
{
	RDP_CLIENT_ENTRY_POINTS entry = WINPR_C_ARRAY_INIT;
	entry.Version = RDP_CLIENT_INTERFACE_VERSION;
	entry.Size = sizeof(RDP_CLIENT_ENTRY_POINTS_V1);
	entry.ContextSize = sizeof(rdpClientContext);

	rdpContext* context = freerdp_client_context_new(&entry);
	if (!context)
		return UINT16_MAX;

	if (!freerdp_settings_set_bool(context->settings, FreeRDP_SynchronousDynamicChannels, TRUE))
		goto fail;

	PVIRTUALCHANNELENTRYEX entryEx =
	    WINPR_FUNC_PTR_CAST(freerdp_channels_load_static_addin_entry(
	                            DRDYNVC_SVC_CHANNEL_NAME, nullptr, nullptr,
	                            FREERDP_ADDIN_CHANNEL_STATIC | FREERDP_ADDIN_CHANNEL_ENTRYEX),
	                        PVIRTUALCHANNELENTRYEX);
	if (!entryEx)
		goto fail;

	CHANNEL_ENTRY_POINTS_FREERDP_EX entryPoints = WINPR_C_ARRAY_INIT;
	entryPoints.cbSize = sizeof(entryPoints);
	entryPoints.protocolVersion = VIRTUAL_CHANNEL_VERSION_WIN2000;
	entryPoints.pVirtualChannelInitEx = test_init_ex;
	entryPoints.pVirtualChannelOpenEx = test_open_ex;
	entryPoints.pVirtualChannelCloseEx = test_close_ex;
	entryPoints.pVirtualChannelWriteEx = test_write_ex;
	entryPoints.MagicNumber = FREERDP_CHANNEL_MAGIC_NUMBER;
	entryPoints.context = context;

	const test_vc empty = WINPR_C_ARRAY_INIT;
	g_vc = empty;
	if (!entryEx((PCHANNEL_ENTRY_POINTS_EX)&entryPoints, &g_initHandle) || !g_vc.initEvent)
		goto fail;

	g_vc.initEvent(g_vc.userParam, &g_initHandle, CHANNEL_EVENT_INITIALIZED, nullptr, 0);
	g_vc.initEvent(g_vc.userParam, &g_initHandle, CHANNEL_EVENT_CONNECTED, nullptr, 0);

	BYTE pdu[12] = WINPR_C_ARRAY_INIT;
	wStream sbuffer = WINPR_C_ARRAY_INIT;
	Stream_StaticInit(&sbuffer, pdu, sizeof(pdu));
	Stream_Write_UINT8(&sbuffer, (BYTE)(CAPABILITY_REQUEST_PDU << 4));
	Stream_Write_UINT8(&sbuffer, 0); /* pad */
	Stream_Write_UINT16(&sbuffer, serverVersion);
	const UINT32 length = (serverVersion >= 2) ? (UINT32)sizeof(pdu) : 4;
	g_vc.openEvent(g_vc.userParam, TEST_OPEN_HANDLE, CHANNEL_EVENT_DATA_RECEIVED, pdu, length,
	               length, CHANNEL_FLAG_FIRST | CHANNEL_FLAG_LAST);

	g_vc.initEvent(g_vc.userParam, &g_initHandle, CHANNEL_EVENT_DISCONNECTED, nullptr, 0);
	/* frees the plugin */
	g_vc.initEvent(g_vc.userParam, &g_initHandle, CHANNEL_EVENT_TERMINATED, nullptr, 0);

fail:
	freerdp_client_context_free(context);
	return g_vc.haveCapsResponse ? g_vc.capsVersion : UINT16_MAX;
}

int TestDrdynvcCapabilityVersion(int argc, char* argv[])
{
	WINPR_UNUSED(argc);
	WINPR_UNUSED(argv);

	const struct
	{
		UINT16 server;
		UINT16 response;
	} cases[] = { { 1, 1 }, { 2, 2 }, { 3, 3 }, { 99, 3 } };

	for (size_t x = 0; x < ARRAYSIZE(cases); x++)
	{
		const UINT16 response = capability_response_for(cases[x].server);
		if (response != cases[x].response)
		{
			(void)fprintf(
			    stderr, "server version %" PRIu16 ": response %" PRIu16 ", expected %" PRIu16 "\n",
			    cases[x].server, response, cases[x].response);
			return -1;
		}
	}

	if (capability_response_for(0) != UINT16_MAX)
	{
		(void)fprintf(stderr, "server version 0 received a response\n");
		return -1;
	}

	return 0;
}
