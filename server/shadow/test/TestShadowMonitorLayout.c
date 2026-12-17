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

#include <freerdp/config.h>

#include "../shadow_subsystem.h"

static BOOL expect_bounds(const MONITOR_DEF* monitors, UINT32 count, INT32 left, INT32 top,
                          INT32 right, INT32 bottom)
{
	MONITOR_DEF bounds = WINPR_C_ARRAY_INIT;
	if (!shadow_monitor_layout_bounds(monitors, count, &bounds))
		return FALSE;

	return (bounds.left == left) && (bounds.top == top) && (bounds.right == right) &&
	       (bounds.bottom == bottom);
}

static BOOL expect_monitor(const rdpSettings* settings, UINT32 index, INT32 x, INT32 y, INT32 width,
                           INT32 height, BOOL primary)
{
	const rdpMonitor* m =
	    freerdp_settings_get_pointer_array(settings, FreeRDP_MonitorDefArray, index);
	return m && (m->x == x) && (m->y == y) && (m->width == width) && (m->height == height) &&
	       (m->is_primary == primary);
}

/* A client with two monitors of its own gets the server's */
static BOOL test_apply(void)
{
	BOOL rc = FALSE;
	const rdpMonitor server[] = { { .x = 800, .width = 1024, .height = 768, .is_primary = TRUE },
		                          { .width = 800, .height = 600 } };
	const rdpMonitor client[] = { { .width = 1920, .height = 1080, .is_primary = TRUE },
		                          { .x = 1920, .width = 1920, .height = 1080 } };
	rdpSettings* shared = freerdp_settings_new(FREERDP_SETTINGS_SERVER_MODE);
	rdpSettings* settings = freerdp_settings_new(FREERDP_SETTINGS_SERVER_MODE);
	if (!shared || !settings)
		goto fail;
	if (!freerdp_settings_set_monitor_def_array_sorted(shared, server, ARRAYSIZE(server)) ||
	    !freerdp_settings_set_monitor_def_array_sorted(settings, client, ARRAYSIZE(client)))
		goto fail;

	/* twice: for the Monitor Layout PDU and for Reset Graphics */
	for (int x = 0; x < 2; x++)
	{
		if (!shadow_monitor_layout_apply(shared, 1824, 768, settings))
			goto fail;
		if (freerdp_settings_get_uint32(settings, FreeRDP_MonitorCount) != 2)
			goto fail;
		const rdpMonitor* first =
		    freerdp_settings_get_pointer_array(settings, FreeRDP_MonitorDefArray, 0);
		if (!first)
			goto fail;
		const UINT32 primary = first->is_primary ? 0 : 1;
		if (!expect_monitor(settings, primary, 0, 0, 1024, 768, TRUE) ||
		    !expect_monitor(settings, 1 - primary, -800, 0, 800, 600, FALSE))
			goto fail;
	}

	/* the desktop was resized since: the layout from the start does not cover it */
	if (!shadow_monitor_layout_apply(shared, 1600, 900, settings))
		goto fail;
	if ((freerdp_settings_get_uint32(settings, FreeRDP_MonitorCount) != 1) ||
	    !expect_monitor(settings, 0, 0, 0, 1600, 900, TRUE))
		goto fail;

	rc = !shadow_monitor_layout_apply(shared, 0, 768, settings);
fail:
	freerdp_settings_free(shared);
	freerdp_settings_free(settings);
	return rc;
}

int TestShadowMonitorLayout(int argc, char* argv[])
{
	WINPR_UNUSED(argc);
	WINPR_UNUSED(argv);

	const MONITOR_DEF sideBySide[] = {
		{ .left = 0, .top = 0, .right = 1919, .bottom = 1079, .flags = MONITOR_PRIMARY },
		{ .left = 1920, .top = 0, .right = 3839, .bottom = 1079, .flags = 0 }
	};
	if (!expect_bounds(sideBySide, ARRAYSIZE(sideBySide), 0, 0, 3839, 1079))
		return -1;

	/* Windows places the primary monitor at the physical origin and uses
	 * negative coordinates for monitors above or to the left of it. */
	const MONITOR_DEF negativeSpace[] = {
		{ .left = 0, .top = 0, .right = 1919, .bottom = 1079, .flags = MONITOR_PRIMARY },
		{ .left = -1920, .top = 0, .right = -1, .bottom = 1079, .flags = 0 },
		{ .left = 0, .top = -1080, .right = 1919, .bottom = -1, .flags = 0 }
	};
	if (!expect_bounds(negativeSpace, ARRAYSIZE(negativeSpace), -1920, -1080, 1919, 1079))
		return -2;

	const MONITOR_DEF inverted[] = {
		{ .left = 10, .top = 0, .right = 9, .bottom = 10, .flags = MONITOR_PRIMARY }
	};
	MONITOR_DEF bounds = WINPR_C_ARRAY_INIT;
	if (shadow_monitor_layout_bounds(inverted, ARRAYSIZE(inverted), &bounds))
		return -3;
	if (shadow_monitor_layout_bounds(nullptr, 0, &bounds))
		return -4;
	if (shadow_monitor_layout_bounds(sideBySide, 0, &bounds))
		return -5;
	if (!test_apply())
		return -6;

	return 0;
}
