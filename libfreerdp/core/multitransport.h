/**
 * FreeRDP: A Remote Desktop Protocol Implementation
 * Multitransport PDUs
 *
 * Copyright 2014 Dell Software <Mike.McDonald@software.dell.com>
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

#ifndef FREERDP_LIB_CORE_MULTITRANSPORT_H
#define FREERDP_LIB_CORE_MULTITRANSPORT_H

typedef struct rdp_multitransport rdpMultitransport;

#include "rdp.h"
#include "state.h"

#include <freerdp/freerdp.h>
#include <freerdp/api.h>

#include <winpr/stream.h>

typedef enum
{
	INITIATE_REQUEST_PROTOCOL_UDPFECR = 0x01,
	INITIATE_REQUEST_PROTOCOL_UDPFECL = 0x02
} MultitransportRequestProtocol;

typedef state_run_t (*MultiTransportRequestCb)(rdpMultitransport* multi, UINT32 reqId,
                                               UINT16 reqProto, const BYTE* cookie);
typedef state_run_t (*MultiTransportResponseCb)(rdpMultitransport* multi, UINT32 reqId,
                                                UINT32 hrResponse);

#define RDPUDP_COOKIE_LEN 16
#define RDPUDP_COOKIE_HASHLEN 32

WINPR_ATTR_NODISCARD
FREERDP_LOCAL state_run_t multitransport_recv_request(rdpMultitransport* multi, wStream* s);

WINPR_ATTR_NODISCARD
FREERDP_LOCAL state_run_t multitransport_server_request(rdpMultitransport* multi, UINT16 reqProto);

WINPR_ATTR_NODISCARD
FREERDP_LOCAL state_run_t multitransport_recv_response(rdpMultitransport* multi, wStream* s);

WINPR_ATTR_NODISCARD
FREERDP_LOCAL BOOL multitransport_client_send_response(rdpMultitransport* multi, UINT32 reqId,
                                                       HRESULT hr);

/** Client: an Initiate Multitransport Request that came on the "conctrl" channel of Azure
 *  Virtual Desktop, with the host's ICE candidates. The tunnel runs on the pair ICE finds, and
 *  the response goes back on "conctrl".
 *  @param remote the host's candidate JSON, or nullptr if it sent none
 *  @param iceServers the iceServersConfig JSON of the gateway, or nullptr */
WINPR_ATTR_NODISCARD
FREERDP_LOCAL state_run_t multitransport_client_request_ice(rdpMultitransport* multi, UINT32 reqId,
                                                            UINT16 reqProto, const BYTE* cookie,
                                                            const char* remote, size_t remoteLength,
                                                            const char* iceServers);

/** Event that is set while tunnel events wait for multitransport_check(). */
WINPR_ATTR_NODISCARD
FREERDP_LOCAL HANDLE multitransport_get_event_handle(rdpMultitransport* multi);

/** Handles tunnel events on the thread running the main loop. */
WINPR_ATTR_NODISCARD
FREERDP_LOCAL BOOL multitransport_check(rdpMultitransport* multi);

/** Sends a complete RDP_TUNNEL_SUBHEADER auto-detect PDU over the reliable UDP tunnel. */
WINPR_ATTR_NODISCARD
FREERDP_LOCAL BOOL multitransport_send_autodetect_response(rdpMultitransport* multi,
                                                           const BYTE* data, size_t length);

/* TRUE while the reliable UDP tunnel is up and carries data. */
WINPR_ATTR_NODISCARD
FREERDP_LOCAL BOOL multitransport_tunnel_ready(rdpMultitransport* multi);

#if defined(WITH_RDPEUDP_SERVER)
/** Server: queues a DVC PDU for the reliable UDP tunnel. Use multitransport_flush_dvc() to
 *  send the batch, or freerdp_multitransport_send_dvc() to send immediately. */
WINPR_ATTR_NODISCARD
FREERDP_LOCAL BOOL multitransport_queue_dvc(rdpMultitransport* multi, const BYTE* data,
                                            size_t length);

/** Server: sends all DVC PDUs that have been queued using multitransport_queue_dvc(). */
WINPR_ATTR_NODISCARD
FREERDP_LOCAL BOOL multitransport_flush_dvc(rdpMultitransport* multi);

/** Server: while \b hold is set the tunnel accepts no more data from the client, which sends it
 *  again later. Data already on its way to the main loop still arrives. Any thread.
 *  @param multi may be \b nullptr */
FREERDP_LOCAL void multitransport_hold_tunnel_data(rdpMultitransport* multi, BOOL hold);

/** Server: \b TRUE if the tunnel thread has failed the tunnel, also before the main loop has
 *  handled that and told the channel code. Any thread.
 *  @param multi may be \b nullptr */
WINPR_ATTR_NODISCARD
FREERDP_LOCAL BOOL multitransport_tunnel_has_failed(rdpMultitransport* multi);

/** Server: Sends a Bandwidth Measure Start or Stop over the tunnel if the transport
 *  selects it. These must remain ordered with channel data, as the client measures
 *  the data in between. If the tunnel is not ready, the request fails rather than
 *  falling back to TCP.
 *  @param rc Set to FALSE on error or if the tunnel is not ready.
 *  @return TRUE for RDP_TRANSPORT_UDP_R. */
WINPR_ATTR_NODISCARD
FREERDP_LOCAL BOOL multitransport_server_send_autodetect(rdpMultitransport* multi,
                                                         RDP_TRANSPORT_TYPE transport,
                                                         UINT16 sequenceNumber, UINT16 requestType,
                                                         BOOL* rc);

/** Server: appends the multitransport event handle to the events array if the server
 *  offers a tunnel.
 *  @return the new number of handles in use */
WINPR_ATTR_NODISCARD
FREERDP_LOCAL DWORD multitransport_server_add_event(rdpMultitransport* multi, HANDLE* events,
                                                    DWORD used, DWORD count);

/** Stops the tunnel of a disconnecting server peer. LinkChanged reports
 *  FREERDP_UDP_LINK_NONE first, while the application context remains valid. */
FREERDP_LOCAL void multitransport_server_disconnect(rdpContext* context);

#endif

/** TRUE when the connection was ended because its UDP tunnel broke down. Cleared by
 * multitransport_reset(). */
WINPR_ATTR_NODISCARD
FREERDP_LOCAL BOOL multitransport_ended_connection(const rdpMultitransport* multi);

/** Tears down any tunnel, e.g. when the main connection goes away. */
FREERDP_LOCAL void multitransport_reset(rdpMultitransport* multi);

FREERDP_LOCAL void multitransport_free(rdpMultitransport* multi);

WINPR_ATTR_MALLOC(multitransport_free, 1)
WINPR_ATTR_NODISCARD
FREERDP_LOCAL rdpMultitransport* multitransport_new(rdpRdp* rdp, UINT16 protocol);

#endif /* FREERDP_LIB_CORE_MULTITRANSPORT_H */
