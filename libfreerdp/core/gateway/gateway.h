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

#pragma once

#include <winpr/wtypes.h>
#include <winpr/winpr.h>
#include <winpr/winsock.h>

#include <freerdp/api.h>
#include <freerdp/types.h>
#include <freerdp/settings.h>

/* needed for BIO */
#include <openssl/ssl.h>

/* Deliberately no backend headers here: transport.h includes this header, and tsg.h includes
 * transport.h again (through rpc.h and tcp.h). */
typedef struct rdp_tsg rdpTsg;

/**
 * A gateway tunnel carrying the RDP connection, independent of the protocol used to reach the
 * gateway. The transport owns exactly one of these while connected through a gateway.
 *
 * Every backend implements creation, connection, the front BIO and event handles. A backend can
 * also implement tunnel reuse: on a server redirection the authorized tunnel is detached from the
 * old transport, kept across the transport reset, and only the channel inside it is replaced for
 * the redirected target. This avoids authenticating to the gateway again (which may involve MFA).
 *
 * Every backend either implements reuse or names the reason it cannot: the RDG HTTP transport
 * (two connections or websocket) implements it, the RPC transport (TSG) and WST cannot.
 *
 * The generic layer decides whether reuse is enabled, remembers which gateway the tunnel belongs
 * to and checks that the redirected connection still goes through that same gateway. The backend
 * only decides whether its own protocol state allows the tunnel to be detached and does the
 * protocol exchange that replaces the channel.
 */
typedef struct rdp_gateway rdpGateway;

typedef enum
{
	GATEWAY_TYPE_WST, /**< Websocket transport (GatewayUrl, e.g. Azure Virtual Desktop) */
	GATEWAY_TYPE_RDG, /**< RD Gateway over HTTP or websocket [MS-TSGU] 2.2.3 */
	GATEWAY_TYPE_TSG  /**< RD Gateway over RPC [MS-TSGU] 2.2.2 */
} GATEWAY_TYPE;

/** Parameters needed to open an [MS-TSGU] RDGUDP side channel to the gateway.
 *  Pointers are borrowed from the gateway and remain valid only during the synchronous setup call;
 *  callers starting a background thread must copy what they need. */
typedef struct
{
	struct sockaddr_storage address;
	size_t addressLength;
	UINT16 udpPort;
	UINT16 targetPort;
	const char* gatewayHostname;
	const BYTE* gatewayPublicKey;
	size_t gatewayPublicKeyLength;
	const BYTE* authnCookie;
	size_t authnCookieLength;
	UINT32 tlsSecLevel;
	BOOL hasCorrelationId;
	BYTE correlationId[16];
} rdpGatewayUdpInfo;

FREERDP_LOCAL void gateway_free(rdpGateway* gateway);

/** Create an unconnected gateway of the given type. */
WINPR_ATTR_MALLOC(gateway_free, 1)
FREERDP_LOCAL rdpGateway* gateway_new(rdpTransport* transport, GATEWAY_TYPE type);

/** Wrap an existing backend instance (rdpWst*, rdpRdg* or rdpTsg*), taking ownership of it.
 *  The backend instance is freed if wrapping fails. */
WINPR_ATTR_MALLOC(gateway_free, 1)
FREERDP_LOCAL rdpGateway* gateway_wrap(rdpContext* context, GATEWAY_TYPE type, void* backend);

WINPR_ATTR_NODISCARD
FREERDP_LOCAL GATEWAY_TYPE gateway_get_type(const rdpGateway* gateway);

WINPR_ATTR_NODISCARD
FREERDP_LOCAL const char* gateway_type_string(GATEWAY_TYPE type);

/** @return the TSG backend, or nullptr if this is not an RPC gateway. */
WINPR_ATTR_NODISCARD
FREERDP_LOCAL rdpTsg* gateway_get_tsg(rdpGateway* gateway);

/**
 * Establish the tunnel and the channel to hostname:port.
 * @param rpcFallback Only used by GATEWAY_TYPE_RDG: set when the gateway asks for RPC instead.
 */
WINPR_ATTR_NODISCARD
FREERDP_LOCAL BOOL gateway_connect(rdpGateway* gateway, const char* hostname, UINT16 port,
                                   DWORD timeout, BOOL* rpcFallback);

/** The BIO the RDP transport reads and writes. The caller owns it afterwards. */
WINPR_ATTR_NODISCARD
FREERDP_LOCAL BIO* gateway_get_front_bio_and_take_ownership(rdpGateway* gateway);

WINPR_ATTR_NODISCARD
FREERDP_LOCAL DWORD gateway_get_event_handles(rdpGateway* gateway, HANDLE* events, DWORD count);

/** Populate \b info if the gateway supports [MS-TSGU] UDP transport and returned a UDP port and
 *  authentication cookie for the active channel. */
WINPR_ATTR_NODISCARD
FREERDP_LOCAL BOOL gateway_get_udp_info(rdpGateway* gateway, rdpGatewayUdpInfo* info);

/* --- Tunnel reuse across a server redirection --- */

/** Whether this gateway's backend implements tunnel reuse at all. */
WINPR_ATTR_NODISCARD
FREERDP_LOCAL BOOL gateway_supports_redirect(const rdpGateway* gateway);

/**
 * Detach the tunnel from the front BIO handed out earlier, so that the gateway survives the
 * destruction of that BIO and of the transport it is part of. Records the gateway the tunnel
 * belongs to. On failure the gateway is unchanged and must be freed as usual.
 */
WINPR_ATTR_NODISCARD
FREERDP_LOCAL BOOL gateway_detach_for_redirect(rdpGateway* gateway);

/** Whether a detached tunnel can carry a connection made with these settings. */
WINPR_ATTR_NODISCARD
FREERDP_LOCAL BOOL gateway_redirect_matches(const rdpGateway* gateway, const rdpSettings* settings);

/**
 * Replace the channel inside a detached tunnel with one to hostname:port. On success the front
 * BIO for the new channel is available from gateway_get_front_bio_and_take_ownership. On failure
 * the tunnel is unusable and the gateway must be freed.
 */
WINPR_ATTR_NODISCARD
FREERDP_LOCAL BOOL gateway_reopen_for_redirect(rdpGateway* gateway, const char* hostname,
                                               UINT16 port, DWORD timeout);
