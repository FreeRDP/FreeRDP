/**
 * FreeRDP: A Remote Desktop Protocol Implementation
 * FreeRDP Proxy Server
 *
 * Copyright 2019 Mati Shabtay <matishabtay@gmail.com>
 * Copyright 2019 Kobi Mizrachi <kmizrachi18@gmail.com>
 * Copyright 2019 Idan Freiberg <speidy@gmail.com>
 * Copyright 2021 Armin Novak <anovak@thincast.com>
 * Copyright 2021 Thincast Technologies GmbH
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

#ifndef FREERDP_SERVER_PROXY_PFCONTEXT_INTERNAL_H
#define FREERDP_SERVER_PROXY_PFCONTEXT_INTERNAL_H

#include <freerdp/settings.h>
#include <winpr/wtypes.h>

/** @brief Apply the settings negotiated with the target to the peer, before a reactivation.
 *
 * ServerMode, ConfigPath and CertificateName of \b dst are kept.
 *
 * @param dst The settings of the proxy's peer
 * @param src The settings of the proxy's client
 * @return \b TRUE for success, \b FALSE otherwise
 */
WINPR_ATTR_NODISCARD BOOL pf_context_apply_target_settings(rdpSettings* dst,
                                                           const rdpSettings* src);

#endif /* FREERDP_SERVER_PROXY_PFCONTEXT_INTERNAL_H */
