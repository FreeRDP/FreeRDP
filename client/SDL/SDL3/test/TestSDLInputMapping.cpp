/**
 * FreeRDP: A Remote Desktop Protocol Implementation
 * SDL Client captured pointer mapping tests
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

#include "../sdl_input_mapping.hpp"

#include <cmath>
#include <iostream>

static bool expect(const char* name, const SDL_FPoint& pos, const SDL_Rect& source,
                   const SDL_Rect& target, std::optional<SDL_FPoint> expected)
{
	const auto result = sdl_pointer_in_window(pos, source, target);
	if (result.has_value() == expected.has_value() &&
	    (!result || (std::fabs(result->x - expected->x) < 0.001f &&
	                 std::fabs(result->y - expected->y) < 0.001f)))
		return true;
	std::cerr << name << " failed\n";
	return false;
}

static bool expectInput(const char* name, const std::vector<SdlInputWindow>& windows, size_t source,
                        const SDL_FPoint& pos, const SDL_Point& origin,
                        std::optional<SDL_FPoint> expected)
{
	const auto result = sdl_window_to_input(windows, source, pos, origin);
	if (result.has_value() == expected.has_value() &&
	    (!result || (std::fabs(result->x - expected->x) < 0.001f &&
	                 std::fabs(result->y - expected->y) < 0.001f)))
		return true;
	std::cerr << name << " failed";
	if (result)
		std::cerr << ": got " << result->x << "," << result->y;
	std::cerr << "\n";
	return false;
}

static bool expectOrigin(const char* name, const std::vector<SDL_Rect>& monitors,
                         const SDL_Point& expected)
{
	const auto result = sdl_layout_input_origin(monitors);
	if ((result.x == expected.x) && (result.y == expected.y))
		return true;
	std::cerr << name << " failed: got " << result.x << "," << result.y << "\n";
	return false;
}

static bool testLayoutOrigin()
{
	bool ok = true;
	ok &= expectOrigin("empty layout", {}, { 0, 0 });
	ok &= expectOrigin("primary only", { { 0, 0, 1920, 1080 } }, { 0, 0 });
	ok &= expectOrigin("left and above",
	                   { { 0, 0, 3840, 2160 }, { -1920, 0, 1920, 1080 }, { 0, -1080, 1920, 1080 } },
	                   { -1920, -1080 });
	ok &= expectOrigin("right only", { { 0, 0, 1920, 1080 }, { 1920, 0, 1920, 1080 } }, { 0, 0 });
	return ok;
}

static bool testWindowToInput()
{
	bool ok = true;

	/* Single desktop window: one 'monitor', the window itself. */
	const SdlInputWindow single{ { 100, 100, 1024, 768 }, 1.0f, { 1.0f, 1.0f }, { 0, 0 } };
	ok &= expectInput("single window", { single }, 0, { 100, 50 }, { 0, 0 }, SDL_FPoint{ 100, 50 });

	SdlInputWindow hidpi = single;
	hidpi.density = 2.0f;
	ok &= expectInput("single HiDPI window", { hidpi }, 0, { 100, 50 }, { 0, 0 },
	                  SDL_FPoint{ 200, 100 });

	SdlInputWindow smart = single;
	smart.scale = { 0.5f, 0.25f };
	ok &= expectInput("smart-sizing", { smart }, 0, { 100, 50 }, { 0, 0 }, SDL_FPoint{ 200, 200 });

	/* Single window: a position outside it during a captured drag keeps its mapping. */
	ok &= expectInput("single window outside", { single }, 0, { -10, 900 }, { 0, 0 },
	                  SDL_FPoint{ -10, 900 });

	/* /multimon, a monitor left of the primary: the bounding box starts at its left edge. */
	const std::vector<SdlInputWindow> leftOfPrimary = {
		{ { -1920, 0, 1920, 1080 }, 1.0f, { 1.0f, 1.0f }, { -1920, 0 } },
		{ { 0, 0, 1920, 1080 }, 1.0f, { 1.0f, 1.0f }, { 0, 0 } },
	};
	const SDL_Point leftOrigin{ -1920, 0 };
	ok &= expectInput("left monitor", leftOfPrimary, 0, { 100, 100 }, leftOrigin,
	                  SDL_FPoint{ 100, 100 });
	ok &= expectInput("primary right of it", leftOfPrimary, 1, { 100, 100 }, leftOrigin,
	                  SDL_FPoint{ 2020, 100 });

	/* /multimon with mixed pixel densities: Dell 1x left of an M27UP 2x primary. Both are
	 * 1920x1080 points locally; the M27UP is 3840x2160 pixels in the layout. */
	const std::vector<SdlInputWindow> mixed = {
		{ { 0, -1080, 1920, 1080 }, 1.0f, { 1.0f, 1.0f }, { -1920, 0 } },
		{ { 1920, -1080, 1920, 1080 }, 2.0f, { 1.0f, 1.0f }, { 0, 0 } },
	};
	const SDL_Point mixedOrigin{ -1920, 0 };
	ok &= expectInput("Dell", mixed, 0, { 1100, 269 }, mixedOrigin, SDL_FPoint{ 1100, 269 });
	ok &= expectInput("M27UP", mixed, 1, { 632, 269 }, mixedOrigin, SDL_FPoint{ 3184, 538 });
	/* Captured drag: SDL keeps reporting relative to the source window. Without rebasing,
	 * M27UP to Dell would give 2 * -820 + 1920 = 280 instead of 1100. */
	ok &= expectInput("captured M27UP to Dell", mixed, 1, { -820, 269 }, mixedOrigin,
	                  SDL_FPoint{ 1100, 269 });
	ok &= expectInput("captured Dell to M27UP", mixed, 0, { 2552, 269 }, mixedOrigin,
	                  SDL_FPoint{ 3184, 538 });
	ok &= expectInput("captured outside all windows", mixed, 0, { 100, 1200 }, mixedOrigin,
	                  SDL_FPoint{ 100, 1200 });

	/* RemoteApp: a window shows the part of the layout at its server position. */
	const std::vector<SdlInputWindow> rail = {
		{ { 420, 200, 800, 600 }, 1.0f, { 1.0f, 1.0f }, { -1500, 200 } },
	};
	ok &=
	    expectInput("RemoteApp window", rail, 0, { 100, 100 }, mixedOrigin, SDL_FPoint{ 520, 300 });

	/* RemoteApp on Wayland: no local bounds, positions outside keep the source mapping. */
	const std::vector<SdlInputWindow> wayland = {
		{ {}, 1.0f, { 1.0f, 1.0f }, { -1500, 200 } },
	};
	ok &= expectInput("RemoteApp without bounds", wayland, 0, { -50, 10 }, mixedOrigin,
	                  SDL_FPoint{ 370, 210 });

	/* RemoteApp with mixed pixel densities: a drag from a 1x window onto a 2x window. */
	const std::vector<SdlInputWindow> railMixed = {
		{ { 0, -1080, 800, 600 }, 1.0f, { 1.0f, 1.0f }, { -1500, 200 } },
		{ { 1920, -1080, 800, 600 }, 2.0f, { 1.0f, 1.0f }, { 400, 100 } },
	};
	ok &= expectInput("captured RemoteApp 1x to 2x", railMixed, 0, { 2020, 10 }, mixedOrigin,
	                  SDL_FPoint{ 2520, 120 });

	ok &= expectInput("invalid source", mixed, 2, { 0, 0 }, mixedOrigin, std::nullopt);
	SdlInputWindow broken = single;
	broken.density = 0.0f;
	ok &= expectInput("invalid density", { broken }, 0, { 0, 0 }, { 0, 0 }, std::nullopt);
	broken = single;
	broken.scale = { 1.0f, 0.0f };
	ok &= expectInput("invalid scale", { broken }, 0, { 0, 0 }, { 0, 0 }, std::nullopt);
	return ok;
}

static bool expectDelta(const char* name, const SdlInputWindow& window, const SDL_FPoint& delta,
                        const SDL_FPoint& expected)
{
	const auto result = sdl_window_delta_to_input(window, delta);
	if ((std::fabs(result.x - expected.x) < 0.001f) && (std::fabs(result.y - expected.y) < 0.001f))
		return true;
	std::cerr << name << " failed: got " << result.x << "," << result.y << "\n";
	return false;
}

static bool testDeltaToInput()
{
	bool ok = true;
	SdlInputWindow window{ { 100, 100, 1024, 768 }, 1.0f, { 1.0f, 1.0f }, { -1920, 0 } };
	ok &= expectDelta("plain delta", window, { 3, -2 }, { 3, -2 });
	window.density = 2.0f;
	ok &= expectDelta("HiDPI delta", window, { 3, -2 }, { 6, -4 });
	window.scale = { 0.5f, 0.25f };
	ok &= expectDelta("smart-sizing delta", window, { 3, -2 }, { 12, -16 });
	window.density = 0.0f;
	ok &= expectDelta("invalid density delta", window, { 3, -2 }, { 3, -2 });
	return ok;
}

int main()
{
	bool mapping = testLayoutOrigin();
	mapping &= testWindowToInput();
	mapping &= testDeltaToInput();

	const SDL_Rect dell{ 0, -1080, 1920, 1080 };
	const SDL_Rect m27{ 1920, -1080, 1920, 1080 };
	const SDL_Rect below{ 0, 0, 1470, 956 };
	bool ok = true;

	// The measured captured positions must become destination-local points
	// BEFORE the renderer applies Dell's 1x or M27UP's 2x pixel scale.
	ok &= expect("M27UP to Dell", { -820, 269 }, m27, dell, SDL_FPoint{ 1100, 269 });
	ok &= expect("Dell to M27UP", { 2552, 269 }, dell, m27, SDL_FPoint{ 632, 269 });
	ok &= expect("same window", { 632, 269 }, m27, m27, SDL_FPoint{ 632, 269 });
	ok &= expect("fractional point", { -0.25f, 269.5f }, m27, dell, SDL_FPoint{ 1919.75f, 269.5f });
	ok &= expect("seam belongs to right window", { 1920, 269 }, dell, m27, SDL_FPoint{ 0, 269 });
	ok &= expect("seam outside left window", { 1920, 269 }, dell, dell, std::nullopt);
	ok &= expect("bottom edge", { 632, 1080 }, dell, below, SDL_FPoint{ 632, 0 });
	ok &= expect("below to upper right", { 2552, -811 }, below, m27, SDL_FPoint{ 632, 269 });
	ok &= expect("outside selected surface", { 632, 1200 }, dell, m27, std::nullopt);
	ok &= expect("invalid source geometry", { 0, 0 }, {}, dell, std::nullopt);
	ok &= expect("invalid target geometry", { 0, 0 }, dell, {}, std::nullopt);

	// Moving a window changes the next event's rebasing without cached origins.
	ok &= expect("moved source", { -820, 269 }, { 1920, -980, 1920, 1080 }, dell,
	             SDL_FPoint{ 1100, 369 });
	ok &= expect("negative horizontal origin", { -820, 269 }, { 0, 0, 1920, 1080 },
	             { -1920, 0, 1920, 1080 }, SDL_FPoint{ 1100, 269 });
	return (ok && mapping) ? 0 : 1;
}
