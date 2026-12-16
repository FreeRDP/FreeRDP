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
#include <cassert>
#include <algorithm>
#include <optional>
#include <unordered_set>

#include <winpr/cast.h>

#include "../sdl_utils.hpp"
#include "sdl_widget_list.hpp"
#include "sdl_input_widget_pair_list.hpp"

static const Uint32 vpadding = 5;

SdlInputWidgetPairList::SdlInputWidgetPairList(const std::string& title,
                                               const std::vector<std::string>& labels,
                                               const std::vector<std::string>& initial,
                                               const std::vector<Uint32>& flags, ssize_t selected)
{
	assert(labels.size() == initial.size());
	assert(labels.size() == flags.size());
	const std::vector<int> buttonids = { INPUT_BUTTON_ACCEPT, INPUT_BUTTON_CANCEL };
	const std::vector<std::string> buttonlabels = { "accept", "cancel" };

	const size_t widget_width = 300;
	const size_t widget_height = 50;

	const size_t total_width = widget_width + widget_width;
	const size_t input_height = labels.size() * (widget_height + vpadding) + vpadding;
	const size_t total_height = input_height + widget_height;
	assert(total_width <= INT32_MAX);
	assert(total_height <= INT32_MAX);

	if (reset(title, total_width, total_height))
	{
		for (size_t x = 0; x < labels.size(); x++)
		{
			auto widget =
			    std::make_shared<SdlInputWidgetPair>(_renderer, labels.at(x), initial.at(x),
			                                         flags.at(x), x, widget_width, widget_height);
			m_list.emplace_back(widget);
		}

		std::ignore = _buttons.populate(
		    _renderer, buttonlabels, buttonids, total_width, static_cast<Sint32>(input_height),
		    static_cast<Sint32>(widget_width), static_cast<Sint32>(widget_height));
		_buttons.set_highlight(0);
		m_currentActiveTextInput = selected;
	}
}

ssize_t SdlInputWidgetPairList::next(ssize_t current, bool backward)
{
	size_t iteration = 0;
	auto val = static_cast<size_t>(current);

	do
	{
		if (iteration >= m_list.size())
			return -1;

		if ((iteration == 0) && (current < 0))
			val = backward ? m_list.size() - 1 : 0;
		else if (backward)
			val += m_list.size() - 1;
		else
			val++;
		iteration++;
		val %= m_list.size();
	} while (!valid(static_cast<ssize_t>(val)));
	return static_cast<ssize_t>(val);
}

bool SdlInputWidgetPairList::valid(ssize_t current) const
{
	if (current < 0)
		return false;
	auto s = static_cast<size_t>(current);
	if (s >= m_list.size())
		return false;
	return !m_list.at(s)->readonly();
}

std::shared_ptr<SdlInputWidgetPair> SdlInputWidgetPairList::get(ssize_t index)
{
	if (index < 0)
		return nullptr;
	auto s = static_cast<size_t>(index);
	if (s >= m_list.size())
		return nullptr;
	return m_list.at(s);
}

SdlInputWidgetPairList::~SdlInputWidgetPairList()
{
	m_list.clear();
	_buttons.clear();
}

bool SdlInputWidgetPairList::updateInternal()
{
	for (auto& btn : m_list)
	{
		if (!btn->update())
			return false;
	}

	return true;
}

ssize_t SdlInputWidgetPairList::get_index(const SDL_MouseButtonEvent& button)
{
	const auto x = button.x;
	const auto y = button.y;
	for (size_t i = 0; i < m_list.size(); i++)
	{
		auto& cur = m_list.at(i);
		auto r = cur->input_rect();

		if ((x >= r.x) && (x <= r.x + r.w) && (y >= r.y) && (y <= r.y + r.h))
			return WINPR_ASSERTING_INT_CAST(ssize_t, i);
	}
	return -1;
}

int SdlInputWidgetPairList::run(std::vector<std::string>& result)
{
	int res = -1;
	ssize_t LastActiveTextInput = -1;
	m_currentActiveTextInput = next(m_currentActiveTextInput);

	if (!_window || !_renderer)
		return -2;

	if (!SDL_StartTextInput(_window.get()))
		return -3;

	std::optional<SDL_Event> forward;
	std::unordered_set<SDL_Scancode> pressed;
	try
	{
		bool running = true;
		while (running)
		{
			if (!update())
				throw std::exception();

			SDL_Event event = {};
			if (!SDL_WaitEventTimeout(&event, 30))
				continue;
			do
			{
				switch (event.type)
				{
					case SDL_EVENT_KEY_DOWN:
						if (!event.key.repeat)
							pressed.insert(event.key.scancode);
						break;
					case SDL_EVENT_KEY_UP:
					{
						if (pressed.erase(event.key.scancode) == 0)
							break;

						switch (event.key.key)
						{
							case SDLK_BACKSPACE:
							{
								auto cur = get(m_currentActiveTextInput);
								if (cur)
								{
									if ((event.key.mod & SDL_KMOD_CTRL) != 0)
									{
										if (!cur->set_str(""))
											throw std::exception();
									}
									else
									{
										if (!cur->remove_str(1))
											throw std::exception();
									}
								}
							}
							break;
							case SDLK_TAB:
								m_currentActiveTextInput =
								    next(m_currentActiveTextInput,
								         (event.key.mod & SDL_KMOD_SHIFT) != 0);
								break;
							case SDLK_RETURN:
							case SDLK_RETURN2:
							case SDLK_KP_ENTER:
								running = false;
								res = INPUT_BUTTON_ACCEPT;
								break;
							case SDLK_ESCAPE:
								running = false;
								res = INPUT_BUTTON_CANCEL;
								break;
							case SDLK_V:
								if ((event.key.mod & SDL_KMOD_CTRL) != 0)
								{
									auto cur = get(m_currentActiveTextInput);
									if (cur)
									{
										auto text = SDL_GetClipboardText();
										if (!cur->set_str(text))
											throw std::exception();
									}
								}
								break;
							default:
								break;
						}
					}
					break;
					case SDL_EVENT_TEXT_INPUT:
					{
						auto cur = get(m_currentActiveTextInput);
						if (cur)
						{
							if (!cur->append_str(event.text.text))
								throw std::exception();
						}
					}
					break;
					case SDL_EVENT_MOUSE_MOTION:
					{
						auto TextInputIndex = get_index(event.button);
						for (auto& cur : m_list)
						{
							cur->set_mouseover(false);
						}
						if (TextInputIndex >= 0)
						{
							auto& cur = m_list.at(static_cast<size_t>(TextInputIndex));
							cur->set_mouseover(true);
						}

						_buttons.set_mouseover(event.button.x, event.button.y);
					}
					break;
					case SDL_EVENT_MOUSE_BUTTON_DOWN:
					{
						auto val = get_index(event.button);
						if (valid(val))
							m_currentActiveTextInput = val;

						auto button = _buttons.get_selected(event.button);
						if (button)
						{
							running = false;
							if (button->id() == INPUT_BUTTON_CANCEL)
								res = INPUT_BUTTON_CANCEL;
							else
								res = INPUT_BUTTON_ACCEPT;
						}
					}
					break;
					case SDL_EVENT_WINDOW_CLOSE_REQUESTED:
						/* Closing any window cancels the dialog. The event of another
						 * window is queued again once the dialog is done, so the main
						 * loop still handles it. */
						if (event.window.windowID != SDL_GetWindowID(_window.get()))
							forward = event;
						res = INPUT_BUTTON_CANCEL;
						running = false;
						break;
					case SDL_EVENT_WINDOW_DESTROYED:
						/* Only events of our own window cancel the dialog. Hiding the
						 * connection dialog for this prompt destroys its window, and that
						 * event is still queued when this loop starts. */
						if (event.window.windowID != SDL_GetWindowID(_window.get()))
							break;
						res = INPUT_BUTTON_CANCEL;
						running = false;
						break;
					case SDL_EVENT_TERMINATING:
					case SDL_EVENT_QUIT:
						res = INPUT_BUTTON_CANCEL;
						running = false;
						break;
					default:
						break;
				}
			} while (running && SDL_PollEvent(&event));

			if (LastActiveTextInput != m_currentActiveTextInput)
			{
				LastActiveTextInput = m_currentActiveTextInput;
			}

			for (auto& cur : m_list)
			{
				if (!cur->set_highlight(false))
					throw std::exception();
			}
			auto cur = get(m_currentActiveTextInput);
			if (cur)
			{
				if (!cur->set_highlight(true))
					throw std::exception();
			}
		}

		for (auto& cur : m_list)
			result.push_back(cur->value());
	}
	catch (...)
	{
		res = -2;
	}

	/* Drop the input that was meant for the dialog, so it does not reach the session.
	 * Other events, such as window and clipboard events, are still handled. */
	SDL_PumpEvents();
	SDL_FlushEvents(SDL_EVENT_KEY_DOWN, SDL_EVENT_MOUSE_REMOVED);
	SDL_FlushEvents(SDL_EVENT_FINGER_DOWN, SDL_EVENT_FINGER_CANCELED);
	SDL_FlushEvents(SDL_EVENT_PEN_PROXIMITY_IN, SDL_EVENT_PEN_AXIS);
	if (forward)
		std::ignore = SDL_PushEvent(&*forward);

	if (!SDL_StopTextInput(_window.get()))
		return -4;

	return res;
}

void SdlInputWidgetPairList::parent(SDL_Window* parent)
{
	if (!parent)
		return;
	SDL_SetWindowParent(_window.get(), parent);
	SDL_SetWindowModal(_window.get(), true);
}
