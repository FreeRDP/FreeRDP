/**
 * FreeRDP: A Remote Desktop Protocol Implementation
 * ICE (RFC 8445, controlled agent) for the Azure Virtual Desktop UDP transport, on libjuice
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

#ifndef FREERDP_LIB_CORE_ICE_H
#define FREERDP_LIB_CORE_ICE_H

#include <winpr/wtypes.h>
#include <winpr/winsock.h>
#include <winpr/wlog.h>

#include <freerdp/api.h>

/** @brief One ICE agent, run by libjuice on its own thread.
 *
 * libjuice gathers a host candidate, a server-reflexive one and a relayed one per TURN server,
 * answers the host's checks and keeps the allocations alive. The host is the controlling agent:
 * it nominates the pair, ice_is_nominated() tells when it has, and from then on ice_send() and
 * the deliver callback of ice_check() carry the RDP-UDP datagrams on that pair.
 *
 * ice_get_socket() is a loopback socket that becomes readable when libjuice has a datagram for
 * the tunnel or its state has changed. Not thread-safe: the tunnel thread drives it, under the
 * tunnel lock.
 */
typedef struct rdp_ice rdpIce;

/** Called by ice_check() with a datagram that is not STUN and came on the nominated pair. The
 *  buffer may be changed (rdpudp_receive() works in place). FALSE fails the agent. */
typedef BOOL (*rdpIceDeliverFn)(void* custom, BYTE* data, size_t length);

FREERDP_LOCAL void ice_free(rdpIce* ice);

/**
 * @param iceServers the iceServersConfig JSON of the gateway (ARM) reply, or nullptr: only
 *        "turnServers" is used. Never logged, it holds credentials.
 * @param remote the host's candidate JSON ("conctrl" PDU 0x15)
 */
WINPR_ATTR_MALLOC(ice_free, 1)
WINPR_ATTR_NODISCARD
FREERDP_LOCAL rdpIce* ice_new(wLog* log, const char* iceServers, const char* remote,
                              size_t remoteLength);

/** Starts libjuice: it resolves the TURN servers and gathers. May block on DNS, so it runs on
 *  the tunnel thread. */
WINPR_ATTR_NODISCARD
FREERDP_LOCAL BOOL ice_start(rdpIce* ice);

WINPR_ATTR_NODISCARD
FREERDP_LOCAL SOCKET ice_get_socket(const rdpIce* ice);

/** Milliseconds until ice_check() wants to run without the socket being readable. */
WINPR_ATTR_NODISCARD
FREERDP_LOCAL UINT32 ice_get_timeout(const rdpIce* ice);

/** Hands up the datagrams libjuice has received. FALSE once ICE has failed. */
WINPR_ATTR_NODISCARD
FREERDP_LOCAL BOOL ice_check(rdpIce* ice, rdpIceDeliverFn deliver, void* custom);

/** Our candidate JSON for the host, once gathering is done; nullptr before. Owned by ice. */
WINPR_ATTR_NODISCARD
FREERDP_LOCAL const char* ice_get_local_description(const rdpIce* ice, size_t* length);

WINPR_ATTR_NODISCARD
FREERDP_LOCAL BOOL ice_is_nominated(const rdpIce* ice);

/** Sends one datagram on the nominated pair. Loss is not an error. */
WINPR_ATTR_NODISCARD
FREERDP_LOCAL BOOL ice_send(rdpIce* ice, const BYTE* data, size_t length);

/** Test only: hands libjuice's log handler a message of level (WLOG_*), as if it came at now
 *  (milliseconds). */
FREERDP_LOCAL void ice_juice_log_at(DWORD level, const char* message, UINT64 now);

/** Test only: what ice_check() does with libjuice's log, at now. */
FREERDP_LOCAL void ice_juice_log_flush_at(UINT64 now);

/** Test only: our ICE password, to sign checks as the host would. */
FREERDP_LOCAL const char* ice_get_local_password(const rdpIce* ice);

/** Test only: our ICE username fragment. */
FREERDP_LOCAL const char* ice_get_local_ufrag(const rdpIce* ice);

#endif /* FREERDP_LIB_CORE_ICE_H */
