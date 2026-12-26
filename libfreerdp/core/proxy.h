/**
 * FreeRDP: A Remote Desktop Protocol Implementation
 * HTTP proxy support
 *
 * Copyright 2014 Christian Plattner <ccpp@gmx.at>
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

#ifndef FREERDP_LIB_CORE_HTTP_PROXY_H
#define FREERDP_LIB_CORE_HTTP_PROXY_H

#include "freerdp/settings.h"
#include <openssl/bio.h>

/** @brief get the proxy to use for a connection
 *
 *  @param isProxy set to \b TRUE if a proxy must be used, \b FALSE for a direct connection.
 *  The other output parameters are only updated if a proxy must be used.
 *  @return \b FALSE if a proxy is configured but can not be used. The connection must fail then,
 *  do not fall back to a direct one.
 */
WINPR_ATTR_NODISCARD
FREERDP_LOCAL BOOL proxy_prepare(rdpSettings* settings, BOOL* isProxy, const char** lpPeerHostname,
                                 UINT16* lpPeerPort, const char** lpProxyUsername,
                                 const char** lpProxyPassword);

WINPR_ATTR_NODISCARD
FREERDP_LOCAL BOOL proxy_connect(rdpContext* context, BIO* bio, const char* proxyUsername,
                                 const char* proxyPassword, const char* hostname, UINT16 port);

#endif /* FREERDP_LIB_CORE_HTTP_PROXY_H */
