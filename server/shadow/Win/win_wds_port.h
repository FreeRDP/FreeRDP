/**
 * FreeRDP: A Remote Desktop Protocol Implementation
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

#ifndef FREERDP_SERVER_SHADOW_WIN_WDS_PORT_H
#define FREERDP_SERVER_SHADOW_WIN_WDS_PORT_H

#include <winpr/wtypes.h>

#define WIN_SHADOW_WDS_PORT_BASE 40000ul
#define WIN_SHADOW_WDS_PORT_RANGE 5000ul

/* Several shadow servers may run on one host. Deriving the loopback endpoint
 * from the public server port keeps their RDPSessions apart; the range stays
 * below the ephemeral port range. Port 0 means that there is no public server
 * port and maps to the base port. */
WINPR_ATTR_NODISCARD
static inline long win_shadow_wds_port_id(DWORD port)
{
	return (long)(WIN_SHADOW_WDS_PORT_BASE + (port % WIN_SHADOW_WDS_PORT_RANGE));
}

#endif /* FREERDP_SERVER_SHADOW_WIN_WDS_PORT_H */
