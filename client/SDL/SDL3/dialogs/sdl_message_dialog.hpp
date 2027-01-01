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

#pragma once

#include <memory>
#include <optional>
#include <string>
#include <vector>

#include <SDL3/SDL.h>

#include "sdl_ui.hpp"
#include "sdl_ui_dialog.hpp"

/** A dialog that shows a message and waits for one of a few answers.
 *
 * The message is plain text, as it is also printed on a terminal. Its lines of the form
 * "Name: value" are set as a table, a line that ends with a colon is a heading and everything
 * else is running text, so a certificate reads like a form and not like a log. */
class SdlMessageDialog
{
  public:
	SdlMessageDialog(const std::string& title, const std::string& message, sdl::ui::Icon icon,
	                 sdl::ui::Tone tone, std::vector<sdl::ui::DialogButton> buttons, int accept,
	                 int cancel);
	SdlMessageDialog(const SdlMessageDialog& other) = delete;
	SdlMessageDialog(SdlMessageDialog&& other) = delete;
	~SdlMessageDialog();

	SdlMessageDialog& operator=(const SdlMessageDialog& other) = delete;
	SdlMessageDialog& operator=(SdlMessageDialog&& other) = delete;

	void parent(SDL_Window* parent);

	/** @return the id of the button pressed: accept for Return, cancel for Escape and when
	 * the window is closed */
	[[nodiscard]] int run();

  private:
	struct Block
	{
		enum Kind
		{
			Text,
			Heading,
			Pair
		};
		Kind kind = Text;
		std::string name;
		std::string text;
	};

	void parse(const std::string& message);
	/** Lay out the message below y, draw it when asked to.
	 * @return its height */
	float body(sdl::ui::Ui& ui, float x, float y, float width, bool paint) const;
	[[nodiscard]] std::optional<int> draw(sdl::ui::Ui& ui);

	std::unique_ptr<sdl::ui::Window> _window;
	std::string _title;
	std::vector<Block> _blocks;
	sdl::ui::Icon _icon;
	sdl::ui::Tone _tone;
	std::vector<sdl::ui::DialogButton> _buttons;
	int _accept;
	int _cancel;
	float _viewHeight = 0.0f;
};
