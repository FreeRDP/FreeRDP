/**
 * FreeRDP: A Remote Desktop Protocol Implementation
 * Multitransport tunnel ([MS-RDPEMT]) over reliable RDP-UDP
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

#ifndef FREERDP_LIB_CORE_RDPEMT_H
#define FREERDP_LIB_CORE_RDPEMT_H

#include <winpr/wtypes.h>
#include <winpr/winsock.h>
#include <winpr/wlog.h>
#include <winpr/stream.h>
#include <winpr/collections.h>

#include <freerdp/config.h>
#include <freerdp/api.h>
#include "gateway/gateway.h"
#if defined(WITH_RDPEUDP)
#include "udplistener.h"
#include "ice.h"
#endif

/** @brief A client side multitransport tunnel.
 *
 * Runs its own thread: it brings up a reliable RDP-UDP connection, a TLS session inside it, and
 * the [MS-RDPEMT] tunnel inside that, and then carries tunnel data both ways.
 */
typedef struct rdp_emt rdpEmt;

typedef enum
{
	RDPEMT_EVENT_READY,        /**< Server accepted the Tunnel Create Request. */
	RDPEMT_EVENT_FAILED,       /**< Tunnel setup failed or connection lost. */
	RDPEMT_EVENT_DATA,         /**< HigherLayerData from a Tunnel Data PDU. */
	RDPEMT_EVENT_AUTODETECT,   /**< RDP_TUNNEL_SUBHEADER (from SubHeaderLength):
	 TYPE_ID_AUTODETECT_REQUEST on client,
	 TYPE_ID_AUTODETECT_RESPONSE on server. */
	RDPEMT_EVENT_SYN_RECEIVED, /**< Server: SYN with cookie hash received. */
	RDPEMT_EVENT_WRITABLE,     /**< Server: tunnel send buffer has space. */
	RDPEMT_EVENT_RESPONSE_DUE, /**< Server: 1s after RDPEMT_SERVER_RESPONSE_TIMEOUT_MS expired. */
	RDPEMT_EVENT_CANDIDATES    /**< Client with ICE: our candidates for the host (JSON), see
	                              rdpemt_start_ice(). */
} RDPEMT_EVENT;

/** Server: timeout for client to send Initiate Multitransport Response before the
 *  tunnel is torn down. */
#define RDPEMT_SERVER_RESPONSE_TIMEOUT_MS 30000

/** Called on the tunnel thread. Data for RDPEMT_EVENT_DATA and RDPEMT_EVENT_AUTODETECT
 * is valid only for the duration of the call. */
typedef void (*rdpEmtEventFn)(void* custom, rdpEmt* emt, RDPEMT_EVENT event, const BYTE* data,
                              size_t length);

/** Called on the tunnel thread instead of RDPEMT_EVENT_DATA, see rdpemt_set_receiver(). It owns
 * \b s, sealed and at position 0. \b FALSE fails the tunnel. */
typedef BOOL (*rdpEmtReceiverFn)(void* custom, wStream* s);

/** Called on the tunnel thread before each client datagram, see rdpemt_set_receive_hold().
 * \b TRUE while the owner cannot take more tunnel data. Must not block or take locks. */
typedef BOOL (*rdpEmtHoldFn)(void* custom);

#if defined(WITH_RDPEUDP)

/** UDP multitransport is compiled in (-DWITH_RDPEUDP=ON, which requires OpenSSL). */
WINPR_ATTR_NODISCARD
FREERDP_LOCAL BOOL rdpemt_is_supported(void);

FREERDP_LOCAL void rdpemt_free(rdpEmt* emt);

/**
 * @param requestId the requestId of the Initiate Multitransport Request PDU
 * @param cookie the 16 byte securityCookie of that request
 * @param hostname the server name, used for SNI
 * @param publicKey the public key of the server certificate on the main connection. The TLS
 *        session inside the tunnel is only accepted when it presents the same key.
 */
WINPR_ATTR_MALLOC(rdpemt_free, 1)
WINPR_ATTR_NODISCARD
FREERDP_LOCAL rdpEmt* rdpemt_new(wLog* log, UINT32 requestId, const BYTE* cookie,
                                 const char* hostname, const BYTE* publicKey,
                                 size_t publicKeyLength, rdpEmtEventFn callback, void* custom);

WINPR_ATTR_NODISCARD
FREERDP_LOCAL BOOL rdpemt_start(rdpEmt* emt, const struct sockaddr* addr, size_t addrlen);

/** Client: starts the tunnel over an [MS-TSGU] RDGUDP side channel to the RD Gateway. */
WINPR_ATTR_NODISCARD
FREERDP_LOCAL BOOL rdpemt_start_gateway(rdpEmt* emt, const rdpGatewayUdpInfo* gateway);

/** Starts the tunnel on a path that ICE finds, e.g. through a TURN relay. The tunnel thread
 *  drives ice: it gathers candidates (RDPEMT_EVENT_CANDIDATES carries them for the host), answers
 *  the host's checks and sends the SYN on the pair the host nominates.
 *  @param ice taken over by the tunnel, also when this fails */
WINPR_ATTR_NODISCARD
FREERDP_LOCAL BOOL rdpemt_start_ice(rdpEmt* emt, rdpIce* ice);

#if defined(WITH_RDPEUDP_SERVER)
/** @brief Server-side reliable tunnel for an Initiate Multitransport Request.
 * Waits on its flow (see rdpemt_get_flow()) for a client SYN carrying the cookie hash,
 * performs TLS using the main connection's cert/key, and accepts a Tunnel Create Request
 * matching requestId and cookie. RDPEMT_EVENT_READY follows the Tunnel Create Response.
 * @param manual If TRUE, no internal thread is created; freerdp_udp_flow_check() drives the tunnel.
 */
WINPR_ATTR_MALLOC(rdpemt_free, 1)
WINPR_ATTR_NODISCARD
FREERDP_LOCAL rdpEmt* rdpemt_new_server(wLog* log, UINT32 requestId, const BYTE* cookie,
                                        struct rdp_certificate* cert,
                                        const struct rdp_private_key* key, BOOL manual,
                                        rdpEmtEventFn callback, void* custom);
#endif

/** Server: applies main connection TLS settings; call before TLS handshake. The tunnel
 *  requires at least TLS 1.2.
 *  @param maxVersion 0 for highest supported version.
 *  @param ciphers Cipher list, or \b nullptr for default ECDHE ciphers.
 *  @return \b FALSE if maxVersion < TLS 1.2; in this case, do not offer the tunnel. */
WINPR_ATTR_NODISCARD
FREERDP_LOCAL BOOL rdpemt_set_tls_settings(rdpEmt* emt, UINT16 minVersion, UINT16 maxVersion,
                                           UINT32 secLevel, const char* ciphers);

/** Server: asks \b hold, with the custom pointer of the tunnel's callback, before each client
 *  datagram. While it returns \b TRUE the tunnel accepts no data from the client, which sends
 *  it again later (rdpudp_set_receive_hold()), so what the owner has queued stops growing. */
FREERDP_LOCAL void rdpemt_set_receive_hold(rdpEmt* emt, rdpEmtHoldFn hold);

/** \b TRUE once the tunnel has failed; the RDPEMT_EVENT_FAILED for it may still be on its way. */
WINPR_ATTR_NODISCARD
FREERDP_LOCAL BOOL rdpemt_has_failed(rdpEmt* emt);

#if defined(WITH_RDPEUDP_SERVER)
/** Server: flow from which the tunnel receives datagrams. Owned by the tunnel. */
WINPR_ATTR_NODISCARD
FREERDP_LOCAL rdpUdpFlow* rdpemt_get_flow(const rdpEmt* emt);
#endif

/** Server: tunnel's view of the link. Thread-safe. */
FREERDP_LOCAL void rdpemt_get_send_state(rdpEmt* emt, rdpUdpSendState* state);

/** Server: maximum data queued for the link before the tunnel fails. Thread-safe.
 *  @param limit Limit in bytes; 0 for default. */
FREERDP_LOCAL void rdpemt_set_send_limit(rdpEmt* emt, size_t limit);

/** Sends one Tunnel Data PDU. Thread safe. */
WINPR_ATTR_NODISCARD
FREERDP_LOCAL BOOL rdpemt_send_data(rdpEmt* emt, const BYTE* data, size_t length);

/** Sends one RDP_TUNNEL_SUBHEADER, from SubHeaderLength on, in a Tunnel Data PDU without
 * HigherLayerData. Thread safe. */
WINPR_ATTR_NODISCARD
FREERDP_LOCAL BOOL rdpemt_send_subheader(rdpEmt* emt, const BYTE* subHeader, size_t length);

/** Server: flushes data batched by rdpemt_send_data(). Thread-safe. */
WINPR_ATTR_NODISCARD
FREERDP_LOCAL BOOL rdpemt_flush(rdpEmt* emt);

WINPR_ATTR_NODISCARD
FREERDP_LOCAL UINT32 rdpemt_get_request_id(const rdpEmt* emt);

/** @return A unique identifier for this tunnel within the current process. */
WINPR_ATTR_NODISCARD
FREERDP_LOCAL UINT32 rdpemt_get_serial(const rdpEmt* emt);

/** Hands tunnel data to \b receiver from now on, instead of raising RDPEMT_EVENT_DATA. Thread
 * safe.
 * @param pending the queue the events go to. Without a receiver set already, it is only set
 *        while pending is empty, so data does not overtake data still waiting there.
 * @return \b FALSE if data may still wait in pending */
WINPR_ATTR_NODISCARD
FREERDP_LOCAL BOOL rdpemt_set_receiver(rdpEmt* emt, rdpEmtReceiverFn receiver, void* custom,
                                       wQueue* pending);

/** Raises RDPEMT_EVENT_DATA again. Once this returns, the tunnel thread is out of the receiver
 * it had. Thread safe. */
FREERDP_LOCAL void rdpemt_clear_receiver(rdpEmt* emt);

/** The tunnel data handed to the receiver since the last call, after the tunnel headers. Thread
 * safe. */
WINPR_ATTR_NODISCARD
FREERDP_LOCAL UINT32 rdpemt_take_direct_bytes(rdpEmt* emt);

#else

/* Built without UDP multitransport: requests are declined and no tunnel ever exists. */
WINPR_ATTR_NODISCARD
static inline BOOL rdpemt_is_supported(void)
{
	return FALSE;
}

static inline void rdpemt_free(WINPR_ATTR_UNUSED rdpEmt* emt)
{
}

WINPR_ATTR_NODISCARD
static inline rdpEmt*
rdpemt_new(WINPR_ATTR_UNUSED wLog* log, WINPR_ATTR_UNUSED UINT32 requestId,
           WINPR_ATTR_UNUSED const BYTE* cookie, WINPR_ATTR_UNUSED const char* hostname,
           WINPR_ATTR_UNUSED const BYTE* publicKey, WINPR_ATTR_UNUSED size_t publicKeyLength,
           WINPR_ATTR_UNUSED rdpEmtEventFn callback, WINPR_ATTR_UNUSED void* custom)
{
	return nullptr;
}

WINPR_ATTR_NODISCARD
static inline BOOL rdpemt_start(WINPR_ATTR_UNUSED rdpEmt* emt,
                                WINPR_ATTR_UNUSED const struct sockaddr* addr,
                                WINPR_ATTR_UNUSED size_t addrlen)
{
	return FALSE;
}

WINPR_ATTR_NODISCARD
static inline BOOL rdpemt_start_gateway(WINPR_ATTR_UNUSED rdpEmt* emt,
                                        WINPR_ATTR_UNUSED const rdpGatewayUdpInfo* gateway)
{
	return FALSE;
}

WINPR_ATTR_NODISCARD
static inline BOOL rdpemt_send_data(WINPR_ATTR_UNUSED rdpEmt* emt,
                                    WINPR_ATTR_UNUSED const BYTE* data,
                                    WINPR_ATTR_UNUSED size_t length)
{
	return FALSE;
}

WINPR_ATTR_NODISCARD
static inline BOOL rdpemt_send_subheader(WINPR_ATTR_UNUSED rdpEmt* emt,
                                         WINPR_ATTR_UNUSED const BYTE* subHeader,
                                         WINPR_ATTR_UNUSED size_t length)
{
	return FALSE;
}

WINPR_ATTR_NODISCARD
static inline UINT32 rdpemt_get_request_id(WINPR_ATTR_UNUSED const rdpEmt* emt)
{
	return 0;
}

WINPR_ATTR_NODISCARD
static inline UINT32 rdpemt_get_serial(WINPR_ATTR_UNUSED const rdpEmt* emt)
{
	return 0;
}

WINPR_ATTR_NODISCARD
static inline BOOL rdpemt_set_receiver(WINPR_ATTR_UNUSED rdpEmt* emt,
                                       WINPR_ATTR_UNUSED rdpEmtReceiverFn receiver,
                                       WINPR_ATTR_UNUSED void* custom,
                                       WINPR_ATTR_UNUSED wQueue* pending)
{
	return FALSE;
}

static inline void rdpemt_clear_receiver(WINPR_ATTR_UNUSED rdpEmt* emt)
{
}

WINPR_ATTR_NODISCARD
static inline BOOL rdpemt_flush(WINPR_ATTR_UNUSED rdpEmt* emt)
{
	return FALSE;
}

#endif

#endif /* FREERDP_LIB_CORE_RDPEMT_H */
