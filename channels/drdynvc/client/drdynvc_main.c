/**
 * FreeRDP: A Remote Desktop Protocol Implementation
 * Dynamic Virtual Channel
 *
 * Copyright 2010-2011 Vic Lee
 * Copyright 2015 Thincast Technologies GmbH
 * Copyright 2015 DI (FH) Martin Haimberger <martin.haimberger@thincast.com>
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

#include <freerdp/config.h>

#include <winpr/crt.h>
#include <winpr/cast.h>
#include <winpr/stream.h>
#include <winpr/interlocked.h>

#include <freerdp/freerdp.h>
#include <freerdp/multitransport.h>
#if defined(WITH_RDPEUDP)
#include <freerdp/channels/channels.h>
#endif
#include <freerdp/channels/drdynvc.h>
#include <freerdp/utils/drdynvc.h>
#include <freerdp/codec/zgfx.h>

#include "drdynvc_main.h"

#define TAG CHANNELS_TAG("drdynvc.client")

/* drdynvc message queue ids */
typedef enum WINPR_C23_ENUM_TYPE(uint32_t)
{
	DRDYNVC_MSG_DATA = 0,
	DRDYNVC_MSG_TUNNEL_DATA = 1,
	DRDYNVC_MSG_TUNNEL_STATE = 2
} DRDYNVC_MSG_ID;

/* Tunnel data held back until the Soft-Sync Request arrives, see drdynvc_receive_tunnel_pdu */
#define DRDYNVC_MAX_TUNNEL_BACKLOG 4096

/* Distinct tunnel types a Soft-Sync Response can name */
#define DRDYNVC_MAX_SOFT_SYNC_TUNNELS 8

/* [MS-RDPEDYC] 1.7: versions 1, 2 and 3 exist; this client supports all three. */
#define DRDYNVC_CLIENT_MAX_VERSION 3

WINPR_ATTR_NODISCARD
static const char* channel_state2str(DVC_CHANNEL_STATE state)
{
	switch (state)
	{
		case DVC_CHANNEL_INIT:
			return "DVC_CHANNEL_INIT";
		case DVC_CHANNEL_RUNNING:
			return "DVC_CHANNEL_RUNNING";
		case DVC_CHANNEL_CLOSED:
			return "DVC_CHANNEL_CLOSED";
		default:
			return "DVC_CHANNEL_UNKNOWN";
	}
}

static void dvcman_channel_free(DVCMAN_CHANNEL* channel);

static UINT dvcman_channel_close(DVCMAN_CHANNEL* channel, BOOL perRequest, BOOL fromHashTableFn);
static void dvcman_free(drdynvcPlugin* drdynvc, IWTSVirtualChannelManager* pChannelMgr);

WINPR_ATTR_NODISCARD
static UINT drdynvc_write_data(drdynvcPlugin* drdynvc, UINT32 ChannelId, UINT32 tunnelType,
                               const BYTE* data, UINT32 dataSize, BOOL* close,
                               DVCMAN_CHANNEL_STATS* stats);

WINPR_ATTR_NODISCARD
static UINT drdynvc_send(drdynvcPlugin* drdynvc, wStream* s, DVCMAN_CHANNEL_STATS* stats);
WINPR_ATTR_NODISCARD
static UINT drdynvc_send_on(drdynvcPlugin* drdynvc, wStream* s, DVCMAN_CHANNEL_STATS* stats,
                            UINT32* tunnelType, BOOL continuation);

static void dvcman_wtslistener_free(DVCMAN_LISTENER* listener)
{
	if (listener)
		free(listener->channel_name);
	free(listener);
}

/**
 * Function description
 *
 * @return 0 on success, otherwise a Win32 error code
 */
WINPR_ATTR_NODISCARD
static UINT dvcman_get_configuration(IWTSListener* pListener, void** ppPropertyBag)
{
	WINPR_ASSERT(ppPropertyBag);
	WINPR_UNUSED(pListener);
	*ppPropertyBag = nullptr;
	return ERROR_INTERNAL_ERROR;
}

/**
 * Function description
 *
 * @return 0 on success, otherwise a Win32 error code
 */
WINPR_ATTR_NODISCARD
static UINT dvcman_create_listener(IWTSVirtualChannelManager* pChannelMgr,
                                   const char* pszChannelName, ULONG ulFlags,
                                   IWTSListenerCallback* pListenerCallback,
                                   IWTSListener** ppListener)
{
	DVCMAN* dvcman = (DVCMAN*)pChannelMgr;
	DVCMAN_LISTENER* listener = nullptr;

	WINPR_ASSERT(dvcman);
	WLog_DBG(TAG, "create_listener: %" PRIuz ".%s.", HashTable_Count(dvcman->listeners) + 1,
	         pszChannelName);
	listener = (DVCMAN_LISTENER*)calloc(1, sizeof(DVCMAN_LISTENER));

	if (!listener)
	{
		WLog_ERR(TAG, "calloc failed!");
		return CHANNEL_RC_NO_MEMORY;
	}

	listener->iface.GetConfiguration = dvcman_get_configuration;
	listener->iface.pInterface = nullptr;
	listener->dvcman = dvcman;
	listener->channel_name = _strdup(pszChannelName);

	if (!listener->channel_name)
	{
		WLog_ERR(TAG, "_strdup failed!");
		dvcman_wtslistener_free(listener);
		return CHANNEL_RC_NO_MEMORY;
	}

	listener->flags = ulFlags;
	listener->listener_callback = pListenerCallback;

	if (ppListener)
		*ppListener = (IWTSListener*)listener;

	if (!HashTable_Insert(dvcman->listeners, listener->channel_name, listener))
	{
		dvcman_wtslistener_free(listener);
		return ERROR_INTERNAL_ERROR;
	}

	// NOLINTNEXTLINE(clang-analyzer-unix.Malloc): HashTable_Insert takes ownership of listener
	return CHANNEL_RC_OK;
}

WINPR_ATTR_NODISCARD
static UINT dvcman_destroy_listener(IWTSVirtualChannelManager* pChannelMgr, IWTSListener* pListener)
{
	DVCMAN_LISTENER* listener = (DVCMAN_LISTENER*)pListener;

	WINPR_UNUSED(pChannelMgr);

	if (listener)
	{
		DVCMAN* dvcman = listener->dvcman;
		if (dvcman)
			HashTable_Remove(dvcman->listeners, listener->channel_name);
	}

	return CHANNEL_RC_OK;
}

/**
 * Function description
 *
 * @return 0 on success, otherwise a Win32 error code
 */
WINPR_ATTR_NODISCARD
static UINT dvcman_register_plugin(IDRDYNVC_ENTRY_POINTS* pEntryPoints, const char* name,
                                   IWTSPlugin* pPlugin)
{
	WINPR_ASSERT(pEntryPoints);
	DVCMAN* dvcman = ((DVCMAN_ENTRY_POINTS*)pEntryPoints)->dvcman;

	WINPR_ASSERT(dvcman);
	if (!ArrayList_Append(dvcman->plugin_names, name))
		return ERROR_INTERNAL_ERROR;
	if (!ArrayList_Append(dvcman->plugins, pPlugin))
		return ERROR_INTERNAL_ERROR;

	WLog_DBG(TAG, "register_plugin: num_plugins %" PRIuz, ArrayList_Count(dvcman->plugins));
	return CHANNEL_RC_OK;
}

WINPR_ATTR_NODISCARD
static IWTSPlugin* dvcman_get_plugin(IDRDYNVC_ENTRY_POINTS* pEntryPoints, const char* name)
{
	IWTSPlugin* plugin = nullptr;
	size_t nc = 0;
	size_t pc = 0;
	WINPR_ASSERT(pEntryPoints);
	DVCMAN* dvcman = ((DVCMAN_ENTRY_POINTS*)pEntryPoints)->dvcman;
	if (!dvcman || !pEntryPoints || !name)
		return nullptr;

	nc = ArrayList_Count(dvcman->plugin_names);
	pc = ArrayList_Count(dvcman->plugins);
	if (nc != pc)
		return nullptr;

	ArrayList_Lock(dvcman->plugin_names);
	ArrayList_Lock(dvcman->plugins);
	for (size_t i = 0; i < pc; i++)
	{
		const char* cur = ArrayList_GetItem(dvcman->plugin_names, i);
		if (strcmp(cur, name) == 0)
		{
			plugin = ArrayList_GetItem(dvcman->plugins, i);
			break;
		}
	}
	ArrayList_Unlock(dvcman->plugin_names);
	ArrayList_Unlock(dvcman->plugins);
	return plugin;
}

WINPR_ATTR_NODISCARD
static const ADDIN_ARGV* dvcman_get_plugin_data(IDRDYNVC_ENTRY_POINTS* pEntryPoints)
{
	WINPR_ASSERT(pEntryPoints);
	return ((DVCMAN_ENTRY_POINTS*)pEntryPoints)->args;
}

WINPR_ATTR_NODISCARD
static rdpContext* dvcman_get_rdp_context(IDRDYNVC_ENTRY_POINTS* pEntryPoints)
{
	DVCMAN_ENTRY_POINTS* entry = (DVCMAN_ENTRY_POINTS*)pEntryPoints;
	WINPR_ASSERT(entry);
	return entry->context;
}

WINPR_ATTR_NODISCARD
static rdpSettings* dvcman_get_rdp_settings(IDRDYNVC_ENTRY_POINTS* pEntryPoints)
{
	rdpContext* context = dvcman_get_rdp_context(pEntryPoints);
	WINPR_ASSERT(context);

	return context->settings;
}

WINPR_ATTR_NODISCARD
static UINT32 dvcman_get_channel_id(IWTSVirtualChannel* channel)
{
	DVCMAN_CHANNEL* dvc = (DVCMAN_CHANNEL*)channel;
	WINPR_ASSERT(dvc);
	return dvc->channel_id;
}

WINPR_ATTR_NODISCARD
static const char* dvcman_get_channel_name(IWTSVirtualChannel* channel)
{
	DVCMAN_CHANNEL* dvc = (DVCMAN_CHANNEL*)channel;
	WINPR_ASSERT(dvc);
	return dvc->channel_name;
}

WINPR_ATTR_NODISCARD
static DVCMAN_CHANNEL* dvcman_get_channel_by_id(IWTSVirtualChannelManager* pChannelMgr,
                                                UINT32 ChannelId, BOOL doRef)
{
	DVCMAN* dvcman = (DVCMAN*)pChannelMgr;
	DVCMAN_CHANNEL* dvcChannel = nullptr;

	WINPR_ASSERT(dvcman);
	HashTable_Lock(dvcman->channelsById);
	dvcChannel = HashTable_GetItemValue(dvcman->channelsById, &ChannelId);
	if (dvcChannel)
	{
		if (doRef)
			InterlockedIncrement(&dvcChannel->refCounter);
	}
	else
		HashTable_Unlock(dvcman->channelsById);

	return dvcChannel;
}

static void dvcman_return_channel(IWTSVirtualChannelManager* pChannelMgr, DVCMAN_CHANNEL* channel)
{
	DVCMAN* dvcman = (DVCMAN*)pChannelMgr;

	if (!channel)
		return;

	WINPR_ASSERT(dvcman);
	HashTable_Unlock(dvcman->channelsById);
}

WINPR_ATTR_NODISCARD
static IWTSVirtualChannel* dvcman_find_channel_by_id(IWTSVirtualChannelManager* pChannelMgr,
                                                     UINT32 ChannelId)
{
	DVCMAN_CHANNEL* channel = dvcman_get_channel_by_id(pChannelMgr, ChannelId, FALSE);
	if (!channel)
		return nullptr;
	dvcman_return_channel(pChannelMgr, channel);

	return &channel->iface;
}

static void dvcman_plugin_terminate(void* plugin)
{
	IWTSPlugin* pPlugin = plugin;

	WINPR_ASSERT(pPlugin);
	UINT error = IFCALLRESULT(CHANNEL_RC_OK, pPlugin->Terminated, pPlugin);
	if (error != CHANNEL_RC_OK)
		WLog_ERR(TAG, "Terminated failed with error %" PRIu32 "!", error);
}

static void wts_listener_free(void* arg)
{
	DVCMAN_LISTENER* listener = (DVCMAN_LISTENER*)arg;
	dvcman_wtslistener_free(listener);
}

WINPR_ATTR_NODISCARD
static BOOL channelIdMatch(const void* k1, const void* k2)
{
	WINPR_ASSERT(k1);
	WINPR_ASSERT(k2);
	return *((const UINT32*)k1) == *((const UINT32*)k2);
}

WINPR_ATTR_NODISCARD
static UINT32 channelIdHash(const void* id)
{
	WINPR_ASSERT(id);
	return *((const UINT32*)id);
}

static void channelByIdCleanerFn(void* value)
{
	DVCMAN_CHANNEL* channel = (DVCMAN_CHANNEL*)value;
	if (channel)
	{
		dvcman_channel_close(channel, FALSE, TRUE);
		dvcman_channel_free(channel);
	}
}

WINPR_ATTR_MALLOC(dvcman_free, 2)
static IWTSVirtualChannelManager* dvcman_new(drdynvcPlugin* plugin)
{
	wObject* obj = nullptr;
	DVCMAN* dvcman = (DVCMAN*)calloc(1, sizeof(DVCMAN));

	if (!dvcman)
		return nullptr;

	dvcman->iface.CreateListener = dvcman_create_listener;
	dvcman->iface.DestroyListener = dvcman_destroy_listener;
	dvcman->iface.FindChannelById = dvcman_find_channel_by_id;
	dvcman->iface.GetChannelId = dvcman_get_channel_id;
	dvcman->iface.GetChannelName = dvcman_get_channel_name;
	dvcman->drdynvc = plugin;
	dvcman->channelsById = HashTable_New(TRUE);

	if (!dvcman->channelsById)
		goto fail;

	if (!HashTable_SetHashFunction(dvcman->channelsById, channelIdHash))
		goto fail;

	obj = HashTable_KeyObject(dvcman->channelsById);
	WINPR_ASSERT(obj);
	obj->fnObjectEquals = channelIdMatch;

	obj = HashTable_ValueObject(dvcman->channelsById);
	WINPR_ASSERT(obj);
	obj->fnObjectFree = channelByIdCleanerFn;

	dvcman->pool = StreamPool_New(TRUE, 10);
	if (!dvcman->pool)
		goto fail;

	dvcman->listeners = HashTable_New(TRUE);
	if (!dvcman->listeners)
		goto fail;

	if (!HashTable_SetHashFunction(dvcman->listeners, HashTable_StringHash))
		goto fail;

	obj = HashTable_KeyObject(dvcman->listeners);
	obj->fnObjectEquals = HashTable_StringCompare;

	obj = HashTable_ValueObject(dvcman->listeners);
	obj->fnObjectFree = wts_listener_free;

	dvcman->plugin_names = ArrayList_New(TRUE);
	if (!dvcman->plugin_names)
		goto fail;
	obj = ArrayList_Object(dvcman->plugin_names);
	obj->fnObjectNew = winpr_ObjectStringClone;
	obj->fnObjectFree = winpr_ObjectStringFree;

	dvcman->plugins = ArrayList_New(TRUE);
	if (!dvcman->plugins)
		goto fail;
	obj = ArrayList_Object(dvcman->plugins);
	obj->fnObjectFree = dvcman_plugin_terminate;
	return &dvcman->iface;
fail:
	dvcman_free(plugin, &dvcman->iface);
	return nullptr;
}

/**
 * Function description
 *
 * @return 0 on success, otherwise a Win32 error code
 */
WINPR_ATTR_NODISCARD
static UINT dvcman_load_addin(drdynvcPlugin* drdynvc, IWTSVirtualChannelManager* pChannelMgr,
                              const ADDIN_ARGV* args, rdpContext* context)
{
	WINPR_ASSERT(drdynvc);
	WINPR_ASSERT(pChannelMgr);
	WINPR_ASSERT(args);
	WINPR_ASSERT(context);

	WLog_Print(drdynvc->log, WLOG_INFO, "Loading Dynamic Virtual Channel %s", args->argv[0]);

	PVIRTUALCHANNELENTRY pvce = freerdp_load_channel_addin_entry(args->argv[0], nullptr, nullptr,
	                                                             FREERDP_ADDIN_CHANNEL_DYNAMIC);
	PDVC_PLUGIN_ENTRY pDVCPluginEntry = WINPR_FUNC_PTR_CAST(pvce, PDVC_PLUGIN_ENTRY);

	if (pDVCPluginEntry)
	{
		DVCMAN_ENTRY_POINTS entryPoints = WINPR_C_ARRAY_INIT;

		entryPoints.iface.RegisterPlugin = dvcman_register_plugin;
		entryPoints.iface.GetPlugin = dvcman_get_plugin;
		entryPoints.iface.GetPluginData = dvcman_get_plugin_data;
		entryPoints.iface.GetRdpSettings = dvcman_get_rdp_settings;
		entryPoints.iface.GetRdpContext = dvcman_get_rdp_context;
		entryPoints.dvcman = (DVCMAN*)pChannelMgr;
		entryPoints.args = args;
		entryPoints.context = context;
		return pDVCPluginEntry(&entryPoints.iface);
	}

	return ERROR_INVALID_FUNCTION;
}

static void dvcman_channel_free(DVCMAN_CHANNEL* channel)
{
	if (!channel)
		return;

	if (channel->dvcman)
	{
		drdynvcPlugin* plugin = channel->dvcman->drdynvc;
		if (plugin)
		{
			rdpContext* context = plugin->rdpcontext;
			if (context)
			{
				ChannelTerminatedEventArgs e = WINPR_C_ARRAY_INIT;
				EventArgsInit(&e, "freerdp");
				e.name = channel->channel_name;
				e.pInterface = channel->pInterface;

				const int rc = PubSub_OnChannelTerminated(context->pubSub, context, &e);
				if (rc < 0)
					WLog_WARN(TAG, "PubSub_OnChannelTerminated(%s) failed", channel->channel_name);
			}
		}
	}

	if (channel->dvc_data)
		Stream_Release(channel->dvc_data);

	zgfx_context_free(channel->decompressor);
	DeleteCriticalSection(&(channel->lock));
	free(channel->channel_name);
	free(channel);
}

static void dvcman_channel_unref(DVCMAN_CHANNEL* channel)
{
	WINPR_ASSERT(channel);
	if (InterlockedDecrement(&channel->refCounter))
		return;

	DVCMAN* dvcman = channel->dvcman;
	if (dvcman)
		HashTable_Remove(dvcman->channelsById, &channel->channel_id);
}

WINPR_ATTR_NODISCARD
static UINT32 dvcman_channel_get_tunnel(DVCMAN_CHANNEL* channel)
{
	WINPR_ASSERT(channel);
	EnterCriticalSection(&channel->lock);
	const UINT32 tunnelType = channel->tunnelType;
	LeaveCriticalSection(&channel->lock);
	return tunnelType;
}

/* Waits for a message the channel is writing to be out, see DVCMAN_CHANNEL::tunnelType. */
static void dvcman_channel_set_tunnel(DVCMAN_CHANNEL* channel, UINT32 tunnelType)
{
	WINPR_ASSERT(channel);
	EnterCriticalSection(&channel->lock);
	channel->tunnelType = tunnelType;
	LeaveCriticalSection(&channel->lock);
}

WINPR_ATTR_NODISCARD
static UINT dvcchannel_send_close(DVCMAN_CHANNEL* channel)
{
	WINPR_ASSERT(channel);
	DVCMAN* dvcman = channel->dvcman;
	drdynvcPlugin* drdynvc = dvcman->drdynvc;
	wStream* s = StreamPool_Take(dvcman->pool, 5);

	if (!s)
	{
		WLog_Print(drdynvc->log, WLOG_ERROR, "StreamPool_Take failed!");
		return CHANNEL_RC_NO_MEMORY;
	}

	Stream_Write_UINT8(s, (CLOSE_REQUEST_PDU << 4) | 0x02);
	Stream_Write_UINT32(s, channel->channel_id);
	UINT32 tunnelType = dvcman_channel_get_tunnel(channel);
	return drdynvc_send_on(drdynvc, s, &channel->stats, &tunnelType, FALSE);
}

static void check_open_close_receive(DVCMAN_CHANNEL* channel)
{
	WINPR_ASSERT(channel);

	IWTSVirtualChannelCallback* cb = channel->channel_callback;
	const char* name = channel->channel_name;
	const UINT32 id = channel->channel_id;

	WINPR_ASSERT(cb);
	if (!cb->OnOpen || !cb->OnClose || !cb->OnDataReceived)
		WLog_VRB(TAG, "{%s:%" PRIu32 "} OnOpen=%p, OnClose=%p, OnDataReceived=%p", name, id,
		         WINPR_FUNC_PTR_CAST(cb->OnOpen, const void*),
		         WINPR_FUNC_PTR_CAST(cb->OnClose, const void*),
		         WINPR_FUNC_PTR_CAST(cb->OnDataReceived, const void*));
}

WINPR_ATTR_NODISCARD
static UINT dvcman_call_on_receive(DVCMAN_CHANNEL* channel, wStream* data)
{
	WINPR_ASSERT(channel);
	WINPR_ASSERT(data);

	channel->stats.packetsIn++;

	IWTSVirtualChannelCallback* cb = channel->channel_callback;
	WINPR_ASSERT(cb);

	check_open_close_receive(channel);
	WINPR_ASSERT(cb->OnDataReceived);
	return cb->OnDataReceived(cb, data);
}

static UINT dvcman_channel_close(DVCMAN_CHANNEL* channel, BOOL perRequest, BOOL fromHashTableFn)
{
	UINT error = CHANNEL_RC_OK;
	DrdynvcClientContext* context = nullptr;

	WINPR_ASSERT(channel);
	switch (channel->state)
	{
		case DVC_CHANNEL_INIT:
			break;
		case DVC_CHANNEL_RUNNING:
			if (channel->dvcman)
			{
				drdynvcPlugin* drdynvc = channel->dvcman->drdynvc;
				WINPR_ASSERT(drdynvc);
				context = drdynvc->context;
				if (perRequest)
					WLog_Print(drdynvc->log, WLOG_DEBUG, "sending close confirm for '%s'",
					           channel->channel_name);

				error = dvcchannel_send_close(channel);
				if (error != CHANNEL_RC_OK)
				{
					if (perRequest)
						WLog_Print(drdynvc->log, WLOG_DEBUG,
						           "error when sending closeRequest for '%s'",
						           channel->channel_name);
					else
						WLog_Print(drdynvc->log, WLOG_DEBUG,
						           "error when sending close confirm for '%s'",
						           channel->channel_name);
				}
				WLog_Print(drdynvc->log, WLOG_DEBUG, "listener %s destroyed channel %" PRIu32 "",
				           channel->channel_name, channel->channel_id);
			}

			channel->state = DVC_CHANNEL_CLOSED;

			{
				check_open_close_receive(channel);

				IWTSVirtualChannelCallback* cb = channel->channel_callback;
				channel->channel_callback = nullptr;
				if (cb)
					error = IFCALLRESULT(CHANNEL_RC_OK, cb->OnClose, cb);
			}

#if defined(WITH_RDPEUDP)
			/* not announced to the application, see dvcman_create_channel */
			if (channel->staticBridge)
				context = nullptr;
#endif
			if (channel->dvcman && channel->dvcman->drdynvc)
			{
				if (context)
				{
					IFCALLRET(context->OnChannelDisconnected, error, context, channel->channel_name,
					          channel->pInterface);
				}
			}

			if (!fromHashTableFn)
				dvcman_channel_unref(channel);
			break;
		case DVC_CHANNEL_CLOSED:
			break;
		default:
			break;
	}

	return error;
}

WINPR_ATTR_MALLOC(dvcman_channel_free, 1)
static DVCMAN_CHANNEL* dvcman_channel_new(drdynvcPlugin* drdynvc,
                                          IWTSVirtualChannelManager* pChannelMgr, UINT32 ChannelId,
                                          const char* ChannelName)
{
	WINPR_ASSERT(drdynvc);
	WINPR_ASSERT(pChannelMgr);
	DVCMAN_CHANNEL* channel = (DVCMAN_CHANNEL*)calloc(1, sizeof(DVCMAN_CHANNEL));

	if (!channel)
		return nullptr;

	channel->dvcman = (DVCMAN*)pChannelMgr;
	channel->channel_id = ChannelId;
	channel->refCounter = 1;
	channel->state = DVC_CHANNEL_INIT;
	channel->channel_name = _strdup(ChannelName);
	if (!channel->channel_name)
		goto fail;

	channel->decompressor = zgfx_context_new(FALSE);
	if (!channel->decompressor)
		goto fail;

	if (!InitializeCriticalSectionEx(&(channel->lock), 0, 0))
		goto fail;

	if (drdynvc)
	{
		rdpContext* context = drdynvc->rdpcontext;
		if (context)
		{
			ChannelInitializedEventArgs e = WINPR_C_ARRAY_INIT;
			EventArgsInit(&e, "freerdp");
			e.name = channel->channel_name;
			e.pInterface = channel->pInterface;

			const int rc = PubSub_OnChannelInitialized(context->pubSub, context, &e);
			if (rc < 0)
				WLog_WARN(TAG, "PubSub_OnChannelInitialized(%s) failed", channel->channel_name);
		}
	}

	return channel;
fail:
	dvcman_channel_free(channel);
	return nullptr;
}

static void dvcman_clear(drdynvcPlugin* drdynvc, IWTSVirtualChannelManager* pChannelMgr)
{
	DVCMAN* dvcman = (DVCMAN*)pChannelMgr;

	WINPR_ASSERT(dvcman);
	WINPR_UNUSED(drdynvc);

	HashTable_Clear(dvcman->channelsById);
	ArrayList_Clear(dvcman->plugins);
	ArrayList_Clear(dvcman->plugin_names);
	HashTable_Clear(dvcman->listeners);
}

static void dvcman_free(drdynvcPlugin* drdynvc, IWTSVirtualChannelManager* pChannelMgr)
{
	DVCMAN* dvcman = (DVCMAN*)pChannelMgr;

	WINPR_ASSERT(dvcman);
	WINPR_UNUSED(drdynvc);

	HashTable_Free(dvcman->channelsById);
	ArrayList_Free(dvcman->plugins);
	ArrayList_Free(dvcman->plugin_names);
	HashTable_Free(dvcman->listeners);

	StreamPool_Free(dvcman->pool);
	free(dvcman);
}

/**
 * Function description
 *
 * @return 0 on success, otherwise a Win32 error code
 */
WINPR_ATTR_NODISCARD
static UINT dvcman_init(drdynvcPlugin* drdynvc, IWTSVirtualChannelManager* pChannelMgr)
{
	DVCMAN* dvcman = (DVCMAN*)pChannelMgr;
	UINT error = CHANNEL_RC_OK;

	WINPR_ASSERT(dvcman);
	ArrayList_Lock(dvcman->plugins);
	for (size_t i = 0; i < ArrayList_Count(dvcman->plugins); i++)
	{
		IWTSPlugin* pPlugin = ArrayList_GetItem(dvcman->plugins, i);

		error = IFCALLRESULT(CHANNEL_RC_OK, pPlugin->Initialize, pPlugin, pChannelMgr);
		if (error != CHANNEL_RC_OK)
		{
			WLog_Print(drdynvc->log, WLOG_ERROR, "Initialize failed with error %" PRIu32 "!",
			           error);
			goto fail;
		}
	}

fail:
	ArrayList_Unlock(dvcman->plugins);
	return error;
}

/**
 * Function description
 *
 * @return 0 on success, otherwise a Win32 error code
 */
WINPR_ATTR_NODISCARD
static UINT dvcman_write_channel(IWTSVirtualChannel* pChannel, ULONG cbSize, const BYTE* pBuffer,
                                 void* pReserved)
{
	BOOL close = FALSE;
	UINT status = 0;
	DVCMAN_CHANNEL* channel = (DVCMAN_CHANNEL*)pChannel;

	WINPR_UNUSED(pReserved);
	if (!channel || !channel->dvcman)
		return CHANNEL_RC_BAD_CHANNEL;

	EnterCriticalSection(&(channel->lock));
	status = drdynvc_write_data(channel->dvcman->drdynvc, channel->channel_id, channel->tunnelType,
	                            pBuffer, cbSize, &close, &channel->stats);
	LeaveCriticalSection(&(channel->lock));
	/* Close delayed, it removes the channel struct */
	if (close)
		dvcman_channel_close(channel, FALSE, FALSE);

	return status;
}

/**
 * Function description
 *
 * @return 0 on success, otherwise a Win32 error code
 */
WINPR_ATTR_NODISCARD
static UINT dvcman_close_channel_iface(IWTSVirtualChannel* pChannel)
{
	DVCMAN_CHANNEL* channel = (DVCMAN_CHANNEL*)pChannel;

	if (!channel)
		return CHANNEL_RC_BAD_CHANNEL;

	WLog_DBG(TAG, "close_channel_iface: id=%" PRIu32 "", channel->channel_id);
	return dvcman_channel_close(channel, FALSE, FALSE);
}

struct stats_collector_argument
{
	DrdynvcClientChannelStat* stats;
	size_t count;
	size_t used;
};

WINPR_ATTR_NODISCARD
static BOOL stats_collector(WINPR_ATTR_UNUSED const void* key, void* value, void* arg)
{
	struct stats_collector_argument* args = arg;
	WINPR_ASSERT(args);

	DVCMAN_CHANNEL* channel = value;
	WINPR_ASSERT(channel);
	if (args->used >= args->count)
		return FALSE;

	DrdynvcClientChannelStat* stat = &args->stats[args->used++];

	if (channel->channel_name)
	{
		const size_t len = strnlen(channel->channel_name, ARRAYSIZE(stat->channelName) - 1);
		strncpy(stat->channelName, channel->channel_name, len);
	}
	else
		memset(stat->channelName, 0, sizeof(stat->channelName));
	stat->channelId = channel->channel_id;
	stat->bytesIn = channel->stats.bytesIn;
	stat->bytesOut = channel->stats.bytesOut;
	stat->fragmentsIn = channel->stats.fragmentsIn;
	stat->fragmentsOut = channel->stats.fragmentsOut;
	stat->packetsIn = channel->stats.packetsIn;
	stat->packetsOut = channel->stats.packetsOut;
	return TRUE;
}

WINPR_ATTR_MALLOC(free, 1)
static DrdynvcClientChannelStat* drdynvc_get_channel_stats(DrdynvcClientContext* context,
                                                           size_t* pCount)
{
	WINPR_ASSERT(context);
	WINPR_ASSERT(pCount);

	drdynvcPlugin* drdynvc = (drdynvcPlugin*)context->handle;
	WINPR_ASSERT(drdynvc);

	DVCMAN* dvcman = (DVCMAN*)drdynvc->channel_mgr;
	*pCount = 0;
	if (!dvcman)
		return nullptr;

	struct stats_collector_argument args = { .stats = nullptr, .count = 0 };

	HashTable_Lock(dvcman->channelsById);
	const size_t count = HashTable_Count(dvcman->channelsById);
	if (count > 0)
	{
		args.stats = calloc(count, sizeof(DrdynvcClientChannelStat));
		if (args.stats)
		{
			args.count = count;
			const BOOL rc = HashTable_Foreach(dvcman->channelsById, stats_collector, &args);
			if (!rc)
			{
				HashTable_Unlock(dvcman->channelsById);
				free(args.stats);
				return nullptr;
			}
		}
	}
	HashTable_Unlock(dvcman->channelsById);
	*pCount = args.used;
	return args.stats;
}

#if defined(WITH_RDPEUDP)
/* [MS-RDPEDYC] 3.1.5.4: a server tunnelling static virtual channel traffic opens a dynamic
 * channel with the name of a static one for it, and both ends then send and receive that static
 * channel's data on the dynamic channel. Servers have been seen doing so also when the client did
 * not advertise TRANSPORTTYPE_UDP_PREFERRED, so with UDP multitransport any such channel is
 * taken: what arrives on it is handed to the static channel's plugin as if it had come on the
 * static channel, and what the plugin writes goes out on it (freerdp_channels_set_static_bridge).
 * Windows 11 reads the clipboard's answers only there. Without UDP multitransport such a channel
 * is refused, as any channel without a listener. */
typedef struct
{
	IWTSVirtualChannelCallback iface;
	freerdp* instance;
	UINT16 staticChannelId;
	char staticChannelName[CHANNEL_NAME_LEN + 1];

	/* the custom of the sends it set; the static channel owns it, here it is only compared */
	void* target;
	/* target until dvcman_static_bridge_publish sets it, owned here until then */
	void* pending;
} DVCMAN_STATIC_BRIDGE;

/* What the static channel's sends are passed, see dvcman_static_bridge_send. */
typedef struct
{
	drdynvcPlugin* drdynvc;
	UINT32 channelId;
} DVCMAN_STATIC_BRIDGE_TARGET;

/* [MS-RDPEDYC] 3.1.5.4.2: the static channel's data is sent on the dynamic channel that carries
 * it. Called for each message the static channel's plugin writes; one for a dynamic channel that
 * closed since is discarded. */
WINPR_ATTR_NODISCARD
static BOOL dvcman_static_bridge_send(void* custom, const BYTE* data, size_t length)
{
	const DVCMAN_STATIC_BRIDGE_TARGET* target = custom;
	WINPR_ASSERT(target);
	WINPR_ASSERT(target->drdynvc);

	if (length > UINT32_MAX)
		return FALSE;

	/* the reference keeps the channel, the table is not held while it writes */
	IWTSVirtualChannelManager* mgr = target->drdynvc->channel_mgr;
	DVCMAN_CHANNEL* channel = dvcman_get_channel_by_id(mgr, target->channelId, TRUE);
	if (!channel)
		return TRUE;
	dvcman_return_channel(mgr, channel);

	UINT rc = CHANNEL_RC_OK;
	if ((channel->state == DVC_CHANNEL_RUNNING) && channel->staticBridge)
		rc = dvcman_write_channel(&channel->iface, (ULONG)length, data, nullptr);
	dvcman_channel_unref(channel);
	return rc == CHANNEL_RC_OK;
}

/* One chunk for the static channel, with the Channel PDU Header flags and total length it would
 * have had there. A plugin that closed its static channel takes no data, which is then
 * discarded ([MS-RDPEDYC] 3.1.5.4.5). */
static void dvcman_static_bridge_deliver(DVCMAN_STATIC_BRIDGE* bridge, const BYTE* data,
                                         size_t length, UINT32 flags, size_t totalLength)
{
	WINPR_ASSERT(bridge);

	if ((length > 0) &&
	    !freerdp_channels_data_bridge(bridge->instance, bridge->staticChannelId, data, length, flags,
	                                  totalLength))
		WLog_DBG(TAG, "static channel %" PRIu16 " took no data, %" PRIuz " bytes discarded",
		         bridge->staticChannelId, length);
}

/* dvcman_receive_channel_data hands a bridge its chunks without this, see
 * dvcman_static_bridge_receive; anything else is one whole message. */
WINPR_ATTR_NODISCARD
static UINT dvcman_static_bridge_on_data(IWTSVirtualChannelCallback* pChannelCallback,
                                         wStream* data)
{
	WINPR_ASSERT(data);
	const size_t length = Stream_GetRemainingLength(data);
	dvcman_static_bridge_deliver((DVCMAN_STATIC_BRIDGE*)pChannelCallback, Stream_ConstPointer(data),
	                             length, CHANNEL_FLAG_FIRST | CHANNEL_FLAG_LAST, length);
	return CHANNEL_RC_OK;
}

/* [MS-RDPEDYC] 3.1.5.4.2: the data is not reassembled, each chunk of the data PDUs goes to the
 * static channel as it came so that its endpoint reassembles it. 3.1.5.4.4: CHANNEL_FLAG_FIRST
 * comes from a DATA_FIRST PDU or a DATA PDU with a whole message, CHANNEL_FLAG_LAST from the DATA
 * PDU that completes the message. */
WINPR_ATTR_NODISCARD
static UINT dvcman_static_bridge_receive(DVCMAN_CHANNEL* channel, wStream* data)
{
	WINPR_ASSERT(channel);
	WINPR_ASSERT(data);

	const size_t length = Stream_GetRemainingLength(data);
	UINT32 flags = CHANNEL_FLAG_FIRST | CHANNEL_FLAG_LAST;
	size_t totalLength = length;

	if (channel->bridgeFragmented)
	{
		if (length > channel->dvc_data_length - channel->bridgeReceived)
		{
			WLog_Print(channel->dvcman->drdynvc->log, WLOG_ERROR,
			           "data exceeding declared length!");
			channel->bridgeFragmented = FALSE;
			return ERROR_INVALID_DATA;
		}

		flags = (channel->bridgeReceived == 0) ? CHANNEL_FLAG_FIRST : 0;
		channel->bridgeReceived += (UINT32)length;
		totalLength = channel->dvc_data_length;
		channel->stats.fragmentsIn++;
		if (channel->bridgeReceived >= channel->dvc_data_length)
		{
			flags |= CHANNEL_FLAG_LAST;
			channel->bridgeFragmented = FALSE;
		}
	}
	if (flags & CHANNEL_FLAG_LAST)
		channel->stats.packetsIn++;

	dvcman_static_bridge_deliver((DVCMAN_STATIC_BRIDGE*)channel->channel_callback,
	                             Stream_ConstPointer(data), length, flags, totalLength);
	return CHANNEL_RC_OK;
}

WINPR_ATTR_NODISCARD
static UINT dvcman_static_bridge_on_close(IWTSVirtualChannelCallback* pChannelCallback)
{
	DVCMAN_STATIC_BRIDGE* bridge = (DVCMAN_STATIC_BRIDGE*)pChannelCallback;
	WINPR_ASSERT(bridge);

	/* Remove this bridge without restoring the original static transport.  Once Soft-Sync has
	 * moved a channel, [MS-RDPEDYC] 3.1.5.4.1 forbids using that static transport again. */
	if (bridge->target &&
	    !freerdp_channels_set_static_bridge(bridge->instance, bridge->staticChannelName, nullptr,
	                                        nullptr, bridge->target))
		WLog_DBG(TAG, "static channel %s is gone already", bridge->staticChannelName);
	free(bridge->pending);
	free(bridge);
	return CHANNEL_RC_OK;
}

/* [MS-RDPEDYC] 3.1.5.4.2: the static channel's sends move to the dynamic channel once the
 * Create Response is out, so none reaches the server ahead of it. */
static void dvcman_static_bridge_publish(drdynvcPlugin* drdynvc, DVCMAN_CHANNEL* channel)
{
	WINPR_ASSERT(drdynvc);
	WINPR_ASSERT(channel);

	if (!channel->staticBridge)
		return;
	DVCMAN_STATIC_BRIDGE* bridge = (DVCMAN_STATIC_BRIDGE*)channel->channel_callback;
	WINPR_ASSERT(bridge);
	void* target = bridge->pending;
	bridge->pending = nullptr;
	if (target && freerdp_channels_set_static_bridge(bridge->instance, bridge->staticChannelName,
	                                                 dvcman_static_bridge_send, free, target))
		bridge->target = target;
	else
	{
		WLog_Print(drdynvc->log, WLOG_WARN,
		           "static channel %s goes on sending on itself, the server may not read it",
		           bridge->staticChannelName);
		free(target);
	}
}

/* A bridge for a dynamic channel named like a joined static channel, nullptr for any other. */
WINPR_ATTR_NODISCARD
static DVCMAN_STATIC_BRIDGE* dvcman_static_bridge_new(drdynvcPlugin* drdynvc,
                                                      const char* ChannelName)
{
	WINPR_ASSERT(drdynvc);
	WINPR_ASSERT(ChannelName);

	/* the channel that carries the dynamic ones stays static (3.1.5.4.2) */
	if (_stricmp(ChannelName, DRDYNVC_SVC_CHANNEL_NAME) == 0)
		return nullptr;
	if (!drdynvc->rdpcontext || !drdynvc->rdpcontext->instance)
		return nullptr;

	/* only along with UDP multitransport: Soft-Sync, which the tunnelling goes with (3.1.5.4.1),
	 * is negotiated when both ends do it */
	const rdpSettings* settings = drdynvc->rdpcontext->settings;
	if (!settings || !freerdp_settings_get_bool(settings, FreeRDP_SupportMultitransport) ||
	    ((freerdp_settings_get_uint32(settings, FreeRDP_MultitransportFlags) &
	      SOFTSYNC_TCP_TO_UDP) == 0))
		return nullptr;

	freerdp* instance = drdynvc->rdpcontext->instance;
	const UINT16 id = freerdp_channels_get_id_by_name(instance, ChannelName);
	if (id == 0)
		return nullptr;

	DVCMAN_STATIC_BRIDGE* bridge = calloc(1, sizeof(DVCMAN_STATIC_BRIDGE));
	if (!bridge)
		return nullptr;
	bridge->iface.OnDataReceived = dvcman_static_bridge_on_data;
	bridge->iface.OnClose = dvcman_static_bridge_on_close;
	bridge->instance = instance;
	bridge->staticChannelId = id;
	(void)_snprintf(bridge->staticChannelName, sizeof(bridge->staticChannelName), "%s",
	                ChannelName);
	return bridge;
}
#endif

/**
 * Function description
 *
 * @return 0 on success, otherwise a Win32 error code
 */
WINPR_ATTR_NODISCARD
static DVCMAN_CHANNEL* dvcman_create_channel(drdynvcPlugin* drdynvc,
                                             IWTSVirtualChannelManager* pChannelMgr,
                                             UINT32 ChannelId, const char* ChannelName, UINT* res)
{
	BOOL bAccept = 0;
	DrdynvcClientContext* context = nullptr;
	DVCMAN* dvcman = (DVCMAN*)pChannelMgr;
	IWTSVirtualChannelCallback* pCallback = nullptr;

	WINPR_ASSERT(dvcman);
	WINPR_ASSERT(res);

	HashTable_Lock(dvcman->listeners);
	/* Refuse channels without a listener before registering anything, so a refused
	 * ChannelId leaves no state behind and the server may reuse it. */
	DVCMAN_LISTENER* listener =
	    (DVCMAN_LISTENER*)HashTable_GetItemValue(dvcman->listeners, ChannelName);
#if defined(WITH_RDPEUDP)
	/* or a static channel to carry */
	DVCMAN_STATIC_BRIDGE* bridge =
	    listener ? nullptr : dvcman_static_bridge_new(drdynvc, ChannelName);
	if (!listener && !bridge)
#else
	if (!listener)
#endif
	{
		HashTable_Unlock(dvcman->listeners);
		*res = ERROR_NOT_FOUND;
		return nullptr;
	}

	DVCMAN_CHANNEL* channel = dvcman_get_channel_by_id(pChannelMgr, ChannelId, FALSE);
	if (channel)
	{
		switch (channel->state)
		{
			case DVC_CHANNEL_RUNNING:
				WLog_Print(drdynvc->log, WLOG_ERROR,
				           "Protocol error: Duplicated ChannelId %" PRIu32 " (%s)!", ChannelId,
				           ChannelName);
				*res = CHANNEL_RC_ALREADY_OPEN;
				goto out;

			case DVC_CHANNEL_CLOSED:
			case DVC_CHANNEL_INIT:
			default:
			{
				WLog_Print(drdynvc->log, WLOG_ERROR, "not expecting a createChannel from state %s",
				           channel_state2str(channel->state));
				*res = CHANNEL_RC_INITIALIZATION_ERROR;
				goto out;
			}
		}
	}
	else
	{
		HashTable_Lock(dvcman->channelsById);
		if (HashTable_Count(dvcman->channelsById) >= DRDYNVC_MAX_CHANNELS)
		{
			WLog_Print(drdynvc->log, WLOG_ERROR,
			           "Too many open channels (%d), refusing ChannelId %" PRIu32 " (%s)!",
			           DRDYNVC_MAX_CHANNELS, ChannelId, ChannelName);
			*res = CHANNEL_RC_TOO_MANY_CHANNELS;
			goto out;
		}
		channel = dvcman_channel_new(drdynvc, pChannelMgr, ChannelId, ChannelName);
		if (!channel)
		{
			WLog_Print(drdynvc->log, WLOG_ERROR, "dvcman_channel_new failed!");
			*res = CHANNEL_RC_NO_MEMORY;
			goto out;
		}
	}

	if (!HashTable_Insert(dvcman->channelsById, &channel->channel_id, channel))
	{
		WLog_Print(drdynvc->log, WLOG_ERROR, "unable to register channel in our channel list");
		*res = ERROR_INTERNAL_ERROR;
		dvcman_channel_free(channel);
		channel = nullptr;
		goto out;
	}

	channel->iface.Write = dvcman_write_channel;
	channel->iface.Close = dvcman_close_channel_iface;
	bAccept = TRUE;

#if defined(WITH_RDPEUDP)
	if (bridge)
	{
		/* No OnChannelConnected: clients take the pInterface of a channel named like a static
		 * one for that channel's interface, and a bridge has none. */
		WLog_Print(drdynvc->log, WLOG_INFO,
		           "dynamic channel %" PRIu32 " carries the data of static channel %s",
		           channel->channel_id, ChannelName);
		channel->staticBridge = TRUE;
		channel->state = DVC_CHANNEL_RUNNING;
		channel->channel_callback = &bridge->iface;

		/* published once the Create Response is out, see dvcman_static_bridge_publish */
		DVCMAN_STATIC_BRIDGE_TARGET* target = calloc(1, sizeof(DVCMAN_STATIC_BRIDGE_TARGET));
		if (target)
		{
			target->drdynvc = drdynvc;
			target->channelId = channel->channel_id;
		}
		bridge->pending = target;
		bridge = nullptr;
		*res = CHANNEL_RC_OK;
		goto out;
	}
#endif

	*res = listener->listener_callback->OnNewChannelConnection(
	    listener->listener_callback, &channel->iface, nullptr, &bAccept, &pCallback);

	if (*res != CHANNEL_RC_OK)
	{
		WLog_Print(drdynvc->log, WLOG_ERROR,
		           "OnNewChannelConnection failed with error %" PRIu32 "!", *res);
		*res = ERROR_INTERNAL_ERROR;
		dvcman_channel_unref(channel);
		channel = nullptr;
		goto out;
	}

	if (!bAccept)
	{
		WLog_Print(drdynvc->log, WLOG_ERROR, "OnNewChannelConnection returned with bAccept FALSE!");
		*res = ERROR_INTERNAL_ERROR;
		dvcman_channel_unref(channel);
		channel = nullptr;
		goto out;
	}

	WLog_Print(drdynvc->log, WLOG_DEBUG, "listener %s created new channel %" PRIu32 "",
	           listener->channel_name, channel->channel_id);
	channel->state = DVC_CHANNEL_RUNNING;
	channel->channel_callback = pCallback;
	channel->pInterface = listener->iface.pInterface;
	context = dvcman->drdynvc->context;

	IFCALLRET(context->OnChannelConnected, *res, context, ChannelName, listener->iface.pInterface);
	if (*res != CHANNEL_RC_OK)
	{
		WLog_Print(drdynvc->log, WLOG_ERROR,
		           "context.OnChannelConnected failed with error %" PRIu32 "", *res);
	}

out:
	HashTable_Unlock(dvcman->listeners);
	HashTable_Unlock(dvcman->channelsById);
#if defined(WITH_RDPEUDP)
	free(bridge);
#endif

	return channel;
}

/**
 * Function description
 *
 * @return 0 on success, otherwise a Win32 error code
 */
WINPR_ATTR_NODISCARD
static UINT dvcman_open_channel(drdynvcPlugin* drdynvc, DVCMAN_CHANNEL* channel)
{
	UINT error = CHANNEL_RC_OK;

	WINPR_ASSERT(drdynvc);
	WINPR_ASSERT(channel);
	if (channel->state == DVC_CHANNEL_RUNNING)
	{
		IWTSVirtualChannelCallback* pCallback = channel->channel_callback;

		if (pCallback->OnOpen)
		{
			check_open_close_receive(channel);
			error = pCallback->OnOpen(pCallback);
			if (error)
			{
				WLog_Print(drdynvc->log, WLOG_ERROR, "OnOpen failed with error %" PRIu32 "!",
				           error);
				goto out;
			}
		}

		WLog_Print(drdynvc->log, WLOG_DEBUG, "open_channel: ChannelId %" PRIu32 "",
		           channel->channel_id);
	}

out:
	return error;
}

/**
 * Function description
 *
 * @return 0 on success, otherwise a Win32 error code
 */
WINPR_ATTR_NODISCARD
static UINT dvcman_receive_channel_data_first(DVCMAN_CHANNEL* channel, UINT32 length)
{
	WINPR_ASSERT(channel);
	WINPR_ASSERT(channel->dvcman);
#if defined(WITH_RDPEUDP)
	if (channel->staticBridge)
	{
		/* not reassembled here, see dvcman_static_bridge_receive */
		channel->dvc_data_length = length;
		channel->bridgeReceived = 0;
		channel->bridgeFragmented = TRUE;
		return CHANNEL_RC_OK;
	}
#endif
	if (channel->dvc_data)
		Stream_Release(channel->dvc_data);

	channel->dvc_data = StreamPool_Take(channel->dvcman->pool, 1600);

	if (!channel->dvc_data)
	{
		drdynvcPlugin* drdynvc = channel->dvcman->drdynvc;
		WLog_Print(drdynvc->log, WLOG_ERROR, "StreamPool_Take failed!");
		return CHANNEL_RC_NO_MEMORY;
	}

	channel->dvc_data_length = length;
	return CHANNEL_RC_OK;
}

/**
 * Function description
 *
 * @return 0 on success, otherwise a Win32 error code
 */
WINPR_ATTR_NODISCARD
static UINT dvcman_receive_channel_data(DVCMAN_CHANNEL* channel, wStream* data,
                                        WINPR_ATTR_UNUSED UINT32 ThreadingFlags)
{
	UINT status = CHANNEL_RC_OK;
	size_t dataSize = Stream_GetRemainingLength(data);

	WINPR_ASSERT(channel);
	WINPR_ASSERT(channel->dvcman);

	channel->stats.bytesIn += Stream_Length(data);
#if defined(WITH_RDPEUDP)
	if (channel->staticBridge)
		return dvcman_static_bridge_receive(channel, data);
#endif
	if (channel->dvc_data)
	{
		drdynvcPlugin* drdynvc = channel->dvcman->drdynvc;

		/* Fragmented data */
		if (Stream_GetPosition(channel->dvc_data) + dataSize > channel->dvc_data_length)
		{
			WLog_Print(drdynvc->log, WLOG_ERROR, "data exceeding declared length!");
			Stream_Release(channel->dvc_data);
			channel->dvc_data = nullptr;
			status = ERROR_INVALID_DATA;
			goto out;
		}
		if (!Stream_EnsureRemainingCapacity(channel->dvc_data, dataSize))
		{
			Stream_Release(channel->dvc_data);
			channel->dvc_data = nullptr;
			status = ERROR_INVALID_DATA;
			goto out;
		}

		Stream_Copy(data, channel->dvc_data, dataSize);
		channel->stats.fragmentsIn++;

		if (Stream_GetPosition(channel->dvc_data) >= channel->dvc_data_length)
		{
			Stream_SealLength(channel->dvc_data);
			Stream_ResetPosition(channel->dvc_data);

			status = dvcman_call_on_receive(channel, channel->dvc_data);
			Stream_Release(channel->dvc_data);
			channel->dvc_data = nullptr;
		}
	}
	else
		status = dvcman_call_on_receive(channel, data);

out:
	return status;
}

WINPR_ATTR_NODISCARD
static UINT8 drdynvc_write_variable_uint(wStream* s, UINT32 val)
{
	UINT8 cb = 0;

	if (val <= 0xFF)
	{
		cb = 0;
		Stream_Write_UINT8(s, (UINT8)val);
	}
	else if (val <= 0xFFFF)
	{
		cb = 1;
		Stream_Write_UINT16(s, (UINT16)val);
	}
	else
	{
		cb = 2;
		Stream_Write_UINT32(s, val);
	}

	return cb;
}

/**
 * Function description
 *
 * @return 0 on success, otherwise a Win32 error code
 */
WINPR_ATTR_NODISCARD
static UINT drdynvc_send(drdynvcPlugin* drdynvc, wStream* s, DVCMAN_CHANNEL_STATS* stats)
{
	UINT status = 0;

	if (!drdynvc)
		status = CHANNEL_RC_BAD_CHANNEL_HANDLE;
	else
	{
		const size_t len = Stream_GetPosition(s);

		if (stats)
			stats->bytesOut += len;

		WINPR_ASSERT(drdynvc->channelEntryPoints.pVirtualChannelWriteEx);
		status = drdynvc->channelEntryPoints.pVirtualChannelWriteEx(
		    drdynvc->InitHandle, drdynvc->OpenHandle, Stream_Buffer(s), (UINT32)len, s);
	}

	switch (status)
	{
		case CHANNEL_RC_OK:
			return CHANNEL_RC_OK;

		case CHANNEL_RC_NOT_CONNECTED:
			Stream_Release(s);
			return CHANNEL_RC_OK;

		case CHANNEL_RC_BAD_CHANNEL_HANDLE:
			Stream_Release(s);
			WLog_ERR(TAG, "VirtualChannelWriteEx failed with CHANNEL_RC_BAD_CHANNEL_HANDLE");
			return status;

		default:
			Stream_Release(s);
			WLog_Print(drdynvc->log, WLOG_ERROR,
			           "VirtualChannelWriteEx failed with %s [%08" PRIX32 "]",
			           WTSErrorToString(status), status);
			return status;
	}
}

/**
 * Ends the session over data of a tunnelled channel that can no longer be sent in order. The
 * client then reconnects, which is how the main connection handles a broken transport too.
 */
static void drdynvc_tunnel_abort(drdynvcPlugin* drdynvc, const char* why)
{
	WINPR_ASSERT(drdynvc);
	WINPR_ASSERT(why);

	WLog_Print(drdynvc->log, WLOG_ERROR, "%s, ending the session", why);
	if (!drdynvc->rdpcontext)
		return;
	freerdp_set_last_error_if_not(drdynvc->rdpcontext, FREERDP_ERROR_CONNECT_TRANSPORT_FAILED);
	(void)freerdp_abort_connect_context(drdynvc->rdpcontext);
}

/**
 * Sends a PDU of a channel the way that channel's data travels: on its multitransport tunnel,
 * or on the drdynvc static channel.
 *
 * A tunnel that is gone falls back to the static channel, and tunnelType is set to 0 so the
 * rest of the message follows. A continuation, a later fragment of a message whose start went
 * over the tunnel, cannot: on TCP it could overtake that start or be read without it.
 *
 * @return 0 on success, otherwise a Win32 error code
 */
WINPR_ATTR_NODISCARD
static UINT drdynvc_send_on(drdynvcPlugin* drdynvc, wStream* s, DVCMAN_CHANNEL_STATS* stats,
                            UINT32* tunnelType, BOOL continuation)
{
	WINPR_ASSERT(s);
	WINPR_ASSERT(tunnelType);
	if (drdynvc && (*tunnelType != 0))
	{
		const size_t len = Stream_GetPosition(s);
		if (freerdp_multitransport_send_dvc(drdynvc->rdpcontext, *tunnelType, Stream_Buffer(s),
		                                    len))
		{
			if (stats)
				stats->bytesOut += len;
			Stream_Release(s);
			return CHANNEL_RC_OK;
		}
		if (continuation)
		{
			Stream_Release(s);
			drdynvc_tunnel_abort(drdynvc, "the tunnel failed in the middle of a message");
			return ERROR_BROKEN_PIPE;
		}
		*tunnelType = 0;
	}
	return drdynvc_send(drdynvc, s, stats);
}

/**
 * Function description
 *
 * @return 0 on success, otherwise a Win32 error code
 */
WINPR_ATTR_NODISCARD
static UINT drdynvc_write_data(drdynvcPlugin* drdynvc, UINT32 ChannelId, UINT32 tunnelType,
                               const BYTE* data, UINT32 dataSize, BOOL* close,
                               DVCMAN_CHANNEL_STATS* stats)
{
	size_t pos = 0;
	UINT8 cbChId = 0;
	UINT8 cbLen = 0;
	UINT status = CHANNEL_RC_BAD_INIT_HANDLE;
	DVCMAN* dvcman = nullptr;

	if (!drdynvc)
		return CHANNEL_RC_BAD_CHANNEL_HANDLE;

	dvcman = (DVCMAN*)drdynvc->channel_mgr;
	WINPR_ASSERT(dvcman);

	/* All fragments of one message take the same way, so a message never starts on one
	 * transport and continues on the other. */
	if ((tunnelType != 0) &&
	    (freerdp_multitransport_get_tunnel_state(drdynvc->rdpcontext, tunnelType) !=
	     FREERDP_MULTITRANSPORT_TUNNEL_READY))
		tunnelType = 0;

	WLog_Print(drdynvc->log, WLOG_TRACE, "write_data: ChannelId=%" PRIu32 " size=%" PRIu32 "",
	           ChannelId, dataSize);
	wStream* data_out = StreamPool_Take(dvcman->pool, CHANNEL_CHUNK_LENGTH);

	if (!data_out)
	{
		WLog_Print(drdynvc->log, WLOG_ERROR, "StreamPool_Take failed!");
		return CHANNEL_RC_NO_MEMORY;
	}

	if (!Stream_SetPosition(data_out, 1))
	{
		Stream_Release(data_out);
		return ERROR_INVALID_DATA;
	}
	cbChId = drdynvc_write_variable_uint(data_out, ChannelId);
	pos = Stream_GetPosition(data_out);

	if (dataSize == 0)
	{
		/* TODO: shall treat that case with write(0) that do a close */
		*close = TRUE;
		Stream_Release(data_out);
	}
	else if (dataSize <= CHANNEL_CHUNK_LENGTH - pos)
	{
		Stream_ResetPosition(data_out);
		Stream_Write_UINT8(data_out, (DATA_PDU << 4) | cbChId);
		if (!Stream_SetPosition(data_out, pos))
		{
			Stream_Release(data_out);
			return ERROR_INVALID_DATA;
		}
		Stream_Write(data_out, data, dataSize);
		stats->packetsOut++;
		status = drdynvc_send_on(drdynvc, data_out, stats, &tunnelType, FALSE);
	}
	else
	{
		/* Fragment the data */
		cbLen = drdynvc_write_variable_uint(data_out, dataSize);
		pos = Stream_GetPosition(data_out);
		Stream_ResetPosition(data_out);

		const INT32 pdu = (DATA_FIRST_PDU << 4) | cbChId | (cbLen << 2);
		Stream_Write_UINT8(data_out, WINPR_ASSERTING_INT_CAST(UINT8, pdu));
		if (!Stream_SetPosition(data_out, pos))
		{
			Stream_Release(data_out);
			return ERROR_INVALID_DATA;
		}

		{
			WINPR_ASSERT(pos <= CHANNEL_CHUNK_LENGTH);
			const uint32_t chunkLength =
			    CHANNEL_CHUNK_LENGTH - WINPR_ASSERTING_INT_CAST(uint32_t, pos);
			Stream_Write(data_out, data, chunkLength);

			data += chunkLength;
			dataSize -= chunkLength;
		}
		if (dataSize > 0)
			stats->fragmentsOut++;

		status = drdynvc_send_on(drdynvc, data_out, stats, &tunnelType, FALSE);

		while (status == CHANNEL_RC_OK && dataSize > 0)
		{
			data_out = StreamPool_Take(dvcman->pool, CHANNEL_CHUNK_LENGTH);

			if (!data_out)
			{
				WLog_Print(drdynvc->log, WLOG_ERROR, "StreamPool_Take failed!");
				return CHANNEL_RC_NO_MEMORY;
			}

			if (!Stream_SetPosition(data_out, 1))
			{
				Stream_Release(data_out);
				return ERROR_INVALID_DATA;
			}

			cbChId = drdynvc_write_variable_uint(data_out, ChannelId);
			pos = Stream_GetPosition(data_out);
			Stream_ResetPosition(data_out);
			Stream_Write_UINT8(data_out, (DATA_PDU << 4) | cbChId);
			if (!Stream_SetPosition(data_out, pos))
			{
				Stream_Release(data_out);
				return ERROR_INVALID_DATA;
			}

			uint32_t chunkLength = dataSize;

			WINPR_ASSERT(pos <= CHANNEL_CHUNK_LENGTH);
			const uint32_t clen = CHANNEL_CHUNK_LENGTH - WINPR_ASSERTING_INT_CAST(uint32_t, pos);
			if (chunkLength > clen)
			{
				stats->fragmentsOut++;
				chunkLength = clen;
			}
			else
				stats->packetsOut++;

			Stream_Write(data_out, data, chunkLength);
			data += chunkLength;
			dataSize -= chunkLength;

			status = drdynvc_send_on(drdynvc, data_out, stats, &tunnelType, TRUE);
		}
	}

	if (status != CHANNEL_RC_OK)
	{
		WLog_Print(drdynvc->log, WLOG_ERROR, "VirtualChannelWriteEx failed with %s [%08" PRIX32 "]",
		           WTSErrorToString(status), status);
		return status;
	}

	return CHANNEL_RC_OK;
}

/**
 * Function description
 *
 * @return 0 on success, otherwise a Win32 error code
 */
WINPR_ATTR_NODISCARD
static UINT drdynvc_send_capability_response(drdynvcPlugin* drdynvc)
{
	UINT status = 0;
	wStream* s = nullptr;
	DVCMAN* dvcman = nullptr;

	if (!drdynvc)
		return CHANNEL_RC_BAD_CHANNEL_HANDLE;

	dvcman = (DVCMAN*)drdynvc->channel_mgr;
	WINPR_ASSERT(dvcman);

	WLog_Print(drdynvc->log, WLOG_TRACE, "capability_response");
	s = StreamPool_Take(dvcman->pool, 4);

	if (!s)
	{
		WLog_Print(drdynvc->log, WLOG_ERROR, "Stream_New failed!");
		return CHANNEL_RC_NO_MEMORY;
	}

	Stream_Write_UINT16(s, 0x0050); /* Cmd+Sp+cbChId+Pad. Note: MSTSC sends 0x005c */
	Stream_Write_UINT16(s, drdynvc->version);
	status = drdynvc_send(drdynvc, s, nullptr);

	if (status != CHANNEL_RC_OK)
	{
		WLog_Print(drdynvc->log, WLOG_ERROR, "VirtualChannelWriteEx failed with %s [%08" PRIX32 "]",
		           WTSErrorToString(status), status);
	}

	return status;
}

/**
 * Function description
 *
 * @return 0 on success, otherwise a Win32 error code
 */
WINPR_ATTR_NODISCARD
static UINT drdynvc_process_capability_request(drdynvcPlugin* drdynvc, int Sp, int cbChId,
                                               wStream* s)
{
	UINT status = 0;

	if (!drdynvc)
		return CHANNEL_RC_BAD_INIT_HANDLE;

	if (!Stream_CheckAndLogRequiredLength(TAG, s, 3))
		return ERROR_INVALID_DATA;

	WLog_Print(drdynvc->log, WLOG_TRACE, "capability_request Sp=%d cbChId=%d", Sp, cbChId);
	Stream_Seek(s, 1); /* pad */
	const UINT16 version = Stream_Get_UINT16(s);
	if (version == 0)
	{
		WLog_Print(drdynvc->log, WLOG_ERROR, "capability request with version 0");
		return ERROR_INVALID_DATA;
	}

	/* The server names its maximum, the answer must not exceed what this client
	 * supports ([MS-RDPEDYC] 1.7). A newer server can still use version 3. */
	drdynvc->version = version;
	if (drdynvc->version > DRDYNVC_CLIENT_MAX_VERSION)
		drdynvc->version = DRDYNVC_CLIENT_MAX_VERSION;

	/* RDP8 servers offer version 3, though Microsoft forgot to document it
	 * in their early documents.  It behaves the same as version 2.
	 */
	if ((version == 2) || (version == 3))
	{
		if (!Stream_CheckAndLogRequiredLength(TAG, s, 8))
			return ERROR_INVALID_DATA;

		Stream_Read_UINT16(s, drdynvc->PriorityCharge0);
		Stream_Read_UINT16(s, drdynvc->PriorityCharge1);
		Stream_Read_UINT16(s, drdynvc->PriorityCharge2);
		Stream_Read_UINT16(s, drdynvc->PriorityCharge3);
	}

	status = drdynvc_send_capability_response(drdynvc);
	drdynvc->state = DRDYNVC_STATE_READY;
	return status;
}

WINPR_ATTR_NODISCARD
static UINT32 drdynvc_cblen_to_bytes(int cbLen)
{
	switch (cbLen)
	{
		case 0:
			return 1;

		case 1:
			return 2;

		default:
			return 4;
	}
}

WINPR_ATTR_NODISCARD
static UINT32 drdynvc_read_variable_uint(wStream* s, int cbLen)
{
	UINT32 val = 0;

	switch (cbLen)
	{
		case 0:
			Stream_Read_UINT8(s, val);
			break;

		case 1:
			Stream_Read_UINT16(s, val);
			break;

		default:
			Stream_Read_UINT32(s, val);
			break;
	}

	return val;
}

/**
 * Function description
 *
 * @return 0 on success, otherwise a Win32 error code
 */
WINPR_ATTR_NODISCARD
static UINT drdynvc_process_create_request(drdynvcPlugin* drdynvc, UINT8 Sp, UINT8 cbChId,
                                           wStream* s, UINT32 tunnelType)
{
	UINT status = 0;
	wStream* data_out = nullptr;
	UINT channel_status = 0;
	DVCMAN* dvcman = nullptr;
	DVCMAN_CHANNEL* channel = nullptr;
	INT32 retStatus = 0;

	WINPR_UNUSED(Sp);
	if (!drdynvc)
		return CHANNEL_RC_BAD_CHANNEL_HANDLE;

	dvcman = (DVCMAN*)drdynvc->channel_mgr;
	WINPR_ASSERT(dvcman);

	if (drdynvc->state == DRDYNVC_STATE_CAPABILITIES)
	{
		/**
		 * For some reason the server does not always send the
		 * capabilities pdu as it should. When this happens,
		 * send a capabilities response.
		 */
		drdynvc->version = 3;

		if ((status = drdynvc_send_capability_response(drdynvc)))
		{
			WLog_Print(drdynvc->log, WLOG_ERROR, "drdynvc_send_capability_response failed!");
			return status;
		}

		drdynvc->state = DRDYNVC_STATE_READY;
	}

	if (!Stream_CheckAndLogRequiredLength(TAG, s, drdynvc_cblen_to_bytes(cbChId)))
		return ERROR_INVALID_DATA;

	const UINT32 ChannelId = drdynvc_read_variable_uint(s, cbChId);
	const size_t pos = Stream_GetPosition(s);
	const char* name = Stream_ConstPointer(s);
	const size_t length = Stream_GetRemainingLength(s);

	if (strnlen(name, length) >= length)
		return ERROR_INVALID_DATA;

	WLog_Print(drdynvc->log, WLOG_DEBUG,
	           "process_create_request: ChannelId=%" PRIu32 " ChannelName=%s", ChannelId, name);

	data_out = StreamPool_Take(dvcman->pool, pos + 4);
	if (!data_out)
	{
		WLog_Print(drdynvc->log, WLOG_ERROR, "StreamPool_Take failed!");
		return CHANNEL_RC_NO_MEMORY;
	}

	Stream_Write_UINT8(data_out, (CREATE_REQUEST_PDU << 4) | cbChId);
	if (!Stream_SetPosition(s, 1))
		return ERROR_INVALID_DATA;
	Stream_Copy(s, data_out, pos - 1);

	channel =
	    dvcman_create_channel(drdynvc, drdynvc->channel_mgr, ChannelId, name, &channel_status);
	switch (channel_status)
	{
		case CHANNEL_RC_OK:
			WLog_Print(drdynvc->log, WLOG_DEBUG, "channel created");
			retStatus = 0;
			break;
		case CHANNEL_RC_NO_MEMORY:
			WLog_Print(drdynvc->log, WLOG_DEBUG, "not enough memory for channel creation");
			retStatus = STATUS_NO_MEMORY;
			break;
		case ERROR_NOT_FOUND:
			WLog_Print(drdynvc->log, WLOG_DEBUG, "no listener for '%s'", name);
			retStatus = STATUS_NOT_FOUND; /* same code used by mstsc, STATUS_UNSUCCESSFUL */
			break;
		default:
			WLog_Print(drdynvc->log, WLOG_DEBUG, "channel creation error");
			retStatus = STATUS_UNSUCCESSFUL; /* same code used by mstsc, STATUS_UNSUCCESSFUL */
			break;
	}
	Stream_Write_INT32(data_out, retStatus);

	/* A channel created on a tunnel is read there by the server, so it is answered there. */
	if (channel && (channel_status == CHANNEL_RC_OK))
		dvcman_channel_set_tunnel(channel, tunnelType);
	UINT32 responseTunnel = tunnelType;
	status = drdynvc_send_on(drdynvc, data_out, nullptr, &responseTunnel, FALSE);
	if (status != CHANNEL_RC_OK)
	{
		WLog_Print(drdynvc->log, WLOG_ERROR, "VirtualChannelWriteEx failed with %s [%08" PRIX32 "]",
		           WTSErrorToString(status), status);
		if (channel_status == CHANNEL_RC_OK)
			dvcman_channel_unref(channel);
		return status;
	}

	if (channel_status == CHANNEL_RC_OK)
	{
#if defined(WITH_RDPEUDP)
		dvcman_static_bridge_publish(drdynvc, channel);
#endif
		if ((status = dvcman_open_channel(drdynvc, channel)))
		{
			WLog_Print(drdynvc->log, WLOG_ERROR,
			           "dvcman_open_channel failed with error %" PRIu32 "!", status);
			return status;
		}
	}

	return status;
}

/**
 * Function description
 *
 * @return 0 on success, otherwise a Win32 error code
 */
WINPR_ATTR_NODISCARD
static UINT drdynvc_process_data_first(drdynvcPlugin* drdynvc, int Sp, int cbChId, wStream* s,
                                       BOOL compressed, UINT32 ThreadingFlags, UINT32 tunnelType)
{
	WINPR_ASSERT(drdynvc);
	if (!Stream_CheckAndLogRequiredLength(
	        TAG, s, drdynvc_cblen_to_bytes(cbChId) + drdynvc_cblen_to_bytes(Sp)))
		return ERROR_INVALID_DATA;

	UINT32 ChannelId = drdynvc_read_variable_uint(s, cbChId);
	UINT32 Length = drdynvc_read_variable_uint(s, Sp);
	WLog_Print(drdynvc->log, WLOG_TRACE,
	           "process_data_first: Sp=%d cbChId=%d, ChannelId=%" PRIu32 " Length=%" PRIu32 "", Sp,
	           cbChId, ChannelId, Length);

	DVCMAN_CHANNEL* channel = dvcman_get_channel_by_id(drdynvc->channel_mgr, ChannelId, TRUE);
	if (!channel)
	{
		/**
		 * Windows Server 2012 R2 can send some messages over
		 * Microsoft::Windows::RDS::Geometry::v08.01 even if the dynamic virtual channel wasn't
		 * registered on our side. Ignoring it works.
		 */
		WLog_Print(drdynvc->log, WLOG_ERROR, "ChannelId %" PRIu32 " not found!", ChannelId);
		return CHANNEL_RC_OK;
	}

	UINT status = CHANNEL_RC_OK;
	BOOL shouldFree = FALSE;
	if (tunnelType != 0)
		dvcman_channel_set_tunnel(channel, tunnelType);
	if (channel->state != DVC_CHANNEL_RUNNING)
		goto out;

	if (compressed)
	{
		BYTE* data = nullptr;
		UINT32 dataSize = 0;
		if (zgfx_decompress(channel->decompressor, Stream_Pointer(s),
		                    WINPR_ASSERTING_INT_CAST(UINT32, Stream_GetRemainingLength(s)), &data,
		                    &dataSize, 0) < 0)
		{
			status = ERROR_INVALID_DATA;
			WLog_Print(drdynvc->log, WLOG_ERROR, "error de-compressing first packet");
			goto out;
		}

		if (dataSize == 0)
		{
			status = ERROR_INVALID_DATA;
			WLog_Print(drdynvc->log, WLOG_ERROR, "error de-compressing first packet");
			free(data);
			goto out;
		}

		s = Stream_New(data, dataSize);
		if (!s)
		{
			status = CHANNEL_RC_NO_MEMORY;
			WLog_Print(drdynvc->log, WLOG_ERROR, "error allocating new Stream(len=%" PRIu32 ")",
			           dataSize);
			free(data);
			goto out;
		}
		shouldFree = TRUE;
	}

	status = dvcman_receive_channel_data_first(channel, Length);

	if (status == CHANNEL_RC_OK)
		status = dvcman_receive_channel_data(channel, s, ThreadingFlags);

	if (status != CHANNEL_RC_OK)
		status = dvcman_channel_close(channel, FALSE, FALSE);

out:
	if (shouldFree)
		Stream_Free(s, TRUE);
	dvcman_channel_unref(channel);
	dvcman_return_channel(drdynvc->channel_mgr, channel);
	return status;
}

/**
 * Function description
 *
 * @return 0 on success, otherwise a Win32 error code
 */
WINPR_ATTR_NODISCARD
static UINT drdynvc_process_data(drdynvcPlugin* drdynvc, int Sp, int cbChId, wStream* s,
                                 BOOL compressed, UINT32 ThreadingFlags, UINT32 tunnelType)
{
	WINPR_ASSERT(drdynvc);
	if (!Stream_CheckAndLogRequiredLength(TAG, s, drdynvc_cblen_to_bytes(cbChId)))
		return ERROR_INVALID_DATA;

	UINT32 ChannelId = drdynvc_read_variable_uint(s, cbChId);
	WLog_Print(drdynvc->log, WLOG_TRACE, "process_data: Sp=%d cbChId=%d, ChannelId=%" PRIu32 "", Sp,
	           cbChId, ChannelId);

	DVCMAN_CHANNEL* channel = dvcman_get_channel_by_id(drdynvc->channel_mgr, ChannelId, TRUE);
	if (!channel)
	{
		/**
		 * Windows Server 2012 R2 can send some messages over
		 * Microsoft::Windows::RDS::Geometry::v08.01 even if the dynamic virtual channel wasn't
		 * registered on our side. Ignoring it works.
		 */
		WLog_Print(drdynvc->log, WLOG_ERROR, "ChannelId %" PRIu32 " not found!", ChannelId);
		return CHANNEL_RC_OK;
	}

	BOOL shouldFree = FALSE;
	UINT status = CHANNEL_RC_OK;
	if (tunnelType != 0)
		dvcman_channel_set_tunnel(channel, tunnelType);
	if (channel->state != DVC_CHANNEL_RUNNING)
		goto out;

	if (compressed)
	{
		BYTE* data = nullptr;
		UINT32 dataSize = 0;

		if (zgfx_decompress(channel->decompressor, Stream_Pointer(s),
		                    WINPR_ASSERTING_INT_CAST(UINT32, Stream_GetRemainingLength(s)), &data,
		                    &dataSize, 0) < 0)
		{
			status = ERROR_INVALID_DATA;
			WLog_Print(drdynvc->log, WLOG_ERROR, "error de-compressing data packet");
			free(data);
			goto out;
		}

		if (dataSize == 0)
		{
			status = ERROR_INVALID_DATA;
			WLog_Print(drdynvc->log, WLOG_ERROR, "error de-compressing data packet");
			free(data);
			goto out;
		}

		s = Stream_New(data, dataSize);
		if (!s)
		{
			status = CHANNEL_RC_NO_MEMORY;
			WLog_Print(drdynvc->log, WLOG_ERROR, "error allocating new Stream(len=%" PRIu32 ")",
			           dataSize);
			free(data);
			goto out;
		}
		shouldFree = TRUE;
	}

	status = dvcman_receive_channel_data(channel, s, ThreadingFlags);
	if (status != CHANNEL_RC_OK)
		status = dvcman_channel_close(channel, FALSE, FALSE);

out:
	if (shouldFree)
		Stream_Free(s, TRUE);
	dvcman_channel_unref(channel);
	dvcman_return_channel(drdynvc->channel_mgr, channel);
	return status;
}

/**
 * Function description
 *
 * @return 0 on success, otherwise a Win32 error code
 */
WINPR_ATTR_NODISCARD
static UINT drdynvc_process_close_request(drdynvcPlugin* drdynvc, int Sp, int cbChId, wStream* s,
                                          UINT32 tunnelType)
{
	UINT32 ChannelId = 0;
	DVCMAN_CHANNEL* channel = nullptr;

	WINPR_ASSERT(drdynvc);
	if (!Stream_CheckAndLogRequiredLength(TAG, s, drdynvc_cblen_to_bytes(cbChId)))
		return ERROR_INVALID_DATA;

	ChannelId = drdynvc_read_variable_uint(s, cbChId);
	WLog_Print(drdynvc->log, WLOG_DEBUG,
	           "process_close_request: Sp=%d cbChId=%d, ChannelId=%" PRIu32 "", Sp, cbChId,
	           ChannelId);

	channel = dvcman_get_channel_by_id(drdynvc->channel_mgr, ChannelId, TRUE);
	if (!channel)
	{
		WLog_Print(drdynvc->log, WLOG_ERROR, "dvcman_close_request channel %" PRIu32 " not present",
		           ChannelId);
		return CHANNEL_RC_OK;
	}

	if (tunnelType != 0)
		dvcman_channel_set_tunnel(channel, tunnelType);
	dvcman_channel_close(channel, TRUE, FALSE);
	dvcman_channel_unref(channel);
	dvcman_return_channel(drdynvc->channel_mgr, channel);
	return CHANNEL_RC_OK;
}

WINPR_ATTR_NODISCARD
static BOOL drdynvc_soft_sync_negotiated(drdynvcPlugin* drdynvc)
{
	WINPR_ASSERT(drdynvc);
	if (!drdynvc->rdpcontext)
		return FALSE;
	const UINT32 flags =
	    freerdp_settings_get_uint32(drdynvc->rdpcontext->settings, FreeRDP_MultitransportFlags);
	return (flags & SOFTSYNC_TCP_TO_UDP) != 0;
}

WINPR_ATTR_NODISCARD
static UINT drdynvc_order_recv(drdynvcPlugin* drdynvc, wStream* s, UINT32 ThreadingFlags,
                               UINT32 tunnelType);

static void drdynvc_tunnel_backlog_clear(drdynvcPlugin* drdynvc)
{
	WINPR_ASSERT(drdynvc);
	for (size_t x = 0; x < drdynvc->tunnelBacklogCount; x++)
		Stream_Release(drdynvc->tunnelBacklog[x]);
	drdynvc->tunnelBacklogCount = 0;
}

/* Hands up tunnel data that arrived before the Soft-Sync Request, in arrival order. The backlog
 * is taken out first, so a PDU handed up that leads back here finds it empty instead of entries
 * this loop has handed up already. */
WINPR_ATTR_NODISCARD
static UINT drdynvc_tunnel_backlog_flush(drdynvcPlugin* drdynvc)
{
	WINPR_ASSERT(drdynvc);

	wStream** backlog = drdynvc->tunnelBacklog;
	UINT32* types = drdynvc->tunnelBacklogTypes;
	const size_t count = drdynvc->tunnelBacklogCount;
	drdynvc->tunnelBacklog = nullptr;
	drdynvc->tunnelBacklogTypes = nullptr;
	drdynvc->tunnelBacklogCount = 0;
	drdynvc->tunnelBacklogCapacity = 0;

	UINT error = CHANNEL_RC_OK;
	for (size_t x = 0; x < count; x++)
	{
		const UINT rc = drdynvc_order_recv(drdynvc, backlog[x], TRUE, types[x]);
		Stream_Release(backlog[x]);
		if (rc != CHANNEL_RC_OK)
			error = rc;
	}
	free((void*)backlog);
	free(types);
	return error;
}

WINPR_ATTR_NODISCARD
static BOOL drdynvc_tunnel_backlog_add(drdynvcPlugin* drdynvc, wStream* s, UINT32 tunnelType)
{
	WINPR_ASSERT(drdynvc);
	WINPR_ASSERT(s);

	if (drdynvc->tunnelBacklogCount == drdynvc->tunnelBacklogCapacity)
	{
		/* bounded by DRDYNVC_MAX_TUNNEL_BACKLOG, checked anyway */
		if (drdynvc->tunnelBacklogCapacity > SIZE_MAX / 2 / sizeof(wStream*))
			return FALSE;
		const size_t capacity =
		    (drdynvc->tunnelBacklogCapacity == 0) ? 32 : drdynvc->tunnelBacklogCapacity * 2;
		wStream** streams =
		    (wStream**)realloc((void*)drdynvc->tunnelBacklog, capacity * sizeof(wStream*));
		if (!streams)
			return FALSE;
		drdynvc->tunnelBacklog = streams;
		UINT32* types = realloc(drdynvc->tunnelBacklogTypes, capacity * sizeof(UINT32));
		if (!types)
			return FALSE;
		drdynvc->tunnelBacklogTypes = types;
		drdynvc->tunnelBacklogCapacity = capacity;
	}
	drdynvc->tunnelBacklog[drdynvc->tunnelBacklogCount] = s;
	drdynvc->tunnelBacklogTypes[drdynvc->tunnelBacklogCount] = tunnelType;
	drdynvc->tunnelBacklogCount++;
	return TRUE;
}

/**
 * A PDU that arrived on a multitransport tunnel. Takes ownership of the stream.
 *
 * [MS-RDPEDYC] 3.2.5.3.1: the client must not read dynamic channel data from a tunnel before it
 * has the Soft-Sync Request, which tells it the server has flushed those channels on TCP. Data
 * that overtakes the request on the faster path waits for it.
 */
WINPR_ATTR_NODISCARD
static UINT drdynvc_receive_tunnel_pdu(drdynvcPlugin* drdynvc, wStream* s, UINT32 tunnelType)
{
	WINPR_ASSERT(drdynvc);
	WINPR_ASSERT(s);

	if (drdynvc_soft_sync_negotiated(drdynvc) && !drdynvc->softSyncDone)
	{
		/* Reading on without the request would interleave tunnel and TCP data in no defined
		 * order, so a server that never sends it ends the session. */
		if (drdynvc->tunnelBacklogCount >= DRDYNVC_MAX_TUNNEL_BACKLOG)
		{
			Stream_Release(s);
			drdynvc_tunnel_backlog_clear(drdynvc);
			drdynvc_tunnel_abort(drdynvc,
			                     "no Soft-Sync Request after the tunnel backlog filled up");
			return ERROR_INVALID_DATA;
		}
		if (!drdynvc_tunnel_backlog_add(drdynvc, s, tunnelType))
		{
			/* acknowledged to the server already, dropping it leaves a hole in the stream */
			Stream_Release(s);
			drdynvc_tunnel_abort(drdynvc, "no memory to hold tunnel data until the Soft-Sync");
			return CHANNEL_RC_NO_MEMORY;
		}
		return CHANNEL_RC_OK;
	}

	const UINT error = drdynvc_order_recv(drdynvc, s, TRUE, tunnelType);
	Stream_Release(s);
	return error;
}

/* Moves a channel's data to a tunnel, if the channel exists. The lookup and the move happen under
 * the channel table's lock, so the channel cannot go away in between. */
static void dvcman_move_channel_to_tunnel(drdynvcPlugin* drdynvc, UINT32 channelId,
                                          UINT32 tunnelType)
{
	WINPR_ASSERT(drdynvc);
	DVCMAN* dvcman = (DVCMAN*)drdynvc->channel_mgr;
	WINPR_ASSERT(dvcman);

	HashTable_Lock(dvcman->channelsById);
	DVCMAN_CHANNEL* channel = HashTable_GetItemValue(dvcman->channelsById, &channelId);
	if (channel)
	{
		dvcman_channel_set_tunnel(channel, tunnelType);
		WLog_Print(drdynvc->log, WLOG_DEBUG,
		           "channel %" PRIu32 " (%s) moves to tunnel 0x%08" PRIx32, channelId,
		           channel->channel_name, tunnelType);
	}
	HashTable_Unlock(dvcman->channelsById);
}

WINPR_ATTR_NODISCARD
static UINT drdynvc_send_soft_sync_response(drdynvcPlugin* drdynvc, const UINT32* tunnels,
                                            UINT32 count)
{
	WINPR_ASSERT(drdynvc);
	WINPR_ASSERT(tunnels || (count == 0));
	DVCMAN* dvcman = (DVCMAN*)drdynvc->channel_mgr;
	WINPR_ASSERT(dvcman);

	/* count is the number of tunnels we accept, never a value from the wire */
	if (count > DRDYNVC_MAX_SOFT_SYNC_TUNNELS)
		return ERROR_INVALID_PARAMETER;
	wStream* s = StreamPool_Take(dvcman->pool, 6 + sizeof(UINT32) * count);
	if (!s)
		return CHANNEL_RC_NO_MEMORY;

	/* [MS-RDPEDYC] 2.2.5.2 DYNVC_SOFT_SYNC_RESPONSE */
	Stream_Write_UINT8(s, SOFT_SYNC_RESPONSE_PDU << 4);
	Stream_Write_UINT8(s, 0); /* Pad */
	Stream_Write_UINT32(s, count);
	for (UINT32 x = 0; x < count; x++)
		Stream_Write_UINT32(s, tunnels[x]);

	/* always on the drdynvc static channel */
	return drdynvc_send(drdynvc, s, nullptr);
}

/**
 * [MS-RDPEDYC] 2.2.5.1 DYNVC_SOFT_SYNC_REQUEST, positioned after the header byte.
 */
WINPR_ATTR_NODISCARD
static UINT drdynvc_process_soft_sync_request(drdynvcPlugin* drdynvc, wStream* s)
{
	WINPR_ASSERT(drdynvc);
	WINPR_ASSERT(s);

	/* the header byte was read already */
	const size_t position = Stream_GetPosition(s);
	if (position < 1)
		return ERROR_INVALID_DATA;
	const size_t start = position - 1;
	if (!Stream_CheckAndLogRequiredLength(TAG, s, 9))
		return ERROR_INVALID_DATA;

	Stream_Seek_UINT8(s); /* Pad */
	const UINT32 length = Stream_Get_UINT32(s);
	const UINT16 flags = Stream_Get_UINT16(s);
	const UINT16 numberOfTunnels = Stream_Get_UINT16(s);

	/* Windows counts Length from the Length field on, the header byte and Pad are not in it. The
	 * channel lists must fit in it, nothing after it belongs to them. */
	const size_t total = Stream_Length(s);
	if ((total < start) || (total - start < 2))
		return ERROR_INVALID_DATA;
	const size_t available = total - start - 2;
	if ((length < 8) || (length > available))
	{
		WLog_Print(drdynvc->log, WLOG_ERROR,
		           "Soft-Sync Request Length %" PRIu32 " with %" PRIuz " bytes present", length,
		           available);
		return ERROR_INVALID_DATA;
	}
	/* length <= available, so the request ends inside the stream */
	if (!Stream_SetLength(s, total - (available - length)))
		return ERROR_INVALID_DATA;

	WLog_Print(drdynvc->log, WLOG_DEBUG,
	           "Soft-Sync Request: flags 0x%04" PRIx16 ", %" PRIu16 " tunnel(s)", flags,
	           numberOfTunnels);

	/* [MS-RDPEDYC] 2.2.5.1: SOFT_SYNC_TCP_FLUSHED must be set. Without it the server has not
	 * said its TCP data for these channels is out, so none of them moves: an empty response
	 * keeps them all on TCP. */
	if (!(flags & SOFT_SYNC_TCP_FLUSHED))
	{
		WLog_Print(drdynvc->log, WLOG_WARN,
		           "Soft-Sync Request without SOFT_SYNC_TCP_FLUSHED, channels stay on TCP");
		const UINT error = drdynvc_send_soft_sync_response(drdynvc, nullptr, 0);
		if (error != CHANNEL_RC_OK)
			return error;
		drdynvc->softSyncDone = TRUE;
		return drdynvc_tunnel_backlog_flush(drdynvc);
	}

	const size_t lists = Stream_GetPosition(s);

	/* A tunnel that is still being set up gets its answer once it is up, or has failed. The
	 * response must not name a tunnel before the Initiate Multitransport Response for it went
	 * out ([MS-RDPEDYC] 3.2.5.3.2). */
	if (flags & SOFT_SYNC_CHANNEL_LIST_PRESENT)
	{
		for (UINT16 x = 0; x < numberOfTunnels; x++)
		{
			if (!Stream_CheckAndLogRequiredLength(TAG, s, 6))
				return ERROR_INVALID_DATA;
			const UINT32 tunnelType = Stream_Get_UINT32(s);
			const UINT16 count = Stream_Get_UINT16(s);
			if (!Stream_CheckAndLogRequiredLengthOfSize(TAG, s, count, sizeof(UINT32)))
				return ERROR_INVALID_DATA;
			Stream_Seek(s, 4ull * count);

			if (freerdp_multitransport_get_tunnel_state(drdynvc->rdpcontext, tunnelType) ==
			    FREERDP_MULTITRANSPORT_TUNNEL_PENDING)
			{
				WLog_Print(drdynvc->log, WLOG_DEBUG,
				           "tunnel 0x%08" PRIx32 " is not up yet, answering Soft-Sync later",
				           tunnelType);
				const size_t size = Stream_Length(s) - start;
				Stream_Free(drdynvc->pendingSoftSync, TRUE);
				drdynvc->pendingSoftSync = Stream_New(nullptr, size);
				if (!drdynvc->pendingSoftSync)
					return CHANNEL_RC_NO_MEMORY;
				Stream_Write(drdynvc->pendingSoftSync, Stream_Buffer(s) + start, size);
				Stream_SealLength(drdynvc->pendingSoftSync);
				return CHANNEL_RC_OK;
			}
		}
	}

	UINT32 accepted[DRDYNVC_MAX_SOFT_SYNC_TUNNELS] = WINPR_C_ARRAY_INIT;
	UINT32 acceptedCount = 0;
	if (!Stream_SetPosition(s, lists))
		return ERROR_INVALID_DATA;

	if (flags & SOFT_SYNC_CHANNEL_LIST_PRESENT)
	{
		for (UINT16 x = 0; x < numberOfTunnels; x++)
		{
			const UINT32 tunnelType = Stream_Get_UINT32(s);
			const UINT16 count = Stream_Get_UINT16(s);
			const BOOL ready =
			    freerdp_multitransport_get_tunnel_state(drdynvc->rdpcontext, tunnelType) ==
			    FREERDP_MULTITRANSPORT_TUNNEL_READY;

			for (UINT16 y = 0; y < count; y++)
			{
				const UINT32 channelId = Stream_Get_UINT32(s);
				if (ready)
					dvcman_move_channel_to_tunnel(drdynvc, channelId, tunnelType);
			}

			if (ready && (acceptedCount < ARRAYSIZE(accepted)))
			{
				BOOL known = FALSE;
				for (UINT32 z = 0; z < acceptedCount; z++)
					known |= (accepted[z] == tunnelType);
				if (!known)
					accepted[acceptedCount++] = tunnelType;
			}
		}
	}
	else if (freerdp_multitransport_get_tunnel_state(drdynvc->rdpcontext, TUNNELTYPE_UDPFECR) ==
	         FREERDP_MULTITRANSPORT_TUNNEL_READY)
	{
		accepted[acceptedCount++] = TUNNELTYPE_UDPFECR;
	}

	WLog_Print(drdynvc->log, WLOG_INFO,
	           "Soft-Sync: %" PRIu32 " tunnel(s) will carry dynamic channel data", acceptedCount);

	const UINT error = drdynvc_send_soft_sync_response(drdynvc, accepted, acceptedCount);
	if (error != CHANNEL_RC_OK)
		return error;

	drdynvc->softSyncDone = TRUE;
	return drdynvc_tunnel_backlog_flush(drdynvc);
}

/* A tunnel came up or went away: a deferred Soft-Sync Request can be answered now. */
WINPR_ATTR_NODISCARD
static UINT drdynvc_tunnel_state_changed(drdynvcPlugin* drdynvc)
{
	WINPR_ASSERT(drdynvc);
	if (drdynvc->pendingSoftSync)
	{
		wStream* s = drdynvc->pendingSoftSync;
		drdynvc->pendingSoftSync = nullptr;
		Stream_ResetPosition(s);
		const UINT error = drdynvc_order_recv(drdynvc, s, TRUE, 0);
		Stream_Free(s, TRUE);
		if (error != CHANNEL_RC_OK)
			return error;
	}

	/* without a tunnel there is nothing to wait for */
	if (!drdynvc->softSyncDone &&
	    (freerdp_multitransport_get_tunnel_state(drdynvc->rdpcontext, TUNNELTYPE_UDPFECR) ==
	     FREERDP_MULTITRANSPORT_TUNNEL_NONE))
		return drdynvc_tunnel_backlog_flush(drdynvc);
	return CHANNEL_RC_OK;
}

/**
 * Function description
 *
 * @return 0 on success, otherwise a Win32 error code
 */
WINPR_ATTR_NODISCARD
static UINT drdynvc_order_recv(drdynvcPlugin* drdynvc, wStream* s, UINT32 ThreadingFlags,
                               UINT32 tunnelType)
{
	WINPR_ASSERT(drdynvc);
	if (!Stream_CheckAndLogRequiredLength(TAG, s, 1))
		return ERROR_INVALID_DATA;

	UINT8 value = Stream_Get_UINT8(s);
	const UINT8 Cmd = (value & 0xf0) >> 4;
	const UINT8 Sp = (value & 0x0c) >> 2;
	const UINT8 cbChId = (value & 0x03) >> 0;
	WLog_Print(drdynvc->log, WLOG_TRACE, "order_recv: Cmd=%s, Sp=%" PRIu8 " cbChId=%" PRIu8,
	           drdynvc_get_packet_type(Cmd), Sp, cbChId);

	/* Capabilities and Soft-Sync travel on the drdynvc static channel only, a tunnel carries the
	 * channels themselves. Accepting a Soft-Sync Request from the tunnel would also let it run
	 * while the tunnel backlog is being handed up. */
	if ((tunnelType != 0) && ((Cmd == CAPABILITY_REQUEST_PDU) || (Cmd == SOFT_SYNC_REQUEST_PDU)))
	{
		WLog_Print(drdynvc->log, WLOG_ERROR, "%s on tunnel 0x%08" PRIx32 ", rejected",
		           drdynvc_get_packet_type(Cmd), tunnelType);
		return ERROR_INVALID_DATA;
	}

	switch (Cmd)
	{
		case CAPABILITY_REQUEST_PDU:
			return drdynvc_process_capability_request(drdynvc, Sp, cbChId, s);

		case CREATE_REQUEST_PDU:
			return drdynvc_process_create_request(drdynvc, Sp, cbChId, s, tunnelType);

		case DATA_FIRST_PDU:
		case DATA_FIRST_COMPRESSED_PDU:
			return drdynvc_process_data_first(drdynvc, Sp, cbChId, s,
			                                  (Cmd == DATA_FIRST_COMPRESSED_PDU), ThreadingFlags,
			                                  tunnelType);

		case DATA_PDU:
		case DATA_COMPRESSED_PDU:
			return drdynvc_process_data(drdynvc, Sp, cbChId, s, (Cmd == DATA_COMPRESSED_PDU),
			                            ThreadingFlags, tunnelType);

		case CLOSE_REQUEST_PDU:
			return drdynvc_process_close_request(drdynvc, Sp, cbChId, s, tunnelType);

		case SOFT_SYNC_REQUEST_PDU:
			/* Only valid once both ends advertised SOFTSYNC_TCP_TO_UDP */
			if (!drdynvc_soft_sync_negotiated(drdynvc))
			{
				WLog_Print(drdynvc->log, WLOG_WARN, "%s was not negotiated, ignoring",
				           drdynvc_get_packet_type(Cmd));
				return CHANNEL_RC_OK;
			}
			return drdynvc_process_soft_sync_request(drdynvc, s);

		case SOFT_SYNC_RESPONSE_PDU:
			WLog_Print(drdynvc->log, WLOG_ERROR,
			           "not expecting a SOFT_SYNC_RESPONSE_PDU as a client");
			return ERROR_INTERNAL_ERROR;

		default:
			WLog_Print(drdynvc->log, WLOG_ERROR, "unknown drdynvc cmd 0x%x", Cmd);
			return ERROR_INTERNAL_ERROR;
	}
}

/**
 * Function description
 *
 * @return 0 on success, otherwise a Win32 error code
 */
WINPR_ATTR_NODISCARD
static UINT drdynvc_virtual_channel_event_data_received(drdynvcPlugin* drdynvc, void* pData,
                                                        UINT32 dataLength, UINT32 totalLength,
                                                        UINT32 dataFlags)
{
	wStream* data_in = nullptr;

	WINPR_ASSERT(drdynvc);
	if ((dataFlags & CHANNEL_FLAG_SUSPEND) || (dataFlags & CHANNEL_FLAG_RESUME))
	{
		return CHANNEL_RC_OK;
	}

	if (dataFlags & CHANNEL_FLAG_FIRST)
	{
		if (drdynvc->firstFlagReceived)
			return ERROR_INVALID_DATA;
		drdynvc->firstFlagReceived = TRUE;

		DVCMAN* mgr = (DVCMAN*)drdynvc->channel_mgr;
		if (drdynvc->data_in)
			Stream_Release(drdynvc->data_in);

		drdynvc->data_in = StreamPool_Take(mgr->pool, dataLength);
		drdynvc->totalLength = totalLength;
	}

	if (!(data_in = drdynvc->data_in))
	{
		WLog_Print(drdynvc->log, WLOG_ERROR, "StreamPool_Take failed!");
		return CHANNEL_RC_NO_MEMORY;
	}

	if (!Stream_EnsureRemainingCapacity(data_in, dataLength))
	{
		WLog_Print(drdynvc->log, WLOG_ERROR, "Stream_EnsureRemainingCapacity failed!");
		Stream_Release(drdynvc->data_in);
		drdynvc->data_in = nullptr;
		return ERROR_INTERNAL_ERROR;
	}

	Stream_Write(data_in, pData, dataLength);

	if ((Stream_GetPosition(data_in) > totalLength) || (drdynvc->totalLength != totalLength))
	{
		Stream_Release(drdynvc->data_in);
		drdynvc->data_in = nullptr;
		return ERROR_INVALID_DATA;
	}

	if (dataFlags & CHANNEL_FLAG_LAST)
	{
		if (!drdynvc->firstFlagReceived)
			return ERROR_INVALID_DATA;
		drdynvc->firstFlagReceived = FALSE;

		const size_t pos = Stream_GetPosition(data_in);
		if (drdynvc->totalLength != pos)
		{
			WLog_Print(drdynvc->log, WLOG_ERROR, "drdynvc_plugin_process_received: read error");
			return ERROR_INVALID_DATA;
		}

		drdynvc->totalLength = 0;
		drdynvc->data_in = nullptr;
		Stream_SealLength(data_in);
		Stream_ResetPosition(data_in);

		if (drdynvc->async)
		{
			if (!MessageQueue_Post(drdynvc->queue, nullptr, DRDYNVC_MSG_DATA, (void*)data_in,
			                       nullptr))
			{
				WLog_Print(drdynvc->log, WLOG_ERROR, "MessageQueue_Post failed!");
				return ERROR_INTERNAL_ERROR;
			}
		}
		else
		{
			UINT error = drdynvc_order_recv(drdynvc, data_in, TRUE, 0);
			Stream_Release(data_in);

			if (error)
			{
				WLog_Print(drdynvc->log, WLOG_WARN,
				           "drdynvc_order_recv failed with error %" PRIu32 "!", error);
				return error;
			}
		}
	}

	return CHANNEL_RC_OK;
}

static void VCAPITYPE drdynvc_virtual_channel_open_event_ex(LPVOID lpUserParam, DWORD openHandle,
                                                            UINT event, LPVOID pData,
                                                            UINT32 dataLength, UINT32 totalLength,
                                                            UINT32 dataFlags)
{
	UINT error = CHANNEL_RC_OK;
	drdynvcPlugin* drdynvc = (drdynvcPlugin*)lpUserParam;

	WINPR_ASSERT(drdynvc);
	switch (event)
	{
		case CHANNEL_EVENT_DATA_RECEIVED:
			if (!drdynvc || (drdynvc->OpenHandle != openHandle))
			{
				WLog_ERR(TAG, "drdynvc_virtual_channel_open_event: error no match");
				return;
			}
			if ((error = drdynvc_virtual_channel_event_data_received(drdynvc, pData, dataLength,
			                                                         totalLength, dataFlags)))
				WLog_Print(drdynvc->log, WLOG_ERROR,
				           "drdynvc_virtual_channel_event_data_received failed with error %" PRIu32
				           "",
				           error);

			break;

		case CHANNEL_EVENT_WRITE_CANCELLED:
		case CHANNEL_EVENT_WRITE_COMPLETE:
		{
			wStream* s = (wStream*)pData;
			Stream_Release(s);
		}
		break;

		case CHANNEL_EVENT_USER:
			break;
		default:
			break;
	}

	if (error && drdynvc && drdynvc->rdpcontext)
		setChannelError(drdynvc->rdpcontext, error,
		                "drdynvc_virtual_channel_open_event reported an error");
}

WINPR_ATTR_NODISCARD
static DWORD WINAPI drdynvc_virtual_channel_client_thread(LPVOID arg)
{
	/* TODO: rewrite this */
	wStream* data = nullptr;
	wMessage message = WINPR_C_ARRAY_INIT;
	UINT error = CHANNEL_RC_OK;
	drdynvcPlugin* drdynvc = (drdynvcPlugin*)arg;

	if (!drdynvc)
	{
		ExitThread((DWORD)CHANNEL_RC_BAD_CHANNEL_HANDLE);
		return CHANNEL_RC_BAD_CHANNEL_HANDLE;
	}

	while (1)
	{
		if (!MessageQueue_Wait(drdynvc->queue))
		{
			WLog_Print(drdynvc->log, WLOG_ERROR, "MessageQueue_Wait failed!");
			error = ERROR_INTERNAL_ERROR;
			break;
		}

		if (!MessageQueue_Peek(drdynvc->queue, &message, TRUE))
		{
			WLog_Print(drdynvc->log, WLOG_ERROR, "MessageQueue_Peek failed!");
			error = ERROR_INTERNAL_ERROR;
			break;
		}

		if (message.id == WMQ_QUIT)
			break;

		if (message.id == DRDYNVC_MSG_DATA)
		{
			UINT32 ThreadingFlags = TRUE;
			data = (wStream*)message.wParam;

			if ((error = drdynvc_order_recv(drdynvc, data, ThreadingFlags, 0)))
			{
				WLog_Print(drdynvc->log, WLOG_WARN,
				           "drdynvc_order_recv failed with error %" PRIu32 "!", error);
			}

			Stream_Release(data);
		}
		else if (message.id == DRDYNVC_MSG_TUNNEL_DATA)
		{
			data = (wStream*)message.wParam;
			const UINT32 tunnelType = WINPR_ASSERTING_INT_CAST(UINT32, (UINT_PTR)message.lParam);

			if ((error = drdynvc_receive_tunnel_pdu(drdynvc, data, tunnelType)))
			{
				WLog_Print(drdynvc->log, WLOG_WARN,
				           "drdynvc_receive_tunnel_pdu failed with error %" PRIu32 "!", error);
			}
		}
		else if (message.id == DRDYNVC_MSG_TUNNEL_STATE)
		{
			if ((error = drdynvc_tunnel_state_changed(drdynvc)))
			{
				WLog_Print(drdynvc->log, WLOG_WARN,
				           "drdynvc_tunnel_state_changed failed with error %" PRIu32 "!", error);
			}
		}
	}

	{
		/* Disconnect remaining dynamic channels that the server did not.
		 * This is required to properly shut down channels by calling the appropriate
		 * event handlers. */
		DVCMAN* drdynvcMgr = (DVCMAN*)drdynvc->channel_mgr;

		HashTable_Clear(drdynvcMgr->channelsById);
	}

	if (error && drdynvc->rdpcontext)
		setChannelError(drdynvc->rdpcontext, error,
		                "drdynvc_virtual_channel_client_thread reported an error");

	ExitThread((DWORD)error);
	return error;
}

static void drdynvc_queue_object_free(void* obj)
{
	wStream* s = nullptr;
	wMessage* msg = (wMessage*)obj;

	if (!msg || ((msg->id != DRDYNVC_MSG_DATA) && (msg->id != DRDYNVC_MSG_TUNNEL_DATA)))
		return;

	s = (wStream*)msg->wParam;

	if (s)
		Stream_Release(s);
}

/* Multitransport hooks, called on the thread running the main loop, and tunnel data on the
 * tunnel thread when the plugin has its own thread. Like data from the static channel, a failure
 * here ends the connection. */
WINPR_ATTR_NODISCARD
static BOOL drdynvc_on_tunnel_data(void* custom, UINT32 tunnelType, wStream* s)
{
	drdynvcPlugin* drdynvc = custom;
	WINPR_ASSERT(drdynvc);
	WINPR_ASSERT(s);

	if (!drdynvc->channel_mgr || (Stream_Length(s) == 0))
	{
		Stream_Release(s);
		return TRUE;
	}

	if (drdynvc->async)
	{
		if (!MessageQueue_Post(drdynvc->queue, nullptr, DRDYNVC_MSG_TUNNEL_DATA, s,
		                       (void*)(UINT_PTR)tunnelType))
		{
			WLog_Print(drdynvc->log, WLOG_ERROR, "MessageQueue_Post failed!");
			Stream_Release(s);
			return FALSE;
		}
		return TRUE;
	}

	const UINT error = drdynvc_receive_tunnel_pdu(drdynvc, s, tunnelType);
	if (error)
	{
		WLog_Print(drdynvc->log, WLOG_WARN,
		           "drdynvc_receive_tunnel_pdu failed with error %" PRIu32 "!", error);
		return FALSE;
	}
	return TRUE;
}

WINPR_ATTR_NODISCARD
static BOOL drdynvc_on_tunnel_state(void* custom, UINT32 tunnelType,
                                    FreeRDP_MultitransportTunnelState state)
{
	drdynvcPlugin* drdynvc = custom;
	WINPR_ASSERT(drdynvc);

	WLog_Print(drdynvc->log, WLOG_DEBUG, "tunnel 0x%08" PRIx32 " is %s", tunnelType,
	           (state == FREERDP_MULTITRANSPORT_TUNNEL_READY) ? "ready" : "gone");

	if (drdynvc->async)
	{
		if (!MessageQueue_Post(drdynvc->queue, nullptr, DRDYNVC_MSG_TUNNEL_STATE, nullptr, nullptr))
		{
			WLog_Print(drdynvc->log, WLOG_ERROR, "MessageQueue_Post failed!");
			return FALSE;
		}
		return TRUE;
	}

	const UINT error = drdynvc_tunnel_state_changed(drdynvc);
	if (error)
	{
		WLog_Print(drdynvc->log, WLOG_WARN,
		           "drdynvc_tunnel_state_changed failed with error %" PRIu32 "!", error);
		return FALSE;
	}
	return TRUE;
}

static void drdynvc_soft_sync_reset(drdynvcPlugin* drdynvc)
{
	WINPR_ASSERT(drdynvc);
	drdynvc->softSyncDone = FALSE;
	Stream_Free(drdynvc->pendingSoftSync, TRUE);
	drdynvc->pendingSoftSync = nullptr;
	drdynvc_tunnel_backlog_clear(drdynvc);
}

/* After this no tunnel event reaches the plugin. */
static void drdynvc_tunnel_hooks_remove(drdynvcPlugin* drdynvc)
{
	WINPR_ASSERT(drdynvc);

	/* fails only without a multitransport, then nothing was registered */
	if (!freerdp_multitransport_set_dvc_callbacks(drdynvc->rdpcontext, nullptr, nullptr))
		WLog_Print(drdynvc->log, WLOG_DEBUG, "no multitransport tunnel hooks to remove");
}

WINPR_ATTR_NODISCARD
static UINT drdynvc_virtual_channel_event_initialized(drdynvcPlugin* drdynvc, LPVOID pData,
                                                      UINT32 dataLength)
{
	wObject* obj = nullptr;
	WINPR_UNUSED(pData);
	WINPR_UNUSED(dataLength);

	if (!drdynvc)
		goto error;

	drdynvc->queue = MessageQueue_New(nullptr);

	if (!drdynvc->queue)
	{
		WLog_Print(drdynvc->log, WLOG_ERROR, "MessageQueue_New failed!");
		goto error;
	}

	obj = MessageQueue_Object(drdynvc->queue);
	obj->fnObjectFree = drdynvc_queue_object_free;
	drdynvc->channel_mgr = dvcman_new(drdynvc);

	if (!drdynvc->channel_mgr)
	{
		WLog_Print(drdynvc->log, WLOG_ERROR, "dvcman_new failed!");
		goto error;
	}

	return CHANNEL_RC_OK;
error:
	return ERROR_INTERNAL_ERROR;
}

/**
 * Function description
 *
 * @return 0 on success, otherwise a Win32 error code
 */
WINPR_ATTR_NODISCARD
static UINT drdynvc_virtual_channel_event_connected(drdynvcPlugin* drdynvc, LPVOID pData,
                                                    UINT32 dataLength)
{
	UINT error = 0;
	UINT32 status = 0;
	rdpSettings* settings = nullptr;

	WINPR_ASSERT(drdynvc);
	WINPR_UNUSED(pData);
	WINPR_UNUSED(dataLength);

	if (!drdynvc)
		return CHANNEL_RC_BAD_CHANNEL_HANDLE;

	WINPR_ASSERT(drdynvc->channelEntryPoints.pVirtualChannelOpenEx);
	status = drdynvc->channelEntryPoints.pVirtualChannelOpenEx(
	    drdynvc->InitHandle, &drdynvc->OpenHandle, drdynvc->channelDef.name,
	    drdynvc_virtual_channel_open_event_ex);

	if (status != CHANNEL_RC_OK)
	{
		WLog_Print(drdynvc->log, WLOG_ERROR, "pVirtualChannelOpen failed with %s [%08" PRIX32 "]",
		           WTSErrorToString(status), status);
		return status;
	}

	WINPR_ASSERT(drdynvc->rdpcontext);
	settings = drdynvc->rdpcontext->settings;
	WINPR_ASSERT(settings);

	for (UINT32 index = 0;
	     index < freerdp_settings_get_uint32(settings, FreeRDP_DynamicChannelCount); index++)
	{
		const ADDIN_ARGV* args =
		    freerdp_settings_get_pointer_array(settings, FreeRDP_DynamicChannelArray, index);
		error = dvcman_load_addin(drdynvc, drdynvc->channel_mgr, args, drdynvc->rdpcontext);

		if (CHANNEL_RC_OK != error)
			goto error;
	}

	if ((error = dvcman_init(drdynvc, drdynvc->channel_mgr)))
	{
		WLog_Print(drdynvc->log, WLOG_ERROR, "dvcman_init failed with error %" PRIu32 "!", error);
		goto error;
	}

	drdynvc->state = DRDYNVC_STATE_CAPABILITIES;

	if (drdynvc->async)
	{
		if (!(drdynvc->thread = CreateThread(nullptr, 0, drdynvc_virtual_channel_client_thread,
		                                     (void*)drdynvc, 0, nullptr)))
		{
			error = ERROR_INTERNAL_ERROR;
			WLog_Print(drdynvc->log, WLOG_ERROR, "CreateThread failed!");
			goto error;
		}

		if (!SetThreadPriority(drdynvc->thread, THREAD_PRIORITY_HIGHEST))
			WLog_Print(drdynvc->log, WLOG_WARN, "SetThreadPriority failed, ignoring.");
	}

	{
		drdynvc_soft_sync_reset(drdynvc);
		const FreeRDP_MultitransportDvcCallbacks callbacks = {
			.TunnelDataReceived = drdynvc_on_tunnel_data,
			.TunnelStateChanged = drdynvc_on_tunnel_state,
			.DataOnTunnelThread = drdynvc->async
		};
		if (!freerdp_multitransport_set_dvc_callbacks(drdynvc->rdpcontext, &callbacks, drdynvc))
			WLog_Print(drdynvc->log, WLOG_WARN,
			           "multitransport tunnels unavailable, using the static channel only");
	}

error:
	return error;
}

/**
 * Function description
 *
 * @return 0 on success, otherwise a Win32 error code
 */
WINPR_ATTR_NODISCARD
static UINT drdynvc_virtual_channel_event_disconnected(drdynvcPlugin* drdynvc)
{
	UINT status = 0;

	if (!drdynvc)
		return CHANNEL_RC_BAD_CHANNEL_HANDLE;

	/* registered on initialization, whether the channel opened or not */
	drdynvc_tunnel_hooks_remove(drdynvc);

	if (drdynvc->OpenHandle == 0)
		return CHANNEL_RC_OK;

	if (drdynvc->queue)
	{
		if (!MessageQueue_PostQuit(drdynvc->queue, 0))
		{
			status = GetLastError();
			WLog_Print(drdynvc->log, WLOG_ERROR,
			           "MessageQueue_PostQuit failed with error %" PRIu32 "", status);
			return status;
		}
	}

	if (drdynvc->thread)
	{
		if (WaitForSingleObject(drdynvc->thread, INFINITE) != WAIT_OBJECT_0)
		{
			status = GetLastError();
			WLog_Print(drdynvc->log, WLOG_ERROR,
			           "WaitForSingleObject failed with error %" PRIu32 "", status);
			return status;
		}

		(void)CloseHandle(drdynvc->thread);
		drdynvc->thread = nullptr;
	}
	else
	{
		{
			/* Disconnect remaining dynamic channels that the server did not.
			 * This is required to properly shut down channels by calling the appropriate
			 * event handlers. */
			DVCMAN* drdynvcMgr = (DVCMAN*)drdynvc->channel_mgr;

			HashTable_Clear(drdynvcMgr->channelsById);
		}
	}

	WINPR_ASSERT(drdynvc->channelEntryPoints.pVirtualChannelCloseEx);
	status = drdynvc->channelEntryPoints.pVirtualChannelCloseEx(drdynvc->InitHandle,
	                                                            drdynvc->OpenHandle);

	if (status != CHANNEL_RC_OK)
	{
		WLog_Print(drdynvc->log, WLOG_ERROR, "pVirtualChannelClose failed with %s [%08" PRIX32 "]",
		           WTSErrorToString(status), status);
	}

	drdynvc_soft_sync_reset(drdynvc);
	dvcman_clear(drdynvc, drdynvc->channel_mgr);
	if (drdynvc->queue)
		MessageQueue_Clear(drdynvc->queue);
	drdynvc->OpenHandle = 0;

	if (drdynvc->data_in)
	{
		Stream_Release(drdynvc->data_in);
		drdynvc->data_in = nullptr;
	}

	return status;
}

/**
 * Function description
 *
 * @return 0 on success, otherwise a Win32 error code
 */
WINPR_ATTR_NODISCARD
static UINT drdynvc_virtual_channel_event_terminated(drdynvcPlugin* drdynvc)
{
	if (!drdynvc)
		return CHANNEL_RC_BAD_CHANNEL_HANDLE;

	/* the hooks point at this plugin, which is freed below */
	drdynvc_tunnel_hooks_remove(drdynvc);

	MessageQueue_Free(drdynvc->queue);
	drdynvc->queue = nullptr;

	drdynvc_soft_sync_reset(drdynvc);
	free((void*)drdynvc->tunnelBacklog);
	free(drdynvc->tunnelBacklogTypes);

	if (drdynvc->channel_mgr)
	{
		dvcman_free(drdynvc, drdynvc->channel_mgr);
		drdynvc->channel_mgr = nullptr;
	}
	drdynvc->InitHandle = nullptr;
	free(drdynvc->context);
	free(drdynvc);
	return CHANNEL_RC_OK;
}

WINPR_ATTR_NODISCARD
static UINT drdynvc_virtual_channel_event_attached(drdynvcPlugin* drdynvc)
{
	UINT error = CHANNEL_RC_OK;
	DVCMAN* dvcman = nullptr;

	if (!drdynvc)
		return CHANNEL_RC_BAD_CHANNEL_HANDLE;

	dvcman = (DVCMAN*)drdynvc->channel_mgr;

	if (!dvcman)
		return CHANNEL_RC_BAD_CHANNEL_HANDLE;

	ArrayList_Lock(dvcman->plugins);
	for (size_t i = 0; i < ArrayList_Count(dvcman->plugins); i++)
	{
		IWTSPlugin* pPlugin = ArrayList_GetItem(dvcman->plugins, i);

		error = IFCALLRESULT(CHANNEL_RC_OK, pPlugin->Attached, pPlugin);
		if (error != CHANNEL_RC_OK)
		{
			WLog_Print(drdynvc->log, WLOG_ERROR, "Attach failed with error %" PRIu32 "!", error);
			goto fail;
		}
	}

fail:
	ArrayList_Unlock(dvcman->plugins);
	return error;
}

WINPR_ATTR_NODISCARD
static UINT drdynvc_virtual_channel_event_detached(drdynvcPlugin* drdynvc)
{
	UINT error = CHANNEL_RC_OK;
	DVCMAN* dvcman = nullptr;

	if (!drdynvc)
		return CHANNEL_RC_BAD_CHANNEL_HANDLE;

	dvcman = (DVCMAN*)drdynvc->channel_mgr;

	if (!dvcman)
		return CHANNEL_RC_BAD_CHANNEL_HANDLE;

	ArrayList_Lock(dvcman->plugins);
	for (size_t i = 0; i < ArrayList_Count(dvcman->plugins); i++)
	{
		IWTSPlugin* pPlugin = ArrayList_GetItem(dvcman->plugins, i);

		error = IFCALLRESULT(CHANNEL_RC_OK, pPlugin->Detached, pPlugin);
		if (error != CHANNEL_RC_OK)
		{
			WLog_Print(drdynvc->log, WLOG_ERROR, "Detach failed with error %" PRIu32 "!", error);
			goto fail;
		}
	}

fail:
	ArrayList_Unlock(dvcman->plugins);

	return error;
}

static VOID VCAPITYPE drdynvc_virtual_channel_init_event_ex(LPVOID lpUserParam, LPVOID pInitHandle,
                                                            UINT event, LPVOID pData,
                                                            UINT dataLength)
{
	UINT error = CHANNEL_RC_OK;
	drdynvcPlugin* drdynvc = (drdynvcPlugin*)lpUserParam;

	if (!drdynvc || (drdynvc->InitHandle != pInitHandle))
	{
		WLog_ERR(TAG, "drdynvc_virtual_channel_init_event: error no match");
		return;
	}

	switch (event)
	{
		case CHANNEL_EVENT_INITIALIZED:
			error = drdynvc_virtual_channel_event_initialized(drdynvc, pData, dataLength);
			break;
		case CHANNEL_EVENT_CONNECTED:
			if ((error = drdynvc_virtual_channel_event_connected(drdynvc, pData, dataLength)))
				WLog_Print(drdynvc->log, WLOG_ERROR,
				           "drdynvc_virtual_channel_event_connected failed with error %" PRIu32 "",
				           error);

			break;

		case CHANNEL_EVENT_DISCONNECTED:
			if ((error = drdynvc_virtual_channel_event_disconnected(drdynvc)))
				WLog_Print(drdynvc->log, WLOG_ERROR,
				           "drdynvc_virtual_channel_event_disconnected failed with error %" PRIu32
				           "",
				           error);

			break;

		case CHANNEL_EVENT_TERMINATED:
			if ((error = drdynvc_virtual_channel_event_terminated(drdynvc)))
				WLog_Print(drdynvc->log, WLOG_ERROR,
				           "drdynvc_virtual_channel_event_terminated failed with error %" PRIu32 "",
				           error);

			break;

		case CHANNEL_EVENT_ATTACHED:
			if ((error = drdynvc_virtual_channel_event_attached(drdynvc)))
				WLog_Print(drdynvc->log, WLOG_ERROR,
				           "drdynvc_virtual_channel_event_attached failed with error %" PRIu32 "",
				           error);

			break;

		case CHANNEL_EVENT_DETACHED:
			if ((error = drdynvc_virtual_channel_event_detached(drdynvc)))
				WLog_Print(drdynvc->log, WLOG_ERROR,
				           "drdynvc_virtual_channel_event_detached failed with error %" PRIu32 "",
				           error);

			break;

		default:
			break;
	}

	if (error && drdynvc->rdpcontext)
		setChannelError(drdynvc->rdpcontext, error,
		                "drdynvc_virtual_channel_init_event_ex reported an error");
}

/**
 * Channel Client Interface
 */

WINPR_ATTR_NODISCARD
static int drdynvc_get_version(DrdynvcClientContext* context)
{
	WINPR_ASSERT(context);
	drdynvcPlugin* drdynvc = (drdynvcPlugin*)context->handle;
	WINPR_ASSERT(drdynvc);
	return drdynvc->version;
}

/* drdynvc is always built-in */
#define VirtualChannelEntryEx drdynvc_VirtualChannelEntryEx

FREERDP_ENTRY_POINT(BOOL VCAPITYPE VirtualChannelEntryEx(PCHANNEL_ENTRY_POINTS_EX pEntryPoints,
                                                         PVOID pInitHandle))
{
	UINT rc = 0;
	drdynvcPlugin* drdynvc = nullptr;
	DrdynvcClientContext* context = nullptr;
	CHANNEL_ENTRY_POINTS_FREERDP_EX* pEntryPointsEx = nullptr;
	drdynvc = (drdynvcPlugin*)calloc(1, sizeof(drdynvcPlugin));

	WINPR_ASSERT(pEntryPoints);
	if (!drdynvc)
	{
		WLog_ERR(TAG, "calloc failed!");
		return FALSE;
	}

	drdynvc->channelDef.options =
	    CHANNEL_OPTION_INITIALIZED | CHANNEL_OPTION_ENCRYPT_RDP | CHANNEL_OPTION_COMPRESS_RDP;
	(void)sprintf_s(drdynvc->channelDef.name, ARRAYSIZE(drdynvc->channelDef.name),
	                DRDYNVC_SVC_CHANNEL_NAME);
	drdynvc->state = DRDYNVC_STATE_INITIAL;
	pEntryPointsEx = (CHANNEL_ENTRY_POINTS_FREERDP_EX*)pEntryPoints;

	if ((pEntryPointsEx->cbSize >= sizeof(CHANNEL_ENTRY_POINTS_FREERDP_EX)) &&
	    (pEntryPointsEx->MagicNumber == FREERDP_CHANNEL_MAGIC_NUMBER))
	{
		context = (DrdynvcClientContext*)calloc(1, sizeof(DrdynvcClientContext));

		if (!context)
		{
			WLog_Print(drdynvc->log, WLOG_ERROR, "calloc failed!");
			free(drdynvc);
			return FALSE;
		}

		context->handle = (void*)drdynvc;
		context->custom = nullptr;
		drdynvc->context = context;
		context->GetVersion = drdynvc_get_version;
		context->GetChannelStats = drdynvc_get_channel_stats;
		drdynvc->rdpcontext = pEntryPointsEx->context;
		if (!freerdp_settings_get_bool(drdynvc->rdpcontext->settings,
		                               FreeRDP_TransportDumpReplay) &&
		    !freerdp_settings_get_bool(drdynvc->rdpcontext->settings,
		                               FreeRDP_SynchronousDynamicChannels))
			drdynvc->async = TRUE;
	}

	drdynvc->log = WLog_Get(TAG);
	WLog_Print(drdynvc->log, WLOG_DEBUG, "VirtualChannelEntryEx");
	CopyMemory(&(drdynvc->channelEntryPoints), pEntryPoints,
	           sizeof(CHANNEL_ENTRY_POINTS_FREERDP_EX));
	drdynvc->InitHandle = pInitHandle;

	WINPR_ASSERT(drdynvc->channelEntryPoints.pVirtualChannelInitEx);
	rc = drdynvc->channelEntryPoints.pVirtualChannelInitEx(
	    drdynvc, context, pInitHandle, &drdynvc->channelDef, 1, VIRTUAL_CHANNEL_VERSION_WIN2000,
	    drdynvc_virtual_channel_init_event_ex);

	if (CHANNEL_RC_OK != rc)
	{
		WLog_Print(drdynvc->log, WLOG_ERROR, "pVirtualChannelInit failed with %s [%08" PRIX32 "]",
		           WTSErrorToString(rc), rc);
		free(drdynvc->context);
		free(drdynvc);
		return FALSE;
	}

	drdynvc->channelEntryPoints.pInterface = context;
	return TRUE;
}
