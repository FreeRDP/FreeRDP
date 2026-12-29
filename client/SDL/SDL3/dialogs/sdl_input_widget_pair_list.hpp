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

#pragma once

#include <memory>
#include <optional>
#include <string>
#include <vector>
#include <SDL3/SDL.h>

#include "sdl_ui.hpp"

#if defined(_MSC_VER)
#include <BaseTsd.h>
typedef SSIZE_T ssize_t;
#endif

/** A dialog that asks for a few lines of text, such as a user name and a password. */
class SdlInputWidgetPairList
{
  public:
	enum
	{
		SDL_INPUT_MASK = 1,    /**< a secret: shown as dots */
		SDL_INPUT_READONLY = 2 /**< shown, not edited */
	};

	/** @param selected the last line that is already filled in, the one after it is edited
	 * first. Less than 0 to start with the first line. */
	SdlInputWidgetPairList(const std::string& title, const std::vector<std::string>& labels,
	                       const std::vector<std::string>& initial,
	                       const std::vector<Uint32>& flags, ssize_t selected = -1);
	SdlInputWidgetPairList(const SdlInputWidgetPairList& other) = delete;
	SdlInputWidgetPairList(SdlInputWidgetPairList&& other) = delete;

	~SdlInputWidgetPairList();

	SdlInputWidgetPairList& operator=(const SdlInputWidgetPairList& other) = delete;
	SdlInputWidgetPairList& operator=(SdlInputWidgetPairList&& other) = delete;

	/** What the dialog says above its lines, the title when this is not called.
	 * @param accept the label of the button that accepts */
	void describe(sdl::ui::Icon icon, const std::string& heading, const std::string& message,
	              const std::string& accept = "OK");

	/** @return more than 0 when accepted, result then holds one text per line */
	[[nodiscard]] int run(std::vector<std::string>& result);
	void parent(SDL_Window* parent);

  private:
	enum
	{
		INPUT_BUTTON_ACCEPT = 1,
		INPUT_BUTTON_CANCEL = -2
	};

	[[nodiscard]] bool readonly(size_t index) const;
	[[nodiscard]] ssize_t first() const;
	[[nodiscard]] float measure(sdl::ui::Ui& ui) const;
	[[nodiscard]] std::optional<int> draw(sdl::ui::Ui& ui);

	std::unique_ptr<sdl::ui::Window> _window;
	std::vector<std::string> _labels;
	std::vector<std::string> _values;
	std::vector<Uint32> _flags;
	ssize_t _selected = -1;
	sdl::ui::Icon _icon = sdl::ui::Icon::Key;
	std::string _heading;
	std::string _message;
	std::string _accept = "OK";
};
