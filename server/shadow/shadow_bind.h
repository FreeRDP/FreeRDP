/**
 * FreeRDP: A Remote Desktop Protocol Implementation
 * The host part of a /bind-address entry
 *
 * Copyright 2026 Cong Zhang <congzhangzh@gmail.com>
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

#ifndef FREERDP_SERVER_SHADOW_BIND_H
#define FREERDP_SERVER_SHADOW_BIND_H

#include <stddef.h>

#include <winpr/wtypes.h>

/** The host the TCP listener opens for one /bind-address entry: "[<IPv6>]" without its
 *  brackets, any other entry as it is. Fills host (NUL ended).
 *  @return FALSE for a bracket left open ("[::1"), text after the closing one ("[::1]x"), an
 *  empty one in brackets ("[]") or a host longer than size - 1: the server then does not start. */
WINPR_ATTR_NODISCARD
BOOL shadow_bind_address_host(const char* address, char* host, size_t size);

#endif /* FREERDP_SERVER_SHADOW_BIND_H */
