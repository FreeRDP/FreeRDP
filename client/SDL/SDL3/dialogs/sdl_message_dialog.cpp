/**
 * FreeRDP: A Remote Desktop Protocol Implementation
 * SDL Client helper dialogs: a message with a few answers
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

#include "sdl_message_dialog.hpp"

using sdl::ui::DialogButton;
using sdl::ui::dialogButtonHeight;
using sdl::ui::dialogButtons;
using sdl::ui::dialogHeader;
using sdl::ui::dialogHeaderHeight;
using sdl::ui::Icon;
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
	constexpr float dialogWidth = 540.0f;
	constexpr float headerGap = 20.0f;
	constexpr float buttonGap = 20.0f;
	constexpr float blockGap = 12.0f;
	constexpr float wellPadding = 14.0f;
	constexpr float rowGap = 6.0f;
	constexpr float nameWidthLimit = 130.0f;
	constexpr size_t nameLengthLimit = 24;
} // namespace

static std::string trimmed(const std::string& line)
{
	const auto from = line.find_first_not_of(" \t\r");
	if (from == std::string::npos)
		return {};
	const auto to = line.find_last_not_of(" \t\r");
	return line.substr(from, to - from + 1);
}

/* "Common Name: host" and the like: a short name of words, a colon, a value */
static bool splitPair(const std::string& line, std::string& name, std::string& value)
{
	const auto colon = line.find(':');
	if ((colon == std::string::npos) || (colon == 0) || (colon > nameLengthLimit))
		return false;
	if ((colon + 1 >= line.size()) || (line.at(colon + 1) != ' '))
		return false;
	for (size_t i = 0; i < colon; i++)
	{
		const auto c = static_cast<unsigned char>(line.at(i));
		if (!std::isalnum(c) && (c != ' ') && (c != '-') && (c != '.'))
			return false;
	}
	name = trimmed(line.substr(0, colon));
	value = trimmed(line.substr(colon + 1));
	return !name.empty() && !value.empty();
}

SdlMessageDialog::SdlMessageDialog(const std::string& title, const std::string& message, Icon icon,
                                   Tone tone, std::vector<DialogButton> buttons, int accept,
                                   int cancel)
    : _title(title), _icon(icon), _tone(tone), _buttons(std::move(buttons)), _accept(accept),
      _cancel(cancel)
{
	parse(message);
	_window = std::make_unique<Window>(title, dialogWidth, 320.0f);
}

SdlMessageDialog::~SdlMessageDialog() = default;

void SdlMessageDialog::parent(SDL_Window* parent)
{
	if (_window)
		_window->setParent(parent);
}

void SdlMessageDialog::parse(const std::string& message)
{
	/* Running text is broken by hand in the message, to fit a terminal. Its lines are put
	 * together again and broken at the width of the dialog. */
	bool joinText = false;
	size_t start = 0;
	while (start <= message.size())
	{
		const auto end = message.find('\n', start);
		const auto line =
		    trimmed(message.substr(start, (end == std::string::npos) ? end : end - start));

		Block block;
		if (line.empty())
			joinText = false;
		else if (splitPair(line, block.name, block.text))
		{
			block.kind = Block::Pair;
			_blocks.push_back(block);
			joinText = false;
		}
		else if ((line.back() == ':') && (line.size() <= 2 * nameLengthLimit))
		{
			block.kind = Block::Heading;
			block.text = line.substr(0, line.size() - 1);
			_blocks.push_back(block);
			joinText = false;
		}
		else if (joinText && !_blocks.empty())
			_blocks.back().text += " " + line;
		else
		{
			block.kind = Block::Text;
			block.text = line;
			_blocks.push_back(block);
			joinText = true;
		}

		if (end == std::string::npos)
			break;
		start = end + 1;
	}
}

float SdlMessageDialog::body(Ui& ui, float x, float y, float width, bool paint) const
{
	auto& p = ui.painter();
	const auto& t = ui.theme();
	const float top = y;

	for (size_t i = 0; i < _blocks.size();)
	{
		const auto& block = _blocks.at(i);
		if (block.kind != Block::Pair)
		{
			const auto style =
			    (block.kind == Block::Heading) ? TextStyle::BodyStrong : TextStyle::Body;
			const auto color = (block.kind == Block::Heading) ? t.text : t.textSecondary;
			if (paint)
				p.textWrapped(block.text, { x, y, width, 0.0f }, style, color);
			y += p.wrappedSize(block.text, style, width).y;
			y += (block.kind == Block::Heading) ? 6.0f : blockGap;
			i++;
			continue;
		}

		/* the pairs that follow each other share one well */
		size_t last = i;
		float nameWidth = 0.0f;
		while ((last < _blocks.size()) && (_blocks.at(last).kind == Block::Pair))
		{
			nameWidth = std::max(nameWidth, p.textWidth(_blocks.at(last).name, TextStyle::Caption));
			last++;
		}
		nameWidth = std::min(nameWidth, nameWidthLimit);
		const float valueX = x + wellPadding + nameWidth + 16.0f;
		const float valueWidth = width - (valueX - x) - wellPadding;

		float h = 2.0f * wellPadding - rowGap;
		for (size_t r = i; r < last; r++)
			h += p.wrappedSize(_blocks.at(r).text, TextStyle::Body, valueWidth).y + rowGap;

		if (paint)
		{
			const SDL_FRect well = { x, y, width, h };
			p.fillRoundRect(well, 8.0f, t.surface);
			p.strokeRoundRect(well, 8.0f, 1.0f, t.border);

			float ry = y + wellPadding;
			const float lift =
			    (p.lineHeight(TextStyle::Body) - p.lineHeight(TextStyle::Caption)) / 2.0f;
			for (size_t r = i; r < last; r++)
			{
				p.text(_blocks.at(r).name, x + wellPadding, ry + lift, TextStyle::Caption,
				       t.textSecondary, nameWidth);
				ry += p.textWrapped(_blocks.at(r).text, { valueX, ry, valueWidth, 0.0f },
				                    TextStyle::Body, t.text) +
				      rowGap;
			}
		}
		y += h + blockGap;
		i = last;
	}

	return std::max(y - top - blockGap, 0.0f);
}

std::optional<int> SdlMessageDialog::draw(Ui& ui)
{
	const float x = metrics::padding;
	const float width = ui.width() - 2.0f * metrics::padding;

	float y = metrics::padding;
	y += dialogHeader(ui, x, y, width, _icon, _tone, _title, {}) + headerGap;

	/* room for the scroll bar when the message is longer than the window */
	const float full = body(ui, x, y, width, false);
	const bool scrolls = full > (_viewHeight + 0.5f);
	const float bodyWidth = scrolls ? width - 14.0f : width;
	const float content = scrolls ? body(ui, x, y, bodyWidth, false) : full;

	const SDL_FRect view = { x, y, width, _viewHeight };
	const float offset = ui.beginScroll(makeId("message-body"), view, content);
	body(ui, x, y - offset, bodyWidth, true);
	ui.endScroll();
	y += _viewHeight + buttonGap;

	if (auto pressed = dialogButtons(ui, x, y, width, _buttons))
		return pressed;
	if (ui.takeKey(SDLK_ESCAPE))
		return _cancel;
	if (ui.takeKey(SDLK_RETURN) || ui.takeKey(SDLK_KP_ENTER))
		return _accept;
	return std::nullopt;
}

int SdlMessageDialog::run()
{
	if (!_window || !_window->valid())
		return _cancel;

	auto& ui = _window->ui();
	const float width = dialogWidth - 2.0f * metrics::padding;
	const float chrome = metrics::padding + dialogHeaderHeight(ui, _title, {}, width) + headerGap +
	                     buttonGap + dialogButtonHeight + metrics::padding;
	_viewHeight =
	    std::min(body(ui, 0.0f, 0.0f, width, false), std::max(maxDialogHeight() - chrome, 120.0f));
	_window->setSize(dialogWidth, chrome + _viewHeight);

	/* Return goes to the default answer unless the keyboard moved to another button */
	return runModal(*_window, _cancel, [this](Ui& frame) { return draw(frame); });
}
