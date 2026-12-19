/**
 * FreeRDP: A Remote Desktop Protocol Implementation
 * Connection Control ("conctrl") channel during the connection sequence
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

#ifndef FREERDP_LIB_CORE_CONCTRL_H
#define FREERDP_LIB_CORE_CONCTRL_H

#include <winpr/stream.h>

#include <freerdp/api.h>
#include <freerdp/freerdp.h>

#include "state.h"

typedef struct rdp_conctrl rdpConctrl;

FREERDP_LOCAL void conctrl_free(rdpConctrl* conctrl);

WINPR_ATTR_MALLOC(conctrl_free, 1)
WINPR_ATTR_NODISCARD
FREERDP_LOCAL rdpConctrl* conctrl_new(rdpRdp* rdp);

/* Forgets the per-connection state (channel, candidates), e.g. for a redirection. Keeps the
 * ICE servers. */
FREERDP_LOCAL void conctrl_reset(rdpConctrl* conctrl);

/* The gateway's iceServersConfig JSON (TURN servers and credentials), from the ARM reply. */
WINPR_ATTR_NODISCARD
FREERDP_LOCAL BOOL conctrl_set_ice_servers(rdpConctrl* conctrl, const char* iceServers);

/* Sends our ICE candidates (PDU 0x15). */
WINPR_ATTR_NODISCARD
FREERDP_LOCAL BOOL conctrl_send_candidates(rdpConctrl* conctrl, const BYTE* json, size_t length);

/* Sends the Initiate Multitransport Response (PDU 0x18). */
WINPR_ATTR_NODISCARD
FREERDP_LOCAL BOOL conctrl_send_mt_response(rdpConctrl* conctrl, UINT32 requestId, HRESULT hr);

/* TRUE if the "conctrl" channel is part of the connection (loaded with /vc:conctrl). */
WINPR_ATTR_NODISCARD
FREERDP_LOCAL BOOL conctrl_wanted(const rdpConctrl* conctrl);

/* Reads the MCS channel id of a slow-path PDU without consuming anything. FALSE for fast-path
 * and for anything that is not a Send Data Indication. */
WINPR_ATTR_NODISCARD
FREERDP_LOCAL BOOL conctrl_peek_channel_id(wStream* s, UINT16* channelId);

/* Sends the caps request on the "conctrl" static channel, once per connection. FALSE if the
 * channel is not part of the connection (the add-in was not loaded with /vc:conctrl). */
WINPR_ATTR_NODISCARD
FREERDP_LOCAL BOOL conctrl_start(rdpConctrl* conctrl);

/* TRUE if channelId is the "conctrl" channel and conctrl_start() has run. */
WINPR_ATTR_NODISCARD
FREERDP_LOCAL BOOL conctrl_handles_channel(const rdpConctrl* conctrl, UINT16 channelId);

/* Handles one "conctrl" channel PDU from the static channel, on the connection's thread. Once
 * conctrl_start() has run, the core keeps the channel for the whole session: the static channel
 * add-in is connected too late for the exchange. s is positioned after the MCS header, length is
 * what rdp_read_header() returned. A PDU that cannot be read is logged and skipped; FALSE only if
 * the data cannot be decrypted or memory runs out. */
WINPR_ATTR_NODISCARD
FREERDP_LOCAL BOOL conctrl_recv(rdpConctrl* conctrl, wStream* s, UINT16 length);

/* One chunk of a "conctrl" message from the dynamic channel that carries "conctrl"
 * ([MS-RDPEDYC] 3.1.5.4), with the Channel PDU Header's flags and total length. drdynvc's thread:
 * a complete message is handled on the connection's thread (rdp_defer). FALSE only if memory
 * runs out. */
WINPR_ATTR_NODISCARD
FREERDP_LOCAL BOOL conctrl_recv_bridged(rdpConctrl* conctrl, const BYTE* data, size_t length,
                                        UINT32 flags, size_t totalLength);

/* TRUE while a dynamic channel carries "conctrl" ([MS-RDPEDYC] 3.1.5.4). */
WINPR_ATTR_NODISCARD
FREERDP_LOCAL BOOL conctrl_bridged(const rdpConctrl* conctrl);

/* TRUE once we agreed to the host's request to shut the main channel down (0x03): the gateway
 * then closes the TCP connection, and the session goes on over UDP. */
WINPR_ATTR_NODISCARD
FREERDP_LOCAL BOOL conctrl_main_channel_shut_down(rdpConctrl* conctrl);

#endif /* FREERDP_LIB_CORE_CONCTRL_H */
