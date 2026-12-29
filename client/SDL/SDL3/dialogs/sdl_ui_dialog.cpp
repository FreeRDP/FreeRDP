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

#include <algorithm>

#include "sdl_ui_dialog.hpp"

namespace sdl::ui
{
	namespace
	{
		constexpr float tileSize = 40.0f;
		constexpr float tileGap = 16.0f;
	} // namespace

	void iconTile(Ui& ui, const SDL_FRect& rect, Icon icon, Tone tone)
	{
		const auto& t = ui.theme();
		SDL_Color fill = t.accentSubtle;
		SDL_Color ink = t.accentText;
		switch (tone)
		{
			case Tone::Warning:
				fill = t.warningSubtle;
				ink = t.warning;
				break;
			case Tone::Danger:
				fill = t.dangerSubtle;
				ink = t.danger;
				break;
			case Tone::Success:
				fill = t.successSubtle;
				ink = t.success;
				break;
			case Tone::Accent:
			default:
				break;
		}
		ui.painter().fillRoundRect(rect, rect.w / 4.0f, fill);
		const float size = rect.w / 2.0f;
		ui.painter().icon(
		    icon, { rect.x + (rect.w - size) / 2.0f, rect.y + (rect.h - size) / 2.0f, size, size },
		    ink);
	}

	float dialogHeaderHeight(Ui& ui, const std::string& heading, const std::string& message,
	                         float width)
	{
		auto& p = ui.painter();
		const float textWidth = width - tileSize - tileGap;
		float h = p.wrappedSize(heading, TextStyle::Subtitle, textWidth).y;
		if (!message.empty())
			h += 4.0f + p.wrappedSize(message, TextStyle::Body, textWidth).y;
		return std::max(h, tileSize);
	}

	float dialogHeader(Ui& ui, float x, float y, float width, Icon icon, Tone tone,
	                   const std::string& heading, const std::string& message)
	{
		auto& p = ui.painter();
		const auto& t = ui.theme();
		const float textX = x + tileSize + tileGap;
		const float textWidth = width - tileSize - tileGap;
		const float total = dialogHeaderHeight(ui, heading, message, width);

		iconTile(ui, { x, y, tileSize, tileSize }, icon, tone);

		float textHeight = p.wrappedSize(heading, TextStyle::Subtitle, textWidth).y;
		if (!message.empty())
			textHeight += 4.0f + p.wrappedSize(message, TextStyle::Body, textWidth).y;
		/* one line of heading sits in the middle of the tile */
		float ty = y + std::max((total - textHeight) / 2.0f, 0.0f);
		ty += p.textWrapped(heading, { textX, ty, textWidth, 0.0f }, TextStyle::Subtitle, t.text);
		if (!message.empty())
			p.textWrapped(message, { textX, ty + 4.0f, textWidth, 0.0f }, TextStyle::Body,
			              t.textSecondary);
		return total;
	}

	std::optional<int> dialogButtons(Ui& ui, float x, float y, float width,
	                                 const std::vector<DialogButton>& buttons)
	{
		std::optional<int> result;
		auto& p = ui.painter();

		std::vector<float> widths;
		float total = 0.0f;
		for (const auto& b : buttons)
		{
			const float w = std::max(p.textWidth(b.label, TextStyle::BodyStrong) + 32.0f, 92.0f);
			widths.push_back(w);
			total += w;
		}
		total += 10.0f * static_cast<float>(buttons.empty() ? 0 : buttons.size() - 1);

		float bx = x + width - total;
		for (size_t i = 0; i < buttons.size(); i++)
		{
			const auto& b = buttons.at(i);
			const SDL_FRect rect = { bx, y, widths.at(i), dialogButtonHeight };
			if (ui.button(makeId(static_cast<size_t>(b.id) + 1, makeId("dialog-button")), rect,
			              b.label, b.style))
				result = b.id;
			bx += widths.at(i) + 10.0f;
		}
		return result;
	}

	float maxDialogHeight()
	{
		float limit = 560.0f;
		const auto display = SDL_GetPrimaryDisplay();
		if (display == 0)
			return limit;

		SDL_Rect usable{};
		if (!SDL_GetDisplayUsableBounds(display, &usable) || (usable.h <= 0))
			return limit;
		float scale = SDL_GetDisplayContentScale(display);
		if (scale <= 0.0f)
			scale = 1.0f;
		/* The bounds are window units: pixels where the scale applies to windows, points
		 * where it does not. Dividing by the scale is right for the first and only makes the
		 * limit lower for the second. */
		return std::max(static_cast<float>(usable.h) * 0.8f / scale, 240.0f);
	}

	void modalEvent(Window& window, const SDL_Event& ev, int cancel, std::optional<int>& result,
	                std::optional<SDL_Event>& forward)
	{
		const bool mine = window.dispatch(ev);
		switch (ev.type)
		{
			case SDL_EVENT_WINDOW_CLOSE_REQUESTED:
				/* Closing any window cancels the dialog. The event of another window is
				 * queued again once the dialog is done, so the main loop still handles it. */
				if (!mine)
					forward = ev;
				result = cancel;
				break;
			case SDL_EVENT_WINDOW_DESTROYED:
				/* Only events of our own window cancel the dialog. Hiding the connection
				 * dialog for a prompt destroys its window, and that event is still queued
				 * when the prompt starts. */
				if (mine)
					result = cancel;
				break;
			case SDL_EVENT_TERMINATING:
			case SDL_EVENT_QUIT:
				result = cancel;
				break;
			default:
				break;
		}
	}
} // namespace sdl::ui
