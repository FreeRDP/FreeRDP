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

/* The core registers this static channel for every client connection (client.c) and announces
 * it with GCC block 0xC00C (gcc.c); it is used only if the server answers with block 0x0C09. */
#define CONCTRL_CHANNEL_NAME "conctrl"
#define CONCTRL_CHANNEL_OPTIONS \
	(CHANNEL_OPTION_INITIALIZED | CHANNEL_OPTION_ENCRYPT_RDP | CHANNEL_OPTION_COMPRESS_RDP)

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

/* TRUE if the server answered our GCC block 0xC00C with 0x0C09 and the channel is joined. */
WINPR_ATTR_NODISCARD
FREERDP_LOCAL BOOL conctrl_wanted(const rdpConctrl* conctrl);

/* Reads the MCS channel id of a slow-path PDU without consuming anything. FALSE for fast-path
 * and for anything that is not a Send Data Indication. */
WINPR_ATTR_NODISCARD
FREERDP_LOCAL BOOL conctrl_peek_channel_id(wStream* s, UINT16* channelId);

/* After the Client Info PDU: notes the channel and, if conctrl_wanted(), sends the caps request
 * on it, once per connection. TRUE if there is nothing to do. */
WINPR_ATTR_NODISCARD
FREERDP_LOCAL BOOL conctrl_start(rdpConctrl* conctrl);

/* TRUE if channelId is the "conctrl" channel and conctrl_start() has run. */
WINPR_ATTR_NODISCARD
FREERDP_LOCAL BOOL conctrl_handles_channel(const rdpConctrl* conctrl, UINT16 channelId);

/* Handles one "conctrl" channel PDU. Once conctrl_start() has run, the core keeps the channel
 * for the whole session: the static channel add-in is connected too late for the exchange.
 * s is positioned after the MCS header, length is what rdp_read_header() returned. */
WINPR_ATTR_NODISCARD
FREERDP_LOCAL BOOL conctrl_recv(rdpConctrl* conctrl, wStream* s, UINT16 length);

#endif /* FREERDP_LIB_CORE_CONCTRL_H */
