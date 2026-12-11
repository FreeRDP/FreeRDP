/**
 * FreeRDP: A Remote Desktop Protocol Implementation
 * Graphics Pipeline Extension
 *
 * Copyright 2013 Marc-Andre Moreau <marcandre.moreau@gmail.com>
 * Copyright 2015 Thincast Technologies GmbH
 * Copyright 2015 DI (FH) Martin Haimberger <martin.haimberger@thincast.com>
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

#ifndef FREERDP_CHANNEL_RDPGFX_COMMON_H
#define FREERDP_CHANNEL_RDPGFX_COMMON_H

#include <winpr/crt.h>
#include <winpr/stream.h>

#include <freerdp/config.h>
#include <freerdp/channels/rdpgfx.h>
#include <freerdp/api.h>
#include <freerdp/utils/gfx.h>

/* The most update rectangles the client accepts in a single AVC420/AVC444/HEVC frame.
 *
 * MS-RDPEGFX does not limit them, and a server may send one per 16x16 macroblock. Allow one per
 * 16x16 block of the largest frame the codecs define: MaxFS of H.264 level 6.2 and
 * MaxLumaPs / 256 of HEVC level 6.2 are both 139264 (an 8K UHD frame, 7680x4320, has 129600).
 * Beyond 1080 rectangles, the H.264 decoder bounds the work they cause by the 16x16 blocks of the
 * frame (codec/h264.c).
 */
#define RDPGFX_MAX_META_REGION_COUNT 139264

/* The most update rectangles the server sends in a single AVC420/AVC444/HEVC frame: clients from
 * 3.34.0 to 3.34.2 refuse a frame with more, which fails their graphics pipeline. */
#define RDPGFX_SERVER_MAX_META_REGION_COUNT 1080

WINPR_ATTR_NODISCARD
FREERDP_LOCAL UINT rdpgfx_read_header(wLog* log, wStream* s, RDPGFX_HEADER* header,
                                      size_t* pPacketLength);

WINPR_ATTR_NODISCARD
FREERDP_LOCAL UINT rdpgfx_write_header(wStream* s, const RDPGFX_HEADER* header);

WINPR_ATTR_NODISCARD
FREERDP_LOCAL UINT rdpgfx_read_point16(wLog* log, wStream* s, RDPGFX_POINT16* pt16);

WINPR_ATTR_NODISCARD
FREERDP_LOCAL UINT rdpgfx_write_point16(wStream* s, const RDPGFX_POINT16* point16);

WINPR_ATTR_NODISCARD
FREERDP_LOCAL UINT rdpgfx_read_rect16(wLog* log, wStream* s, RECTANGLE_16* rect16, BOOL allowEmpty);

WINPR_ATTR_NODISCARD
FREERDP_LOCAL UINT rdpgfx_write_rect16(wStream* s, const RECTANGLE_16* rect16);

WINPR_ATTR_NODISCARD
FREERDP_LOCAL UINT rdpgfx_read_color32(wLog* log, wStream* s, RDPGFX_COLOR32* color32);

WINPR_ATTR_NODISCARD
FREERDP_LOCAL UINT rdpgfx_write_color32(wStream* s, const RDPGFX_COLOR32* color32);

#endif /* FREERDP_CHANNEL_RDPGFX_COMMON_H */
