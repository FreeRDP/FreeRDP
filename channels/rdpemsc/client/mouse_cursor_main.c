/**
 * FreeRDP: A Remote Desktop Protocol Implementation
 * Mouse Cursor Virtual Channel Extension [MS-RDPEMSC], client side
 *
 * Copyright 2026 FreeRDP contributors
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

/*
 * The server sends the pointer's shape and position on the dynamic channel
 * "Microsoft::Windows::RDS::MouseCursor" instead of the main channel, so that they follow the
 * dynamic channels onto a multitransport tunnel. The client advertises version 1 as soon as the
 * channel opens (3.3.3); after the server's confirm the updates come here. Their update types
 * and bodies are the fast-path pointer updates' ([MS-RDPEMSC] 2.2.2.5, 2.2.2.6, 2.2.3.3), so the
 * core reads them with the same code and calls the same pointer callbacks
 * (freerdp_pointer_update_from_channel).
 */

#include <freerdp/config.h>

#include <winpr/crt.h>
#include <winpr/assert.h>
#include <winpr/stream.h>

#include <freerdp/freerdp.h>
#include <freerdp/pointer.h>
#include <freerdp/channels/log.h>
#include <freerdp/channels/rdpemsc.h>
#include <freerdp/client/channels.h>

#define TAG CHANNELS_TAG("rdpemsc.client")

/* [MS-RDPEMSC] 2.2.2.2: "CAPS" */
#define RDPEMSC_CAPSET_SIGNATURE 0x53504143
/* [MS-RDPEMSC] 2.2.2.3.1: the size of RDP_MOUSE_CURSOR_CAPSET_VERSION1 */
#define RDPEMSC_CAPSET_VERSION1_SIZE 12

typedef struct
{
	GENERIC_DYNVC_PLUGIN base;
	rdpContext* rdpcontext;
	/* The channel that carries the pointer. One that closes gives the pointer back only if it is
	 * still that one: the server may open the next before the old one's close comes. Only
	 * drdynvc's thread uses it. */
	void* active;
} RDPEMSC_PLUGIN;

typedef struct
{
	GENERIC_CHANNEL_CALLBACK base;
	BOOL confirmed;
	UINT32 updates;
} RDPEMSC_CHANNEL_CALLBACK;

static UINT rdpemsc_send_caps_advertise(GENERIC_CHANNEL_CALLBACK* callback)
{
	WINPR_ASSERT(callback);
	WINPR_ASSERT(callback->channel);
	WINPR_ASSERT(callback->channel->Write);

	/* [MS-RDPEMSC] 2.2.3.1, 4.1.1 */
	BYTE pdu[RDPEMSC_HEADER_SIZE + RDPEMSC_CAPSET_VERSION1_SIZE] = WINPR_C_ARRAY_INIT;
	wStream sbuffer = WINPR_C_ARRAY_INIT;
	wStream* s = Stream_StaticInit(&sbuffer, pdu, sizeof(pdu));
	Stream_Write_UINT8(s, PDUTYPE_CS_CAPS_ADVERTISE);
	Stream_Write_UINT8(s, 0);  /* updateType, unused */
	Stream_Write_UINT16(s, 0); /* reserved */
	Stream_Write_UINT32(s, RDPEMSC_CAPSET_SIGNATURE);
	Stream_Write_UINT32(s, RDP_MOUSE_CURSOR_CAPVERSION_1);
	Stream_Write_UINT32(s, RDPEMSC_CAPSET_VERSION1_SIZE);

	WLog_DBG(TAG, "sending the Caps Advertise, version 1");
	return callback->channel->Write(callback->channel, sizeof(pdu), pdu, nullptr);
}

static UINT rdpemsc_on_open(IWTSVirtualChannelCallback* pChannelCallback)
{
	GENERIC_CHANNEL_CALLBACK* callback = (GENERIC_CHANNEL_CALLBACK*)pChannelCallback;
	WINPR_ASSERT(callback);

	/* [MS-RDPEMSC] 3.3.3: sent once the channel is open */
	return rdpemsc_send_caps_advertise(callback);
}

/* [MS-RDPEMSC] 3.3.5.2 */
static UINT rdpemsc_recv_caps_confirm(RDPEMSC_CHANNEL_CALLBACK* callback, wStream* s)
{
	WINPR_ASSERT(callback);
	RDPEMSC_PLUGIN* plugin = (RDPEMSC_PLUGIN*)callback->base.plugin;
	WINPR_ASSERT(plugin);

	if (!Stream_CheckAndLogRequiredLength(TAG, s, 12))
		return ERROR_INVALID_DATA;
	const UINT32 signature = Stream_Get_UINT32(s);
	const UINT32 version = Stream_Get_UINT32(s);
	const UINT32 size = Stream_Get_UINT32(s);

	if ((signature != RDPEMSC_CAPSET_SIGNATURE) || (version != RDP_MOUSE_CURSOR_CAPVERSION_1))
	{
		WLog_WARN(TAG,
		          "caps confirm with signature 0x%08" PRIx32 ", version %" PRIu32 ", size %" PRIu32
		          ": the pointer stays on the main channel",
		          signature, version, size);
		return CHANNEL_RC_OK;
	}

	callback->confirmed = TRUE;
	plugin->active = callback;
	freerdp_pointer_set_channel(plugin->rdpcontext, TRUE);
	WLog_INFO(TAG, "Mouse Cursor version 1: pointer updates come on this channel");
	return CHANNEL_RC_OK;
}

static UINT rdpemsc_recv_pointer_update(RDPEMSC_CHANNEL_CALLBACK* callback, BYTE updateType,
                                        wStream* s)
{
	WINPR_ASSERT(callback);
	RDPEMSC_PLUGIN* plugin = (RDPEMSC_PLUGIN*)callback->base.plugin;
	WINPR_ASSERT(plugin);

	if ((callback->updates++ % 1000) == 0)
		WLog_DBG(TAG, "pointer update %" PRIu32 ", type 0x%02" PRIx8, callback->updates,
		         updateType);

	/* The update types are the fast-path ones (TS_UPDATETYPE_MOUSEPTR_* and
	 * FASTPATH_UPDATETYPE_*: 0x05, 0x06, 0x08, 0x0A, 0x0B, 0x0C). */
	if (!freerdp_pointer_update_from_channel(plugin->rdpcontext, updateType, Stream_ConstPointer(s),
	                                         Stream_GetRemainingLength(s)))
	{
		/* one bad shape is no reason to lose the channel */
		WLog_WARN(TAG, "pointer update type 0x%02" PRIx8 " of %" PRIuz " bytes failed", updateType,
		          Stream_GetRemainingLength(s));
	}
	return CHANNEL_RC_OK;
}

static UINT rdpemsc_on_data_received(IWTSVirtualChannelCallback* pChannelCallback, wStream* s)
{
	RDPEMSC_CHANNEL_CALLBACK* callback = (RDPEMSC_CHANNEL_CALLBACK*)pChannelCallback;
	WINPR_ASSERT(callback);
	WINPR_ASSERT(s);

	if (!Stream_CheckAndLogRequiredLength(TAG, s, RDPEMSC_HEADER_SIZE))
		return ERROR_INVALID_DATA;
	const BYTE pduType = Stream_Get_UINT8(s);
	const BYTE updateType = Stream_Get_UINT8(s);
	Stream_Seek(s, 2); /* reserved */

	switch (pduType)
	{
		case PDUTYPE_SC_CAPS_CONFIRM:
			return rdpemsc_recv_caps_confirm(callback, s);
		case PDUTYPE_SC_MOUSEPTR_UPDATE:
			return rdpemsc_recv_pointer_update(callback, updateType, s);
		default:
			/* [MS-RDPEMSC] 3.1.5.1 */
			WLog_WARN(TAG, "PDU type 0x%02" PRIx8 " ignored", pduType);
			return CHANNEL_RC_OK;
	}
}

static UINT rdpemsc_on_close(IWTSVirtualChannelCallback* pChannelCallback)
{
	RDPEMSC_CHANNEL_CALLBACK* callback = (RDPEMSC_CHANNEL_CALLBACK*)pChannelCallback;
	if (!callback)
		return CHANNEL_RC_OK;

	RDPEMSC_PLUGIN* plugin = (RDPEMSC_PLUGIN*)callback->base.plugin;
	if (plugin && callback->confirmed && (plugin->active == callback))
	{
		plugin->active = nullptr;
		freerdp_pointer_set_channel(plugin->rdpcontext, FALSE);
		WLog_INFO(TAG, "Mouse Cursor channel closed after %" PRIu32 " updates", callback->updates);
	}

	if (plugin && (plugin->base.listener_callback->channel_callback == &callback->base))
		plugin->base.listener_callback->channel_callback = nullptr;
	free(callback);
	return CHANNEL_RC_OK;
}

static UINT rdpemsc_init_plugin(GENERIC_DYNVC_PLUGIN* base, rdpContext* rcontext,
                                WINPR_ATTR_UNUSED rdpSettings* settings)
{
	RDPEMSC_PLUGIN* plugin = (RDPEMSC_PLUGIN*)base;
	WINPR_ASSERT(plugin);
	plugin->rdpcontext = rcontext;
	return CHANNEL_RC_OK;
}

static void rdpemsc_terminate_plugin(GENERIC_DYNVC_PLUGIN* base)
{
	RDPEMSC_PLUGIN* plugin = (RDPEMSC_PLUGIN*)base;
	if (plugin && plugin->rdpcontext && plugin->active)
	{
		plugin->active = nullptr;
		freerdp_pointer_set_channel(plugin->rdpcontext, FALSE);
	}
}

static const IWTSVirtualChannelCallback rdpemsc_callbacks = { rdpemsc_on_data_received,
	                                                          rdpemsc_on_open, rdpemsc_on_close,
	                                                          nullptr };

FREERDP_ENTRY_POINT(UINT VCAPITYPE rdpemsc_DVCPluginEntry(IDRDYNVC_ENTRY_POINTS* pEntryPoints))
{
	return freerdp_generic_DVCPluginEntry(pEntryPoints, TAG, RDPEMSC_DVC_CHANNEL_NAME,
	                                      sizeof(RDPEMSC_PLUGIN), sizeof(RDPEMSC_CHANNEL_CALLBACK),
	                                      &rdpemsc_callbacks, rdpemsc_init_plugin,
	                                      rdpemsc_terminate_plugin);
}
