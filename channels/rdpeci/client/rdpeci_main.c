/**
 * FreeRDP: A Remote Desktop Protocol Implementation
 * Core Input Virtual Channel Extension [MS-RDPECI], client side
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
 * Windows 11 and Windows Server 2022 23H2 and later take keyboard and mouse input on the dynamic
 * channel "Microsoft::Windows::RDS::CoreInput" instead of the main channel. Once a dynamic
 * channel is on a multitransport tunnel (Soft-Sync, [MS-RDPEDYC] 3.1.5.3), so is the input.
 *
 * The server opens the channel. The client sends the Init Request (2.2.3.1) at once and, once
 * the Init Response (2.2.3.2) selects version 1.0, sends the input there: the events are the
 * fast-path input events ([MS-RDPBCGR] 2.2.8.1.2.2), so the core hands over the events it built
 * for the main channel (freerdp_input_set_channel). Before that, and after the channel closes,
 * input goes on the main channel.
 */

#include <freerdp/config.h>

#include <winpr/crt.h>
#include <winpr/assert.h>
#include <winpr/stream.h>
#include <winpr/synch.h>
#include <winpr/interlocked.h>

#include <freerdp/freerdp.h>
#include <freerdp/input.h>
#include <freerdp/channels/log.h>
#include <freerdp/channels/rdpeci.h>
#include <freerdp/client/channels.h>

#define TAG CHANNELS_TAG("rdpeci.client")

/* What the core sends input with, see freerdp_input_set_channel. Held by the core and by the
 * channel: it outlives the channel while a send is in progress, which then finds the channel
 * gone, and the channel can still close after the core moved on to a newer one. */
typedef struct
{
	volatile LONG refs;
	CRITICAL_SECTION lock;
	IWTSVirtualChannel* channel; /* nullptr once the channel closed */
	BOOL failing;                /* the last send failed, logged once */
} RDPECI_SENDER;

typedef struct
{
	GENERIC_DYNVC_PLUGIN base;
	rdpContext* rdpcontext;
	/* The sender handed to the core. A channel that closes takes the input back only if it is
	 * still its own: the server may open the next one before the old one's close comes. Only
	 * drdynvc's thread uses it. */
	void* active;
} RDPECI_PLUGIN;

typedef struct
{
	GENERIC_CHANNEL_CALLBACK base;
	RDPECI_SENDER* sender; /* set once the server took version 1.0 */
} RDPECI_CHANNEL_CALLBACK;

static void rdpeci_sender_unref(void* custom)
{
	RDPECI_SENDER* sender = custom;
	if (!sender || (InterlockedDecrement(&sender->refs) != 0))
		return;
	DeleteCriticalSection(&sender->lock);
	free(sender);
}

/* [MS-RDPECI] 2.2.3.3: the header, then the events as they are on the main channel */
static BOOL rdpeci_sender_send(void* custom, const BYTE* events, size_t length, size_t count)
{
	RDPECI_SENDER* sender = custom;
	WINPR_ASSERT(sender);

	if ((count == 0) || (count > UINT8_MAX) || (length > UINT32_MAX - RDPECI_HEADER_SIZE))
		return FALSE;

	const size_t total = RDPECI_HEADER_SIZE + length;
	BYTE buffer[RDPECI_HEADER_SIZE + 256] = WINPR_C_ARRAY_INIT;
	BYTE* pdu = (total <= sizeof(buffer)) ? buffer : calloc(total, 1);
	if (!pdu)
		return FALSE;
	pdu[0] = RDPECI_SIGNATURE;
	pdu[1] = RDPECI_PDUTYPE_CS_KEYBOARD_AND_MOUSE_INPUT;
	pdu[2] = (BYTE)count;
	pdu[3] = 0; /* padding */
	memcpy(&pdu[RDPECI_HEADER_SIZE], events, length);

	UINT rc = CHANNEL_RC_NOT_OPEN;
	EnterCriticalSection(&sender->lock);
	IWTSVirtualChannel* channel = sender->channel;
	if (channel)
	{
		WINPR_ASSERT(channel->Write);
		rc = channel->Write(channel, (ULONG)total, pdu, nullptr);
	}
	/* once per run of failures: this runs for every mouse move */
	const BOOL report = (rc != CHANNEL_RC_OK) && !sender->failing;
	sender->failing = (rc != CHANNEL_RC_OK);
	LeaveCriticalSection(&sender->lock);

	if (pdu != buffer)
		free(pdu);
	if (report)
		WLog_WARN(TAG,
		          "input not sent on the channel (0x%08" PRIx32 "), it goes on the main channel",
		          rc);
	return rc == CHANNEL_RC_OK;
}

static UINT rdpeci_send_init_request(GENERIC_CHANNEL_CALLBACK* callback)
{
	WINPR_ASSERT(callback);
	WINPR_ASSERT(callback->channel);
	WINPR_ASSERT(callback->channel->Write);

	/* [MS-RDPECI] 2.2.3.1, 4.1.1 */
	BYTE pdu[16] = WINPR_C_ARRAY_INIT;
	wStream sbuffer = WINPR_C_ARRAY_INIT;
	wStream* s = Stream_StaticInit(&sbuffer, pdu, sizeof(pdu));
	Stream_Write_UINT8(s, RDPECI_SIGNATURE);
	Stream_Write_UINT8(s, RDPECI_PDUTYPE_CS_INIT_REQUEST);
	Stream_Write_UINT8(s, 0);                            /* eventCount */
	Stream_Write_UINT8(s, 0);                            /* padding */
	Stream_Write_UINT16(s, RDPECI_PROTOCOL_VERSION_100); /* protocolVersionMin */
	Stream_Write_UINT16(s, RDPECI_PROTOCOL_VERSION_100); /* protocolVersionMax */
	Stream_Zero(s, 8);                                   /* reserved */

	WLog_DBG(TAG, "sending the Init Request");
	return callback->channel->Write(callback->channel, sizeof(pdu), pdu, nullptr);
}

static UINT rdpeci_on_open(IWTSVirtualChannelCallback* pChannelCallback)
{
	GENERIC_CHANNEL_CALLBACK* callback = (GENERIC_CHANNEL_CALLBACK*)pChannelCallback;
	WINPR_ASSERT(callback);

	/* [MS-RDPECI] 3.3.3: sent once the channel is open */
	return rdpeci_send_init_request(callback);
}

/* [MS-RDPECI] 3.3.5.2 */
static UINT rdpeci_recv_init_response(RDPECI_CHANNEL_CALLBACK* callback, wStream* s)
{
	WINPR_ASSERT(callback);
	RDPECI_PLUGIN* plugin = (RDPECI_PLUGIN*)callback->base.plugin;
	WINPR_ASSERT(plugin);

	if (!Stream_CheckAndLogRequiredLength(TAG, s, 4))
		return ERROR_INVALID_DATA;
	const UINT16 selected = Stream_Get_UINT16(s);
	const UINT16 maxVersion = Stream_Get_UINT16(s);

	if (selected != RDPECI_PROTOCOL_VERSION_100)
	{
		WLog_WARN(TAG,
		          "the server selected version 0x%04" PRIx16 " (max 0x%04" PRIx16
		          "), input stays on the main channel",
		          selected, maxVersion);
		return CHANNEL_RC_OK;
	}
	if (callback->sender)
		return CHANNEL_RC_OK;

	RDPECI_SENDER* sender = calloc(1, sizeof(RDPECI_SENDER));
	if (!sender)
		return CHANNEL_RC_NO_MEMORY;
	if (!InitializeCriticalSectionAndSpinCount(&sender->lock, 4000))
	{
		free(sender);
		return CHANNEL_RC_NO_MEMORY;
	}
	sender->channel = callback->base.channel;
	sender->refs = 2; /* the core's and this channel's */

	if (!freerdp_input_set_channel(plugin->rdpcontext, rdpeci_sender_send, rdpeci_sender_unref,
	                               sender))
	{
		DeleteCriticalSection(&sender->lock);
		free(sender);
		return ERROR_INTERNAL_ERROR;
	}
	callback->sender = sender;
	plugin->active = sender;
	WLog_INFO(TAG, "Core Input version 1.0: keyboard and mouse go on this channel");
	return CHANNEL_RC_OK;
}

static UINT rdpeci_on_data_received(IWTSVirtualChannelCallback* pChannelCallback, wStream* s)
{
	RDPECI_CHANNEL_CALLBACK* callback = (RDPECI_CHANNEL_CALLBACK*)pChannelCallback;
	WINPR_ASSERT(callback);
	WINPR_ASSERT(s);

	if (!Stream_CheckAndLogRequiredLength(TAG, s, RDPECI_HEADER_SIZE))
		return ERROR_INVALID_DATA;
	const BYTE signature = Stream_Get_UINT8(s);
	const BYTE pduType = Stream_Get_UINT8(s);
	Stream_Seek(s, 2); /* eventCount, padding */

	if (signature != RDPECI_SIGNATURE)
	{
		WLog_WARN(TAG, "PDU with signature 0x%02" PRIx8 " ignored", signature);
		return CHANNEL_RC_OK;
	}

	switch (pduType)
	{
		case RDPECI_PDUTYPE_SC_INIT_RESPONSE:
			return rdpeci_recv_init_response(callback, s);
		default:
			/* [MS-RDPECI] 3.1.5.1 */
			WLog_WARN(TAG, "PDU type 0x%02" PRIx8 " ignored", pduType);
			return CHANNEL_RC_OK;
	}
}

static UINT rdpeci_on_close(IWTSVirtualChannelCallback* pChannelCallback)
{
	RDPECI_CHANNEL_CALLBACK* callback = (RDPECI_CHANNEL_CALLBACK*)pChannelCallback;
	if (!callback)
		return CHANNEL_RC_OK;

	RDPECI_PLUGIN* plugin = (RDPECI_PLUGIN*)callback->base.plugin;
	RDPECI_SENDER* sender = callback->sender;
	if (sender)
	{
		/* a send in progress finishes first, later ones find no channel */
		EnterCriticalSection(&sender->lock);
		sender->channel = nullptr;
		LeaveCriticalSection(&sender->lock);
		if (plugin && (plugin->active == sender))
		{
			plugin->active = nullptr;
			(void)freerdp_input_set_channel(plugin->rdpcontext, nullptr, nullptr, nullptr);
			WLog_INFO(TAG, "Core Input channel closed, input goes on the main channel");
		}
		else
			WLog_DBG(TAG, "an earlier Core Input channel closed");
		callback->sender = nullptr;
		rdpeci_sender_unref(sender);
	}

	if (plugin && (plugin->base.listener_callback->channel_callback == &callback->base))
		plugin->base.listener_callback->channel_callback = nullptr;
	free(callback);
	return CHANNEL_RC_OK;
}

static UINT rdpeci_init_plugin(GENERIC_DYNVC_PLUGIN* base, rdpContext* rcontext,
                               WINPR_ATTR_UNUSED rdpSettings* settings)
{
	RDPECI_PLUGIN* plugin = (RDPECI_PLUGIN*)base;
	WINPR_ASSERT(plugin);
	plugin->rdpcontext = rcontext;
	return CHANNEL_RC_OK;
}

static void rdpeci_terminate_plugin(GENERIC_DYNVC_PLUGIN* base)
{
	RDPECI_PLUGIN* plugin = (RDPECI_PLUGIN*)base;
	if (plugin && plugin->rdpcontext && plugin->active)
	{
		plugin->active = nullptr;
		(void)freerdp_input_set_channel(plugin->rdpcontext, nullptr, nullptr, nullptr);
	}
}

static const IWTSVirtualChannelCallback rdpeci_callbacks = { rdpeci_on_data_received,
	                                                         rdpeci_on_open, rdpeci_on_close,
	                                                         nullptr };

FREERDP_ENTRY_POINT(UINT VCAPITYPE rdpeci_DVCPluginEntry(IDRDYNVC_ENTRY_POINTS* pEntryPoints))
{
	return freerdp_generic_DVCPluginEntry(pEntryPoints, TAG, RDPECI_DVC_CHANNEL_NAME,
	                                      sizeof(RDPECI_PLUGIN), sizeof(RDPECI_CHANNEL_CALLBACK),
	                                      &rdpeci_callbacks, rdpeci_init_plugin,
	                                      rdpeci_terminate_plugin);
}
