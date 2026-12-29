/**
 * FreeRDP: A Remote Desktop Protocol Implementation
 * SDL Client UI toolkit: windows and controls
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
#include <array>
#include <cfloat>
#include <cmath>
#include <cstring>
#include <string_view>

#include "sdl_ui.hpp"

namespace sdl::ui
{
	namespace
	{
		constexpr Uint64 blinkMs = 530;
		constexpr Uint64 tooltipDelayMs = 550;
		constexpr float popupItemHeight = 32.0f;
		constexpr float popupPadding = 4.0f;
		constexpr float fieldPadding = 10.0f;
		constexpr std::string_view bullet = "\xe2\x80\xa2";
	} // namespace

	static bool contains(const SDL_FRect& r, SDL_FPoint p)
	{
		return (p.x >= r.x) && (p.x < r.x + r.w) && (p.y >= r.y) && (p.y < r.y + r.h);
	}

	static SDL_FRect grow(const SDL_FRect& r, float by)
	{
		return { r.x - by, r.y - by, r.w + 2.0f * by, r.h + 2.0f * by };
	}

	static bool isContinuation(char c)
	{
		return (static_cast<unsigned char>(c) & 0xC0) == 0x80;
	}

	static size_t prevChar(const std::string& s, size_t i)
	{
		if (i == 0)
			return 0;
		i--;
		while ((i > 0) && isContinuation(s.at(i)))
			i--;
		return i;
	}

	static size_t nextChar(const std::string& s, size_t i)
	{
		if (i >= s.size())
			return s.size();
		i++;
		while ((i < s.size()) && isContinuation(s.at(i)))
			i++;
		return i;
	}

	static size_t countChars(const std::string& s, size_t bytes)
	{
		size_t count = 0;
		for (size_t i = 0; (i < bytes) && (i < s.size()); i++)
		{
			if (!isContinuation(s.at(i)))
				count++;
		}
		return count;
	}

	static size_t bytesOfChars(const std::string& s, size_t chars)
	{
		size_t i = 0;
		for (size_t c = 0; (c < chars) && (i < s.size()); c++)
			i = nextChar(s, i);
		return i;
	}

	static size_t prevWord(const std::string& s, size_t i)
	{
		while ((i > 0) && (s.at(i - 1) == ' '))
			i--;
		while ((i > 0) && (s.at(i - 1) != ' '))
			i--;
		return i;
	}

	static size_t nextWord(const std::string& s, size_t i)
	{
		while ((i < s.size()) && (s.at(i) != ' '))
			i++;
		while ((i < s.size()) && (s.at(i) == ' '))
			i++;
		return i;
	}

	static std::string masked(const std::string& s)
	{
		std::string out;
		const auto count = countChars(s, s.size());
		out.reserve(count * bullet.size());
		for (size_t i = 0; i < count; i++)
			out += bullet;
		return out;
	}

	/* one line only: a pasted line break would be invisible in a field */
	static std::string singleLine(const char* text)
	{
		std::string out;
		if (!text)
			return out;
		for (const char* c = text; *c != '\0'; c++)
		{
			if ((*c == '\r') || (*c == '\n'))
				break;
			if (*c == '\t')
				out += ' ';
			else
				out += *c;
		}
		return out;
	}

	static SDL_Cursor* systemCursor(SDL_SystemCursor which)
	{
		static std::array<SDL_Cursor*, SDL_SYSTEM_CURSOR_COUNT> cursors{};
		const auto index = static_cast<size_t>(which);
		if (index >= cursors.size())
			return nullptr;
		if (!cursors.at(index))
			cursors.at(index) = SDL_CreateSystemCursor(which);
		return cursors.at(index);
	}

	Id makeId(std::string_view name, Id parent)
	{
		/* FNV-1a */
		Id hash = 14695981039346656037ULL ^ (parent * 1099511628211ULL);
		for (const char c : name)
		{
			hash ^= static_cast<unsigned char>(c);
			hash *= 1099511628211ULL;
		}
		return (hash == 0) ? 1 : hash;
	}

	Id makeId(size_t index, Id parent)
	{
		Id hash = (parent ^ 0x9E3779B97F4A7C15ULL) * 1099511628211ULL;
		hash ^= static_cast<Id>(index) + 0x9E3779B97F4A7C15ULL + (hash << 6) + (hash >> 2);
		return (hash == 0) ? 1 : hash;
	}

	void flushInput()
	{
		SDL_PumpEvents();
		SDL_FlushEvents(SDL_EVENT_KEY_DOWN, SDL_EVENT_MOUSE_REMOVED);
		SDL_FlushEvents(SDL_EVENT_FINGER_DOWN, SDL_EVENT_FINGER_CANCELED);
		SDL_FlushEvents(SDL_EVENT_PEN_PROXIMITY_IN, SDL_EVENT_PEN_AXIS);
	}

	Ui::Ui(SDL_Window* window, SDL_Renderer* renderer)
	    : _window(window), _painter(renderer), _theme(&currentTheme())
	{
		updateScale();
	}

	Ui::~Ui()
	{
		if (_window && SDL_TextInputActive(_window))
			SDL_StopTextInput(_window);
		if (_cursorSet != SDL_SYSTEM_CURSOR_DEFAULT)
			SDL_SetCursor(systemCursor(SDL_SYSTEM_CURSOR_DEFAULT));
	}

	void Ui::updateScale()
	{
		float scale = SDL_GetWindowDisplayScale(_window);
		if (scale <= 0.0f)
			scale = 1.0f;
		_painter.setScale(scale);

		int w = 0;
		int h = 0;
		if (SDL_GetCurrentRenderOutputSize(_painter.renderer(), &w, &h))
		{
			_width = static_cast<float>(w) / scale;
			_height = static_cast<float>(h) / scale;
		}
	}

	SDL_FPoint Ui::toDp(float x, float y) const
	{
		float density = SDL_GetWindowPixelDensity(_window);
		if (density <= 0.0f)
			density = 1.0f;
		const float f = density / _painter.scale();
		return { x * f, y * f };
	}

	void Ui::event(const SDL_Event& ev)
	{
		switch (ev.type)
		{
			case SDL_EVENT_MOUSE_MOTION:
				_mouse = toDp(ev.motion.x, ev.motion.y);
				_mouseInside = true;
				break;
			case SDL_EVENT_MOUSE_BUTTON_DOWN:
				_mouse = toDp(ev.button.x, ev.button.y);
				_mouseInside = true;
				if (ev.button.button == SDL_BUTTON_LEFT)
				{
					_pressed = true;
					_down = true;
					_clicks = ev.button.clicks;
				}
				break;
			case SDL_EVENT_MOUSE_BUTTON_UP:
				_mouse = toDp(ev.button.x, ev.button.y);
				if (ev.button.button == SDL_BUTTON_LEFT)
				{
					_released = true;
					_down = false;
				}
				break;
			case SDL_EVENT_MOUSE_WHEEL:
				_wheel += (ev.wheel.direction == SDL_MOUSEWHEEL_FLIPPED) ? -ev.wheel.y : ev.wheel.y;
				break;
			case SDL_EVENT_KEY_DOWN:
				/* A held Return or Escape answers one dialog, not the next one as well */
				if (ev.key.repeat &&
				    ((ev.key.key == SDLK_RETURN) || (ev.key.key == SDLK_KP_ENTER) ||
				     (ev.key.key == SDLK_ESCAPE) || (ev.key.key == SDLK_SPACE)))
					break;
				_keys.push_back({ ev.key.key, ev.key.mod, ev.key.repeat });
				break;
			case SDL_EVENT_TEXT_INPUT:
				if (ev.text.text)
					_text += ev.text.text;
				break;
			case SDL_EVENT_WINDOW_MOUSE_LEAVE:
				_mouseInside = false;
				break;
			case SDL_EVENT_WINDOW_FOCUS_LOST:
				if (_down)
					_released = true;
				_down = false;
				break;
			default:
				break;
		}
		_input = true;
	}

	void Ui::begin()
	{
		_now = SDL_GetTicks();
		_theme = &currentTheme();
		updateScale();

		_again = _input;
		_input = false;
		_animate = false;
		_wake = -1;
		_pressTaken = false;
		_clickTaken = false;
		_blocked = false;
		_inert = false;
		_textFocus = false;
		_tipSeen = 0;
		_cursor = SDL_SYSTEM_CURSOR_DEFAULT;
		_orderBefore.swap(_order);
		_order.clear();
		_hitClips.clear();
		_scrollAreas.clear();

		if (_popup.open && !_popup.fresh)
			popupInput();
		_popup.fresh = false;
		_blocked = _popup.open;

		/* Tab walks the controls in the order the last frame drew them */
		for (auto it = _keys.begin(); it != _keys.end();)
		{
			if ((it->key != SDLK_TAB) || _popup.open)
			{
				++it;
				continue;
			}
			if (!_orderBefore.empty())
			{
				const auto count = _orderBefore.size();
				const auto pos = std::find(_orderBefore.begin(), _orderBefore.end(), _focus);
				const bool back = (it->mod & SDL_KMOD_SHIFT) != 0;
				size_t next = back ? count - 1 : 0;
				if (pos != _orderBefore.end())
				{
					const auto index = static_cast<size_t>(pos - _orderBefore.begin());
					next = back ? (index + count - 1) % count : (index + 1) % count;
				}
				setFocus(_orderBefore.at(next), true);
			}
			it = _keys.erase(it);
		}

		_painter.clear(_theme->window);
	}

	void Ui::end()
	{
		popupDraw();
		tooltipDraw();
		SDL_RenderPresent(_painter.renderer());

		/* a click on nothing takes the focus away */
		if (_pressed && !_pressTaken)
			_focus = 0;
		if (_released || !_down)
			_active = 0;
		if (_focus && (std::find(_order.begin(), _order.end(), _focus) == _order.end()))
		{
			/* Focus given to a control that is drawn from the next frame on, the first field
			 * of a page that was just opened, is kept for that frame. */
			if ((_focusGained == _focus) && !_focusCarried)
				_focusCarried = true;
			else
			{
				_focus = 0;
				_focusGained = 0;
				_focusCarried = false;
			}
		}
		else
		{
			_focusGained = 0;
			_focusCarried = false;
		}

		if (_textFocus != SDL_TextInputActive(_window))
		{
			if (_textFocus)
				SDL_StartTextInput(_window);
			else
				SDL_StopTextInput(_window);
		}

		if (_cursor != _cursorSet)
		{
			auto cursor = systemCursor(_cursor);
			if (cursor)
				SDL_SetCursor(cursor);
			_cursorSet = _cursor;
		}

		_mouseBefore = _mouse;
		_pressed = false;
		_released = false;
		_clicks = 0;
		_wheel = 0.0f;
		_keys.clear();
		_text.clear();
	}

	int Ui::timeout() const
	{
		if (_again || _input)
			return 0;
		if (_animate)
			return 16;
		return _wake;
	}

	void Ui::animate()
	{
		_animate = true;
	}

	void Ui::wake(int ms)
	{
		_wake = (_wake < 0) ? ms : std::min(_wake, ms);
	}

	void Ui::setInert(bool inert)
	{
		_inert = inert;
	}

	Painter& Ui::painter()
	{
		return _painter;
	}

	const Theme& Ui::theme() const
	{
		return *_theme;
	}

	float Ui::width() const
	{
		return _width;
	}

	float Ui::height() const
	{
		return _height;
	}

	SDL_FPoint Ui::mouse() const
	{
		return _mouse;
	}

	Uint64 Ui::now() const
	{
		return _now;
	}

	Id Ui::focus() const
	{
		return _focus;
	}

	void Ui::setFocus(Id id, bool fromKeyboard)
	{
		if (_focus != id)
			_focusGained = id;
		_focus = id;
		_focusVisible = fromKeyboard;
	}

	bool Ui::takeKey(SDL_Keycode key)
	{
		for (auto it = _keys.begin(); it != _keys.end(); ++it)
		{
			if (it->key == key)
			{
				_keys.erase(it);
				return true;
			}
		}
		return false;
	}

	bool Ui::popupOpen() const
	{
		return _popup.open;
	}

	void Ui::setCursor(SDL_SystemCursor cursor)
	{
		_cursor = cursor;
	}

	bool Ui::reachable(const SDL_FRect& rect) const
	{
		if (_blocked || _inert || !_mouseInside)
			return false;
		if (!contains(rect, _mouse))
			return false;
		return std::all_of(_hitClips.begin(), _hitClips.end(),
		                   [this](const SDL_FRect& clip) { return contains(clip, _mouse); });
	}

	Interaction Ui::interact(Id id, const SDL_FRect& rect, bool focusable, bool enabled)
	{
		Interaction r;
		if (_inert)
			return r;
		if (!enabled)
		{
			if (_focus == id)
				_focus = 0;
			return r;
		}
		if (focusable)
			_order.push_back(id);

		const bool inside = reachable(rect);
		r.hovered = inside && ((_active == 0) || (_active == id));
		if (inside && _pressed && !_pressTaken)
		{
			_pressTaken = true;
			_active = id;
			r.pressed = true;
			r.doubleClicked = _clicks >= 2;
			if (focusable)
				setFocus(id, false);
		}
		r.held = (_active == id);
		if (_released && (_active == id) && inside && !_clickTaken)
		{
			r.clicked = true;
			_clickTaken = true;
		}
		r.focused = (_focus == id);
		return r;
	}

	void Ui::focusRing(const SDL_FRect& rect, float radius)
	{
		_painter.strokeRoundRect(grow(rect, 3.0f), radius + 3.0f, 2.0f, _theme->accentText);
	}

	bool Ui::button(Id id, const SDL_FRect& rect, const std::string& label, ButtonStyle style,
	                Icon icon, bool enabled)
	{
		const auto i = interact(id, rect, true, enabled);
		bool clicked = i.clicked;
		if (i.focused && (takeKey(SDLK_SPACE) || takeKey(SDLK_RETURN) || takeKey(SDLK_KP_ENTER)))
			clicked = true;

		const auto& t = *_theme;
		SDL_Color fill = t.surface;
		SDL_Color ink = t.text;
		bool outline = false;
		switch (style)
		{
			case ButtonStyle::Primary:
				fill = i.held ? t.accentPressed : (i.hovered ? t.accentHover : t.accent);
				ink = t.onAccent;
				break;
			case ButtonStyle::Danger:
				fill =
				    i.held ? mix(t.danger, t.window, 0.8f) : (i.hovered ? t.dangerHover : t.danger);
				ink = t.onAccent;
				break;
			case ButtonStyle::Subtle:
				fill = i.held ? t.surfacePressed
				              : (i.hovered ? t.surfaceHover : withAlpha(t.surface, 0));
				break;
			case ButtonStyle::Secondary:
			default:
				fill = i.held ? t.surfacePressed : (i.hovered ? t.surfaceHover : t.surface);
				outline = true;
				break;
		}
		if (!enabled)
		{
			fill = (style == ButtonStyle::Subtle) ? withAlpha(t.surface, 0)
			                                      : mix(t.surface, t.window, 0.6f);
			ink = t.textDisabled;
		}

		const float radius = metrics::controlRadius;
		if (i.focused && _focusVisible)
			focusRing(rect, radius);
		if (fill.a != 0)
			_painter.fillRoundRect(rect, radius, fill);
		if (outline)
			_painter.strokeRoundRect(rect, radius, 1.0f, enabled ? t.borderStrong : t.border);

		const float labelWidth = _painter.textWidth(label, TextStyle::BodyStrong);
		const float iconWidth = (icon != Icon::None) ? metrics::iconSize : 0.0f;
		const float space = ((icon != Icon::None) && !label.empty()) ? 8.0f : 0.0f;
		const float content = std::min(labelWidth + iconWidth + space, rect.w - 16.0f);
		float x = rect.x + (rect.w - content) / 2.0f;
		if (icon != Icon::None)
		{
			_painter.icon(icon, { x, rect.y, iconWidth, rect.h }, ink);
			x += iconWidth + space;
		}
		if (!label.empty())
		{
			const SDL_FRect where = { x, rect.y, content - iconWidth - space, rect.h };
			_painter.textInRect(label, where, TextStyle::BodyStrong, ink);
		}
		return clicked;
	}

	bool Ui::iconButton(Id id, const SDL_FRect& rect, Icon icon, const std::string& tip,
	                    bool enabled, bool focusable)
	{
		const auto i = interact(id, rect, focusable, enabled);
		bool clicked = i.clicked;
		if (i.focused && (takeKey(SDLK_SPACE) || takeKey(SDLK_RETURN) || takeKey(SDLK_KP_ENTER)))
			clicked = true;

		const auto& t = *_theme;
		if (i.focused && _focusVisible)
			focusRing(rect, metrics::controlRadius);
		if (i.held)
			_painter.fillRoundRect(rect, metrics::controlRadius, t.surfacePressed);
		else if (i.hovered)
			_painter.fillRoundRect(rect, metrics::controlRadius, t.surfaceHover);

		const SDL_Color ink =
		    !enabled ? t.textDisabled : ((i.hovered || i.focused) ? t.text : t.textSecondary);
		const float size = metrics::iconSize;
		_painter.icon(
		    icon, { rect.x + (rect.w - size) / 2.0f, rect.y + (rect.h - size) / 2.0f, size, size },
		    ink);
		if (!tip.empty())
			tooltip(id, rect, tip);
		return clicked;
	}

	bool Ui::checkbox(Id id, const SDL_FRect& rect, const std::string& label, bool& value)
	{
		const float box = 18.0f;
		const float labelWidth = _painter.textWidth(label, TextStyle::Body);
		const SDL_FRect hit = { rect.x, rect.y, std::min(rect.w, box + 10.0f + labelWidth),
			                    rect.h };
		const auto i = interact(id, hit);
		bool changed = i.clicked;
		if (i.focused && takeKey(SDLK_SPACE))
			changed = true;
		if (changed)
			value = !value;

		const auto& t = *_theme;
		const SDL_FRect mark = { rect.x, rect.y + (rect.h - box) / 2.0f, box, box };
		if (i.focused && _focusVisible)
			focusRing(mark, 4.0f);
		if (value)
		{
			_painter.fillRoundRect(mark, 4.0f, i.hovered ? t.accentHover : t.accent);
			_painter.icon(Icon::Check, grow(mark, -2.0f), t.onAccent);
		}
		else
		{
			_painter.fillRoundRect(mark, 4.0f, i.hovered ? t.surfaceHover : t.sunken);
			_painter.strokeRoundRect(mark, 4.0f, 1.0f, t.borderStrong);
		}
		const SDL_FRect text = { rect.x + box + 10.0f, rect.y, rect.w - box - 10.0f, rect.h };
		_painter.textInRect(label, text, TextStyle::Body, t.text);
		return changed;
	}

	bool Ui::editKeys(std::string& value, Edit& edit, bool hidden)
	{
		bool changed = false;
		auto selectionStart = [&edit]() { return std::min(edit.caret, edit.anchor); };
		auto selectionEnd = [&edit]() { return std::max(edit.caret, edit.anchor); };
		auto eraseSelection = [&]()
		{
			if (edit.caret == edit.anchor)
				return false;
			const auto from = selectionStart();
			value.erase(from, selectionEnd() - from);
			edit.caret = edit.anchor = from;
			return true;
		};
		auto insert = [&](const std::string& what)
		{
			eraseSelection();
			value.insert(edit.caret, what);
			edit.caret += what.size();
			edit.anchor = edit.caret;
			changed = true;
		};

		if (!_text.empty())
		{
			insert(singleLine(_text.c_str()));
			_text.clear();
		}

		for (auto it = _keys.begin(); it != _keys.end();)
		{
			const bool shift = (it->mod & SDL_KMOD_SHIFT) != 0;
			const bool ctrl = (it->mod & (SDL_KMOD_CTRL | SDL_KMOD_GUI)) != 0;
			bool used = true;
			switch (it->key)
			{
				case SDLK_LEFT:
					if (!shift && (edit.caret != edit.anchor))
						edit.caret = selectionStart();
					else
						edit.caret =
						    ctrl ? prevWord(value, edit.caret) : prevChar(value, edit.caret);
					if (!shift)
						edit.anchor = edit.caret;
					break;
				case SDLK_RIGHT:
					if (!shift && (edit.caret != edit.anchor))
						edit.caret = selectionEnd();
					else
						edit.caret =
						    ctrl ? nextWord(value, edit.caret) : nextChar(value, edit.caret);
					if (!shift)
						edit.anchor = edit.caret;
					break;
				case SDLK_HOME:
					edit.caret = 0;
					if (!shift)
						edit.anchor = edit.caret;
					break;
				case SDLK_END:
					edit.caret = value.size();
					if (!shift)
						edit.anchor = edit.caret;
					break;
				case SDLK_BACKSPACE:
					if (!eraseSelection() && (edit.caret > 0))
					{
						const auto from =
						    ctrl ? prevWord(value, edit.caret) : prevChar(value, edit.caret);
						value.erase(from, edit.caret - from);
						edit.caret = edit.anchor = from;
					}
					changed = true;
					break;
				case SDLK_DELETE:
					if (!eraseSelection() && (edit.caret < value.size()))
					{
						const auto to =
						    ctrl ? nextWord(value, edit.caret) : nextChar(value, edit.caret);
						value.erase(edit.caret, to - edit.caret);
					}
					changed = true;
					break;
				case SDLK_A:
					used = ctrl;
					if (ctrl)
					{
						edit.anchor = 0;
						edit.caret = value.size();
					}
					break;
				case SDLK_C:
				case SDLK_X:
					used = ctrl;
					/* a hidden password stays hidden */
					if (ctrl && !hidden && (edit.caret != edit.anchor))
					{
						const auto from = selectionStart();
						const auto part = value.substr(from, selectionEnd() - from);
						SDL_SetClipboardText(part.c_str());
						if (it->key == SDLK_X)
						{
							eraseSelection();
							changed = true;
						}
					}
					break;
				case SDLK_V:
					used = ctrl;
					if (ctrl)
					{
						auto clip = SDL_GetClipboardText();
						const auto line = singleLine(clip);
						SDL_free(clip);
						if (!line.empty())
							insert(line);
					}
					break;
				default:
					used = false;
					break;
			}
			if (used)
			{
				edit.blink = _now;
				it = _keys.erase(it);
			}
			else
				++it;
		}
		return changed;
	}

	bool Ui::textField(Id id, const SDL_FRect& rect, std::string& value,
	                   const FieldOptions& options)
	{
		const auto& t = *_theme;
		auto& edit = _edits[id];
		edit.caret = std::min(edit.caret, value.size());
		edit.anchor = std::min(edit.anchor, value.size());

		const float left = fieldPadding + ((options.leading != Icon::None) ? 24.0f : 0.0f);
		const float right = options.password ? 34.0f : fieldPadding;
		const SDL_FRect inner = { rect.x + left, rect.y, rect.w - left - right, rect.h };

		/* the eye is asked first, so a press on it does not move the caret */
		if (options.password)
		{
			const SDL_FRect eye = { rect.x + rect.w - 31.0f, rect.y + 3.0f, 28.0f, rect.h - 6.0f };
			if (interact(makeId("reveal", id), eye, false).clicked)
				edit.reveal = !edit.reveal;
		}

		const auto i = interact(id, rect, !options.readonly);
		const bool hidden = options.password && !edit.reveal;
		bool changed = false;

		if (i.focused && !options.readonly && !_inert)
		{
			_textFocus = true;
			if (_focusGained == id)
			{
				edit.blink = _now;
				if (_focusVisible)
				{
					edit.anchor = 0;
					edit.caret = value.size();
				}
			}
			changed = editKeys(value, edit, hidden);
		}

		const std::string shown = hidden ? masked(value) : value;
		auto shownIndex = [&](size_t bytes)
		{ return hidden ? countChars(value, bytes) * bullet.size() : bytes; };
		auto valueIndex = [&](size_t bytes)
		{ return hidden ? bytesOfChars(value, bytes / bullet.size()) : bytes; };
		auto offsetOf = [&](size_t bytes)
		{ return _painter.textWidth(shown.substr(0, shownIndex(bytes)), TextStyle::Body); };

		if (i.held && !options.readonly)
		{
			/* the character boundary nearest to the pointer */
			const float x = _mouse.x - inner.x + edit.scroll;
			auto at = valueIndex(_painter.fit(shown, TextStyle::Body, std::max(x, 0.0f)));
			const auto after = nextChar(value, at);
			if ((after != at) && ((offsetOf(after) - x) < (x - offsetOf(at))))
				at = after;

			edit.caret = at;
			if (i.pressed)
			{
				const bool shift = (SDL_GetModState() & SDL_KMOD_SHIFT) != 0;
				if (!shift)
					edit.anchor = at;
				if (i.doubleClicked)
				{
					edit.anchor = 0;
					edit.caret = value.size();
				}
			}
			edit.blink = _now;
		}
		if (i.hovered && !options.readonly && contains(inner, _mouse))
			_cursor = SDL_SYSTEM_CURSOR_TEXT;

		/* keep the caret in view */
		const float caretX = offsetOf(edit.caret);
		const float full = _painter.textWidth(shown, TextStyle::Body);
		if (full <= inner.w)
			edit.scroll = 0.0f;
		else
		{
			if ((caretX - edit.scroll) > (inner.w - 1.0f))
				edit.scroll = caretX - inner.w + 1.0f;
			if ((caretX - edit.scroll) < 0.0f)
				edit.scroll = caretX;
			edit.scroll = std::clamp(edit.scroll, 0.0f, full - inner.w + 1.0f);
		}

		const float radius = metrics::controlRadius;
		_painter.fillRoundRect(rect, radius,
		                       options.readonly ? mix(t.sunken, t.window, 0.4f) : t.sunken);
		if (i.focused && !options.readonly)
			_painter.strokeRoundRect(rect, radius, 2.0f, t.accent);
		else
			_painter.strokeRoundRect(rect, radius, 1.0f,
			                         (i.hovered && !options.readonly) ? t.textDisabled
			                                                          : t.borderStrong);

		if (options.leading != Icon::None)
			_painter.icon(options.leading,
			              { rect.x + fieldPadding, rect.y, metrics::iconSize, rect.h },
			              t.textSecondary);

		const float lineHeight = _painter.lineHeight(TextStyle::Body);
		const float textY = rect.y + (rect.h - lineHeight) / 2.0f;
		_painter.pushClip({ inner.x - 1.0f, rect.y + 2.0f, inner.w + 2.0f, rect.h - 4.0f });
		if (shown.empty())
		{
			if (!options.placeholder.empty())
				_painter.text(options.placeholder, inner.x, textY, TextStyle::Body, t.textDisabled,
				              inner.w);
		}
		else
		{
			if (i.focused && (edit.caret != edit.anchor))
			{
				const float a = offsetOf(std::min(edit.caret, edit.anchor)) - edit.scroll;
				const float b = offsetOf(std::max(edit.caret, edit.anchor)) - edit.scroll;
				_painter.fillRoundRect({ inner.x + a, textY, b - a, lineHeight }, 2.0f,
				                       t.selection);
			}
			_painter.text(shown, inner.x - edit.scroll, textY, TextStyle::Body,
			              options.readonly ? t.textSecondary : t.text);
		}
		if (i.focused && !options.readonly)
		{
			const Uint64 phase = (_now - edit.blink) / blinkMs;
			if ((phase % 2) == 0)
				_painter.fillRect(
				    { inner.x + caretX - edit.scroll, textY + 1.0f, 1.5f, lineHeight - 2.0f },
				    t.text);
			const int next = static_cast<int>(blinkMs - ((_now - edit.blink) % blinkMs));
			_wake = (_wake < 0) ? next : std::min(_wake, next);

			const float s = _painter.scale();
			const SDL_Rect area = { static_cast<int>(rect.x * s), static_cast<int>(rect.y * s),
				                    static_cast<int>(rect.w * s), static_cast<int>(rect.h * s) };
			SDL_SetTextInputArea(_window, &area, static_cast<int>((left + caretX) * s));
		}
		_painter.popClip();

		if (options.password)
		{
			const SDL_FRect eye = { rect.x + rect.w - 31.0f, rect.y + 3.0f, 28.0f, rect.h - 6.0f };
			const bool over = reachable(eye);
			if (over)
				_painter.fillRoundRect(eye, 4.0f, t.surfaceHover);
			_painter.icon(edit.reveal ? Icon::EyeOff : Icon::Eye,
			              { eye.x + 6.0f, eye.y, metrics::iconSize, eye.h },
			              over ? t.text : t.textSecondary);
			tooltip(makeId("reveal", id), eye, edit.reveal ? "Hide" : "Show");
		}
		return changed;
	}

	SDL_FRect Ui::popupRect() const
	{
		const auto count = static_cast<float>(_popup.options.size());
		const float h = count * popupItemHeight + 2.0f * popupPadding;
		const float w = std::max(_popup.anchor.w, 140.0f);
		float x = _popup.anchor.x;
		float y = _popup.anchor.y + _popup.anchor.h + 4.0f;
		if ((y + h) > (_height - 8.0f))
			y = _popup.anchor.y - h - 4.0f;
		y = std::max(y, 8.0f);
		x = std::clamp(x, 8.0f, std::max(_width - w - 8.0f, 8.0f));
		return { x, y, w, h };
	}

	void Ui::popupInput()
	{
		const auto rect = popupRect();
		const int count = static_cast<int>(_popup.options.size());
		const bool inside = _mouseInside && contains(rect, _mouse);
		const bool moved = (std::fabs(_mouse.x - _mouseBefore.x) > FLT_EPSILON) ||
		                   (std::fabs(_mouse.y - _mouseBefore.y) > FLT_EPSILON);
		if (inside && (moved || _pressed))
		{
			const int at = static_cast<int>((_mouse.y - rect.y - popupPadding) / popupItemHeight);
			_popup.hover = std::clamp(at, 0, count - 1);
		}

		auto pick = [this](int index)
		{
			_popup.result = index;
			_popup.picked = true;
			_popup.open = false;
		};

		for (auto it = _keys.begin(); it != _keys.end();)
		{
			bool used = true;
			switch (it->key)
			{
				case SDLK_UP:
					_popup.hover = (_popup.hover <= 0) ? count - 1 : _popup.hover - 1;
					break;
				case SDLK_DOWN:
					_popup.hover = (_popup.hover + 1) % std::max(count, 1);
					break;
				case SDLK_RETURN:
				case SDLK_KP_ENTER:
				case SDLK_SPACE:
					if ((_popup.hover >= 0) && (_popup.hover < count))
						pick(_popup.hover);
					else
						_popup.open = false;
					break;
				case SDLK_ESCAPE:
					_popup.open = false;
					break;
				default:
					used = false;
					break;
			}
			it = used ? _keys.erase(it) : it + 1;
		}

		if (_pressed)
		{
			if (inside && (_popup.hover >= 0) && (_popup.hover < count))
				pick(_popup.hover);
			else
				_popup.open = false;
			/* the press was for the list, not for what is under it */
			_pressed = false;
			_released = false;
		}
		_text.clear();
	}

	void Ui::popupDraw()
	{
		if (!_popup.open)
			return;

		const auto& t = *_theme;
		const auto rect = popupRect();
		_painter.shadow(rect, 8.0f, 14.0f, 4.0f, t.shadow);
		_painter.fillRoundRect(rect, 8.0f, t.surface);
		_painter.strokeRoundRect(rect, 8.0f, 1.0f, t.borderStrong);

		float y = rect.y + popupPadding;
		for (size_t x = 0; x < _popup.options.size(); x++)
		{
			const SDL_FRect row = { rect.x + popupPadding, y, rect.w - 2.0f * popupPadding,
				                    popupItemHeight };
			const bool hover = static_cast<int>(x) == _popup.hover;
			const bool selected = static_cast<int>(x) == _popup.selected;
			if (hover)
				_painter.fillRoundRect(row, 5.0f, t.surfaceHover);
			if (selected)
				_painter.icon(Icon::Check, { row.x + 8.0f, row.y, 14.0f, row.h }, t.accentText);
			_painter.textInRect(_popup.options.at(x),
			                    { row.x + 30.0f, row.y, row.w - 38.0f, row.h }, TextStyle::Body,
			                    t.text);
			y += popupItemHeight;
		}
	}

	bool Ui::combo(Id id, const SDL_FRect& rect, const std::vector<std::string>& options,
	               int& index)
	{
		bool changed = false;
		if (_popup.picked && (_popup.owner == id))
		{
			_popup.picked = false;
			if (_popup.result != index)
			{
				index = _popup.result;
				changed = true;
			}
		}

		const auto i = interact(id, rect);
		bool open = i.clicked;
		if (i.focused && (takeKey(SDLK_SPACE) || takeKey(SDLK_DOWN) || takeKey(SDLK_UP)))
			open = true;
		const bool mine = _popup.open && (_popup.owner == id);
		if (open && !_popup.open && !options.empty())
		{
			_popup = {};
			_popup.open = true;
			_popup.fresh = true;
			_popup.owner = id;
			_popup.options = options;
			_popup.selected = index;
			_popup.hover = index;
			_again = true;
		}
		if (_popup.open && (_popup.owner == id))
			_popup.anchor = rect;

		const auto& t = *_theme;
		const float radius = metrics::controlRadius;
		if (i.focused && _focusVisible)
			focusRing(rect, radius);
		_painter.fillRoundRect(rect, radius,
		                       (i.held || mine) ? t.surfacePressed
		                                        : (i.hovered ? t.surfaceHover : t.surface));
		_painter.strokeRoundRect(rect, radius, 1.0f, t.borderStrong);

		std::string label;
		if ((index >= 0) && (static_cast<size_t>(index) < options.size()))
			label = options.at(static_cast<size_t>(index));
		_painter.textInRect(label, { rect.x + 12.0f, rect.y, rect.w - 44.0f, rect.h },
		                    TextStyle::Body, t.text);
		_painter.icon(Icon::ChevronDown, { rect.x + rect.w - 28.0f, rect.y, 14.0f, rect.h },
		              t.textSecondary);
		return changed;
	}

	void Ui::tooltip(Id id, const SDL_FRect& rect, const std::string& text)
	{
		if (text.empty() || _down || !reachable(rect))
			return;
		_tipSeen = id;
		_tipRect = rect;
		_tipText = text;
	}

	void Ui::tooltipDraw()
	{
		if (_tipSeen == 0)
		{
			_tipId = 0;
			return;
		}
		if (_tipSeen != _tipId)
		{
			_tipId = _tipSeen;
			_tipSince = _now;
		}
		const Uint64 waited = _now - _tipSince;
		if (waited < tooltipDelayMs)
		{
			const int left = static_cast<int>(tooltipDelayMs - waited);
			_wake = (_wake < 0) ? left : std::min(_wake, left);
			return;
		}

		const float w = _painter.textWidth(_tipText, TextStyle::Caption) + 16.0f;
		const float h = 26.0f;
		float x = _tipRect.x + (_tipRect.w - w) / 2.0f;
		float y = _tipRect.y + _tipRect.h + 6.0f;
		if ((y + h) > (_height - 4.0f))
			y = _tipRect.y - h - 6.0f;
		x = std::clamp(x, 4.0f, std::max(_width - w - 4.0f, 4.0f));

		const SDL_FRect box = { x, y, w, h };
		const SDL_Color fill = _theme->dark ? SDL_Color{ 0x48, 0x48, 0x4d, 0xff }
		                                    : SDL_Color{ 0x2b, 0x2b, 0x30, 0xff };
		_painter.shadow(box, 5.0f, 8.0f, 2.0f, _theme->shadow);
		_painter.fillRoundRect(box, 5.0f, fill);
		_painter.textInRect(_tipText, box, TextStyle::Caption, { 0xff, 0xff, 0xff, 0xff },
		                    Align::Center);
	}

	float Ui::beginScroll(Id id, const SDL_FRect& view, float contentHeight)
	{
		auto& offset = _scroll[id];
		const float limit = std::max(contentHeight - view.h, 0.0f);
		if ((_wheel != 0.0f) && reachable(view))
		{
			offset -= _wheel * 60.0f;
			_wheel = 0.0f;
		}
		offset = std::clamp(offset, 0.0f, limit);

		_scrollAreas.push_back({ id, view, contentHeight });
		_painter.pushClip(view);
		_hitClips.push_back(view);
		return offset;
	}

	void Ui::endScroll()
	{
		if (_scrollAreas.empty())
			return;
		const auto area = _scrollAreas.back();
		_scrollAreas.pop_back();
		_painter.popClip();
		if (!_hitClips.empty())
			_hitClips.pop_back();

		const float limit = area.content - area.view.h;
		if (limit <= 0.0f)
			return;

		auto& offset = _scroll[area.id];
		const float thumbH = std::max(area.view.h * area.view.h / area.content, 36.0f);
		const float travel = area.view.h - thumbH;
		const float thumbY = area.view.y + travel * (offset / limit);
		const SDL_FRect grip = { area.view.x + area.view.w - 12.0f, thumbY, 12.0f, thumbH };
		const auto i = interact(makeId("thumb", area.id), grip, false);
		if (i.held && !i.pressed && (travel > 0.0f))
			offset = std::clamp(offset + (_mouse.y - _mouseBefore.y) * limit / travel, 0.0f, limit);

		const bool strong = i.hovered || i.held;
		const float w = strong ? 6.0f : 4.0f;
		_painter.fillRoundRect(
		    { area.view.x + area.view.w - w - 3.0f, thumbY + 2.0f, w, thumbH - 4.0f }, w / 2.0f,
		    withAlpha(_theme->text, strong ? 0x80 : 0x40));
	}

	namespace
	{
		/* the upper part of a window without a title bar, the window is moved by it */
		constexpr float dragHeight = 60.0f;
	} // namespace

	/* On Wayland the title bar of a window is drawn by libdecor, where the compositor
	 * draws none. Its GTK plugin (0.2.5) keeps the surface of the title bar the pointer
	 * is on, and does not let go of it when the window is destroyed there: every move
	 * of the pointer after that reads freed memory, and now and then the program
	 * crashes in the plugin. A window that comes and goes gets no title bar from it. */
	static bool titleBarIsUnsafe()
	{
		const char* driver = SDL_GetCurrentVideoDriver();
		return driver && (std::strcmp(driver, "wayland") == 0);
	}

	Window::Window(const std::string& title, float width, float height, SDL_WindowFlags flags,
	               Kind kind)
	    : _frameless((kind == Kind::Dialog) && titleBarIsUnsafe())
	{
		if (_frameless)
			flags |= SDL_WINDOW_BORDERLESS;
		_window = SDL_CreateWindow(title.c_str(), static_cast<int>(width), static_cast<int>(height),
		                           flags | SDL_WINDOW_HIDDEN | SDL_WINDOW_HIGH_PIXEL_DENSITY);
		if (!_window)
		{
			SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "SDL_CreateWindow failed: %s",
			             SDL_GetError());
			return;
		}
		if (_frameless && !SDL_SetWindowHitTest(_window, hitTest, this))
			SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "SDL_SetWindowHitTest failed: %s",
			            SDL_GetError());
		_renderer = SDL_CreateRenderer(_window, nullptr);
		if (!_renderer)
		{
			SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "SDL_CreateRenderer failed: %s",
			             SDL_GetError());
			return;
		}
		SDL_SetRenderVSync(_renderer, 1);
		_ui = std::make_unique<Ui>(_window, _renderer);
		setSize(width, height);
		SDL_SetWindowPosition(_window, SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED);
	}

	Window::~Window()
	{
		_ui.reset();
		if (_renderer)
			SDL_DestroyRenderer(_renderer);
		if (_window)
			SDL_DestroyWindow(_window);
	}

	bool Window::valid() const
	{
		return _window && _renderer && _ui;
	}

	SDL_Window* Window::handle() const
	{
		return _window;
	}

	SDL_WindowID Window::id() const
	{
		return _window ? SDL_GetWindowID(_window) : 0;
	}

	Ui& Window::ui()
	{
		return *_ui;
	}

	float Window::windowUnits(float dp) const
	{
		float scale = SDL_GetWindowDisplayScale(_window);
		float density = SDL_GetWindowPixelDensity(_window);
		if (scale <= 0.0f)
			scale = 1.0f;
		if (density <= 0.0f)
			density = 1.0f;
		return std::round(dp * scale / density);
	}

	SDL_HitTestResult SDLCALL Window::hitTest(SDL_Window* window, const SDL_Point* point,
	                                          void* data)
	{
		const auto* self = static_cast<const Window*>(data);
		if (!self || !point || (window != self->_window))
			return SDL_HITTEST_NORMAL;
		/* nothing to click is up there: the icon and the heading of the dialog */
		const float limit = self->windowUnits(dragHeight);
		return (static_cast<float>(point->y) < limit) ? SDL_HITTEST_DRAGGABLE : SDL_HITTEST_NORMAL;
	}

	void Window::drawFrame()
	{
		if (!_frameless || !_ui)
			return;
		/* no border and no shadow from the system: a line tells it from what is behind */
		_ui->painter().strokeRoundRect({ 0.0f, 0.0f, _ui->width(), _ui->height() }, 0.0f, 1.0f,
		                               _ui->theme().borderStrong);
	}

	void Window::setSize(float width, float height)
	{
		if (!_window)
			return;
		SDL_SetWindowSize(_window, static_cast<int>(windowUnits(width)),
		                  static_cast<int>(windowUnits(height)));
	}

	void Window::setMinimumSize(float width, float height)
	{
		if (!_window)
			return;
		SDL_SetWindowMinimumSize(_window, static_cast<int>(windowUnits(width)),
		                         static_cast<int>(windowUnits(height)));
	}

	void Window::setParent(SDL_Window* parent)
	{
		if (!_window || !parent || (parent == _window))
			return;
		if (SDL_SetWindowParent(_window, parent))
			SDL_SetWindowModal(_window, true);
	}

	void Window::show()
	{
		if (!_window)
			return;
		/* the size was set after the window was made: put it in the middle once more */
		if ((SDL_GetWindowFlags(_window) & SDL_WINDOW_HIDDEN) != 0)
			SDL_SetWindowPosition(_window, SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED);
		SDL_ShowWindow(_window);
		SDL_RaiseWindow(_window);
	}

	bool Window::dispatch(const SDL_Event& ev)
	{
		if (!valid())
			return false;
		if (SDL_GetWindowFromEvent(&ev) != _window)
			return false;
		_ui->event(ev);
		return true;
	}

	bool Window::wait(SDL_Event& ev, int longest) const
	{
		int t = _ui ? _ui->timeout() : longest;
		if ((t < 0) || (t > longest))
			t = longest;
		return SDL_WaitEventTimeout(&ev, t);
	}
} // namespace sdl::ui
