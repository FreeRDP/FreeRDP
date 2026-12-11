/**
 * FreeRDP: A Remote Desktop Protocol Implementation
 * Gateway transport abstraction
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

#include <stdlib.h>
#include <string.h>

#include <winpr/assert.h>
#include <winpr/string.h>

#include <freerdp/log.h>
#include <freerdp/settings.h>

#include "gateway.h"
#include "rdg.h"
#include "tsg.h"
#include "wst.h"
#include "../transport.h"

#define TAG FREERDP_TAG("core.gateway")

/** What the backend of a gateway must, or may, provide. */
typedef struct
{
	GATEWAY_TYPE type;

	void* (*New)(rdpTransport* transport);
	void (*Free)(void* backend);
	BOOL (*Connect)(void* backend, const char* hostname, UINT16 port, DWORD timeout,
	                BOOL* rpcFallback);
	BIO* (*TakeFrontBio)(void* backend);
	DWORD (*GetEventHandles)(void* backend, HANDLE* events, DWORD count);
	BOOL (*GetUdpInfo)(void* backend, rdpGatewayUdpInfo* info);

	/* Tunnel reuse on redirection. All three are nullptr for a backend without support, which
	 * must then say why in RedirectUnsupported. */
	const char* RedirectUnsupported;

	/** Whether the settings select this backend in a configuration it can reuse. */
	BOOL (*RedirectSettingsEligible)(const rdpSettings* settings);
	/** Release the front BIO's hold on the tunnel, if its protocol state allows it. */
	BOOL (*DetachForRedirect)(void* backend);
	/** Close the old channel inside the tunnel and open one to the redirected target. */
	BOOL (*ReopenForRedirect)(void* backend, const char* hostname, UINT16 port, DWORD timeout);
} rdpGatewayOps;

/** The settings that identify a gateway. A detached tunnel is only reused for the same one. */
typedef struct
{
	char* hostname;
	UINT32 port;
	char* url;
	BOOL http;
	BOOL rpc;
	BOOL arm;
	BOOL websockets;
} rdpGatewayEndpoint;

struct rdp_gateway
{
	const rdpGatewayOps* ops;
	void* backend;
	rdpContext* context;
	BOOL detached;
	rdpGatewayEndpoint endpoint; /* only set while detached */
};

/* --- WST --- */

static void* gateway_wst_new(rdpTransport* transport)
{
	return wst_new(transport_get_context(transport));
}

static void gateway_wst_free(void* backend)
{
	wst_free(backend);
}

static BOOL gateway_wst_connect(void* backend, WINPR_ATTR_UNUSED const char* hostname,
                                WINPR_ATTR_UNUSED UINT16 port, DWORD timeout,
                                WINPR_ATTR_UNUSED BOOL* rpcFallback)
{
	return wst_connect(backend, timeout);
}

static BIO* gateway_wst_take_front_bio(void* backend)
{
	BIO* bio = wst_get_front_bio_and_take_ownership(backend);
	if (bio)
		(void)BIO_set_nonblock(bio, 0);
	return bio;
}

static DWORD gateway_wst_get_event_handles(void* backend, HANDLE* events, DWORD count)
{
	return wst_get_event_handles(backend, events, count);
}

static const rdpGatewayOps gateway_wst_ops = {
	GATEWAY_TYPE_WST,
	gateway_wst_new,
	gateway_wst_free,
	gateway_wst_connect,
	gateway_wst_take_front_bio,
	gateway_wst_get_event_handles,
	nullptr,
	"the websocket carries the RDP connection itself, there is no channel inside it that "
	"could be replaced, and the gateway ends it together with the connection to the old target",
	nullptr,
	nullptr,
	nullptr
};

/* --- RDG --- */

static void* gateway_rdg_new(rdpTransport* transport)
{
	return rdg_new(transport_get_context(transport));
}

static void gateway_rdg_free(void* backend)
{
	rdg_free(backend);
}

static BOOL gateway_rdg_connect(void* backend, WINPR_ATTR_UNUSED const char* hostname,
                                WINPR_ATTR_UNUSED UINT16 port, DWORD timeout, BOOL* rpcFallback)
{
	return rdg_connect(backend, timeout, rpcFallback);
}

static BIO* gateway_rdg_take_front_bio(void* backend)
{
	BIO* bio = rdg_get_front_bio_and_take_ownership(backend);
	if (bio)
		(void)BIO_set_nonblock(bio, 0);
	return bio;
}

static DWORD gateway_rdg_get_event_handles(void* backend, HANDLE* events, DWORD count)
{
	return rdg_get_event_handles(backend, events, count);
}

static BOOL gateway_rdg_get_udp_info(void* backend, rdpGatewayUdpInfo* info)
{
	return rdg_get_udp_info(backend, info);
}

static BOOL gateway_rdg_redirect_settings_eligible(const rdpSettings* settings)
{
	/* The HTTP transport, over two connections or a websocket, allows a new channel in an
	 * authorized tunnel ([MS-TSGU] 3.3.1, one channel state machine per channel). A GatewayUrl
	 * selects WST first and ARM resolves the target through a broker of its own, so neither
	 * is reused. */
	return freerdp_settings_get_bool(settings, FreeRDP_GatewayHttpTransport) &&
	       !freerdp_settings_get_bool(settings, FreeRDP_GatewayArmTransport) &&
	       !freerdp_settings_get_string(settings, FreeRDP_GatewayUrl) &&
	       freerdp_settings_get_string(settings, FreeRDP_GatewayHostname);
}

static BOOL gateway_rdg_detach_for_redirect(void* backend)
{
	return rdg_detach_for_redirect(backend);
}

static BOOL gateway_rdg_reopen_for_redirect(void* backend, WINPR_ATTR_UNUSED const char* hostname,
                                            WINPR_ATTR_UNUSED UINT16 port,
                                            WINPR_ATTR_UNUSED DWORD timeout)
{
	/* The channel create request takes the target from the settings, which the redirection
	 * already updated. Each phase is bounded by GatewayResponseTimeout, not the TCP timeout. */
	return rdg_reopen_channel(backend);
}

static const rdpGatewayOps gateway_rdg_ops = { GATEWAY_TYPE_RDG,
                                               gateway_rdg_new,
                                               gateway_rdg_free,
                                               gateway_rdg_connect,
                                               gateway_rdg_take_front_bio,
                                               gateway_rdg_get_event_handles,
                                               gateway_rdg_get_udp_info,
                                               nullptr,
                                               gateway_rdg_redirect_settings_eligible,
                                               gateway_rdg_detach_for_redirect,
                                               gateway_rdg_reopen_for_redirect };

/* --- TSG (RPC) --- */

static void* gateway_tsg_new(rdpTransport* transport)
{
	return tsg_new(transport);
}

static void gateway_tsg_free(void* backend)
{
	tsg_free(backend);
}

static BOOL gateway_tsg_connect(void* backend, const char* hostname, UINT16 port, DWORD timeout,
                                WINPR_ATTR_UNUSED BOOL* rpcFallback)
{
	return tsg_connect(backend, hostname, port, timeout);
}

static BIO* gateway_tsg_take_front_bio(void* backend)
{
	/* tsg_free does not free this BIO, whoever takes it owns it. */
	return tsg_get_bio(backend);
}

static DWORD gateway_tsg_get_event_handles(void* backend, HANDLE* events, DWORD count)
{
	return tsg_get_event_handles(backend, events, count);
}

static const rdpGatewayOps gateway_tsg_ops = {
	GATEWAY_TYPE_TSG,
	gateway_tsg_new,
	gateway_tsg_free,
	gateway_tsg_connect,
	gateway_tsg_take_front_bio,
	gateway_tsg_get_event_handles,
	nullptr,
	"[MS-TSGU] 3.2.3: TsProxyCloseChannel moves an RPC tunnel to Tunnel Close Pending, and "
	"TsProxyCreateChannel is only valid in Authorized, so a new channel needs a new tunnel",
	nullptr,
	nullptr,
	nullptr
};

/* --- generic --- */

static const rdpGatewayOps* gateway_ops_for_type(GATEWAY_TYPE type)
{
	switch (type)
	{
		case GATEWAY_TYPE_WST:
			return &gateway_wst_ops;
		case GATEWAY_TYPE_RDG:
			return &gateway_rdg_ops;
		case GATEWAY_TYPE_TSG:
			return &gateway_tsg_ops;
		default:
			return nullptr;
	}
}

static BOOL gateway_ops_support_redirect(const rdpGatewayOps* ops)
{
	return ops && ops->RedirectSettingsEligible && ops->DetachForRedirect && ops->ReopenForRedirect;
}

const char* gateway_type_string(GATEWAY_TYPE type)
{
	switch (type)
	{
		case GATEWAY_TYPE_WST:
			return "WST";
		case GATEWAY_TYPE_RDG:
			return "RDG";
		case GATEWAY_TYPE_TSG:
			return "TSG";
		default:
			return "UNKNOWN";
	}
}

static void gateway_endpoint_clear(rdpGatewayEndpoint* endpoint)
{
	WINPR_ASSERT(endpoint);
	free(endpoint->hostname);
	free(endpoint->url);
	const rdpGatewayEndpoint empty = WINPR_C_ARRAY_INIT;
	*endpoint = empty;
}

static BOOL gateway_copy_string(char** dst, const char* src)
{
	*dst = nullptr;
	if (!src)
		return TRUE;
	*dst = _strdup(src);
	return *dst != nullptr;
}

static BOOL gateway_endpoint_from_settings(rdpGatewayEndpoint* endpoint,
                                           const rdpSettings* settings)
{
	WINPR_ASSERT(endpoint);
	WINPR_ASSERT(settings);

	rdpGatewayEndpoint ep = WINPR_C_ARRAY_INIT;
	ep.port = freerdp_settings_get_uint32(settings, FreeRDP_GatewayPort);
	ep.http = freerdp_settings_get_bool(settings, FreeRDP_GatewayHttpTransport);
	ep.rpc = freerdp_settings_get_bool(settings, FreeRDP_GatewayRpcTransport);
	ep.arm = freerdp_settings_get_bool(settings, FreeRDP_GatewayArmTransport);
	ep.websockets = freerdp_settings_get_bool(settings, FreeRDP_GatewayHttpUseWebsockets);
	if (!gateway_copy_string(&ep.hostname,
	                         freerdp_settings_get_string(settings, FreeRDP_GatewayHostname)) ||
	    !gateway_copy_string(&ep.url, freerdp_settings_get_string(settings, FreeRDP_GatewayUrl)))
	{
		gateway_endpoint_clear(&ep);
		return FALSE;
	}
	*endpoint = ep;
	return TRUE;
}

static BOOL gateway_string_equal(const char* a, const char* b, BOOL ignoreCase)
{
	if (!a || !b)
		return a == b;
	return ignoreCase ? (_stricmp(a, b) == 0) : (strcmp(a, b) == 0);
}

static BOOL gateway_endpoint_matches(const rdpGatewayEndpoint* endpoint,
                                     const rdpSettings* settings)
{
	WINPR_ASSERT(endpoint);
	WINPR_ASSERT(settings);

	return (endpoint->port == freerdp_settings_get_uint32(settings, FreeRDP_GatewayPort)) &&
	       (endpoint->http == freerdp_settings_get_bool(settings, FreeRDP_GatewayHttpTransport)) &&
	       (endpoint->rpc == freerdp_settings_get_bool(settings, FreeRDP_GatewayRpcTransport)) &&
	       (endpoint->arm == freerdp_settings_get_bool(settings, FreeRDP_GatewayArmTransport)) &&
	       (endpoint->websockets ==
	        freerdp_settings_get_bool(settings, FreeRDP_GatewayHttpUseWebsockets)) &&
	       gateway_string_equal(endpoint->hostname,
	                            freerdp_settings_get_string(settings, FreeRDP_GatewayHostname),
	                            TRUE) &&
	       gateway_string_equal(endpoint->url,
	                            freerdp_settings_get_string(settings, FreeRDP_GatewayUrl), FALSE);
}

rdpGateway* gateway_wrap(rdpContext* context, GATEWAY_TYPE type, void* backend)
{
	const rdpGatewayOps* ops = gateway_ops_for_type(type);
	if (!backend)
		return nullptr;

	rdpGateway* gateway = ops ? calloc(1, sizeof(rdpGateway)) : nullptr;
	if (!gateway)
	{
		if (ops)
			ops->Free(backend);
		return nullptr;
	}

	/* A backend either implements all of tunnel reuse or says why it cannot. */
	WINPR_ASSERT(gateway_ops_support_redirect(ops) || ops->RedirectUnsupported);
	gateway->ops = ops;
	gateway->backend = backend;
	gateway->context = context;
	return gateway;
}

rdpGateway* gateway_new(rdpTransport* transport, GATEWAY_TYPE type)
{
	WINPR_ASSERT(transport);

	const rdpGatewayOps* ops = gateway_ops_for_type(type);
	if (!ops)
		return nullptr;

	void* backend = ops->New(transport);
	if (!backend)
	{
		WLog_ERR(TAG, "creating the %s gateway failed", gateway_type_string(type));
		return nullptr;
	}
	return gateway_wrap(transport_get_context(transport), type, backend);
}

void gateway_free(rdpGateway* gateway)
{
	if (!gateway)
		return;

	gateway->ops->Free(gateway->backend);
	gateway_endpoint_clear(&gateway->endpoint);
	free(gateway);
}

GATEWAY_TYPE gateway_get_type(const rdpGateway* gateway)
{
	WINPR_ASSERT(gateway);
	return gateway->ops->type;
}

rdpTsg* gateway_get_tsg(rdpGateway* gateway)
{
	if (!gateway || (gateway->ops->type != GATEWAY_TYPE_TSG))
		return nullptr;
	return gateway->backend;
}

BOOL gateway_connect(rdpGateway* gateway, const char* hostname, UINT16 port, DWORD timeout,
                     BOOL* rpcFallback)
{
	WINPR_ASSERT(gateway);
	WINPR_ASSERT(!gateway->detached);
	return gateway->ops->Connect(gateway->backend, hostname, port, timeout, rpcFallback);
}

BIO* gateway_get_front_bio_and_take_ownership(rdpGateway* gateway)
{
	WINPR_ASSERT(gateway);
	WINPR_ASSERT(!gateway->detached);
	return gateway->ops->TakeFrontBio(gateway->backend);
}

DWORD gateway_get_event_handles(rdpGateway* gateway, HANDLE* events, DWORD count)
{
	WINPR_ASSERT(gateway);
	return gateway->ops->GetEventHandles(gateway->backend, events, count);
}

BOOL gateway_get_udp_info(rdpGateway* gateway, rdpGatewayUdpInfo* info)
{
	WINPR_ASSERT(info);
	if (!gateway || gateway->detached || !gateway->ops->GetUdpInfo)
		return FALSE;
	return gateway->ops->GetUdpInfo(gateway->backend, info);
}

BOOL gateway_supports_redirect(const rdpGateway* gateway)
{
	return gateway && gateway_ops_support_redirect(gateway->ops);
}

BOOL gateway_detach_for_redirect(rdpGateway* gateway)
{
	if (!gateway || gateway->detached)
		return FALSE;

	const char* name = gateway_type_string(gateway->ops->type);
	if (!gateway_supports_redirect(gateway))
	{
		WLog_INFO(TAG, "[GATEWAY-REUSE] The %s gateway cannot reuse its tunnel: %s", name,
		          gateway->ops->RedirectUnsupported);
		return FALSE;
	}

	WINPR_ASSERT(gateway->context);
	const rdpSettings* settings = gateway->context->settings;
	if (!freerdp_settings_get_bool(settings, FreeRDP_GatewayEnabled) ||
	    !gateway->ops->RedirectSettingsEligible(settings))
	{
		WLog_INFO(TAG, "[GATEWAY-REUSE] The %s gateway settings are not eligible for reuse", name);
		return FALSE;
	}

	/* Record the gateway first: nothing below can fail after the backend has let go. */
	rdpGatewayEndpoint endpoint = WINPR_C_ARRAY_INIT;
	if (!gateway_endpoint_from_settings(&endpoint, settings))
	{
		WLog_INFO(TAG, "[GATEWAY-REUSE] Cannot record the %s gateway endpoint", name);
		return FALSE;
	}

	if (!gateway->ops->DetachForRedirect(gateway->backend))
	{
		WLog_INFO(TAG, "[GATEWAY-REUSE] The %s tunnel state does not allow reuse", name);
		gateway_endpoint_clear(&endpoint);
		return FALSE;
	}

	gateway_endpoint_clear(&gateway->endpoint);
	gateway->endpoint = endpoint;
	gateway->detached = TRUE;
	WLog_DBG(TAG, "[GATEWAY-REUSE] Detached the %s tunnel", name);
	return TRUE;
}

BOOL gateway_redirect_matches(const rdpGateway* gateway, const rdpSettings* settings)
{
	return gateway && settings && gateway->detached && gateway_supports_redirect(gateway) &&
	       freerdp_settings_get_bool(settings, FreeRDP_GatewayEnabled) &&
	       gateway->ops->RedirectSettingsEligible(settings) &&
	       gateway_endpoint_matches(&gateway->endpoint, settings);
}

BOOL gateway_reopen_for_redirect(rdpGateway* gateway, const char* hostname, UINT16 port,
                                 DWORD timeout)
{
	WINPR_ASSERT(gateway);
	WINPR_ASSERT(gateway->detached);
	WINPR_ASSERT(gateway_supports_redirect(gateway));

	if (!gateway->ops->ReopenForRedirect(gateway->backend, hostname, port, timeout))
		return FALSE;

	gateway_endpoint_clear(&gateway->endpoint);
	gateway->detached = FALSE;
	return TRUE;
}
