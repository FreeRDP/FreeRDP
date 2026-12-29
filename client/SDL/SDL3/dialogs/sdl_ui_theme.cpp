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

#include <algorithm>
#include <cctype>
#include <cmath>

#include "sdl_ui_theme.hpp"

namespace sdl::ui
{
	static ThemeMode s_mode = ThemeMode::System;

	static constexpr SDL_Color rgb(Uint32 v)
	{
		return { static_cast<Uint8>((v >> 16) & 0xff), static_cast<Uint8>((v >> 8) & 0xff),
			     static_cast<Uint8>(v & 0xff), 0xff };
	}

	static Theme makeDark()
	{
		Theme t;
		t.dark = true;
		t.window = rgb(0x1c1c1e);
		t.surface = rgb(0x2a2a2d);
		t.surfaceHover = rgb(0x343438);
		t.surfacePressed = rgb(0x26262a);
		t.sunken = rgb(0x141416);
		t.border = rgb(0x38383c);
		t.borderStrong = rgb(0x4d4d52);

		t.text = rgb(0xf2f2f3);
		t.textSecondary = rgb(0xa9a9b0);
		t.textDisabled = rgb(0x6c6c73);

		t.accent = rgb(0x2f7cf0);
		t.accentHover = rgb(0x4a8ef5);
		t.accentPressed = rgb(0x2567cc);
		t.onAccent = rgb(0xffffff);
		t.accentText = rgb(0x6aa8ff);
		t.accentSubtle = rgb(0x1f3354);

		t.danger = rgb(0xe5484d);
		t.dangerHover = rgb(0xf2555a);
		t.dangerSubtle = rgb(0x4a2225);
		t.warning = rgb(0xf5b83d);
		t.warningSubtle = rgb(0x47391a);
		t.success = rgb(0x46c46a);
		t.successSubtle = rgb(0x1d3d27);

		t.selection = rgb(0x2b4f8a);
		t.shadow = { 0, 0, 0, 0x90 };
		return t;
	}

	static Theme makeLight()
	{
		Theme t;
		t.dark = false;
		t.window = rgb(0xf4f4f6);
		t.surface = rgb(0xffffff);
		t.surfaceHover = rgb(0xf0f0f3);
		t.surfacePressed = rgb(0xe6e6ea);
		t.sunken = rgb(0xffffff);
		t.border = rgb(0xdedee3);
		t.borderStrong = rgb(0xc2c2ca);

		t.text = rgb(0x1b1b1f);
		t.textSecondary = rgb(0x5d5d66);
		t.textDisabled = rgb(0xa3a3ac);

		t.accent = rgb(0x1464d2);
		t.accentHover = rgb(0x1f72e4);
		t.accentPressed = rgb(0x0f52ad);
		t.onAccent = rgb(0xffffff);
		t.accentText = rgb(0x1464d2);
		t.accentSubtle = rgb(0xdfeafc);

		t.danger = rgb(0xc9252d);
		t.dangerHover = rgb(0xdb333b);
		t.dangerSubtle = rgb(0xfce4e5);
		t.warning = rgb(0xb7791a);
		t.warningSubtle = rgb(0xfcf0d6);
		t.success = rgb(0x1f8a43);
		t.successSubtle = rgb(0xddf3e3);

		t.selection = rgb(0xb9d4fb);
		t.shadow = { 0, 0, 0, 0x38 };
		return t;
	}

	void setThemeMode(ThemeMode mode)
	{
		s_mode = mode;
	}

	ThemeMode themeMode()
	{
		return s_mode;
	}

	ThemeMode themeModeFromString(const std::string& name)
	{
		std::string lower = name;
		std::transform(lower.begin(), lower.end(), lower.begin(),
		               [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
		if (lower == "light")
			return ThemeMode::Light;
		if (lower == "dark")
			return ThemeMode::Dark;
		return ThemeMode::System;
	}

	const Theme& lightTheme()
	{
		static const Theme theme = makeLight();
		return theme;
	}

	const Theme& darkTheme()
	{
		static const Theme theme = makeDark();
		return theme;
	}

	const Theme& currentTheme()
	{
		switch (s_mode)
		{
			case ThemeMode::Light:
				return lightTheme();
			case ThemeMode::Dark:
				return darkTheme();
			case ThemeMode::System:
			default:
				return (SDL_GetSystemTheme() == SDL_SYSTEM_THEME_LIGHT) ? lightTheme()
				                                                        : darkTheme();
		}
	}

	SDL_Color mix(SDL_Color a, SDL_Color b, float amount)
	{
		const float t = std::clamp(amount, 0.0f, 1.0f);
		auto channel = [t](Uint8 x, Uint8 y)
		{
			return static_cast<Uint8>(
			    std::lround(static_cast<float>(x) * t + static_cast<float>(y) * (1.0f - t)));
		};
		return { channel(a.r, b.r), channel(a.g, b.g), channel(a.b, b.b), 0xff };
	}
} // namespace sdl::ui
