/**
 * FreeRDP: A Remote Desktop Protocol Implementation
 * Remote Desktop Gateway (RDG)
 *
 * Copyright 2015 Denis Vincent <dvincent@devolutions.net>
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
#include <winpr/stream.h>
#include <winpr/winpr.h>

#include <freerdp/api.h>
#include <freerdp/types.h>
#include "gateway.h"

/* needed for BIO */
#include <openssl/ssl.h>

typedef struct rdp_rdg rdpRdg;

FREERDP_LOCAL void rdg_free(rdpRdg* rdg);

WINPR_ATTR_MALLOC(rdg_free, 1)
WINPR_ATTR_NODISCARD
FREERDP_LOCAL rdpRdg* rdg_new(rdpContext* context);

WINPR_ATTR_NODISCARD
FREERDP_LOCAL BIO* rdg_get_front_bio_and_take_ownership(rdpRdg* rdg);

WINPR_ATTR_NODISCARD
FREERDP_LOCAL BOOL rdg_connect(rdpRdg* rdg, DWORD timeout, BOOL* rpcFallback);

/* Tunnel reuse on redirection, see gateway.h. Only the protocol side lives here: whether the
 * tunnel state allows detaching it, and replacing the channel inside it. */
WINPR_ATTR_NODISCARD
FREERDP_LOCAL BOOL rdg_detach_for_redirect(rdpRdg* rdg);

WINPR_ATTR_NODISCARD
FREERDP_LOCAL BOOL rdg_reopen_channel(rdpRdg* rdg);

WINPR_ATTR_NODISCARD
FREERDP_LOCAL DWORD rdg_get_event_handles(rdpRdg* rdg, HANDLE* events, DWORD count);

WINPR_ATTR_NODISCARD
FREERDP_LOCAL BOOL rdg_get_udp_info(rdpRdg* rdg, rdpGatewayUdpInfo* info);
