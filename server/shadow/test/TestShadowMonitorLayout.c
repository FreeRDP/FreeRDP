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

	return 0;
}
