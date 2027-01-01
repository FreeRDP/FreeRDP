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
#include <cassert>

#include "sdl_input_widget_pair_list.hpp"
#include "sdl_ui_dialog.hpp"

using sdl::ui::ButtonStyle;
using sdl::ui::DialogButton;
using sdl::ui::dialogButtonHeight;
using sdl::ui::dialogButtons;
using sdl::ui::dialogHeader;
using sdl::ui::dialogHeaderHeight;
using sdl::ui::FieldOptions;
using sdl::ui::Icon;
using sdl::ui::Id;
using sdl::ui::makeId;
using sdl::ui::runModal;
using sdl::ui::TextStyle;
using sdl::ui::Tone;
using sdl::ui::Ui;
using sdl::ui::Window;
namespace metrics = sdl::ui::metrics;

namespace
{
	constexpr float dialogWidth = 440.0f;
	constexpr float fieldHeight = 36.0f;
	constexpr float fieldGap = 14.0f;
	constexpr float labelGap = 6.0f;
	constexpr float headerGap = 22.0f;
	constexpr float buttonGap = 12.0f;
} // namespace

/* "Username:   " is how a terminal asks, a label above a field is just "Username" */
static std::string plainLabel(const std::string& label)
{
	auto end = label.find_last_not_of(" \t:");
	if (end == std::string::npos)
		return {};
	return label.substr(0, end + 1);
}

SdlInputWidgetPairList::SdlInputWidgetPairList(const std::string& title,
                                               const std::vector<std::string>& labels,
                                               const std::vector<std::string>& initial,
                                               const std::vector<Uint32>& flags, ssize_t selected)
    : _values(initial), _flags(flags), _selected(selected), _heading(title)
{
	assert(labels.size() == initial.size());
	assert(labels.size() == flags.size());

	_labels.reserve(labels.size());
	for (const auto& label : labels)
		_labels.push_back(plainLabel(label));
	_values.resize(_labels.size());
	_flags.resize(_labels.size());

	_window = std::make_unique<Window>(title, dialogWidth, 320.0f);
}

SdlInputWidgetPairList::~SdlInputWidgetPairList() = default;

void SdlInputWidgetPairList::describe(Icon icon, const std::string& heading,
                                      const std::string& message, const std::string& accept)
{
	_icon = icon;
	_heading = heading;
	_message = message;
	_accept = accept;
}

bool SdlInputWidgetPairList::readonly(size_t index) const
{
	return (_flags.at(index) & SDL_INPUT_READONLY) != 0;
}

ssize_t SdlInputWidgetPairList::first() const
{
	const auto count = _labels.size();
	if (count == 0)
		return -1;

	/* the first line that can be edited after the selected one, starting over at the top */
	const size_t start = (_selected < 0) ? 0 : (static_cast<size_t>(_selected) + 1) % count;
	for (size_t x = 0; x < count; x++)
	{
		const size_t index = (start + x) % count;
		if (!readonly(index))
			return static_cast<ssize_t>(index);
	}
	return -1;
}

float SdlInputWidgetPairList::measure(Ui& ui) const
{
	const float width = dialogWidth - 2.0f * metrics::padding;
	const float label = ui.painter().lineHeight(TextStyle::Caption) + labelGap;
	float h = metrics::padding + dialogHeaderHeight(ui, _heading, _message, width) + headerGap;
	h += static_cast<float>(_labels.size()) * (label + fieldHeight + fieldGap);
	h += buttonGap + dialogButtonHeight + metrics::padding;
	return h;
}

std::optional<int> SdlInputWidgetPairList::draw(Ui& ui)
{
	auto& p = ui.painter();
	const auto& t = ui.theme();
	const float x = metrics::padding;
	const float width = ui.width() - 2.0f * metrics::padding;
	const Id fields = makeId("input-field");

	float y = metrics::padding;
	y += dialogHeader(ui, x, y, width, _icon, Tone::Accent, _heading, _message) + headerGap;

	for (size_t i = 0; i < _labels.size(); i++)
	{
		p.text(_labels.at(i), x, y, TextStyle::Caption, t.textSecondary, width);
		y += p.lineHeight(TextStyle::Caption) + labelGap;

		FieldOptions options;
		options.password = (_flags.at(i) & SDL_INPUT_MASK) != 0;
		options.readonly = readonly(i);
		ui.textField(makeId(i, fields), { x, y, width, fieldHeight }, _values.at(i), options);
		y += fieldHeight + fieldGap;
	}

	y += buttonGap;
	const std::vector<DialogButton> buttons = {
		{ INPUT_BUTTON_CANCEL, "Cancel", ButtonStyle::Secondary },
		{ INPUT_BUTTON_ACCEPT, _accept, ButtonStyle::Primary }
	};
	if (auto pressed = dialogButtons(ui, x, y, width, buttons))
		return pressed;

	if (ui.takeKey(SDLK_ESCAPE))
		return INPUT_BUTTON_CANCEL;
	if (ui.takeKey(SDLK_RETURN) || ui.takeKey(SDLK_KP_ENTER))
		return INPUT_BUTTON_ACCEPT;
	return std::nullopt;
}

int SdlInputWidgetPairList::run(std::vector<std::string>& result)
{
	if (!_window || !_window->valid())
		return -2;

	auto& ui = _window->ui();
	_window->setSize(dialogWidth, measure(ui));

	const auto start = first();
	if (start >= 0)
		ui.setFocus(makeId(static_cast<size_t>(start), makeId("input-field")), true);

	const int res =
	    runModal(*_window, INPUT_BUTTON_CANCEL, [this](Ui& frame) { return draw(frame); });
	for (const auto& value : _values)
		result.push_back(value);
	return res;
}

void SdlInputWidgetPairList::parent(SDL_Window* parent)
{
	if (_window)
		_window->setParent(parent);
}
