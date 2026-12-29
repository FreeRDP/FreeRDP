/**
 * FreeRDP: A Remote Desktop Protocol Implementation
 * SDL Client UI toolkit: colors and metrics
 *
 * Copyright 2026 sphinxid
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

#include <string>

#include <SDL3/SDL.h>

namespace sdl::ui
{
	/** The colors of one appearance. Every window of the client draws with these, so they
	 * look like one application. */
	struct Theme
	{
		bool dark = true;

		SDL_Color window{};         /**< window background */
		SDL_Color surface{};        /**< cards, panels, secondary buttons */
		SDL_Color surfaceHover{};   /**< a surface under the pointer */
		SDL_Color surfacePressed{}; /**< a surface while pressed */
		SDL_Color sunken{};         /**< text fields, wells */
		SDL_Color border{};         /**< hairlines, card outlines */
		SDL_Color borderStrong{};   /**< outlines of controls */

		SDL_Color text{};
		SDL_Color textSecondary{};
		SDL_Color textDisabled{};

		SDL_Color accent{};
		SDL_Color accentHover{};
		SDL_Color accentPressed{};
		SDL_Color onAccent{};     /**< text on an accent fill */
		SDL_Color accentText{};   /**< accent colored text and icons on the window */
		SDL_Color accentSubtle{}; /**< a tinted fill behind accent colored icons */

		SDL_Color danger{};
		SDL_Color dangerHover{};
		SDL_Color dangerSubtle{};
		SDL_Color warning{};
		SDL_Color warningSubtle{};
		SDL_Color success{};
		SDL_Color successSubtle{};

		SDL_Color selection{}; /**< selected text */
		SDL_Color shadow{};
	};

	enum class ThemeMode
	{
		System, /**< follow the desktop, dark when it does not say */
		Light,
		Dark
	};

	/** The mode all windows use. Set once at startup, from the configuration. */
	void setThemeMode(ThemeMode mode);
	[[nodiscard]] ThemeMode themeMode();
	[[nodiscard]] ThemeMode themeModeFromString(const std::string& name);

	/** The colors of the current mode. */
	[[nodiscard]] const Theme& currentTheme();
	[[nodiscard]] const Theme& lightTheme();
	[[nodiscard]] const Theme& darkTheme();

	/** Sizes in device independent pixels, scaled by the display scale when drawn. */
	namespace metrics
	{
		constexpr float controlHeight = 34.0f;
		constexpr float controlRadius = 6.0f;
		constexpr float cardRadius = 10.0f;
		constexpr float padding = 24.0f;
		constexpr float gap = 12.0f;
		constexpr float iconSize = 16.0f;
	} // namespace metrics

	[[nodiscard]] constexpr SDL_Color withAlpha(SDL_Color c, Uint8 a)
	{
		return { c.r, c.g, c.b, a };
	}

	/** a over b, both opaque: the color a at the given opacity leaves on b */
	[[nodiscard]] SDL_Color mix(SDL_Color a, SDL_Color b, float amount);
} // namespace sdl::ui
