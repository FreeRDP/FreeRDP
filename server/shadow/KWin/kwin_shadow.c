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

/* The shadow server for a KDE Plasma session, through KWin's own Wayland protocols. The PipeWire
 * side is that of mutter_shadow.c.
 *
 *   1. wl_output                                  the output shared: KWin's first
 *   2. zkde_screencast_unstable_v1.stream_output  casts it to a PipeWire node, the cursor as
 *                                                 metadata (the clients draw it)
 *   3. org.kde.KWin.EIS.RemoteDesktop (D-Bus)     keys, pointer and wheel through libei
 *
 * KWin offers zkde_screencast only to clients it trusts: from KWin 6.8 every
 * client that is not sandboxed (Flatpak, Snap); before, programs listed in a desktop file, or
 * all of them with KWIN_WAYLAND_NO_PERMISSION_CHECKS=1 in KWin's environment. Casting also needs
 * KWin to composite with OpenGL: KWin 6.8 does so in software with /dev/udmabuf, older KWin
 * needs a DRM render node.
 *
 * The frames arrive as a PipeWire stream in shared memory, with the damaged regions and the
 * cursor as buffer metadata. One thread reads the Wayland connection and runs the PipeWire loop;
 * the clients' threads send input to libei under a lock.
 */

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pwd.h>
#include <string.h>
#include <unistd.h>

#include <linux/input-event-codes.h>

#include <wayland-client.h>

#include <libei.h>
#include <systemd/sd-bus.h>

#include <spa/param/video/format-utils.h>
#include <spa/param/buffers.h>
#include <spa/buffer/meta.h>

#include <winpr/assert.h>
#include <winpr/crt.h>
#include <winpr/input.h>
#include <winpr/interlocked.h>
#include <winpr/path.h>
#include <winpr/synch.h>
#include <winpr/sysinfo.h>

#include <freerdp/server/server-common.h>
#include <freerdp/codec/color.h>
#include <freerdp/codec/region.h>
#include <freerdp/constants.h>
#include <freerdp/log.h>

#ifdef WITH_PAM
#include <security/pam_appl.h>
#endif

#include "zkde-screencast-unstable-v1-client-protocol.h"

#include "kwin_shadow.h"

#define TAG SERVER_TAG("shadow.kwin")

/* zkde_screencast_unstable_v1 pointer mode: the cursor comes as buffer metadata, not painted in */
#define KWIN_POINTER_METADATA 4u

/* the versions bound: wl_output tells its name from version 4 */
#define KWIN_SCREENCAST_VERSION 6u
#define KWIN_OUTPUT_VERSION 4u

/* connectToEIS: the kinds of devices asked for */
#define KWIN_EIS_KEYBOARD 1
#define KWIN_EIS_POINTER 2

/* xkb's bits of the lock keys (Lock, Mod2) */
#define KWIN_MOD_LOCK (1u << 1)
#define KWIN_MOD_NUM (1u << 4)

/* how long KWin may take to announce the stream's node, and the stream to get a format */
#define KWIN_STREAM_TIMEOUT_MS 5000u
#define KWIN_FORMAT_TIMEOUT_MS 5000u

/* cursor metadata: position, hot spot and, when the shape changes, a bitmap of up to 384x384 */
#define KWIN_CURSOR_META_SIZE(width, height) \
	(sizeof(struct spa_meta_cursor) + sizeof(struct spa_meta_bitmap) + 4ull * (width) * (height))
#define KWIN_CURSOR_META_MAX 384u

/* the largest pointer sent to the clients */
#define KWIN_CURSOR_MAX 96u

/* how long after a client's own pointer motion the server leaves the pointer position to it */
#define KWIN_CURSOR_QUIET_MS 500u

/* damage rectangles taken from one buffer */
#define KWIN_MAX_DAMAGE 16u

/* ------------------------------------------------------------------------ */
/* the cursor                                                                */
/* ------------------------------------------------------------------------ */

static void kwin_cursor_msg_free(UINT32 id, SHADOW_MSG_OUT* msg)
{
	if (msg && (id == SHADOW_MSG_OUT_POINTER_ALPHA_UPDATE_ID))
	{
		SHADOW_MSG_OUT_POINTER_ALPHA_UPDATE* shape = (SHADOW_MSG_OUT_POINTER_ALPHA_UPDATE*)msg;
		free(shape->xorMaskData);
		free(shape->andMaskData);
	}
	free(msg);
}

WINPR_ATTR_NODISCARD
static UINT32 kwin_cursor_hash(const BYTE* pixels, UINT32 width, UINT32 height, UINT32 xHot,
                               UINT32 yHot)
{
	WINPR_ASSERT(pixels);

	/* FNV-1a over the size, the hot spot and the pixels */
	UINT32 hash = 2166136261u;
	const UINT32 header[] = { width, height, xHot, yHot };
	const BYTE* parts[] = { (const BYTE*)header, pixels };
	const size_t sizes[] = { sizeof(header), 4ull * width * height };
	for (size_t p = 0; p < ARRAYSIZE(parts); p++)
	{
		for (size_t x = 0; x < sizes[p]; x++)
		{
			hash ^= parts[p][x];
			hash *= 16777619u;
		}
	}
	return hash;
}

static void kwin_cursor_send_shape(kwinShadowSubsystem* kwin, const BYTE* pixels, UINT32 width,
                                   UINT32 height, UINT32 xHot, UINT32 yHot)
{
	WINPR_ASSERT(kwin);
	WINPR_ASSERT(pixels);

	const UINT32 hash = kwin_cursor_hash(pixels, width, height, xHot, yHot);
	if (kwin->cursorKnown && !kwin->cursorResend && (hash == kwin->cursorHash))
		return;

	SHADOW_MSG_OUT_POINTER_ALPHA_UPDATE* msg =
	    calloc(1, sizeof(SHADOW_MSG_OUT_POINTER_ALPHA_UPDATE));
	if (!msg)
		return;

	msg->xHot = xHot;
	msg->yHot = yHot;
	msg->width = width;
	msg->height = height;
	/* the bitmaps of the cursor metadata are premultiplied RGBA */
	if (shadow_subsystem_pointer_convert_alpha_pointer_data_to_format(pixels, PIXEL_FORMAT_RGBA32,
	                                                                  TRUE, width, height, msg) < 0)
	{
		free(msg);
		return;
	}

	msg->common.Free = kwin_cursor_msg_free;
	if (shadow_client_boardcast_msg(kwin->common.server, nullptr,
	                                SHADOW_MSG_OUT_POINTER_ALPHA_UPDATE_ID, &msg->common,
	                                nullptr) >= 0)
	{
		kwin->cursorHash = hash;
		kwin->cursorKnown = TRUE;
		kwin->cursorResend = FALSE;
	}
}

static void kwin_cursor_send_position(kwinShadowSubsystem* kwin, INT32 x, INT32 y)
{
	WINPR_ASSERT(kwin);

	if ((x == kwin->cursorX) && (y == kwin->cursorY))
		return;
	kwin->cursorX = x;
	kwin->cursorY = y;

	/* while a client moves the pointer, it already knows where it is */
	EnterCriticalSection(&kwin->inputLock);
	const UINT64 input = kwin->pointerInput;
	LeaveCriticalSection(&kwin->inputLock);
	if (GetTickCount64() - input < KWIN_CURSOR_QUIET_MS)
		return;

	if ((x < 0) || (y < 0) || ((UINT32)x >= kwin->width) || ((UINT32)y >= kwin->height))
		return;

	kwin->common.pointerX = (UINT32)x;
	kwin->common.pointerY = (UINT32)y;

	SHADOW_MSG_OUT_POINTER_POSITION_UPDATE* msg =
	    calloc(1, sizeof(SHADOW_MSG_OUT_POINTER_POSITION_UPDATE));
	if (!msg)
		return;
	msg->xPos = (UINT32)x;
	msg->yPos = (UINT32)y;
	msg->common.Free = kwin_cursor_msg_free;
	/* the message is freed with its last reference, also when no client took it */
	if (shadow_client_boardcast_msg(kwin->common.server, nullptr,
	                                SHADOW_MSG_OUT_POINTER_POSITION_UPDATE_ID, &msg->common,
	                                nullptr) < 0)
		WLog_DBG(TAG, "the pointer position was not sent");
}

/* the shape goes again to a client that connects later */
static void kwin_cursor_remember(kwinShadowSubsystem* kwin, const BYTE* pixels, UINT32 width,
                                 UINT32 height, UINT32 xHot, UINT32 yHot)
{
	WINPR_ASSERT(kwin);
	WINPR_ASSERT(pixels);

	const size_t size = 4ull * width * height;
	BYTE* copy = malloc(size);
	if (!copy)
		return;
	memcpy(copy, pixels, size);

	free(kwin->cursorPixels);
	kwin->cursorPixels = copy;
	kwin->cursorWidth = width;
	kwin->cursorHeight = height;
	kwin->cursorXHot = xHot;
	kwin->cursorYHot = yHot;
}

/* Until KWin has sent a shape: an arrow, so a client is never left with no pointer */
static void kwin_cursor_send_default(kwinShadowSubsystem* kwin)
{
	static const char* const arrow[] = { "X          ", "XX         ", "X.X        ", "X..X       ",
		                                 "X...X      ", "X....X     ", "X.....X    ", "X......X   ",
		                                 "X.......X  ", "X........X ", "X.....XXXXX", "X..X..X    ",
		                                 "X.X X..X   ", "XX  X..X   ", "X    X..X  ", "     X..X  ",
		                                 "      XX   " };
	enum
	{
		ARROW_WIDTH = 11,
		ARROW_HEIGHT = ARRAYSIZE(arrow)
	};
	BYTE pixels[4ull * ARROW_WIDTH * ARROW_HEIGHT] = WINPR_C_ARRAY_INIT;
	for (size_t y = 0; y < ARROW_HEIGHT; y++)
	{
		for (size_t x = 0; x < ARROW_WIDTH; x++)
		{
			BYTE* pixel = &pixels[4ull * (y * ARROW_WIDTH + x)];
			if (arrow[y][x] == ' ')
				continue;
			const BYTE value = (arrow[y][x] == '.') ? 0xff : 0x00;
			pixel[0] = pixel[1] = pixel[2] = value;
			pixel[3] = 0xff;
		}
	}
	kwin_cursor_send_shape(kwin, pixels, ARROW_WIDTH, ARROW_HEIGHT, 0, 0);
}

/* The cursor in a buffer's metadata: its position, and its shape when it changed */
static void kwin_cursor_update(kwinShadowSubsystem* kwin, struct spa_buffer* buf)
{
	WINPR_ASSERT(kwin);
	WINPR_ASSERT(buf);

	struct spa_meta* meta = spa_buffer_find_meta(buf, SPA_META_Cursor);
	if (!meta || (meta->size < sizeof(struct spa_meta_cursor)))
		return;

	const struct spa_meta_cursor* mc = (const struct spa_meta_cursor*)meta->data;
	if (mc->id == 0)
		return; /* no cursor in this buffer */

	if (mc->bitmap_offset != 0)
	{
		if ((size_t)mc->bitmap_offset + sizeof(struct spa_meta_bitmap) > meta->size)
			return;

		const struct spa_meta_bitmap* mb =
		    SPA_PTROFF(mc, mc->bitmap_offset, const struct spa_meta_bitmap);
		if ((mb->format == 0) || (mb->offset == 0) || (mb->size.width == 0) ||
		    (mb->size.height == 0))
		{
			/* an empty bitmap: the pointer is hidden */
			const BYTE transparent[4] = WINPR_C_ARRAY_INIT;
			kwin_cursor_remember(kwin, transparent, 1, 1, 0, 0);
			kwin_cursor_send_shape(kwin, transparent, 1, 1, 0, 0);
		}
		else
		{
			const UINT32 width = mb->size.width;
			const UINT32 height = mb->size.height;
			const UINT32 stride = (mb->stride > 0) ? (UINT32)mb->stride : width * 4;
			if ((mb->format != SPA_VIDEO_FORMAT_RGBA) || (width > KWIN_CURSOR_META_MAX) ||
			    (height > KWIN_CURSOR_META_MAX) || (stride < width * 4) ||
			    ((size_t)mc->bitmap_offset + mb->offset + (size_t)stride * height > meta->size))
			{
				WLog_DBG(TAG,
				         "unusable pointer bitmap (format %" PRIu32 ", %" PRIu32 "x%" PRIu32 ")",
				         mb->format, width, height);
			}
			else
			{
				const BYTE* src = SPA_PTROFF(mb, mb->offset, const BYTE);

				/* a pointer larger than the clients take is shrunk, nearest pixel */
				const UINT32 side = MAX(width, height);
				const UINT32 scaled = MIN(side, KWIN_CURSOR_MAX);
				const UINT32 outW = MAX(1, width * scaled / side);
				const UINT32 outH = MAX(1, height * scaled / side);
				BYTE* pixels = calloc(4ull * outW, outH);
				if (pixels)
				{
					for (UINT32 y = 0; y < outH; y++)
					{
						const BYTE* row = src + (size_t)(y * side / scaled) * stride;
						for (UINT32 x = 0; x < outW; x++)
							memcpy(&pixels[4ull * (y * outW + x)], &row[4ull * (x * side / scaled)],
							       4);
					}
					const UINT32 xHot =
					    MIN((UINT32)MAX(mc->hotspot.x, 0) * scaled / side, outW - 1);
					const UINT32 yHot =
					    MIN((UINT32)MAX(mc->hotspot.y, 0) * scaled / side, outH - 1);
					kwin_cursor_remember(kwin, pixels, outW, outH, xHot, yHot);
					kwin_cursor_send_shape(kwin, pixels, outW, outH, xHot, yHot);
					free(pixels);
				}
			}
		}
	}

	kwin_cursor_send_position(kwin, mc->position.x, mc->position.y);
}

/* ------------------------------------------------------------------------ */
/* PipeWire                                                                  */
/* ------------------------------------------------------------------------ */

/* one monitor, the output shared, at the stream's size */
static void kwin_set_monitor_size(kwinShadowSubsystem* kwin)
{
	WINPR_ASSERT(kwin);

	rdpShadowSubsystem* subsystem = &kwin->common;
	subsystem->numMonitors = 1;
	subsystem->selectedMonitor = 0;
	subsystem->monitors[0] =
	    (MONITOR_DEF){ 0, 0, (INT32)kwin->width - 1, (INT32)kwin->height - 1, 1 };
	subsystem->virtualScreen = subsystem->monitors[0];
}

static void kwin_on_param_changed(void* data, uint32_t id, const struct spa_pod* param)
{
	kwinShadowSubsystem* kwin = (kwinShadowSubsystem*)data;
	WINPR_ASSERT(kwin);

	struct spa_video_info_raw info = WINPR_C_ARRAY_INIT;
	uint8_t podBuffer[1024] = WINPR_C_ARRAY_INIT;
	struct spa_pod_builder b = SPA_POD_BUILDER_INIT(podBuffer, sizeof(podBuffer));
	const struct spa_pod* params[4] = WINPR_C_ARRAY_INIT;

	if (!param || (id != SPA_PARAM_Format))
		return;
	if (spa_format_video_raw_parse(param, &info) < 0)
	{
		WLog_ERR(TAG, "cannot parse the stream format");
		return;
	}

	/* the first format sizes the surface the server starts with */
	const BOOL sized = kwin->haveFormat;
	const BOOL changed = (info.size.width != kwin->width) || (info.size.height != kwin->height);
	/* the client threads map the pointer with it */
	EnterCriticalSection(&kwin->inputLock);
	kwin->width = info.size.width;
	kwin->height = info.size.height;
	kwin->haveFormat = TRUE;
	LeaveCriticalSection(&kwin->inputLock);
	kwin->format =
	    (info.format == SPA_VIDEO_FORMAT_BGRA) ? PIXEL_FORMAT_BGRA32 : PIXEL_FORMAT_BGRX32;
	kwin->fullPaint = TRUE;
	WLog_INFO(TAG, "stream: %" PRIu32 "x%" PRIu32 " %s", kwin->width, kwin->height,
	          (info.format == SPA_VIDEO_FORMAT_BGRA) ? "BGRA" : "BGRx");

	if (sized && changed)
	{
		/* KWin's output changed its mode: the clients get the new size */
		kwin_set_monitor_size(kwin);
		if (!shadow_screen_resize(kwin->common.server->screen))
			WLog_ERR(TAG, "cannot resize the screen to %" PRIu32 "x%" PRIu32, kwin->width,
			         kwin->height);
	}

	WINPR_PRAGMA_DIAG_PUSH
	WINPR_PRAGMA_DIAG("-Wgnu-statement-expression-from-macro-expansion")
	/* shared memory only (no dma-buf), with the damage and the cursor */
	const int32_t stride = (int32_t)kwin->width * 4;
	params[0] = spa_pod_builder_add_object(
	    &b, SPA_TYPE_OBJECT_ParamBuffers, SPA_PARAM_Buffers, SPA_PARAM_BUFFERS_buffers,
	    SPA_POD_CHOICE_RANGE_Int(4, 2, 16), SPA_PARAM_BUFFERS_blocks, SPA_POD_Int(1),
	    SPA_PARAM_BUFFERS_size, SPA_POD_Int(stride * (int32_t)kwin->height),
	    SPA_PARAM_BUFFERS_stride, SPA_POD_Int(stride), SPA_PARAM_BUFFERS_dataType,
	    SPA_POD_CHOICE_FLAGS_Int((1 << SPA_DATA_MemFd) | (1 << SPA_DATA_MemPtr)));
	params[1] = spa_pod_builder_add_object(&b, SPA_TYPE_OBJECT_ParamMeta, SPA_PARAM_Meta,
	                                       SPA_PARAM_META_type, SPA_POD_Id(SPA_META_Header),
	                                       SPA_PARAM_META_size,
	                                       SPA_POD_Int(sizeof(struct spa_meta_header)));
	params[2] = spa_pod_builder_add_object(
	    &b, SPA_TYPE_OBJECT_ParamMeta, SPA_PARAM_Meta, SPA_PARAM_META_type,
	    SPA_POD_Id(SPA_META_VideoDamage), SPA_PARAM_META_size,
	    SPA_POD_CHOICE_RANGE_Int(sizeof(struct spa_meta_region) * KWIN_MAX_DAMAGE,
	                             sizeof(struct spa_meta_region),
	                             sizeof(struct spa_meta_region) * KWIN_MAX_DAMAGE));
	params[3] = spa_pod_builder_add_object(
	    &b, SPA_TYPE_OBJECT_ParamMeta, SPA_PARAM_Meta, SPA_PARAM_META_type,
	    SPA_POD_Id(SPA_META_Cursor), SPA_PARAM_META_size,
	    SPA_POD_CHOICE_RANGE_Int(
	        KWIN_CURSOR_META_SIZE(64, 64), KWIN_CURSOR_META_SIZE(1, 1),
	        KWIN_CURSOR_META_SIZE(KWIN_CURSOR_META_MAX, KWIN_CURSOR_META_MAX)));
	WINPR_PRAGMA_DIAG_POP

	if (pw_stream_update_params(kwin->pwStream, params, ARRAYSIZE(params)) < 0)
		WLog_WARN(TAG, "cannot set the stream's buffers and metadata");
}

/* under the surface's lock: the part of the frame at x, y */
static void kwin_copy_rect(const kwinShadowSubsystem* kwin, rdpShadowSurface* surface,
                           const BYTE* src, UINT32 stride, INT32 x, INT32 y, INT32 width,
                           INT32 height)
{
	WINPR_ASSERT(kwin);
	WINPR_ASSERT(surface);
	WINPR_ASSERT(src);

	const INT32 maxW = MIN((INT32)kwin->width, (INT32)surface->width);
	const INT32 maxH = MIN((INT32)kwin->height, (INT32)surface->height);
	const INT32 left = MAX(x, 0);
	const INT32 top = MAX(y, 0);
	const INT32 right = MIN(x + width, maxW);
	const INT32 bottom = MIN(y + height, maxH);
	if ((right <= left) || (bottom <= top))
		return;

	if (!freerdp_image_copy_no_overlap(surface->data, surface->format, surface->scanline,
	                                   (UINT32)left, (UINT32)top, (UINT32)(right - left),
	                                   (UINT32)(bottom - top), src, kwin->format, stride,
	                                   (UINT32)left, (UINT32)top, nullptr, FREERDP_FLIP_NONE))
	{
		WLog_ERR(TAG, "cannot copy the frame to the surface");
		return;
	}
	const RECTANGLE_16 rect = { (UINT16)left, (UINT16)top, (UINT16)right, (UINT16)bottom };
	if (!region16_union_rect(&surface->invalidRegion, &surface->invalidRegion, &rect))
		WLog_ERR(TAG, "cannot mark the changed region");
}

static void kwin_on_process(void* data)
{
	kwinShadowSubsystem* kwin = (kwinShadowSubsystem*)data;
	WINPR_ASSERT(kwin);

	rdpShadowServer* server = kwin->common.server;
	if (!server || !server->surface)
		return;
	rdpShadowSurface* surface = server->surface;
	BOOL painted = FALSE;
	struct pw_buffer* pb = nullptr;

	/* every queued buffer: no damage is lost when frames come faster */
	while ((pb = pw_stream_dequeue_buffer(kwin->pwStream)) != nullptr)
	{
		struct spa_buffer* buf = pb->buffer;
		struct spa_data* d = &buf->datas[0]; // codespell:ignore datas

		kwin_cursor_update(kwin, buf);

		const struct spa_meta_header* h =
		    spa_buffer_find_meta_data(buf, SPA_META_Header, sizeof(struct spa_meta_header));
		if ((h && (h->flags & SPA_META_HEADER_FLAG_CORRUPTED)) || !d->data || !d->chunk ||
		    (d->chunk->size == 0) || (d->chunk->flags & SPA_CHUNK_FLAG_CORRUPTED))
		{
			/* no picture in this buffer (only the cursor moved): KWin says so in the chunk's
			 * flags, with a full size and whatever the buffer held before */
			(void)pw_stream_queue_buffer(kwin->pwStream, pb);
			continue;
		}

		const BYTE* src = (const BYTE*)d->data + d->chunk->offset;
		const UINT32 stride = (d->chunk->stride > 0) ? (UINT32)d->chunk->stride : kwin->width * 4;

		/* a buffer of the old size, still queued when the stream grew, is skipped */
		const size_t need =
		    (kwin->height == 0) ? 0 : (size_t)stride * (kwin->height - 1) + 4ull * kwin->width;
		if ((stride < 4ull * kwin->width) || (d->chunk->offset > d->maxsize) ||
		    (d->chunk->size < need) || (d->maxsize - d->chunk->offset < need))
		{
			kwin->fullPaint = TRUE;
			(void)pw_stream_queue_buffer(kwin->pwStream, pb);
			continue;
		}

		EnterCriticalSection(&surface->lock);
		struct spa_meta* dm = spa_buffer_find_meta(buf, SPA_META_VideoDamage);
		if (!dm || kwin->fullPaint)
		{
			kwin_copy_rect(kwin, surface, src, stride, 0, 0, (INT32)kwin->width,
			               (INT32)kwin->height);
			kwin->fullPaint = FALSE;
		}
		else
		{
			struct spa_meta_region* r = nullptr;
			spa_meta_for_each(r, dm)
			{
				if (!spa_meta_region_is_valid(r))
					break;
				kwin_copy_rect(kwin, surface, src, stride, r->region.position.x,
				               r->region.position.y, (INT32)r->region.size.width,
				               (INT32)r->region.size.height);
			}
		}
		LeaveCriticalSection(&surface->lock);
		painted = TRUE;
		(void)pw_stream_queue_buffer(kwin->pwStream, pb);
	}

	if (!painted)
		return;

	/* Not under the clients list lock: this waits until every client has encoded the frame */
	if (ArrayList_Count(server->clients) > 0)
		shadow_subsystem_frame_update(&kwin->common);

	EnterCriticalSection(&surface->lock);
	region16_clear(&surface->invalidRegion);
	LeaveCriticalSection(&surface->lock);
}

static void kwin_on_state_changed(WINPR_ATTR_UNUSED void* data,
                                  WINPR_ATTR_UNUSED enum pw_stream_state old,
                                  enum pw_stream_state state, const char* error)
{
	WLog_DBG(TAG, "stream %s%s%s", pw_stream_state_as_string(state), error ? ": " : "",
	         error ? error : "");
}

static const struct pw_stream_events kwin_stream_events = {
	PW_VERSION_STREAM_EVENTS,
	.state_changed = kwin_on_state_changed,
	.param_changed = kwin_on_param_changed,
	.process = kwin_on_process,
};

static void kwin_on_core_error(WINPR_ATTR_UNUSED void* data, uint32_t id, WINPR_ATTR_UNUSED int seq,
                               WINPR_ATTR_UNUSED int res, const char* message)
{
	WLog_ERR(TAG, "PipeWire error on %" PRIu32 ": %s", id, message);
}

static const struct pw_core_events kwin_core_events = {
	PW_VERSION_CORE_EVENTS,
	.error = kwin_on_core_error,
};

/* The stream of KWin's node, and its first format: the surface needs the size before the server
 * starts */
WINPR_ATTR_NODISCARD
static BOOL kwin_connect_stream(kwinShadowSubsystem* kwin)
{
	WINPR_ASSERT(kwin);

	pw_init(nullptr, nullptr);
	kwin->loop = pw_loop_new(nullptr);
	if (!kwin->loop)
		return FALSE;
	kwin->context = pw_context_new(kwin->loop, nullptr, 0);
	if (!kwin->context)
		return FALSE;
	/* the session's PipeWire daemon, through XDG_RUNTIME_DIR */
	kwin->core = pw_context_connect(kwin->context, nullptr, 0);
	if (!kwin->core)
	{
		char buffer[128] = WINPR_C_ARRAY_INIT;
		WLog_ERR(TAG, "cannot connect to PipeWire: %s",
		         winpr_strerror(errno, buffer, sizeof(buffer)));
		return FALSE;
	}
	pw_core_add_listener(kwin->core, &kwin->coreListener, &kwin_core_events, kwin);

	kwin->pwStream =
	    pw_stream_new(kwin->core, "FreeRDP shadow server",
	                  pw_properties_new(PW_KEY_MEDIA_TYPE, "Video", PW_KEY_MEDIA_CATEGORY,
	                                    "Capture", PW_KEY_MEDIA_ROLE, "Screen", nullptr));
	if (!kwin->pwStream)
		return FALSE;
	pw_stream_add_listener(kwin->pwStream, &kwin->streamListener, &kwin_stream_events, kwin);

	const rdpShadowServer* server = kwin->common.server;
	const UINT32 fps = (server && (server->maxFrameRate > 0)) ? server->maxFrameRate : 60;
	const struct spa_rectangle size = SPA_RECTANGLE(1920, 1080);
	const struct spa_rectangle minSize = SPA_RECTANGLE(1, 1);
	const struct spa_rectangle maxSize = SPA_RECTANGLE(8192, 8192);
	const struct spa_fraction rate = SPA_FRACTION(0, 1);
	const struct spa_fraction maxRate = SPA_FRACTION(fps, 1);
	const struct spa_fraction minRate = SPA_FRACTION(1, 1);
	uint8_t podBuffer[1024] = WINPR_C_ARRAY_INIT;
	struct spa_pod_builder b = SPA_POD_BUILDER_INIT(podBuffer, sizeof(podBuffer));

	WINPR_PRAGMA_DIAG_PUSH
	WINPR_PRAGMA_DIAG("-Wgnu-statement-expression-from-macro-expansion")
	/* no modifiers offered: KWin sends frames in shared memory */
	const struct spa_pod* params[1] = { spa_pod_builder_add_object(
		&b, SPA_TYPE_OBJECT_Format, SPA_PARAM_EnumFormat, SPA_FORMAT_mediaType,
		SPA_POD_Id(SPA_MEDIA_TYPE_video), SPA_FORMAT_mediaSubtype,
		SPA_POD_Id(SPA_MEDIA_SUBTYPE_raw), SPA_FORMAT_VIDEO_format,
		SPA_POD_CHOICE_ENUM_Id(3, SPA_VIDEO_FORMAT_BGRx, SPA_VIDEO_FORMAT_BGRx,
		                       SPA_VIDEO_FORMAT_BGRA),
		SPA_FORMAT_VIDEO_size, SPA_POD_CHOICE_RANGE_Rectangle(&size, &minSize, &maxSize),
		SPA_FORMAT_VIDEO_framerate, SPA_POD_Fraction(&rate), SPA_FORMAT_VIDEO_maxFramerate,
		SPA_POD_CHOICE_RANGE_Fraction(&maxRate, &minRate, &maxRate)) };
	WINPR_PRAGMA_DIAG_POP

	if (pw_stream_connect(
	        kwin->pwStream, PW_DIRECTION_INPUT, kwin->nodeId,
	        (enum pw_stream_flags)(PW_STREAM_FLAG_AUTOCONNECT | PW_STREAM_FLAG_MAP_BUFFERS), params,
	        ARRAYSIZE(params)) < 0)
	{
		WLog_ERR(TAG, "pw_stream_connect failed");
		return FALSE;
	}

	const UINT64 start = GetTickCount64();
	while (!kwin->haveFormat)
	{
		if (GetTickCount64() - start > KWIN_FORMAT_TIMEOUT_MS)
		{
			WLog_ERR(TAG, "the stream got no format");
			return FALSE;
		}
		pw_loop_enter(kwin->loop);
		(void)pw_loop_iterate(kwin->loop, 100);
		pw_loop_leave(kwin->loop);
	}
	return TRUE;
}

/* ------------------------------------------------------------------------ */
/* KWin                                                                      */
/* ------------------------------------------------------------------------ */

static void kwin_stream_closed(void* data,
                               WINPR_ATTR_UNUSED struct zkde_screencast_stream_unstable_v1* stream)
{
	kwinShadowSubsystem* kwin = (kwinShadowSubsystem*)data;
	WINPR_ASSERT(kwin);
	kwin->closed = TRUE;
}

static void kwin_stream_created(void* data,
                                WINPR_ATTR_UNUSED struct zkde_screencast_stream_unstable_v1* stream,
                                uint32_t node)
{
	kwinShadowSubsystem* kwin = (kwinShadowSubsystem*)data;
	WINPR_ASSERT(kwin);
	kwin->nodeId = node;
	kwin->haveNode = TRUE;
	WLog_DBG(TAG, "PipeWire node %" PRIu32, node);
}

static void kwin_stream_failed(void* data,
                               WINPR_ATTR_UNUSED struct zkde_screencast_stream_unstable_v1* stream,
                               const char* error)
{
	kwinShadowSubsystem* kwin = (kwinShadowSubsystem*)data;
	WINPR_ASSERT(kwin);

	WLog_ERR(TAG, "KWin cannot cast its output: %s%s", error ? error : "",
	         (error && strstr(error, "compositing"))
	             ? " (KWin casts only while it composites with OpenGL: with a DRM render node, "
	               "or from KWin 6.8 in software through /dev/udmabuf; the session's user needs "
	               "the device's group, as a session without a seat gets no access from logind)"
	             : "");
	kwin->streamFailed = TRUE;
}

static void kwin_stream_serial(WINPR_ATTR_UNUSED void* data,
                               WINPR_ATTR_UNUSED struct zkde_screencast_stream_unstable_v1* stream,
                               WINPR_ATTR_UNUSED uint32_t serialHi,
                               WINPR_ATTR_UNUSED uint32_t serialLow)
{
	/* the node of the created event is what PipeWire connects to */
}

static const struct zkde_screencast_stream_unstable_v1_listener kwin_stream_listener = {
	.closed = kwin_stream_closed,
	.created = kwin_stream_created,
	.failed = kwin_stream_failed,
	.serial = kwin_stream_serial,
};

static void
kwin_output_geometry(WINPR_ATTR_UNUSED void* data, WINPR_ATTR_UNUSED struct wl_output* output,
                     WINPR_ATTR_UNUSED int32_t x, WINPR_ATTR_UNUSED int32_t y,
                     WINPR_ATTR_UNUSED int32_t physicalWidth,
                     WINPR_ATTR_UNUSED int32_t physicalHeight, WINPR_ATTR_UNUSED int32_t subpixel,
                     WINPR_ATTR_UNUSED const char* make, WINPR_ATTR_UNUSED const char* model,
                     WINPR_ATTR_UNUSED int32_t transform)
{
}

static void kwin_output_mode(WINPR_ATTR_UNUSED void* data,
                             WINPR_ATTR_UNUSED struct wl_output* output,
                             WINPR_ATTR_UNUSED uint32_t flags, WINPR_ATTR_UNUSED int32_t width,
                             WINPR_ATTR_UNUSED int32_t height, WINPR_ATTR_UNUSED int32_t refresh)
{
}

static void kwin_output_done(WINPR_ATTR_UNUSED void* data,
                             WINPR_ATTR_UNUSED struct wl_output* output)
{
}

static void kwin_output_scale(WINPR_ATTR_UNUSED void* data,
                              WINPR_ATTR_UNUSED struct wl_output* output,
                              WINPR_ATTR_UNUSED int32_t factor)
{
}

static void kwin_output_name(void* data, WINPR_ATTR_UNUSED struct wl_output* output,
                             const char* name)
{
	kwinShadowSubsystem* kwin = (kwinShadowSubsystem*)data;
	WINPR_ASSERT(kwin);
	free(kwin->outputName);
	kwin->outputName = name ? _strdup(name) : nullptr;
}

static void kwin_output_description(WINPR_ATTR_UNUSED void* data,
                                    WINPR_ATTR_UNUSED struct wl_output* output,
                                    WINPR_ATTR_UNUSED const char* description)
{
}

static const struct wl_output_listener kwin_output_listener = {
	.geometry = kwin_output_geometry,
	.mode = kwin_output_mode,
	.done = kwin_output_done,
	.scale = kwin_output_scale,
	.name = kwin_output_name,
	.description = kwin_output_description,
};

static void kwin_registry_global(void* data, struct wl_registry* registry, uint32_t name,
                                 const char* interface, uint32_t version)
{
	kwinShadowSubsystem* kwin = (kwinShadowSubsystem*)data;
	WINPR_ASSERT(kwin);
	WINPR_ASSERT(interface);

	/* KWin's protocols change between releases: what is bound depends on what is offered */
	if (strcmp(interface, wl_output_interface.name) == 0)
	{
		if (kwin->output)
			return;
		kwin->output = wl_registry_bind(registry, name, &wl_output_interface,
		                                MIN(version, KWIN_OUTPUT_VERSION));
		if (kwin->output)
			(void)wl_output_add_listener(kwin->output, &kwin_output_listener, kwin);
	}
	else if (strcmp(interface, zkde_screencast_unstable_v1_interface.name) == 0)
	{
		kwin->screencastOffered = version;
		if (!kwin->screencast)
			kwin->screencast =
			    wl_registry_bind(registry, name, &zkde_screencast_unstable_v1_interface,
			                     MIN(version, KWIN_SCREENCAST_VERSION));
	}
}

static void kwin_registry_global_remove(WINPR_ATTR_UNUSED void* data,
                                        WINPR_ATTR_UNUSED struct wl_registry* registry,
                                        WINPR_ATTR_UNUSED uint32_t name)
{
}

static const struct wl_registry_listener kwin_registry_listener = {
	.global = kwin_registry_global,
	.global_remove = kwin_registry_global_remove,
};

/* Reads and dispatches what KWin sent, without blocking: the subsystem thread only */
WINPR_ATTR_NODISCARD
static BOOL kwin_dispatch(kwinShadowSubsystem* kwin)
{
	WINPR_ASSERT(kwin);
	WINPR_ASSERT(kwin->display);

	while (wl_display_prepare_read(kwin->display) != 0)
	{
		if (wl_display_dispatch_pending(kwin->display) < 0)
			return FALSE;
	}
	(void)wl_display_flush(kwin->display);
	struct pollfd pfd = { .fd = wl_display_get_fd(kwin->display), .events = POLLIN, .revents = 0 };
	if ((poll(&pfd, 1, 0) > 0) && (pfd.revents & POLLIN))
		(void)wl_display_read_events(kwin->display);
	else
		wl_display_cancel_read(kwin->display);
	(void)wl_display_dispatch_pending(kwin->display);
	(void)wl_display_flush(kwin->display);
	return wl_display_get_error(kwin->display) == 0;
}

/* Waits for the stream's PipeWire node */
WINPR_ATTR_NODISCARD
static BOOL kwin_wait_for_node(kwinShadowSubsystem* kwin)
{
	WINPR_ASSERT(kwin);

	const UINT64 start = GetTickCount64();
	while (!kwin->haveNode && !kwin->streamFailed && !kwin->closed)
	{
		if (GetTickCount64() - start > KWIN_STREAM_TIMEOUT_MS)
		{
			WLog_ERR(TAG, "KWin did not announce the PipeWire node of its output");
			return FALSE;
		}
		(void)wl_display_flush(kwin->display);
		struct pollfd pfd = { .fd = wl_display_get_fd(kwin->display),
			                  .events = POLLIN,
			                  .revents = 0 };
		if ((poll(&pfd, 1, 100) > 0) && (wl_display_dispatch(kwin->display) < 0))
			return FALSE;
	}
	return kwin->haveNode && !kwin->streamFailed && !kwin->closed;
}

/* ------------------------------------------------------------------------ */
/* input                                                                     */
/* ------------------------------------------------------------------------ */

/* under inputLock */
static void kwin_process_ei_events(kwinShadowSubsystem* kwin)
{
	WINPR_ASSERT(kwin);

	struct ei_event* e = nullptr;

	ei_dispatch(kwin->ei);
	while ((e = ei_get_event(kwin->ei)) != nullptr)
	{
		struct ei_device* dev = ei_event_get_device(e);

		switch (ei_event_get_type(e))
		{
			case EI_EVENT_SEAT_ADDED:
				ei_seat_bind_capabilities(ei_event_get_seat(e), EI_DEVICE_CAP_POINTER_ABSOLUTE,
				                          EI_DEVICE_CAP_KEYBOARD, EI_DEVICE_CAP_BUTTON,
				                          EI_DEVICE_CAP_SCROLL, nullptr);
				break;
			case EI_EVENT_DEVICE_ADDED:
				/* KWin gives a new keyboard when the layout changes and a new pointer when the
				 * outputs change: the newest one counts */
				if (ei_device_has_capability(dev, EI_DEVICE_CAP_KEYBOARD))
				{
					ei_device_unref(kwin->keyboard);
					kwin->keyboard = ei_device_ref(dev);
					kwin->keyboardReady = FALSE;
				}
				if (ei_device_has_capability(dev, EI_DEVICE_CAP_POINTER_ABSOLUTE))
				{
					ei_device_unref(kwin->pointer);
					kwin->pointer = ei_device_ref(dev);
					kwin->pointerReady = FALSE;
				}
				WLog_DBG(TAG, "libei device '%s'", ei_device_get_name(dev));
				break;
			case EI_EVENT_DEVICE_RESUMED:
				ei_device_start_emulating(dev, ++kwin->sequence);
				if (dev == kwin->keyboard)
					kwin->keyboardReady = TRUE;
				if (dev == kwin->pointer)
					kwin->pointerReady = TRUE;
				break;
			case EI_EVENT_DEVICE_PAUSED:
				if (dev == kwin->keyboard)
					kwin->keyboardReady = FALSE;
				if (dev == kwin->pointer)
					kwin->pointerReady = FALSE;
				break;
			case EI_EVENT_DEVICE_REMOVED:
				if (dev == kwin->keyboard)
				{
					kwin->keyboard = ei_device_unref(kwin->keyboard);
					kwin->keyboardReady = FALSE;
				}
				if (dev == kwin->pointer)
				{
					kwin->pointer = ei_device_unref(kwin->pointer);
					kwin->pointerReady = FALSE;
				}
				break;
			case EI_EVENT_KEYBOARD_MODIFIERS:
				kwin->lockedMods = ei_event_keyboard_get_xkb_mods_locked(e);
				kwin->lockedModsKnown = TRUE;
				WLog_DBG(TAG, "keyboard: locked modifiers 0x%08" PRIx32, kwin->lockedMods);
				break;
			case EI_EVENT_DISCONNECT:
				WLog_WARN(TAG, "libei disconnected: the clients can only watch");
				break;
			default:
				break;
		}
		ei_event_unref(e);
	}
}

/* Asks KWin for a libei connection. KWin ends it when this D-Bus connection goes, so that stays
 * open as long as the input. */
static void kwin_connect_input(kwinShadowSubsystem* kwin)
{
	WINPR_ASSERT(kwin);

	sd_bus_error err = SD_BUS_ERROR_NULL;
	sd_bus_message* reply = nullptr;
	int fd = -1;
	int cookie = 0;

	int rc = sd_bus_open_user(&kwin->bus);
	if (rc >= 0)
		rc = sd_bus_call_method(kwin->bus, "org.kde.KWin", "/org/kde/KWin/EIS/RemoteDesktop",
		                        "org.kde.KWin.EIS.RemoteDesktop", "connectToEIS", &err, &reply, "i",
		                        KWIN_EIS_KEYBOARD | KWIN_EIS_POINTER);
	if (rc >= 0)
		rc = sd_bus_message_read(reply, "hi", &fd, &cookie);
	if (rc >= 0)
	{
		/* the reply owns the fd */
		fd = fcntl(fd, F_DUPFD_CLOEXEC, 3);
		if (fd < 0)
			rc = -errno;
	}
	if (rc < 0)
	{
		char buffer[128] = WINPR_C_ARRAY_INIT;
		WLog_WARN(TAG, "KWin gave no libei connection: %s: the clients can only watch",
		          err.message ? err.message : winpr_strerror(-rc, buffer, sizeof(buffer)));
	}
	else
	{
		kwin->ei = ei_new_sender(kwin);
		if (!kwin->ei)
			close(fd);
		else
		{
			ei_configure_name(kwin->ei, "FreeRDP shadow server");
			if (ei_setup_backend_fd(kwin->ei, fd) != 0)
			{
				WLog_WARN(TAG, "libei setup failed: the clients can only watch");
				kwin->ei = ei_unref(kwin->ei);
			}
		}
	}
	sd_bus_error_free(&err);
	sd_bus_message_unref(reply);
}

/* under inputLock */
static void kwin_key(kwinShadowSubsystem* kwin, uint32_t code, BOOL down)
{
	WINPR_ASSERT(kwin);

	if (!kwin->keyboard || !kwin->keyboardReady)
		return;
	/* KWin keeps the modifier state itself, as for a real keyboard */
	ei_device_keyboard_key(kwin->keyboard, code, down);
	ei_device_frame(kwin->keyboard, ei_now(kwin->ei));

	/* KWin reports the new locks later: until then follow the lock keys pressed here, or a
	 * Synchronize that comes first would tap them again and undo them */
	if (down && (code == KEY_CAPSLOCK))
		kwin->lockedMods ^= KWIN_MOD_LOCK;
	if (down && (code == KEY_NUMLOCK))
		kwin->lockedMods ^= KWIN_MOD_NUM;
}

WINPR_ATTR_NODISCARD
static BOOL kwin_shadow_input_synchronize_event(rdpShadowSubsystem* subsystem,
                                                rdpShadowClient* client, UINT32 flags)
{
	kwinShadowSubsystem* kwin = (kwinShadowSubsystem*)subsystem;
	if (!kwin || !client)
		return FALSE;

	EnterCriticalSection(&kwin->inputLock);
	/* KWin tells the locks with the first change of a modifier: before that they are unknown and
	 * stay as they are */
	if (kwin->lockedModsKnown)
	{
		/* the client's lock keys win: tap each one that differs */
		const BOOL caps = (flags & KBD_SYNC_CAPS_LOCK) != 0;
		const BOOL num = (flags & KBD_SYNC_NUM_LOCK) != 0;
		if (caps != ((kwin->lockedMods & KWIN_MOD_LOCK) != 0))
		{
			kwin_key(kwin, KEY_CAPSLOCK, TRUE);
			kwin_key(kwin, KEY_CAPSLOCK, FALSE);
		}
		if (num != ((kwin->lockedMods & KWIN_MOD_NUM) != 0))
		{
			kwin_key(kwin, KEY_NUMLOCK, TRUE);
			kwin_key(kwin, KEY_NUMLOCK, FALSE);
		}
	}
	LeaveCriticalSection(&kwin->inputLock);
	return TRUE;
}

WINPR_ATTR_NODISCARD
static BOOL kwin_shadow_input_keyboard_event(rdpShadowSubsystem* subsystem, rdpShadowClient* client,
                                             UINT16 flags, UINT8 code)
{
	kwinShadowSubsystem* kwin = (kwinShadowSubsystem*)subsystem;
	if (!kwin || !client)
		return FALSE;

	DWORD scancode = code;
	if (flags & KBD_FLAGS_EXTENDED)
		scancode |= KBDEXT;

	DWORD vkcode = GetVirtualKeyCodeFromVirtualScanCode(scancode, WINPR_KBD_TYPE_IBM_ENHANCED);
	if (flags & KBD_FLAGS_EXTENDED)
		vkcode |= KBDEXT;
	/* WinPR's evdev table is indexed by the Linux input codes libei takes */
	const DWORD keycode = GetKeycodeFromVirtualKeyCode(vkcode, WINPR_KEYCODE_TYPE_EVDEV);
	if (keycode == 0)
	{
		WLog_DBG(TAG, "no key for scancode 0x%04" PRIx32, scancode);
		return TRUE;
	}

	/* a key is pressed unless the release flag is set (KBD_FLAGS_DOWN marks a repeat) */
	const BOOL down = (flags & KBD_FLAGS_RELEASE) == 0;

	EnterCriticalSection(&kwin->inputLock);
	kwin_key(kwin, keycode, down);
	LeaveCriticalSection(&kwin->inputLock);
	return TRUE;
}

WINPR_ATTR_NODISCARD
static BOOL kwin_shadow_input_unicode_keyboard_event(rdpShadowSubsystem* subsystem,
                                                     rdpShadowClient* client, UINT16 flags,
                                                     UINT16 code)
{
	if (!subsystem || !client)
		return FALSE;

	/* only key codes are sent; typing a character needs a key in the keymap */
	WLog_DBG(TAG, "unicode key U+%04" PRIX16 " (flags 0x%04" PRIx16 ") not supported", code, flags);
	return TRUE;
}

/* under inputLock: the client's position into KWin's layout, in the region of the output cast.
 * KWin names the regions after its outputs since 6.8; before, the first region is taken. */
static void kwin_pointer_move(kwinShadowSubsystem* kwin, UINT16 x, UINT16 y)
{
	WINPR_ASSERT(kwin);

	struct ei_region* region = ei_device_get_region(kwin->pointer, 0);
	for (size_t index = 0; kwin->outputName; index++)
	{
		struct ei_region* r = ei_device_get_region(kwin->pointer, index);
		if (!r)
			break;
		const char* id = ei_region_get_mapping_id(r);
		if (id && (strcmp(id, kwin->outputName) == 0))
		{
			region = r;
			break;
		}
	}
	if (!region || (kwin->width == 0) || (kwin->height == 0))
		return;

	const double px =
	    ei_region_get_x(region) + (double)x * ei_region_get_width(region) / kwin->width;
	const double py =
	    ei_region_get_y(region) + (double)y * ei_region_get_height(region) / kwin->height;
	kwin->pointerInput = GetTickCount64();
	ei_device_pointer_motion_absolute(kwin->pointer, px, py);
	ei_device_frame(kwin->pointer, ei_now(kwin->ei));
}

/* under inputLock */
static void kwin_pointer_button(kwinShadowSubsystem* kwin, uint32_t button, BOOL down)
{
	WINPR_ASSERT(kwin);

	ei_device_button_button(kwin->pointer, button, down);
	ei_device_frame(kwin->pointer, ei_now(kwin->ei));
}

/* under inputLock; 120 is one notch, as in RDP. RDP: positive turns away from the user (up) or to
 * the right; libei: positive scrolls down or to the right */
static void kwin_pointer_wheel(kwinShadowSubsystem* kwin, UINT16 flags, BOOL horizontal)
{
	WINPR_ASSERT(kwin);

	INT32 value = flags & 0xFF;
	if (flags & PTR_FLAGS_WHEEL_NEGATIVE)
		value -= 0x100;
	if (horizontal)
		ei_device_scroll_discrete(kwin->pointer, value, 0);
	else
		ei_device_scroll_discrete(kwin->pointer, 0, -value);
	ei_device_frame(kwin->pointer, ei_now(kwin->ei));
}

WINPR_ATTR_NODISCARD
static BOOL kwin_shadow_input_mouse_event(rdpShadowSubsystem* subsystem, rdpShadowClient* client,
                                          UINT16 flags, UINT16 x, UINT16 y)
{
	kwinShadowSubsystem* kwin = (kwinShadowSubsystem*)subsystem;
	if (!kwin || !client)
		return FALSE;

	EnterCriticalSection(&kwin->inputLock);
	if (kwin->pointer && kwin->pointerReady)
	{
		if (flags & PTR_FLAGS_WHEEL)
			kwin_pointer_wheel(kwin, flags, FALSE);
		else if (flags & PTR_FLAGS_HWHEEL)
			kwin_pointer_wheel(kwin, flags, TRUE);
		else
		{
			/* button events carry the position too */
			kwin_pointer_move(kwin, x, y);

			const BOOL down = (flags & PTR_FLAGS_DOWN) != 0;
			if (flags & PTR_FLAGS_BUTTON1)
				kwin_pointer_button(kwin, BTN_LEFT, down);
			else if (flags & PTR_FLAGS_BUTTON2)
				kwin_pointer_button(kwin, BTN_RIGHT, down);
			else if (flags & PTR_FLAGS_BUTTON3)
				kwin_pointer_button(kwin, BTN_MIDDLE, down);
		}
	}
	LeaveCriticalSection(&kwin->inputLock);
	return TRUE;
}

WINPR_ATTR_NODISCARD
static BOOL kwin_shadow_input_extended_mouse_event(rdpShadowSubsystem* subsystem,
                                                   rdpShadowClient* client, UINT16 flags, UINT16 x,
                                                   UINT16 y)
{
	kwinShadowSubsystem* kwin = (kwinShadowSubsystem*)subsystem;
	if (!kwin || !client)
		return FALSE;

	EnterCriticalSection(&kwin->inputLock);
	if (kwin->pointer && kwin->pointerReady)
	{
		kwin_pointer_move(kwin, x, y);

		const BOOL down = (flags & PTR_XFLAGS_DOWN) != 0;
		if ((flags & PTR_XFLAGS_BUTTON1) != 0)
			kwin_pointer_button(kwin, BTN_SIDE, down);
		else if ((flags & PTR_XFLAGS_BUTTON2) != 0)
			kwin_pointer_button(kwin, BTN_EXTRA, down);
	}
	LeaveCriticalSection(&kwin->inputLock);
	return TRUE;
}

/* ------------------------------------------------------------------------ */
/* login                                                                     */
/* ------------------------------------------------------------------------ */

#ifdef WITH_PAM
typedef struct
{
	const char* user;
	const char* password;
} KWIN_SHADOW_PAM_DATA;

WINPR_ATTR_NODISCARD
static int kwin_shadow_pam_conv(int num_msg, const struct pam_message** msg,
                                struct pam_response** resp, void* appdata_ptr)
{
	const KWIN_SHADOW_PAM_DATA* data = (const KWIN_SHADOW_PAM_DATA*)appdata_ptr;

	if ((num_msg <= 0) || !msg || !resp || !data)
		return PAM_CONV_ERR;

	struct pam_response* response = calloc((size_t)num_msg, sizeof(struct pam_response));
	if (!response)
		return PAM_BUF_ERR;

	for (int index = 0; index < num_msg; index++)
	{
		const char* answer = nullptr;
		switch (msg[index]->msg_style)
		{
			case PAM_PROMPT_ECHO_ON:
				answer = data->user;
				break;
			case PAM_PROMPT_ECHO_OFF:
				answer = data->password;
				break;
			default:
				continue;
		}

		response[index].resp = _strdup(answer);
		if (!response[index].resp)
		{
			for (int x = 0; x < index; x++)
				free(response[x].resp);
			free(response);
			return PAM_BUF_ERR;
		}
	}

	*resp = response;
	return PAM_SUCCESS;
}

/* The session shared belongs to the user running the server: only that user may log in, with
 * the password of their account (as mutter_shadow_pam_authenticate) */
WINPR_ATTR_NODISCARD
static int kwin_shadow_pam_authenticate(WINPR_ATTR_UNUSED rdpShadowSubsystem* subsystem,
                                        WINPR_ATTR_UNUSED rdpShadowClient* client, const char* user,
                                        WINPR_ATTR_UNUSED const char* domain, const char* password)
{
	if (!user || !password)
		return -1;

	struct passwd pbuffer = WINPR_C_ARRAY_INIT;
	struct passwd* owner = nullptr;

	/* -1 means no fixed limit: the usual size */
	long buflen = sysconf(_SC_GETPW_R_SIZE_MAX);
	if (buflen <= 0)
		buflen = 16384;
	char* buf = calloc((size_t)buflen, sizeof(char));
	if (!buf)
	{
		WLog_ERR(TAG, "login as '%s' refused: no memory for the session's account", user);
		return -1;
	}
	const int rc = getpwuid_r(getuid(), &pbuffer, buf, (size_t)buflen, &owner);
	if (rc != 0)
	{
		char msg[128] = WINPR_C_ARRAY_INIT;
		WLog_ERR(TAG, "login as '%s' refused: the session's account: %s", user,
		         winpr_strerror(rc, msg, sizeof(msg)));
		free(buf);
		return -1;
	}
	if (!owner || !owner->pw_name || (strcmp(owner->pw_name, user) != 0))
	{
		WLog_ERR(TAG, "login as '%s' refused: this session belongs to '%s'", user,
		         (owner && owner->pw_name) ? owner->pw_name : "?");
		free(buf);
		return -1;
	}

	KWIN_SHADOW_PAM_DATA data = { .user = user, .password = password };
	const struct pam_conv conv = { .conv = kwin_shadow_pam_conv, .appdata_ptr = &data };
	pam_handle_t* handle = nullptr;

	/* a service of our own if the system has one, else the console login's */
	const char* service =
	    winpr_PathFileExists("/etc/pam.d/freerdp-shadow") ? "freerdp-shadow" : "login";
	int status = pam_start(service, user, &conv, &handle);
	if (status != PAM_SUCCESS)
	{
		WLog_ERR(TAG, "pam_start(%s) failure: %s", service, pam_strerror(handle, status));
		free(buf);
		return -1;
	}

	status = pam_authenticate(handle, 0);
	if (status == PAM_SUCCESS)
		status = pam_acct_mgmt(handle, 0);
	if (status != PAM_SUCCESS)
		WLog_ERR(TAG, "login as '%s' failed: %s", user, pam_strerror(handle, status));

	pam_end(handle, status);
	free(buf);
	return (status == PAM_SUCCESS) ? 1 : -1;
}
#endif

/* ------------------------------------------------------------------------ */
/* the subsystem                                                             */
/* ------------------------------------------------------------------------ */

/* the next frame goes out whole, and the cursor again */
static void kwin_shadow_refresh(kwinShadowSubsystem* kwin)
{
	WINPR_ASSERT(kwin);

	kwin->fullPaint = TRUE;
	kwin->cursorResend = TRUE;
	if (kwin->cursorPixels)
		kwin_cursor_send_shape(kwin, kwin->cursorPixels, kwin->cursorWidth, kwin->cursorHeight,
		                       kwin->cursorXHot, kwin->cursorYHot);
	else
		kwin_cursor_send_default(kwin);

	rdpShadowServer* server = kwin->common.server;
	rdpShadowSurface* surface = server ? server->surface : nullptr;
	if (!surface)
		return;

	/* KWin sends a frame only once something changes: send the surface again */
	EnterCriticalSection(&surface->lock);
	const RECTANGLE_16 all = { 0, 0, (UINT16)surface->width, (UINT16)surface->height };
	if (!region16_union_rect(&surface->invalidRegion, &surface->invalidRegion, &all))
		WLog_ERR(TAG, "cannot mark the screen changed");
	LeaveCriticalSection(&surface->lock);

	if (ArrayList_Count(server->clients) > 0)
		shadow_subsystem_frame_update(&kwin->common);

	EnterCriticalSection(&surface->lock);
	region16_clear(&surface->invalidRegion);
	LeaveCriticalSection(&surface->lock);
}

static DWORD WINAPI kwin_shadow_subsystem_thread(LPVOID arg)
{
	kwinShadowSubsystem* kwin = (kwinShadowSubsystem*)arg;
	WINPR_ASSERT(kwin);

	wMessagePipe* MsgPipe = kwin->common.MsgPipe;
	HANDLE events[5] = WINPR_C_ARRAY_INIT;
	DWORD count = 0;

	HANDLE wlEvent = CreateFileDescriptorEventA(nullptr, FALSE, FALSE,
	                                            wl_display_get_fd(kwin->display), WINPR_FD_READ);
	HANDLE pwEvent = CreateFileDescriptorEventA(nullptr, FALSE, FALSE, pw_loop_get_fd(kwin->loop),
	                                            WINPR_FD_READ);
	HANDLE eiEvent = kwin->ei ? CreateFileDescriptorEventA(nullptr, FALSE, FALSE,
	                                                       ei_get_fd(kwin->ei), WINPR_FD_READ)
	                          : nullptr;
	if (!wlEvent || !pwEvent || (kwin->ei && !eiEvent))
	{
		WLog_ERR(TAG, "cannot wait on the session's connections");
		goto out;
	}

	events[count++] = kwin->stopEvent;
	events[count++] = MessageQueue_Event(MsgPipe->In);
	events[count++] = wlEvent;
	events[count++] = pwEvent;
	if (eiEvent)
		events[count++] = eiEvent;

	while (1)
	{
		const DWORD status = WaitForMultipleObjects(count, events, FALSE, 1000);
		if ((status == WAIT_FAILED) || (WaitForSingleObject(kwin->stopEvent, 0) == WAIT_OBJECT_0))
			break;

		if (!kwin_dispatch(kwin))
		{
			if (!kwin->closed)
				WLog_ERR(TAG, "the Wayland connection to KWin broke (error %d)",
				         wl_display_get_error(kwin->display));
			kwin->closed = TRUE;
		}
		if (kwin->closed && !kwin->closedLogged)
		{
			/* KWin ended the cast (it is ending, or its user stopped the sharing): the server
			 * ends with success, so a service restarted on failure does not share the screen
			 * again against the user's choice */
			WLog_WARN(TAG, "KWin closed the screen cast: the server ends");
			kwin->closedLogged = TRUE;
			if (kwin->common.server)
				(void)SetEvent(kwin->common.server->StopEvent);
		}

		pw_loop_enter(kwin->loop);
		(void)pw_loop_iterate(kwin->loop, 0);
		pw_loop_leave(kwin->loop);

		if (kwin->ei)
		{
			EnterCriticalSection(&kwin->inputLock);
			kwin_process_ei_events(kwin);
			LeaveCriticalSection(&kwin->inputLock);
		}

		wMessage message = WINPR_C_ARRAY_INIT;
		while (MessageQueue_Peek(MsgPipe->In, &message, TRUE))
		{
			if (message.id == WMQ_QUIT)
				goto out;
			if (message.id == SHADOW_MSG_IN_REFRESH_REQUEST_ID)
				kwin_shadow_refresh(kwin);
			else
				WLog_ERR(TAG, "Unknown message id: %" PRIu32 "", message.id);
			if (message.Free)
				message.Free(&message);
		}
	}

out:
	if (wlEvent)
		(void)CloseHandle(wlEvent);
	if (pwEvent)
		(void)CloseHandle(pwEvent);
	if (eiEvent)
		(void)CloseHandle(eiEvent);
	ExitThread(0);
	return 0;
}

WINPR_ATTR_NODISCARD
static int kwin_shadow_subsystem_init(rdpShadowSubsystem* subsystem)
{
	kwinShadowSubsystem* kwin = (kwinShadowSubsystem*)subsystem;
	WINPR_ASSERT(kwin);

	/* what the clients see of this host (General Capability Set) */
	WINPR_ASSERT(subsystem->server);
	if (!freerdp_settings_set_uint32(subsystem->server->settings, FreeRDP_OsMajorType,
	                                 OSMAJORTYPE_UNIX) ||
	    !freerdp_settings_set_uint32(subsystem->server->settings, FreeRDP_OsMinorType,
	                                 OSMINORTYPE_NATIVE_WAYLAND))
		return -1;

	/* WAYLAND_DISPLAY in XDG_RUNTIME_DIR: the session's compositor */
	kwin->display = wl_display_connect(nullptr);
	if (!kwin->display)
	{
		WLog_INFO(TAG, "no Wayland display to connect to: not a KDE Plasma session");
		return -1;
	}
	kwin->registry = wl_display_get_registry(kwin->display);
	if (!kwin->registry ||
	    (wl_registry_add_listener(kwin->registry, &kwin_registry_listener, kwin) != 0) ||
	    (wl_display_roundtrip(kwin->display) < 0))
	{
		WLog_ERR(TAG, "cannot read the compositor's globals");
		return -1;
	}

	WLog_INFO(TAG,
	          "the compositor offers zkde_screencast_unstable_v1 v%" PRIu32
	          " (0: none to this server)",
	          kwin->screencastOffered);
	if (!kwin->output || !kwin->screencast)
	{
		/* another compositor (Mutter, sway), or a KWin that does not trust this server */
		WLog_INFO(TAG,
		          "%s%s: not a KDE Plasma session that lets this server cast its screen (KWin "
		          "6.8 and newer trust a program that is not sandboxed; older KWin needs "
		          "KWIN_WAYLAND_NO_PERMISSION_CHECKS=1 in its environment)",
		          kwin->output ? "" : "no wl_output",
		          kwin->screencast ? ""
		                           : (kwin->output ? "no zkde_screencast_unstable_v1"
		                                           : ", no zkde_screencast_unstable_v1"));
		return -1;
	}
	kwin->stream = zkde_screencast_unstable_v1_stream_output(kwin->screencast, kwin->output,
	                                                         KWIN_POINTER_METADATA);
	if (!kwin->stream || (zkde_screencast_stream_unstable_v1_add_listener(
	                          kwin->stream, &kwin_stream_listener, kwin) != 0))
	{
		WLog_ERR(TAG, "cannot ask KWin to cast its output");
		return -1;
	}
	if (!kwin_wait_for_node(kwin))
		return -1;
	if (!kwin_connect_stream(kwin))
		return -1;

	kwin_set_monitor_size(kwin);
	kwin_connect_input(kwin);

	/* the cursor comes as metadata: the clients draw it, which needs ShowMouseCursor */
	subsystem->server->ShowMouseCursor = TRUE;

	WLog_INFO(TAG,
	          "sharing KWin's output %s: %" PRIu32 "x%" PRIu32 ", PipeWire node %" PRIu32
	          ", input %s",
	          kwin->outputName ? kwin->outputName : "(no name)", kwin->width, kwin->height,
	          kwin->nodeId, kwin->ei ? "through libei" : "off");
	return 1;
}

WINPR_ATTR_NODISCARD
static int kwin_shadow_subsystem_uninit(rdpShadowSubsystem* subsystem)
{
	kwinShadowSubsystem* kwin = (kwinShadowSubsystem*)subsystem;
	if (!kwin)
		return -1;

	if (kwin->pwStream)
		pw_stream_destroy(kwin->pwStream);
	kwin->pwStream = nullptr;
	kwin->haveFormat = FALSE;
	if (kwin->core)
		pw_core_disconnect(kwin->core);
	kwin->core = nullptr;
	if (kwin->context)
		pw_context_destroy(kwin->context);
	kwin->context = nullptr;
	if (kwin->loop)
		pw_loop_destroy(kwin->loop);
	kwin->loop = nullptr;

	/* the clients' threads send input: not while it goes */
	EnterCriticalSection(&kwin->inputLock);
	kwin->keyboard = ei_device_unref(kwin->keyboard);
	kwin->pointer = ei_device_unref(kwin->pointer);
	kwin->ei = ei_unref(kwin->ei);
	kwin->keyboardReady = FALSE;
	kwin->pointerReady = FALSE;
	kwin->lockedModsKnown = FALSE;
	LeaveCriticalSection(&kwin->inputLock);
	kwin->bus = sd_bus_flush_close_unref(kwin->bus);

	if (kwin->stream)
		zkde_screencast_stream_unstable_v1_close(kwin->stream);
	kwin->stream = nullptr;
	if (kwin->screencast)
		zkde_screencast_unstable_v1_destroy(kwin->screencast);
	kwin->screencast = nullptr;
	if (kwin->output)
		wl_output_destroy(kwin->output);
	kwin->output = nullptr;
	free(kwin->outputName);
	kwin->outputName = nullptr;
	if (kwin->registry)
		wl_registry_destroy(kwin->registry);
	kwin->registry = nullptr;
	if (kwin->display)
	{
		(void)wl_display_flush(kwin->display);
		wl_display_disconnect(kwin->display);
	}
	kwin->display = nullptr;

	kwin->haveNode = FALSE;
	kwin->streamFailed = FALSE;
	kwin->closed = FALSE;
	kwin->closedLogged = FALSE;
	return 1;
}

WINPR_ATTR_NODISCARD
static int kwin_shadow_subsystem_start(rdpShadowSubsystem* subsystem)
{
	kwinShadowSubsystem* kwin = (kwinShadowSubsystem*)subsystem;
	if (!kwin || !kwin->display || !kwin->loop)
		return -1;

	(void)ResetEvent(kwin->stopEvent);
	kwin->thread = CreateThread(nullptr, 0, kwin_shadow_subsystem_thread, kwin, 0, nullptr);
	if (!kwin->thread)
	{
		WLog_ERR(TAG, "Failed to create thread");
		return -1;
	}
	return 1;
}

WINPR_ATTR_NODISCARD
static int kwin_shadow_subsystem_stop(rdpShadowSubsystem* subsystem)
{
	kwinShadowSubsystem* kwin = (kwinShadowSubsystem*)subsystem;
	if (!kwin)
		return -1;

	if (kwin->thread)
	{
		(void)SetEvent(kwin->stopEvent);
		(void)WaitForSingleObject(kwin->thread, INFINITE);
		(void)CloseHandle(kwin->thread);
		kwin->thread = nullptr;
	}
	return 1;
}

WINPR_ATTR_NODISCARD
static BOOL kwin_shadow_client_connect(rdpShadowSubsystem* subsystem,
                                       WINPR_ATTR_UNUSED rdpShadowClient* client)
{
	kwinShadowSubsystem* kwin = (kwinShadowSubsystem*)subsystem;
	WINPR_ASSERT(kwin);

	/* a new client gets the cursor shape with the next one seen */
	kwin->cursorResend = TRUE;
	return TRUE;
}

static void kwin_shadow_subsystem_free(rdpShadowSubsystem* subsystem)
{
	kwinShadowSubsystem* kwin = (kwinShadowSubsystem*)subsystem;
	if (!kwin)
		return;

	if (kwin_shadow_subsystem_stop(subsystem) < 0)
		WLog_WARN(TAG, "the subsystem thread did not stop");
	if (kwin_shadow_subsystem_uninit(subsystem) < 0)
		WLog_WARN(TAG, "the subsystem was not uninitialized");
	DeleteCriticalSection(&kwin->inputLock);
	if (kwin->stopEvent)
		(void)CloseHandle(kwin->stopEvent);
	free(kwin->cursorPixels);
	free(kwin);
}

WINPR_ATTR_NODISCARD
static rdpShadowSubsystem* kwin_shadow_subsystem_new(void)
{
	kwinShadowSubsystem* kwin = calloc(1, sizeof(kwinShadowSubsystem));
	if (!kwin)
		return nullptr;

	if (!InitializeCriticalSectionAndSpinCount(&kwin->inputLock, 4000))
	{
		free(kwin);
		return nullptr;
	}

	/* manual reset: WinPR has no auto-reset events, so the thread resets it */
	kwin->stopEvent = CreateEvent(nullptr, TRUE, FALSE, nullptr);
	if (!kwin->stopEvent)
	{
		kwin_shadow_subsystem_free(&kwin->common);
		return nullptr;
	}

	kwin->cursorX = -1;
	kwin->cursorY = -1;
	kwin->common.SynchronizeEvent = kwin_shadow_input_synchronize_event;
	kwin->common.KeyboardEvent = kwin_shadow_input_keyboard_event;
	kwin->common.UnicodeKeyboardEvent = kwin_shadow_input_unicode_keyboard_event;
	kwin->common.MouseEvent = kwin_shadow_input_mouse_event;
	kwin->common.ExtendedMouseEvent = kwin_shadow_input_extended_mouse_event;
	kwin->common.ClientConnect = kwin_shadow_client_connect;
#ifdef WITH_PAM
	kwin->common.Authenticate = kwin_shadow_pam_authenticate;
#endif
	return &kwin->common;
}

static void kwin_probe_global(void* data, WINPR_ATTR_UNUSED struct wl_registry* registry,
                              WINPR_ATTR_UNUSED uint32_t name, const char* interface,
                              WINPR_ATTR_UNUSED uint32_t version)
{
	BOOL* screencast = (BOOL*)data;
	WINPR_ASSERT(screencast);
	if (interface && (strcmp(interface, zkde_screencast_unstable_v1_interface.name) == 0))
		*screencast = TRUE;
}

static void kwin_probe_global_remove(WINPR_ATTR_UNUSED void* data,
                                     WINPR_ATTR_UNUSED struct wl_registry* registry,
                                     WINPR_ATTR_UNUSED uint32_t name)
{
}

static const struct wl_registry_listener kwin_probe_listener = {
	.global = kwin_probe_global,
	.global_remove = kwin_probe_global_remove,
};

/* The server picks the first subsystem whose probe finds a monitor (shadow_subsystem_select): a
 * monitor only where the session's compositor is KWin, which offers its
 * screencast. GNOME, sway, a session with no Wayland at all: none, and the next subsystem is tried.
 * Its outputs are known once it casts: one stands for them. */
WINPR_ATTR_NODISCARD
static UINT32 kwin_shadow_enum_monitors(MONITOR_DEF* monitors, UINT32 maxMonitors)
{
	if (!monitors || (maxMonitors < 1))
		return 0;

	struct wl_display* display = wl_display_connect(nullptr);
	if (!display)
		return 0;
	BOOL screencast = FALSE;
	struct wl_registry* registry = wl_display_get_registry(display);
	if (registry)
	{
		(void)wl_registry_add_listener(registry, &kwin_probe_listener, &screencast);
		(void)wl_display_roundtrip(display);
		wl_registry_destroy(registry);
	}
	wl_display_disconnect(display);

	if (!screencast)
	{
		WLog_DBG(TAG, "the session's compositor offers no zkde_screencast: not KWin");
		return 0;
	}
	monitors[0] = (MONITOR_DEF){ 0, 0, 0, 0, 1 };
	return 1;
}

FREERDP_ENTRY_POINT(WINPR_ATTR_NODISCARD const char* KWinShadowSubsystemName(void))
{
	return "KWin";
}

FREERDP_ENTRY_POINT(
    WINPR_ATTR_NODISCARD int KWinShadowSubsystemEntry(RDP_SHADOW_ENTRY_POINTS* pEntryPoints))
{
	WINPR_ASSERT(pEntryPoints);

	pEntryPoints->New = kwin_shadow_subsystem_new;
	pEntryPoints->Free = kwin_shadow_subsystem_free;
	pEntryPoints->Init = kwin_shadow_subsystem_init;
	pEntryPoints->Uninit = kwin_shadow_subsystem_uninit;
	pEntryPoints->Start = kwin_shadow_subsystem_start;
	pEntryPoints->Stop = kwin_shadow_subsystem_stop;
	pEntryPoints->EnumMonitors = kwin_shadow_enum_monitors;
	return 1;
}
