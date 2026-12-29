/**
 * FreeRDP: A Remote Desktop Protocol Implementation
 * SDL Client UI toolkit: what the dialogs have in common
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

#include <optional>
#include <string>
#include <vector>

#include <SDL3/SDL.h>

#include "sdl_ui.hpp"

namespace sdl::ui
{
	/** What a dialog is about, it picks the colors of its icon */
	enum class Tone
	{
		Accent,
		Warning,
		Danger,
		Success
	};

	struct DialogButton
	{
		int id = 0;
		std::string label;
		ButtonStyle style = ButtonStyle::Secondary;
	};

	constexpr float dialogButtonHeight = 34.0f;

	/** An icon on a tinted tile */
	void iconTile(Ui& ui, const SDL_FRect& rect, Icon icon, Tone tone);

	/** The head of a dialog: an icon, a heading and a few words under it.
	 * @return the height it takes, at this width */
	[[nodiscard]] float dialogHeaderHeight(Ui& ui, const std::string& heading,
	                                       const std::string& message, float width);
	float dialogHeader(Ui& ui, float x, float y, float width, Icon icon, Tone tone,
	                   const std::string& heading, const std::string& message);

	/** A row of buttons, set to the right of the width.
	 * @return the id of the button pressed */
	[[nodiscard]] std::optional<int> dialogButtons(Ui& ui, float x, float y, float width,
	                                               const std::vector<DialogButton>& buttons);

	/** The most a dialog may be high on the display it opens on */
	[[nodiscard]] float maxDialogHeight();

	/** What a dialog does with an event while it is the only thing that takes input.
	 * @param result set when the event ends the dialog
	 * @param forward set to an event that the main loop has to see once the dialog is gone */
	void modalEvent(Window& window, const SDL_Event& ev, int cancel, std::optional<int>& result,
	                std::optional<SDL_Event>& forward);

	/** Show the window and draw it until draw returns a result or the dialog is canceled.
	 * @param cancel the result when the window is closed or the application ends */
	template <typename F> [[nodiscard]] int runModal(Window& window, int cancel, const F& draw)
	{
		std::optional<int> result;
		std::optional<SDL_Event> forward;
		if (!window.valid())
			return cancel;

		window.show();
		bool dirty = true;
		while (!result)
		{
			if (dirty)
			{
				window.frame(
				    [&](Ui& ui)
				    {
					    const std::optional<int> r = draw(ui);
					    if (r)
						    result = r;
				    });
			}
			if (result)
				break;

			/* nothing to draw until there is input, unless something on it moves */
			const bool timed = window.ui().timeout() >= 0;
			SDL_Event ev = {};
			if (!window.wait(ev))
			{
				dirty = timed;
				continue;
			}
			do
			{
				modalEvent(window, ev, cancel, result, forward);
			} while (!result && SDL_PollEvent(&ev));
			dirty = true;
		}

		/* Drop the input that was meant for the dialog, so it does not reach the session.
		 * Other events, such as window and clipboard events, are still handled. */
		flushInput();
		if (forward)
			std::ignore = SDL_PushEvent(&*forward);
		return *result;
	}
} // namespace sdl::ui
