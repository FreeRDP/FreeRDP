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

#ifndef FREERDP_LIB_CORE_GATEWAY_RDG_H
#define FREERDP_LIB_CORE_GATEWAY_RDG_H

#include <winpr/wtypes.h>
#include <winpr/stream.h>
#include <winpr/winpr.h>
#include <winpr/wlog.h>

#include <freerdp/api.h>
#include <freerdp/types.h>

/* needed for BIO */
#include <openssl/ssl.h>

typedef struct rdp_rdg rdpRdg;

FREERDP_LOCAL void rdg_free(rdpRdg* rdg);

/* Reads an HTTP_UNICODE_STRING. If string is not nullptr it receives a newly
 * allocated, aligned copy that the caller must free. */
WINPR_ATTR_NODISCARD
FREERDP_LOCAL BOOL rdg_read_http_unicode_string(wLog* log, wStream* s, WCHAR** string,
                                                UINT16* lengthInBytes);

WINPR_ATTR_MALLOC(rdg_free, 1)
WINPR_ATTR_NODISCARD
FREERDP_LOCAL rdpRdg* rdg_new(rdpContext* context);

WINPR_ATTR_NODISCARD
FREERDP_LOCAL BIO* rdg_get_front_bio_and_take_ownership(rdpRdg* rdg);

WINPR_ATTR_NODISCARD
FREERDP_LOCAL BOOL rdg_connect(rdpRdg* rdg, DWORD timeout, BOOL* rpcFallback);

WINPR_ATTR_NODISCARD
FREERDP_LOCAL DWORD rdg_get_event_handles(rdpRdg* rdg, HANDLE* events, DWORD count);

#endif /* FREERDP_LIB_CORE_GATEWAY_RDG_H */
