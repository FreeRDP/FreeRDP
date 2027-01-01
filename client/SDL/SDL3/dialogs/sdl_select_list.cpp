/**
 * FreeRDP: A Remote Desktop Protocol Implementation
 * SDL Client helper dialogs
 *
 * Copyright 2025 Armin Novak <armin.novak@thincast.com>
 * Copyright 2025 Thincast Technologies GmbH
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

#include "sdl_select_list.hpp"
#include "sdl_ui_dialog.hpp"

using sdl::ui::ButtonStyle;
using sdl::ui::DialogButton;
using sdl::ui::dialogButtonHeight;
using sdl::ui::dialogButtons;
using sdl::ui::dialogHeader;
using sdl::ui::dialogHeaderHeight;
using sdl::ui::Icon;
using sdl::ui::Id;
using sdl::ui::makeId;
using sdl::ui::maxDialogHeight;
using sdl::ui::runModal;
using sdl::ui::TextStyle;
using sdl::ui::Tone;
using sdl::ui::Ui;
using sdl::ui::Window;
namespace metrics = sdl::ui::metrics;

namespace
{
	constexpr float dialogWidth = 520.0f;
	constexpr float entryPadding = 12.0f;
	constexpr float entryGap = 8.0f;
	constexpr float entryIcon = 20.0f;
	constexpr float headerGap = 20.0f;
	constexpr float buttonGap = 20.0f;
} // namespace

static std::string trimmed(const std::string& line)
{
	const auto from = line.find_first_not_of(" \t\r");
	if (from == std::string::npos)
		return {};
	const auto to = line.find_last_not_of(" \t\r");
	return line.substr(from, to - from + 1);
}

SdlSelectList::SdlSelectList(const std::string& title, const std::vector<std::string>& labels)
    : _title(title)
{
	for (const auto& label : labels)
	{
		Entry entry;
		size_t start = 0;
		bool first = true;
		while (start <= label.size())
		{
			const auto end = label.find('\n', start);
			auto line =
			    trimmed(label.substr(start, (end == std::string::npos) ? end : end - start));
			if (first)
				entry.name = line;
			else if (!line.empty())
				entry.details.push_back(line);
			first = false;
			if (end == std::string::npos)
				break;
			start = end + 1;
		}
		_entries.push_back(entry);
	}

	_window = std::make_unique<Window>(title, dialogWidth, 360.0f);
}

SdlSelectList::~SdlSelectList() = default;

float SdlSelectList::entryHeight(Ui& ui, const Entry& entry) const
{
	auto& p = ui.painter();
	return 2.0f * entryPadding + p.lineHeight(TextStyle::BodyStrong) +
	       static_cast<float>(entry.details.size()) * p.lineHeight(TextStyle::Caption);
}

float SdlSelectList::listHeight(Ui& ui) const
{
	float h = 0.0f;
	for (const auto& entry : _entries)
		h += entryHeight(ui, entry) + entryGap;
	return std::max(h - entryGap, 0.0f);
}

std::optional<int> SdlSelectList::draw(Ui& ui)
{
	auto& p = ui.painter();
	const auto& t = ui.theme();
	const float x = metrics::padding;
	const float width = ui.width() - 2.0f * metrics::padding;
	const auto count = static_cast<ssize_t>(_entries.size());
	const Id rows = makeId("select-row");
	std::optional<int> result;

	if (count > 0)
	{
		if (ui.takeKey(SDLK_UP))
			_current = (_current <= 0) ? count - 1 : _current - 1;
		if (ui.takeKey(SDLK_DOWN))
			_current = (_current + 1) % count;
	}

	float y = metrics::padding;
	y += dialogHeader(ui, x, y, width, Icon::Card, Tone::Accent, _title, {}) + headerGap;

	const SDL_FRect view = { x, y, width, _viewHeight };
	const float offset = ui.beginScroll(makeId("select-list"), view, listHeight(ui));
	float ry = y - offset;
	for (ssize_t i = 0; i < count; i++)
	{
		const auto& entry = _entries.at(static_cast<size_t>(i));
		const float h = entryHeight(ui, entry);
		/* room for the scroll bar next to the rows */
		const SDL_FRect row = { x, ry, width - 14.0f, h };
		const auto state = ui.interact(makeId(static_cast<size_t>(i), rows), row, false);
		if (state.pressed)
			_current = i;
		if (state.pressed && state.doubleClicked)
			result = static_cast<int>(i);

		const bool selected = (i == _current);
		if (selected)
		{
			p.fillRoundRect(row, 8.0f, t.accentSubtle);
			p.strokeRoundRect(row, 8.0f, 1.5f, t.accent);
		}
		else
		{
			p.fillRoundRect(row, 8.0f, state.hovered ? t.surfaceHover : t.surface);
			p.strokeRoundRect(row, 8.0f, 1.0f, t.border);
		}

		const float nameHeight = p.lineHeight(TextStyle::BodyStrong);
		p.icon(Icon::Card, { row.x + entryPadding, row.y + entryPadding, entryIcon, nameHeight },
		       selected ? t.accentText : t.textSecondary);
		const float tx = row.x + entryPadding + entryIcon + 12.0f;
		const float tw = row.w - (tx - row.x) - entryPadding;
		float ty = row.y + entryPadding;
		p.text(entry.name, tx, ty, TextStyle::BodyStrong, t.text, tw);
		ty += nameHeight;
		for (const auto& line : entry.details)
		{
			p.text(line, tx, ty, TextStyle::Caption, t.textSecondary, tw);
			ty += p.lineHeight(TextStyle::Caption);
		}
		ry += h + entryGap;
	}
	ui.endScroll();
	y += _viewHeight + buttonGap;

	const std::vector<DialogButton> buttons = {
		{ INPUT_BUTTON_CANCEL, "Cancel", ButtonStyle::Secondary },
		{ INPUT_BUTTON_ACCEPT, "Select", ButtonStyle::Primary }
	};
	if (auto pressed = dialogButtons(ui, x, y, width, buttons))
	{
		if (*pressed == INPUT_BUTTON_CANCEL)
			return INPUT_BUTTON_CANCEL;
		return static_cast<int>(_current);
	}
	if (result)
		return result;

	if (ui.takeKey(SDLK_ESCAPE))
		return INPUT_BUTTON_CANCEL;
	if (ui.takeKey(SDLK_RETURN) || ui.takeKey(SDLK_KP_ENTER))
		return static_cast<int>(_current);
	return std::nullopt;
}

int SdlSelectList::run()
{
	if (!_window || !_window->valid())
		return -2;

	auto& ui = _window->ui();
	const float width = dialogWidth - 2.0f * metrics::padding;
	const float chrome = metrics::padding + dialogHeaderHeight(ui, _title, {}, width) + headerGap +
	                     buttonGap + dialogButtonHeight + metrics::padding;
	_viewHeight = std::min(listHeight(ui), std::max(maxDialogHeight() - chrome, 120.0f));
	_window->setSize(dialogWidth, chrome + _viewHeight);

	return runModal(*_window, INPUT_BUTTON_CANCEL, [this](Ui& frame) { return draw(frame); });
}
