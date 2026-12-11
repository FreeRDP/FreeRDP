/**
 * FreeRDP: A Remote Desktop Protocol Implementation
 * SDL Client pointer coordinate mapping
 *
 * Copyright 2026 FreeRDP contributors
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

#pragma once

#include <algorithm>
#include <cstddef>
#include <optional>
#include <vector>

#include <SDL3/SDL_rect.h>

/* Pointer mapping uses the monitor layout as its only reference.
 *
 * The monitor layout sent to the server is relative to the primary monitor, so monitors left of
 * or above it have negative coordinates. Mouse input is relative to the top left of the layout's
 * bounding box instead. Every window of the session, a desktop window per monitor, the single
 * desktop window or a RemoteApp window, shows a part of that layout, and is described the same
 * way by SdlInputWindow. */
struct SdlInputWindow
{
	/* Window bounds on the local desktop, in points. Empty if the platform cannot report window
	 * positions (Wayland); such a window is never chosen for positions outside its source. */
	SDL_Rect local{};
	/* Window pixels per point. */
	float density = 1.0f;
	/* Window pixels per remote pixel, for smart-sizing; 1 without local scaling. */
	SDL_FPoint scale{ 1.0f, 1.0f };
	/* Top left of the area the window shows, in monitor layout coordinates. */
	SDL_Point layout{};
};

/* Captured coordinates are relative to the source window even when the pointer
 * is over another window. Rebase in logical desktop units, before applying the
 * destination renderer's pixel scale. Bounds are half-open at shared edges. */
[[nodiscard]] inline std::optional<SDL_FPoint>
sdl_pointer_in_window(const SDL_FPoint& pos, const SDL_Rect& source, const SDL_Rect& target)
{
	if (source.w <= 0 || source.h <= 0 || target.w <= 0 || target.h <= 0)
		return std::nullopt;

	const SDL_FPoint local{ pos.x + static_cast<float>(source.x) - static_cast<float>(target.x),
		                    pos.y + static_cast<float>(source.y) - static_cast<float>(target.y) };
	if (local.x >= 0 && local.y >= 0 && local.x < static_cast<float>(target.w) &&
	    local.y < static_cast<float>(target.h))
		return local;
	return std::nullopt;
}

/* Top left of the bounding box of a monitor layout. The primary monitor is at 0/0, so the result
 * is never positive. */
[[nodiscard]] inline SDL_Point sdl_layout_input_origin(const std::vector<SDL_Rect>& monitors)
{
	SDL_Point origin{};
	for (const auto& monitor : monitors)
	{
		origin.x = std::min(origin.x, monitor.x);
		origin.y = std::min(origin.y, monitor.y);
	}
	return origin;
}

/* Map a position relative to windows[source], in points, to mouse input coordinates.
 *
 * A position outside the source window, as SDL reports during a captured drag, is mapped with the
 * window under it, so that window's pixel density and layout position apply. Outside all windows
 * with known bounds, the source window's mapping is kept. */
[[nodiscard]] inline std::optional<SDL_FPoint>
sdl_window_to_input(const std::vector<SdlInputWindow>& windows, size_t source,
                    const SDL_FPoint& pos, const SDL_Point& origin)
{
	if (source >= windows.size())
		return std::nullopt;

	const auto* target = &windows.at(source);
	auto local = pos;
	const auto& bounds = target->local;
	if ((bounds.w > 0) && (bounds.h > 0) && !sdl_pointer_in_window(pos, bounds, bounds))
	{
		for (const auto& window : windows)
		{
			if (const auto point = sdl_pointer_in_window(pos, bounds, window.local))
			{
				target = &window;
				local = *point;
				break;
			}
		}
	}

	if ((target->density <= 0.0f) || (target->scale.x <= 0.0f) || (target->scale.y <= 0.0f))
		return std::nullopt;

	const auto x = static_cast<float>(target->layout.x - origin.x) +
	               local.x * target->density / target->scale.x;
	const auto y = static_cast<float>(target->layout.y - origin.y) +
	               local.y * target->density / target->scale.y;
	return SDL_FPoint{ x, y };
}

/* Map a relative motion in window points to mouse input units, with the window's pixel density
 * and local scaling. */
[[nodiscard]] inline SDL_FPoint sdl_window_delta_to_input(const SdlInputWindow& window,
                                                          const SDL_FPoint& delta)
{
	if ((window.density <= 0.0f) || (window.scale.x <= 0.0f) || (window.scale.y <= 0.0f))
		return delta;
	return SDL_FPoint{ delta.x * window.density / window.scale.x,
		               delta.y * window.density / window.scale.y };
}
