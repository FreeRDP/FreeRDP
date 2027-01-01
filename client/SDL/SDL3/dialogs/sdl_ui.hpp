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

#pragma once

#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include <SDL3/SDL.h>

#include "sdl_ui_painter.hpp"
#include "sdl_ui_theme.hpp"

namespace sdl::ui
{
	using Id = Uint64;

	/** A stable identity for a control: its name, and the identity of what it belongs to */
	[[nodiscard]] Id makeId(std::string_view name, Id parent = 0);
	[[nodiscard]] Id makeId(size_t index, Id parent);

	struct Interaction
	{
		bool hovered = false;
		bool held = false;          /**< the button went down on it and is still down */
		bool pressed = false;       /**< the button went down on it in this frame */
		bool clicked = false;       /**< pressed and released on it */
		bool doubleClicked = false; /**< the press was the second of a double click */
		bool focused = false;
	};

	enum class ButtonStyle
	{
		Primary,
		Secondary,
		Subtle,
		Danger
	};

	struct FieldOptions
	{
		std::string placeholder;
		bool password = false;
		bool readonly = false;
		Icon leading = Icon::None;
	};

	/** The controls of one window, drawn anew for every frame.
	 *
	 * There are no control objects: a frame calls button(), textField() and so on for what it
	 * shows, each call handles the input that arrived since the last frame, draws the control
	 * and returns what happened. What a control has to remember between frames, such as the
	 * caret of a text field, is kept here under its Id. */
	class Ui
	{
	  public:
		Ui(SDL_Window* window, SDL_Renderer* renderer);
		Ui(const Ui& other) = delete;
		Ui(Ui&& other) = delete;
		~Ui();
		Ui& operator=(const Ui& other) = delete;
		Ui& operator=(Ui&& other) = delete;

		/** Input of this window, in the order it arrived */
		void event(const SDL_Event& ev);

		void begin();
		void end();

		/** How long a frame may wait for input, in ms: 0 when another frame is due right
		 * away, less than 0 when nothing changes until there is input. */
		[[nodiscard]] int timeout() const;
		/** Keep drawing frames, for something that moves */
		void animate();
		/** Draw another frame in ms at the latest, input or not */
		void wake(int ms);
		/** While inert, controls are drawn and do not react: they are under something that
		 * has to be answered first. */
		void setInert(bool inert);

		[[nodiscard]] Painter& painter();
		[[nodiscard]] const Theme& theme() const;
		[[nodiscard]] float width() const;
		[[nodiscard]] float height() const;
		[[nodiscard]] SDL_FPoint mouse() const;
		[[nodiscard]] Uint64 now() const;

		[[nodiscard]] Id focus() const;
		/** @param fromKeyboard select a text field's contents and show the focus ring */
		void setFocus(Id id, bool fromKeyboard = false);

		/** Whether key went down in this frame and no control used it. Takes it. */
		[[nodiscard]] bool takeKey(SDL_Keycode key);
		/** Whether a list of choices is open: it takes Escape and Return for itself */
		[[nodiscard]] bool popupOpen() const;

		[[nodiscard]] Interaction interact(Id id, const SDL_FRect& rect, bool focusable = true,
		                                   bool enabled = true);

		bool button(Id id, const SDL_FRect& rect, const std::string& label,
		            ButtonStyle style = ButtonStyle::Secondary, Icon icon = Icon::None,
		            bool enabled = true);
		/** @param focusable false for a button whose action the keyboard reaches another way */
		bool iconButton(Id id, const SDL_FRect& rect, Icon icon, const std::string& tooltip = {},
		                bool enabled = true, bool focusable = true);
		/** @return true when value changed */
		bool textField(Id id, const SDL_FRect& rect, std::string& value,
		               const FieldOptions& options = {});
		bool checkbox(Id id, const SDL_FRect& rect, const std::string& label, bool& value);
		bool combo(Id id, const SDL_FRect& rect, const std::vector<std::string>& options,
		           int& index);

		/** Show text next to the control while the pointer rests on it */
		void tooltip(Id id, const SDL_FRect& rect, const std::string& text);

		/** A part of the window that scrolls its content.
		 * @return how far the content is moved up */
		float beginScroll(Id id, const SDL_FRect& view, float contentHeight);
		void endScroll();

		void setCursor(SDL_SystemCursor cursor);

	  private:
		struct Key
		{
			SDL_Keycode key = SDLK_UNKNOWN;
			SDL_Keymod mod = SDL_KMOD_NONE;
			bool repeat = false;
		};

		struct Edit
		{
			size_t caret = 0;
			size_t anchor = 0;
			float scroll = 0.0f;
			Uint64 blink = 0;
			bool reveal = false;
		};

		struct Popup
		{
			bool open = false;
			bool fresh = false;
			bool picked = false;
			Id owner = 0;
			SDL_FRect anchor{};
			std::vector<std::string> options;
			int selected = -1;
			int hover = -1;
			int result = -1;
		};

		struct ScrollArea
		{
			Id id = 0;
			SDL_FRect view{};
			float content = 0.0f;
		};

		void updateScale();
		[[nodiscard]] SDL_FPoint toDp(float x, float y) const;
		[[nodiscard]] bool reachable(const SDL_FRect& rect) const;
		[[nodiscard]] SDL_FRect popupRect() const;
		void popupInput();
		void popupDraw();
		void tooltipDraw();
		bool editKeys(std::string& value, Edit& edit, bool hidden);
		void focusRing(const SDL_FRect& rect, float radius);

		SDL_Window* _window = nullptr;
		Painter _painter;
		const Theme* _theme = nullptr;
		float _width = 0.0f;
		float _height = 0.0f;
		Uint64 _now = 0;

		/* input since the last frame */
		SDL_FPoint _mouse = { -1.0f, -1.0f };
		SDL_FPoint _mouseBefore = { -1.0f, -1.0f };
		bool _mouseInside = false;
		bool _down = false;
		bool _pressed = false;
		bool _released = false;
		int _clicks = 0;
		float _wheel = 0.0f;
		std::vector<Key> _keys;
		std::string _text;
		bool _input = false;
		bool _again = false;

		/* state between frames */
		Id _active = 0;
		Id _focus = 0;
		bool _focusVisible = false;
		Id _focusGained = 0;
		bool _pressTaken = false;
		bool _clickTaken = false;
		bool _blocked = false;
		bool _inert = false;
		bool _focusCarried = false;
		bool _textFocus = false;
		bool _animate = false;
		int _wake = -1;
		std::vector<Id> _order;
		std::vector<Id> _orderBefore;
		std::vector<SDL_FRect> _hitClips;
		std::vector<ScrollArea> _scrollAreas;
		std::map<Id, Edit> _edits;
		std::map<Id, float> _scroll;
		Popup _popup;

		Id _tipId = 0;
		Id _tipSeen = 0;
		Uint64 _tipSince = 0;
		SDL_FRect _tipRect{};
		std::string _tipText;

		SDL_SystemCursor _cursor = SDL_SYSTEM_CURSOR_DEFAULT;
		SDL_SystemCursor _cursorSet = SDL_SYSTEM_CURSOR_DEFAULT;
	};

	/** A window with its renderer and its controls. The size is given in device independent
	 * pixels, the window is made as large as the display scale asks for. */
	class Window
	{
	  public:
		enum class Kind
		{
			/** A window that stays as long as the program runs */
			Main,
			/** A window that comes and goes while the program runs */
			Dialog
		};

		Window(const std::string& title, float width, float height, SDL_WindowFlags flags = 0,
		       Kind kind = Kind::Dialog);
		Window(const Window& other) = delete;
		Window(Window&& other) = delete;
		~Window();
		Window& operator=(const Window& other) = delete;
		Window& operator=(Window&& other) = delete;

		[[nodiscard]] bool valid() const;
		[[nodiscard]] SDL_Window* handle() const;
		[[nodiscard]] SDL_WindowID id() const;
		[[nodiscard]] Ui& ui();

		void setSize(float width, float height);
		void setMinimumSize(float width, float height);
		void setParent(SDL_Window* parent);
		void show();

		/** @return true when the event was for this window, it then went to its controls */
		bool dispatch(const SDL_Event& ev);

		/** Draw one frame: draw is called with the controls */
		template <typename F> void frame(const F& draw)
		{
			if (!_ui)
				return;
			_ui->begin();
			draw(*_ui);
			drawFrame();
			_ui->end();
		}

		/** Wait for the next event no longer than the controls allow.
		 * @return false when none arrived */
		[[nodiscard]] bool wait(SDL_Event& ev, int longest = 100) const;

	  private:
		[[nodiscard]] float windowUnits(float dp) const;
		void drawFrame();
		static SDL_HitTestResult SDLCALL hitTest(SDL_Window* window, const SDL_Point* point,
		                                         void* data);

		/* without the title bar and the border of the system: it draws its own border and
		 * is moved by its upper part */
		bool _frameless = false;
		SDL_Window* _window = nullptr;
		SDL_Renderer* _renderer = nullptr;
		std::unique_ptr<Ui> _ui;
	};

	/** Throw away the input that was meant for a dialog, so it does not reach the session */
	void flushInput();
} // namespace sdl::ui
