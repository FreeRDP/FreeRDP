/**
 * FreeRDP: A Remote Desktop Protocol Implementation
 * RAIL Virtual Channel Plugin
 *
 * Copyright 2019 Mati Shabtay <matishabtay@gmail.com>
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

#ifndef FREERDP_CHANNEL_RAIL_SERVER_MAIN_H
#define FREERDP_CHANNEL_RAIL_SERVER_MAIN_H

#include <freerdp/rail.h>
#include <freerdp/server/rail.h>
#include <freerdp/utils/channel_pdu_tracker.h>

#include <winpr/crt.h>
#include <winpr/wlog.h>
#include <winpr/stream.h>

#include "../rail_common.h"

struct s_rail_server_private
{
	HANDLE thread;
	HANDLE stopEvent;
	HANDLE channelEvent;
	void* rail_channel;

	DWORD channelFlags;
	ChannelPduTracker* channelPduTracker;
};

#if defined(BUILD_TESTING_INTERNAL)
WINPR_ATTR_NODISCARD
FREERDP_LOCAL UINT rail_server_handle_message_completed(RailServerContext* context, wStream* s,
                                                        UINT16 orderType, UINT16 orderLength);
#endif

#endif /* FREERDP_CHANNEL_RAIL_SERVER_MAIN_H */
