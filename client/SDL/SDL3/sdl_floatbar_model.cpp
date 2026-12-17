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

#include <algorithm>
#include <cmath>
#include <utility>

#include "sdl_floatbar_model.hpp"

namespace sdl::floatbar
{
	/* the metrics of wfreerdp's floatbar */
	static constexpr float barHeight = 27;
	static constexpr float defaultWidth = 576;
	static constexpr float buttonY = 2;
	static constexpr float buttonWidth = 23;
	static constexpr float buttonHeight = 21;
	static constexpr float buttonStep = buttonWidth + 1;
	static constexpr float lockX = barHeight + 5;
	static constexpr float titleX = barHeight + (buttonStep * 3) + 5;
	static constexpr float minWidth = (titleX * 2) + 260;
	static constexpr float gripWidth = 8;
	static constexpr float hiddenStrip = 2;
	static constexpr float pixelsPerMs = 0.1F;
	static constexpr uint64_t hideDelayMs = 3000;
	static constexpr uint64_t frameMs = 10;

	static bool same(float a, float b)
	{
		return std::fabs(a - b) < 0.001F;
	}

	bool Rect::contains(float px, float py) const
	{
		return (px >= x) && (px < x + w) && (py >= y) && (py < y + h);
	}

	Options Options::from(uint32_t flags)
	{
		Options o;
		o.enabled = (flags & 0x01) != 0;
		o.sticky = (flags & 0x02) != 0;
		o.visible = (flags & 0x04) != 0;
		o.inFullscreen = (flags & 0x10) != 0;
		o.inWindow = (flags & 0x20) != 0;
		switch (flags & 0xC0)
		{
			case 0x40:
				o.position = Position::Left;
				break;
			case 0x80:
				o.position = Position::Right;
				break;
			default:
				o.position = Position::Center;
				break;
		}
		return o;
	}

	Model::Model(const Options& options, bool windowButtons, bool fullscreen, uint64_t now)
	    : _options(options), _locked(options.sticky), _width(defaultWidth)
	{
		_buttons.push_back(Button::Lock);
		if (windowButtons)
		{
			_buttons.push_back(Button::Minimize);
			_buttons.push_back(Button::Restore);
		}
		_buttons.push_back(Button::Close);

		_target = (options.sticky || options.visible) ? 0 : hiddenOffset();
		setFullscreen(fullscreen, now);
	}

	void Model::setScale(float scale)
	{
		if (scale > 0)
			_scale = scale;
	}

	void Model::setParentWidth(float width)
	{
		width /= _scale;
		if ((width <= 0) || same(width, _parentWidth))
			return;
		_parentWidth = width;
		if (_moved)
			setGeometry(_left, _width);
		else
			place();
	}

	void Model::setFullscreen(bool fullscreen, uint64_t now)
	{
		_fullscreen = fullscreen;
		_drag = Drag::None;
		_pressed = Button::None;
		_hovered = Button::None;
		_pointerInside = false;
		_offset = _target;
		armHide(now);
	}

	bool Model::active() const
	{
		return _options.enabled && (_fullscreen ? _options.inFullscreen : _options.inWindow);
	}

	bool Model::locked() const
	{
		return _locked;
	}

	bool Model::fullscreen() const
	{
		return _fullscreen;
	}

	bool Model::hasPointer() const
	{
		return _pointerInside || (_drag != Drag::None) || (_pressed != Button::None);
	}

	Button Model::hovered() const
	{
		return _hovered;
	}

	Cursor Model::cursor() const
	{
		switch (_drag)
		{
			case Drag::ResizeLeft:
			case Drag::ResizeRight:
				return Cursor::ResizeHorizontal;
			case Drag::Move:
				return Cursor::Arrow;
			case Drag::None:
			default:
				break;
		}
		if (!hasPointer())
			return Cursor::Session;
		return _overGrip ? Cursor::ResizeHorizontal : Cursor::Arrow;
	}

	float Model::scale() const
	{
		return _scale;
	}

	Rect Model::bounds() const
	{
		return { _left * _scale, -_offset * _scale, _width * _scale, barHeight * _scale };
	}

	Rect Model::titleArea() const
	{
		return { titleX * _scale, 0, (_width - (2 * titleX)) * _scale, barHeight * _scale };
	}

	Rect Model::buttonArea(Button button) const
	{
		const float closeX = _width - lockX - buttonWidth;
		float x = 0;
		switch (button)
		{
			case Button::Lock:
				x = lockX;
				break;
			case Button::Close:
				x = closeX;
				break;
			case Button::Restore:
				x = closeX - buttonStep;
				break;
			case Button::Minimize:
				x = closeX - (2 * buttonStep);
				break;
			case Button::None:
			default:
				return {};
		}
		/* a bar too narrow for all of them drops those that would cover the lock */
		if ((button != Button::Lock) && (x < lockX + buttonStep))
			return {};
		return { x * _scale, buttonY * _scale, buttonWidth * _scale, buttonHeight * _scale };
	}

	const std::vector<Button>& Model::buttons() const
	{
		return _buttons;
	}

	Result Model::motion(float x, float y, bool buttonDown, uint64_t now)
	{
		if (!buttonDown)
		{
			/* the release went missing */
			_drag = Drag::None;
			_pressed = Button::None;
		}
		if (_drag != Drag::None)
			return drag(x, y, now);

		if (_pressed != Button::None)
		{
			const auto hovered = (buttonAt(x, y) == _pressed) ? _pressed : Button::None;
			return { true, std::exchange(_hovered, hovered) != hovered };
		}

		if (buttonDown || !inside(x, y))
			return _pointerInside ? leave(now) : Result{};

		Result result{ true };
		if (!_pointerInside)
		{
			_pointerInside = true;
			_hideAt.reset();
		}
		const auto hovered = buttonAt(x, y);
		result.redraw = std::exchange(_hovered, hovered) != hovered;
		_overGrip = gripAt(x, y) != Drag::None;
		if (!_locked && !same(_target, 0))
			slide(true, now);
		return result;
	}

	Result Model::press(float x, float y)
	{
		_lastPressOnBar = inside(x, y);
		if (!_lastPressOnBar)
			return {};

		_pressed = buttonAt(x, y);
		if (_pressed != Button::None)
			return { true };

		_drag = gripAt(x, y);
		if (_drag == Drag::None)
			_drag = Drag::Move;
		_dragX = x / _scale;
		_dragY = y / _scale;
		_dragLeft = _left;
		_dragWidth = _width;
		_hideAt.reset();
		return { true };
	}

	Result Model::release(float x, float y, uint64_t now)
	{
		const bool outside = !inside(x, y);
		if (_drag != Drag::None)
		{
			_drag = Drag::None;
			if (outside)
				pointerGone();
			armHide(now);
			return { true, outside };
		}

		const auto pressed = std::exchange(_pressed, Button::None);
		if (pressed == Button::None)
			return { _pointerInside };
		if (outside)
		{
			pointerGone();
			armHide(now);
		}
		if (buttonAt(x, y) != pressed)
			return { true, true };

		switch (pressed)
		{
			case Button::Lock:
				_locked = !_locked;
				armHide(now);
				return { true, true };
			case Button::Minimize:
				return { true, true, Action::Minimize };
			case Button::Restore:
				return { true, true, Action::ToggleFullscreen };
			case Button::Close:
				return { true, true, Action::Close };
			case Button::None:
			default:
				return { true };
		}
	}

	Result Model::secondPress(float x, float y)
	{
		if (_lastPressOnBar && inside(x, y) && (buttonAt(x, y) == Button::None) && canToggle())
			return { true, false, Action::ToggleFullscreen };
		return press(x, y);
	}

	Result Model::leave(uint64_t now)
	{
		if ((_drag != Drag::None) || (_pressed != Button::None))
			return { true };

		const bool redraw = _hovered != Button::None;
		pointerGone();
		armHide(now);
		return { false, redraw };
	}

	Result Model::cancel(uint64_t now)
	{
		_drag = Drag::None;
		_pressed = Button::None;
		return leave(now);
	}

	void Model::pointerGone()
	{
		_pointerInside = false;
		_overGrip = false;
		_hovered = Button::None;
		_lastPressOnBar = false;
	}

	bool Model::tick(uint64_t now)
	{
		if (_hideAt && (now >= *_hideAt))
			slide(false, now);
		if (same(_offset, _target))
			return false;

		const float step = pixelsPerMs * static_cast<float>(now - _lastTick);
		_offset = (_offset < _target) ? std::min(_offset + step, _target)
		                              : std::max(_offset - step, _target);
		_lastTick = now;
		if (same(_offset, _target))
			armHide(now);
		return true;
	}

	std::optional<uint64_t> Model::nextTick(uint64_t now) const
	{
		if (!active())
			return std::nullopt;
		if (!same(_offset, _target))
			return frameMs;
		if (_hideAt)
			return (*_hideAt > now) ? (*_hideAt - now) : 0;
		return std::nullopt;
	}

	Result Model::drag(float x, float y, uint64_t now)
	{
		const float dx = (x / _scale) - _dragX;
		const float oldLeft = _left;
		const float oldWidth = _width;
		switch (_drag)
		{
			case Drag::Move:
				if (canToggle() && ((y / _scale) - _dragY > 2 * barHeight))
				{
					_drag = Drag::None;
					armHide(now);
					return { true, true, Action::ToggleFullscreen };
				}
				setGeometry(_dragLeft + dx, _width);
				break;
			case Drag::ResizeLeft:
			{
				float left = _dragLeft + dx;
				float width = _dragWidth - dx;
				if (width < minWidth)
				{
					width = minWidth;
					left = _dragLeft + _dragWidth - width;
				}
				resize(left, width);
			}
			break;
			case Drag::ResizeRight:
				resize(_dragLeft, _dragWidth + dx);
				break;
			case Drag::None:
			default:
				return {};
		}
		_moved = _moved || !same(oldLeft, _left) || !same(oldWidth, _width);
		return { true, true };
	}

	float Model::hiddenOffset()
	{
		return barHeight - hiddenStrip;
	}

	bool Model::inside(float x, float y) const
	{
		if (!active())
			return false;
		const auto b = bounds();
		return (x >= b.x) && (x < b.x + b.w) && (y >= 0) && (y < b.y + b.h);
	}

	Button Model::buttonAt(float x, float y) const
	{
		const auto b = bounds();
		for (const auto button : _buttons)
		{
			if (buttonArea(button).contains(x - b.x, y - b.y))
				return button;
		}
		return Button::None;
	}

	Model::Drag Model::gripAt(float x, float y) const
	{
		if (buttonAt(x, y) != Button::None)
			return Drag::None;
		const auto b = bounds();
		const float grip = gripWidth * _scale;
		if (x - b.x <= grip)
			return Drag::ResizeLeft;
		if (x - b.x >= b.w - grip)
			return Drag::ResizeRight;
		return Drag::None;
	}

	bool Model::canToggle() const
	{
		return _fullscreen &&
		       (std::find(_buttons.begin(), _buttons.end(), Button::Restore) != _buttons.end());
	}

	void Model::place()
	{
		const float width = std::min(defaultWidth, _parentWidth);
		switch (_options.position)
		{
			case Position::Left:
				setGeometry(0, width);
				break;
			case Position::Right:
				setGeometry(_parentWidth - width, width);
				break;
			case Position::Center:
			default:
				setGeometry((_parentWidth - width) / 2, width);
				break;
		}
	}

	void Model::setGeometry(float left, float width)
	{
		_width = std::clamp(width, std::min(minWidth, _parentWidth), _parentWidth);
		_left = std::clamp(left, 0.0F, _parentWidth - _width);
	}

	void Model::resize(float left, float width)
	{
		width = std::max(width, minWidth);
		if (left < 0)
		{
			width += left;
			left = 0;
		}
		width = std::min(width, _parentWidth - left);
		if (width < minWidth)
			left = _parentWidth - minWidth;
		setGeometry(left, width);
	}

	void Model::slide(bool show, uint64_t now)
	{
		_target = show ? 0 : hiddenOffset();
		_lastTick = now;
		_hideAt.reset();
	}

	void Model::armHide(uint64_t now)
	{
		if (!_locked && same(_target, 0) && !hasPointer())
			_hideAt = now + hideDelayMs;
		else
			_hideAt.reset();
	}
} // namespace sdl::floatbar
