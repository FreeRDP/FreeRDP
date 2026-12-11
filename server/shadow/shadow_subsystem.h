/**
 * FreeRDP: A Remote Desktop Protocol Implementation
 *
 * Copyright 2014 Marc-Andre Moreau <marcandre.moreau@gmail.com>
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

#ifndef FREERDP_SERVER_SHADOW_SUBSYSTEM_H
#define FREERDP_SERVER_SHADOW_SUBSYSTEM_H

#include <freerdp/server/shadow.h>

#include <winpr/crt.h>
#include <winpr/synch.h>

#ifdef __cplusplus
extern "C"
{
#endif

	void shadow_subsystem_free(rdpShadowSubsystem* subsystem);

	WINPR_ATTR_MALLOC(shadow_subsystem_free, 1)
	WINPR_ATTR_NODISCARD
	rdpShadowSubsystem* shadow_subsystem_new(void);

	WINPR_ATTR_NODISCARD int shadow_subsystem_init(rdpShadowSubsystem* subsystem,
	                                               rdpShadowServer* server);
	void shadow_subsystem_uninit(rdpShadowSubsystem* subsystem);

	WINPR_ATTR_NODISCARD int shadow_subsystem_start(rdpShadowSubsystem* subsystem);
	int shadow_subsystem_stop(rdpShadowSubsystem* subsystem);

	/** Calculate the inclusive bounding rectangle of a monitor layout.
	 *  The layout coordinates are signed physical desktop coordinates; the
	 *  resulting width and height are right-left+1 and bottom-top+1.
	 *  This is static inline: platform subsystems are separate static
	 *  libraries, and keeping the helper here avoids exporting a private
	 *  freerdp-shadow symbol on Windows. */
	WINPR_ATTR_NODISCARD static inline BOOL
	shadow_monitor_layout_bounds(const MONITOR_DEF* monitors, UINT32 count, MONITOR_DEF* bounds)
	{
		if (!monitors || !bounds || (count == 0))
			return FALSE;

		INT64 left = monitors[0].left;
		INT64 top = monitors[0].top;
		INT64 right = monitors[0].right;
		INT64 bottom = monitors[0].bottom;

		for (UINT32 index = 0; index < count; index++)
		{
			const MONITOR_DEF* monitor = &monitors[index];
			if ((monitor->right < monitor->left) || (monitor->bottom < monitor->top))
				return FALSE;

			left = MIN(left, (INT64)monitor->left);
			top = MIN(top, (INT64)monitor->top);
			right = MAX(right, (INT64)monitor->right);
			bottom = MAX(bottom, (INT64)monitor->bottom);
		}

		/* MONITOR_DEF stores inclusive signed coordinates; the width/height of
		 * the bounding rectangle must still fit their INT32 representation. */
		if ((right - left >= INT32_MAX) || (bottom - top >= INT32_MAX))
			return FALSE;

		bounds->left = (INT32)left;
		bounds->top = (INT32)top;
		bounds->right = (INT32)right;
		bounds->bottom = (INT32)bottom;
		bounds->flags = MONITOR_PRIMARY;
		return TRUE;
	}

	/** Refresh subsystem->virtualScreen from subsystem->monitors. */
	WINPR_ATTR_NODISCARD static inline BOOL
	shadow_subsystem_update_virtual_screen(rdpShadowSubsystem* subsystem)
	{
		if (!subsystem)
			return FALSE;

		return shadow_monitor_layout_bounds(subsystem->monitors, subsystem->numMonitors,
		                                    &subsystem->virtualScreen);
	}

	/** @brief Restrict and order the subsystems tried, e.g. "Mutter,X11" */
	WINPR_ATTR_NODISCARD BOOL shadow_subsystem_set_order(const char* names);

	/** @brief Log the subsystems in the order they are tried, with the monitors each finds */
	void shadow_subsystem_list(void);

#ifdef __cplusplus
}
#endif

#endif /* FREERDP_SERVER_SHADOW_SUBSYSTEM_H */
