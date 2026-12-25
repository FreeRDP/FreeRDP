/**
 * FreeRDP: A Remote Desktop Protocol Implementation
 * SDL Client: the floatbar's state and geometry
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

#include <cstdint>
#include <optional>
#include <vector>

/* The floatbar without SDL: what /floatbar asks for, where the bar and its buttons are, how it
 * slides in and out and what the pointer does to it. Positions are in window pixels, times in
 * ms. */
namespace sdl::floatbar
{
	enum class Button
	{
		None,
		Lock,
		Minimize,
		Restore,
		Close
	};

	enum class Action
	{
		None,
		Minimize,
		ToggleFullscreen,
		Close
	};

	enum class Cursor
	{
		Session,
		Arrow,
		ResizeHorizontal
	};

	enum class Position
	{
		Left,
		Center,
		Right
	};

	struct Rect
	{
		float x = 0;
		float y = 0;
		float w = 0;
		float h = 0;

		[[nodiscard]] bool contains(float px, float py) const;
	};

	/** FreeRDP_Floatbar as parse_floatbar_options() sets it. */
	struct Options
	{
		bool enabled = false;
		bool sticky = false;
		bool visible = false;
		bool inFullscreen = false;
		bool inWindow = false;
		Position position = Position::Center;

		[[nodiscard]] static Options from(uint32_t flags);
	};

	struct Result
	{
		bool consumed = false;
		bool redraw = false;
		Action action = Action::None;
	};

	class Model
	{
	  public:
		/** windowButtons: minimize and restore, only when fullscreen may be toggled */
		Model(const Options& options, bool windowButtons, bool fullscreen, uint64_t now);

		void setScale(float scale);
		void setParentWidth(float width);
		void setFullscreen(bool fullscreen, uint64_t now);

		/** whether the bar is shown in the current window mode at all */
		[[nodiscard]] bool active() const;
		[[nodiscard]] bool locked() const;
		[[nodiscard]] bool fullscreen() const;
		[[nodiscard]] bool hasPointer() const;
		[[nodiscard]] Button hovered() const;
		[[nodiscard]] Cursor cursor() const;
		[[nodiscard]] float scale() const;

		/** in the window, y is negative while the bar is slid out */
		[[nodiscard]] Rect bounds() const;
		/** relative to bounds() */
		[[nodiscard]] Rect titleArea() const;
		[[nodiscard]] Rect buttonArea(Button button) const;
		[[nodiscard]] const std::vector<Button>& buttons() const;

		/** buttonDown: a mouse button or a finger is down */
		[[nodiscard]] Result motion(float x, float y, bool buttonDown, uint64_t now);
		[[nodiscard]] Result press(float x, float y);
		[[nodiscard]] Result release(float x, float y, uint64_t now);
		/** the second press of a double click */
		[[nodiscard]] Result secondPress(float x, float y);
		[[nodiscard]] Result leave(uint64_t now);
		/** the press ended without a release, e.g. a cancelled touch */
		[[nodiscard]] Result cancel(uint64_t now);

		/** @return true when the bar moved */
		[[nodiscard]] bool tick(uint64_t now);
		/** ms until tick() has work, nothing when idle */
		[[nodiscard]] std::optional<uint64_t> nextTick(uint64_t now) const;

	  private:
		enum class Drag
		{
			None,
			Move,
			ResizeLeft,
			ResizeRight
		};

		[[nodiscard]] static float hiddenOffset();
		[[nodiscard]] bool inside(float x, float y) const;
		[[nodiscard]] Button buttonAt(float x, float y) const;
		[[nodiscard]] Drag gripAt(float x, float y) const;
		[[nodiscard]] bool canToggle() const;
		void place();
		[[nodiscard]] Result drag(float x, float y, uint64_t now);
		void setGeometry(float left, float width);
		void resize(float left, float width);
		void slide(bool show, uint64_t now);
		void armHide(uint64_t now);
		void pointerGone();

		Options _options;
		std::vector<Button> _buttons;
		bool _fullscreen = false;
		bool _locked = false;
		float _scale = 1.0F;
		float _parentWidth = 0;
		bool _moved = false;

		/* unscaled pixels, as wfreerdp draws the bar at 96 DPI */
		float _left = 0;
		float _width;
		float _offset = 0;
		float _target = 0;
		uint64_t _lastTick = 0;
		std::optional<uint64_t> _hideAt;

		bool _pointerInside = false;
		bool _overGrip = false;
		bool _lastPressOnBar = false;
		Button _hovered = Button::None;
		Button _pressed = Button::None;
		Drag _drag = Drag::None;
		float _dragX = 0;
		float _dragY = 0;
		float _dragLeft = 0;
		float _dragWidth = 0;
	};
} // namespace sdl::floatbar
