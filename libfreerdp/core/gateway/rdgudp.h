/**
 * FreeRDP: A Remote Desktop Protocol Implementation
 * Remote Desktop Gateway UDP transport ([MS-TSGU] RDGUDP)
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
#include <winpr/winsock.h>
#include <winpr/wlog.h>

#include <freerdp/api.h>

#include "gateway.h"

/** @brief Client side of an [MS-TSGU] RDGUDP side channel.
 *
 * Runs DTLS over UDP to the RD Gateway, authenticates the channel with CONNECT_PKT_FRAGMENT /
 * CONNECT_PKT_RESP, and then encapsulates [MS-RDPEUDP] / [MS-RDPEUDP2] datagrams inside
 * DATA_PKT frames.
 *
 * Not thread-safe; the caller must serialize access (as rdpEmt does with its tunnel lock).
 */
typedef struct rdp_rdg_udp rdpRdgUdp;

typedef enum
{
	RDGUDP_STATE_INITIAL,
	RDGUDP_STATE_DTLS_HANDSHAKE,
	RDGUDP_STATE_CONNECTING,
	RDGUDP_STATE_CONNECTED,
	RDGUDP_STATE_FAILED
} RDGUDP_STATE;

/** Delivers one inner [MS-RDPEUDP] datagram extracted from a DATA_PKT.
 *  The buffer may be modified in place by the receiver (as rdpudp_receive() expects).
 *  Returning FALSE fails the RDGUDP tunnel. */
typedef BOOL (*rdpRdgUdpReceiveFn)(void* custom, BYTE* data, size_t length);

/** Sends one raw outer UDP datagram (used in socketless test mode). */
typedef BOOL (*rdpRdgUdpWireSendFn)(void* custom, const BYTE* data, size_t length);

/** Clock override returning monotonic time in milliseconds (used by unit tests). */
typedef UINT64 (*rdpRdgUdpClockFn)(void* custom);

FREERDP_LOCAL void rdgudp_free(rdpRdgUdp* rdgudp);

/** Creates a new RDGUDP client instance, copying all fields it needs from \b info. */
WINPR_ATTR_MALLOC(rdgudp_free, 1)
WINPR_ATTR_NODISCARD
FREERDP_LOCAL rdpRdgUdp* rdgudp_new(wLog* log, const rdpGatewayUdpInfo* info,
                                    rdpRdgUdpReceiveFn receive, void* custom);

/** Opens a non-blocking UDP socket to the gateway address in \b info and starts the DTLS
 *  handshake. */
WINPR_ATTR_NODISCARD
FREERDP_LOCAL BOOL rdgudp_connect(rdpRdgUdp* rdgudp);

/** Socketless variant for tests: uses \b wireSend for outgoing UDP datagrams and expects
 *  incoming UDP datagrams via rdgudp_receive_wire(). */
WINPR_ATTR_NODISCARD
FREERDP_LOCAL BOOL rdgudp_connect_custom(rdpRdgUdp* rdgudp, rdpRdgUdpWireSendFn wireSend,
                                         void* wireSendCustom);

/** Feeds one raw incoming UDP datagram from the gateway (socketless test mode). */
WINPR_ATTR_NODISCARD
FREERDP_LOCAL BOOL rdgudp_receive_wire(rdpRdgUdp* rdgudp, const BYTE* data, size_t length);

/** Reads pending UDP datagrams from the socket (if owned) and drives DTLS / connect timers. */
WINPR_ATTR_NODISCARD
FREERDP_LOCAL BOOL rdgudp_check(rdpRdgUdp* rdgudp);

/** Sends one inner [MS-RDPEUDP] datagram wrapped in a DATA_PKT over DTLS.
 *  May only be called once rdgudp_get_state() == RDGUDP_STATE_CONNECTED. */
WINPR_ATTR_NODISCARD
FREERDP_LOCAL BOOL rdgudp_send(rdpRdgUdp* rdgudp, const BYTE* data, size_t length);

WINPR_ATTR_NODISCARD
FREERDP_LOCAL SOCKET rdgudp_get_socket(const rdpRdgUdp* rdgudp);

WINPR_ATTR_NODISCARD
FREERDP_LOCAL RDGUDP_STATE rdgudp_get_state(const rdpRdgUdp* rdgudp);

/** Maximum inner [MS-RDPEUDP] datagram size that fits inside DATA_PKT + DTLS for the
 *  negotiated path MTU. */
WINPR_ATTR_NODISCARD
FREERDP_LOCAL UINT16 rdgudp_get_max_payload(const rdpRdgUdp* rdgudp);

/** Milliseconds until the next DTLS or CONNECT_PKT retry timer is due. */
WINPR_ATTR_NODISCARD
FREERDP_LOCAL UINT32 rdgudp_get_timeout(const rdpRdgUdp* rdgudp);

/** Sets AASYNDATA.snSendISN sent in CONNECT_PKT (default -1). Must be called before connect. */
FREERDP_LOCAL void rdgudp_set_send_isn(rdpRdgUdp* rdgudp, INT32 sendIsn);

/** If the gateway established the target [MS-RDPEUDP] SYN/SYN+ACK during CONNECT_PKT and
 *  returned a non-sentinel AASYNDATARESP.snRecvISN (!= -1), writes it to \b recvIsn and
 *  returns TRUE. */
WINPR_ATTR_NODISCARD
FREERDP_LOCAL BOOL rdgudp_get_recv_isn(const rdpRdgUdp* rdgudp, UINT32* recvIsn);

/** Overrides the clock for unit tests. */
FREERDP_LOCAL void rdgudp_set_clock(rdpRdgUdp* rdgudp, rdpRdgUdpClockFn clock, void* custom);
