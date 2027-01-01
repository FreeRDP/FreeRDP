/**
 * FreeRDP: A Remote Desktop Protocol Implementation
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

#ifndef FREERDP_SERVER_SHADOW_KWIN_SHADOW_H
#define FREERDP_SERVER_SHADOW_KWIN_SHADOW_H

#include <freerdp/server/shadow.h>

#include <winpr/synch.h>

#include <freerdp/codec/region.h>

#include <pipewire/pipewire.h>

#include <libei.h>
#include <systemd/sd-bus.h>

typedef struct kwin_shadow_subsystem kwinShadowSubsystem;

struct kwin_shadow_subsystem
{
	rdpShadowSubsystem common;

	HANDLE thread;
	HANDLE stopEvent;

	/* KWin: one Wayland connection, for the subsystem thread only */
	struct wl_display* display;
	struct wl_registry* registry;
	struct wl_output* output; /* the output cast: the first one KWin announces */
	char* outputName;
	struct zkde_screencast_unstable_v1* screencast;
	struct zkde_screencast_stream_unstable_v1* stream;
	UINT32 screencastOffered; /* the version KWin offers, 0 for none: for the log */
	UINT32 nodeId;            /* the stream's PipeWire node */
	BOOL haveNode;
	BOOL streamFailed;
	BOOL closed; /* KWin closed the stream, or the connection broke */
	BOOL closedLogged;

	/* input through libei: all under inputLock, the clients' threads send it */
	CRITICAL_SECTION inputLock;
	sd_bus* bus; /* KWin ends the input when this connection goes */
	struct ei* ei;
	struct ei_device* keyboard;
	struct ei_device* pointer;
	BOOL keyboardReady;
	BOOL pointerReady;
	uint32_t sequence;
	UINT32 lockedMods; /* xkb modifier bits KWin holds locked */
	BOOL lockedModsKnown;
	UINT64 pointerInput; /* when a client last moved the pointer */

	/* PipeWire: the frames */
	struct pw_loop* loop;
	struct pw_context* context;
	struct pw_core* core;
	struct spa_hook coreListener;
	struct pw_stream* pwStream;
	struct spa_hook streamListener;
	UINT32 width; /* the stream's size: the desktop's */
	UINT32 height;
	UINT32 format;
	BOOL haveFormat;
	BOOL fullPaint;

	/* the cursor: KWin sends it as buffer metadata */
	BOOL cursorKnown;
	BOOL cursorResend;
	UINT32 cursorHash;
	INT32 cursorX;
	INT32 cursorY;
	BYTE* cursorPixels;
	UINT32 cursorWidth;
	UINT32 cursorHeight;
	UINT32 cursorXHot;
	UINT32 cursorYHot;
};

#endif /* FREERDP_SERVER_SHADOW_KWIN_SHADOW_H */
