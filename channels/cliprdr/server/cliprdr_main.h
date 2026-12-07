/**
 * FreeRDP: A Remote Desktop Protocol Implementation
 * Clipboard Virtual Channel Extension
 *
 * Copyright 2013 Marc-Andre Moreau <marcandre.moreau@gmail.com>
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

#ifndef FREERDP_CHANNEL_CLIPRDR_SERVER_MAIN_H
#define FREERDP_CHANNEL_CLIPRDR_SERVER_MAIN_H

#include <winpr/crt.h>
#include <winpr/synch.h>
#include <winpr/stream.h>
#include <winpr/thread.h>

#include <freerdp/server/cliprdr.h>
#include <freerdp/channels/log.h>
#include <freerdp/utils/channel_pdu_tracker.h>

#define TAG CHANNELS_TAG("cliprdr.server")

#define CLIPRDR_HEADER_LENGTH 8

typedef struct
{
	HANDLE vcm;
	HANDLE Thread;
	HANDLE StopEvent;
	HANDLE ChannelHandle;
	HANDLE ChannelEvent;
	ChannelPduTracker* channelPduTracker;

	BOOL capabilitiesComplete;

	char temporaryDirectory[260];
	wLog* log;
} CliprdrServerPrivate;

#if defined(BUILD_TESTING_INTERNAL)
WINPR_ATTR_NODISCARD
FREERDP_LOCAL UINT cliprdr_server_receive_pdu(CliprdrServerContext* context, wStream* s,
                                              const CLIPRDR_HEADER* header);
#endif

#endif /* FREERDP_CHANNEL_CLIPRDR_SERVER_MAIN_H */
