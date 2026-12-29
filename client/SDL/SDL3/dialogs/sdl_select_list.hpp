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

/** A dialog to pick one of a few entries, such as the smartcard certificate to log on with.
 * The first line of an entry is its name, the lines after it are details. */
class SdlSelectList
{
  public:
	SdlSelectList(const std::string& title, const std::vector<std::string>& labels);
	SdlSelectList(const SdlSelectList& other) = delete;
	SdlSelectList(SdlSelectList&& other) = delete;
	~SdlSelectList();

	SdlSelectList& operator=(const SdlSelectList& other) = delete;
	SdlSelectList& operator=(SdlSelectList&& other) = delete;

	/** @return the index of the entry picked, less than 0 when the dialog was canceled */
	[[nodiscard]] int run();

  private:
	enum
	{
		INPUT_BUTTON_ACCEPT = 0,
		INPUT_BUTTON_CANCEL = -2
	};

	struct Entry
	{
		std::string name;
		std::vector<std::string> details;
	};

	[[nodiscard]] float entryHeight(sdl::ui::Ui& ui, const Entry& entry) const;
	[[nodiscard]] float listHeight(sdl::ui::Ui& ui) const;
	[[nodiscard]] std::optional<int> draw(sdl::ui::Ui& ui);

	std::unique_ptr<sdl::ui::Window> _window;
	std::string _title;
	std::vector<Entry> _entries;
	ssize_t _current = 0;
	float _viewHeight = 0.0f;
};
