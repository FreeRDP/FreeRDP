/**
 * FreeRDP: A Remote Desktop Protocol Implementation
 * FreeRDP Proxy Server
 *
 * Copyright 2019 Mati Shabtay <matishabtay@gmail.com>
 * Copyright 2019 Kobi Mizrachi <kmizrachi18@gmail.com>
 * Copyright 2019 Idan Freiberg <speidy@gmail.com>
 * Copyright 2021 Armin Novak <anovak@thincast.com>
 * Copyright 2021 Thincast Technologies GmbH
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

#include <winpr/crypto.h>
#include <winpr/print.h>

#include <freerdp/server/proxy/proxy_log.h>
#include <freerdp/server/proxy/proxy_server.h>
#include <freerdp/channels/drdynvc.h>

#include "pf_client.h"
#include "pf_context.h"
#include "pf_server.h"
#include "pf_utils.h"
#include "proxy_modules.h"

#include <freerdp/server/proxy/proxy_context.h>

#include "channels/pf_channel_rdpdr.h"

#define TAG PROXY_TAG("server")

typedef struct
{
	proxyData pdata;
	pClientContext* pc;
} proxyDataInternal;

WINPR_ATTR_NODISCARD
static UINT32 ChannelId_Hash(const void* key)
{
	const UINT32* v = (const UINT32*)key;
	return *v;
}

WINPR_ATTR_NODISCARD
static BOOL ChannelId_Compare(const void* pv1, const void* pv2)
{
	const UINT32* v1 = pv1;
	const UINT32* v2 = pv2;
	WINPR_ASSERT(v1);
	WINPR_ASSERT(v2);
	return (*v1 == *v2);
}

WINPR_ATTR_NODISCARD
static BOOL dyn_intercept(pServerContext* ps, const char* name)
{
	if (strncmp(DRDYNVC_SVC_CHANNEL_NAME, name, sizeof(DRDYNVC_SVC_CHANNEL_NAME)) != 0)
		return FALSE;

	WINPR_ASSERT(ps);
	WINPR_ASSERT(ps->pdata);

	const proxyConfig* cfg = ps->pdata->config;
	WINPR_ASSERT(cfg);
	if (!cfg->GFX)
		return TRUE;
	if (!cfg->AudioOutput)
		return TRUE;
	if (!cfg->AudioInput)
		return TRUE;
	/* Mouse input might also arrive via the ainput dynamic channel */
	if (!cfg->Mouse)
		return TRUE;
	if (!cfg->Multitouch)
		return TRUE;
	if (!cfg->VideoRedirection)
		return TRUE;
	if (!cfg->CameraRedirection)
		return TRUE;
	return FALSE;
}

pServerStaticChannelContext* StaticChannelContext_new(pServerContext* ps, const char* name,
                                                      UINT32 id)
{
	pServerStaticChannelContext* ret = calloc(1, sizeof(*ret));
	if (!ret)
	{
		PROXY_LOG_ERR(TAG, ps, "error allocating channel context for '%s'", name);
		return nullptr;
	}

	ret->front_channel_id = id;
	ret->channel_name = _strdup(name);
	if (!ret->channel_name)
	{
		PROXY_LOG_ERR(TAG, ps, "error allocating name in channel context for '%s'", name);
		free(ret);
		return nullptr;
	}

	proxyChannelToInterceptData channel = { .name = name, .channelId = id, .intercept = FALSE };

	if (pf_modules_run_filter(ps->pdata->module, FILTER_TYPE_STATIC_INTERCEPT_LIST, ps->pdata,
	                          &channel) &&
	    channel.intercept)
		ret->channelMode = PF_UTILS_CHANNEL_INTERCEPT;
	else if (dyn_intercept(ps, name))
		ret->channelMode = PF_UTILS_CHANNEL_INTERCEPT;
	else
		ret->channelMode = pf_utils_get_channel_mode(ps->pdata->config, name);

	/* only intercept channels that are forwarded, the others must not be parsed */
	if ((ret->channelMode == PF_UTILS_CHANNEL_INTERCEPT) &&
	    !pf_config_static_channel_allowed(ps->pdata->config, name))
		ret->channelMode = PF_UTILS_CHANNEL_BLOCK;

	return ret;
}

void StaticChannelContext_free(pServerStaticChannelContext* ctx)
{
	if (!ctx)
		return;

	IFCALL(ctx->contextDtor, ctx->context);

	free(ctx->channel_name);
	free(ctx);
}

static void HashStaticChannelContext_free(void* ptr)
{
	pServerStaticChannelContext* ctx = (pServerStaticChannelContext*)ptr;
	StaticChannelContext_free(ctx);
}

/* Proxy context initialization callback */
static void client_to_proxy_context_free(freerdp_peer* client, rdpContext* ctx);

WINPR_ATTR_NODISCARD
static BOOL client_to_proxy_context_new(freerdp_peer* client, rdpContext* ctx)
{
	wObject* obj = nullptr;
	pServerContext* context = (pServerContext*)ctx;

	WINPR_ASSERT(client);
	WINPR_ASSERT(context);

	context->dynvcReady = nullptr;

	context->vcm = WTSOpenServerA((LPSTR)client->context);

	if (!context->vcm || context->vcm == INVALID_HANDLE_VALUE)
		goto error;

	if (!(context->dynvcReady = CreateEvent(nullptr, TRUE, FALSE, nullptr)))
		goto error;

	context->interceptContextMap = HashTable_New(FALSE);
	if (!context->interceptContextMap)
		goto error;
	if (!HashTable_SetupForStringData(context->interceptContextMap, FALSE))
		goto error;
	obj = HashTable_ValueObject(context->interceptContextMap);
	WINPR_ASSERT(obj);
	obj->fnObjectFree = intercept_context_entry_free;

	/* channels by ids */
	context->channelsByFrontId = HashTable_New(FALSE);
	if (!context->channelsByFrontId)
		goto error;
	if (!HashTable_SetHashFunction(context->channelsByFrontId, ChannelId_Hash))
		goto error;

	obj = HashTable_KeyObject(context->channelsByFrontId);
	obj->fnObjectEquals = ChannelId_Compare;

	obj = HashTable_ValueObject(context->channelsByFrontId);
	obj->fnObjectFree = HashStaticChannelContext_free;

	context->channelsByBackId = HashTable_New(FALSE);
	if (!context->channelsByBackId)
		goto error;
	if (!HashTable_SetHashFunction(context->channelsByBackId, ChannelId_Hash))
		goto error;

	obj = HashTable_KeyObject(context->channelsByBackId);
	obj->fnObjectEquals = ChannelId_Compare;

	return TRUE;

error:
	client_to_proxy_context_free(client, ctx);

	return FALSE;
}

/* Proxy context free callback */
void client_to_proxy_context_free(freerdp_peer* client, rdpContext* ctx)
{
	pServerContext* context = (pServerContext*)ctx;

	WINPR_UNUSED(client);

	if (!context)
		return;

	if (context->dynvcReady)
	{
		(void)CloseHandle(context->dynvcReady);
		context->dynvcReady = nullptr;
	}

	HashTable_Free(context->interceptContextMap);
	HashTable_Free(context->channelsByFrontId);
	HashTable_Free(context->channelsByBackId);

	if (context->vcm && (context->vcm != INVALID_HANDLE_VALUE))
		WTSCloseServer(context->vcm);
	context->vcm = nullptr;
}

BOOL pf_context_init_server_context(freerdp_peer* client)
{
	WINPR_ASSERT(client);

	client->ContextSize = sizeof(pServerContext);
	client->ContextNew = client_to_proxy_context_new;
	client->ContextFree = client_to_proxy_context_free;

	return freerdp_peer_context_new(client);
}

WINPR_ATTR_NODISCARD
static BOOL pf_context_revert_str_settings(rdpSettings* dst, const rdpSettings* before, size_t nr,
                                           const FreeRDP_Settings_Keys_String* ids)
{
	WINPR_ASSERT(dst);
	WINPR_ASSERT(before);
	WINPR_ASSERT(ids || (nr == 0));

	for (size_t x = 0; x < nr; x++)
	{
		FreeRDP_Settings_Keys_String id = ids[x];
		const char* what = freerdp_settings_get_string(before, id);
		if (!freerdp_settings_set_string(dst, id, what))
			return FALSE;
	}

	return TRUE;
}

void intercept_context_entry_free(void* obj)
{
	InterceptContextMapEntry* entry = obj;
	if (!entry)
		return;
	if (!entry->free)
		return;
	entry->free(entry);
}

/* Overwrite dst with src, keeping the values both use cases must not change.
 * Returns the previous content of dst, to be freed by the caller, or nullptr on failure. */
WINPR_ATTR_MALLOC(freerdp_settings_free, 1)
static rdpSettings* pf_context_overwrite_settings(rdpSettings* dst, const rdpSettings* src)
{
	rdpSettings* before_copy = nullptr;
	const FreeRDP_Settings_Keys_String to_revert[] = { FreeRDP_ConfigPath,
		                                               FreeRDP_CertificateName };

	if (!dst || !src)
		return nullptr;

	before_copy = freerdp_settings_clone(dst);
	if (!before_copy)
		return nullptr;

	if (!freerdp_settings_copy(dst, src))
		goto fail;

	/* keep original ServerMode value */
	if (!freerdp_settings_copy_item(dst, before_copy, FreeRDP_ServerMode))
		goto fail;

	/* revert some values that must not be changed */
	if (!pf_context_revert_str_settings(dst, before_copy, ARRAYSIZE(to_revert), to_revert))
		goto fail;

	/* We handle certificate management for this client ourselves. */
	if (!freerdp_settings_set_bool(dst, FreeRDP_ExternalCertificateManagement, TRUE))
		goto fail;

	return before_copy;

fail:
	freerdp_settings_free(before_copy);
	return nullptr;
}

/* Create the initial settings of the proxy's client from the settings of the connected peer */
WINPR_ATTR_NODISCARD
static BOOL pf_context_init_client_settings(rdpSettings* dst, const rdpSettings* src)
{
	BOOL rc = FALSE;
	rdpSettings* before_copy = pf_context_overwrite_settings(dst, src);
	if (!before_copy)
		return FALSE;

	/* adjust instance pointer */
	if (!freerdp_settings_copy_item(dst, before_copy, FreeRDP_instance))
		goto out_fail;

	/*
	 * RdpServerRsaKey must be set to nullptr if `dst` is client's context
	 * it must be freed before setting it to nullptr to avoid a memory leak!
	 */
	rc = freerdp_settings_set_pointer_len(dst, FreeRDP_RdpServerRsaKey, nullptr, 1);

out_fail:
	freerdp_settings_free(before_copy);
	return rc;
}

BOOL pf_context_apply_target_settings(rdpSettings* dst, const rdpSettings* src)
{
	rdpSettings* before_copy = pf_context_overwrite_settings(dst, src);
	if (!before_copy)
		return FALSE;

	freerdp_settings_free(before_copy);
	return TRUE;
}

BOOL pf_context_copy_settings(rdpSettings* dst, const rdpSettings* src)
{
	if (!dst || !src)
		return FALSE;

	if (freerdp_settings_get_bool(dst, FreeRDP_ServerMode))
		return pf_context_apply_target_settings(dst, src);

	return pf_context_init_client_settings(dst, src);
}

pClientContext* pf_context_create_client_context(const rdpSettings* clientSettings)
{
	RDP_CLIENT_ENTRY_POINTS clientEntryPoints = WINPR_C_ARRAY_INIT;

	WINPR_ASSERT(clientSettings);

	RdpClientEntry(&clientEntryPoints);
	rdpContext* context = freerdp_client_context_new(&clientEntryPoints);

	if (!context)
		return nullptr;

	pClientContext* pc = (pClientContext*)context;

	if (!pf_context_init_client_settings(context->settings, clientSettings))
		goto error;

	return pc;
error:
	freerdp_client_context_free(context);
	return nullptr;
}

proxyData* proxy_data_new(void)
{
	BYTE temp[16] = WINPR_C_ARRAY_INIT;
	proxyDataInternal* pintdata = calloc(1, sizeof(proxyDataInternal));
	if (!pintdata)
		return nullptr;

	proxyData* pdata = &pintdata->pdata;
	if (!(pdata->abort_event = CreateEvent(nullptr, TRUE, FALSE, nullptr)))
		goto error;

	if (!(pdata->gfx_server_ready = CreateEvent(nullptr, TRUE, FALSE, nullptr)))
		goto error;

	if (winpr_RAND(&temp, sizeof(temp)) < 0)
		goto error;

	{
		char* hex = winpr_BinToHexString(temp, sizeof(temp), FALSE);
		if (!hex)
			goto error;

		CopyMemory(pdata->session_id, hex, PROXY_SESSION_ID_LENGTH);
		pdata->session_id[PROXY_SESSION_ID_LENGTH] = '\0';
		free(hex);
	}

	if (!(pdata->modules_info = HashTable_New(FALSE)))
		goto error;

	/* modules_info maps between plugin name to custom data */
	if (!HashTable_SetupForStringData(pdata->modules_info, FALSE))
		goto error;

	return pdata;
error:
	WINPR_PRAGMA_DIAG_PUSH
	WINPR_PRAGMA_DIAG_IGNORED_MISMATCHED_DEALLOC
	proxy_data_free(pdata);
	WINPR_PRAGMA_DIAG_POP
	return nullptr;
}

/* updates circular pointers between proxyData and pClientContext instances */
void proxy_data_set_client_context(proxyData* pdata, pClientContext* context)
{
	WINPR_ASSERT(pdata);
	pdata->pc = (rdpContext*)context;
	if (context)
		context->pdata = pdata;
}

pClientContext* proxy_data_get_client_context(proxyData* pdata)
{
	WINPR_ASSERT(pdata);
	HashTable_Lock(pdata->modules_info);
	if (!pdata->pc)
	{
		HashTable_Unlock(pdata->modules_info);
		return nullptr;
	}
	return (pClientContext*)pdata->pc;
}

void proxy_data_return_client_context(proxyData* pdata, pClientContext* pc)
{
	WINPR_ASSERT(pdata);
	if (!pc)
		return;
	HashTable_Unlock(pdata->modules_info);
}

/* updates circular pointers between proxyData and pServerContext instances */
void proxy_data_set_server_context(proxyData* pdata, pServerContext* context)
{
	WINPR_ASSERT(pdata);
	WINPR_ASSERT(context);
	HashTable_Lock(pdata->modules_info);
	pdata->ps = (rdpContext*)context;
	context->pdata = pdata;
	HashTable_Unlock(pdata->modules_info);
}

pServerContext* proxy_data_get_server_context(proxyData* pdata)
{
	WINPR_ASSERT(pdata);
	return (pServerContext*)pdata->ps;
}

void proxy_data_free(proxyData* pdata)
{
	if (!pdata)
		return;

	if (pdata->abort_event)
		(void)CloseHandle(pdata->abort_event);

	if (pdata->client_thread)
		(void)CloseHandle(pdata->client_thread);

	if (pdata->gfx_server_ready)
		(void)CloseHandle(pdata->gfx_server_ready);

	if (pdata->modules_info)
		HashTable_Free(pdata->modules_info);

	/* The client context is owned by the client thread and released when the
	 * thread terminates, so it must not be freed here. */
	proxyDataInternal* pintdata = (proxyDataInternal*)pdata;
	if (pintdata->pc)
		freerdp_client_context_free(&pintdata->pc->cctx.context);
	free(pdata);
}

void proxy_data_abort_connect(proxyData* pdata)
{
	WINPR_ASSERT(pdata);
	WINPR_ASSERT(pdata->abort_event);
	(void)SetEvent(pdata->abort_event);

	pClientContext* pc = proxy_data_get_client_context(pdata);
	if (pc)
		freerdp_abort_connect_context(&pc->cctx.context);
	proxy_data_return_client_context(pdata, pc);
}

BOOL proxy_data_shall_disconnect(proxyData* pdata)
{
	WINPR_ASSERT(pdata);
	WINPR_ASSERT(pdata->abort_event);
	return WaitForSingleObject(pdata->abort_event, 0) == WAIT_OBJECT_0;
}
