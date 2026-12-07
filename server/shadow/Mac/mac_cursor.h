/**
 * FreeRDP: A Remote Desktop Protocol Implementation
 *
 * Copyright 2026 Cong Zhang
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

#ifndef FREERDP_SERVER_SHADOW_MAC_CURSOR_H
#define FREERDP_SERVER_SHADOW_MAC_CURSOR_H

#include <winpr/wtypes.h>

/* The system cursor as AppKit has it: a C interface, so that the rest of the
 * subsystem stays plain C. Sizes and the hot spot are in points. */
typedef struct
{
	UINT32 width;
	UINT32 height;
	UINT32 xHot;
	UINT32 yHot;
	BYTE* pixels; /* 32-bit BGRA, alpha premultiplied, width * 4 bytes a row */
} macCursorImage;

#ifdef __cplusplus
extern "C"
{
#endif

	/* The cursor shown now, scale times its size, made smaller where it would
	 * be larger than maxSize in either direction. Free the pixels with
	 * mac_cursor_image_free. */
	WINPR_ATTR_NODISCARD
	BOOL mac_cursor_get(macCursorImage* image, double scale, UINT32 maxSize);

	/* The pointer size set in System Settings > Accessibility > Display:
	 * WindowServer draws the cursor that many times larger than its image,
	 * from 1 to 4. 1 when it is not set. */
	WINPR_ATTR_NODISCARD
	double mac_cursor_scale(void);

	void mac_cursor_image_free(macCursorImage* image);

#ifdef __cplusplus
}
#endif

#endif /* FREERDP_SERVER_SHADOW_MAC_CURSOR_H */
