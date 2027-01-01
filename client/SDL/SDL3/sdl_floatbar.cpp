/**
 * FreeRDP: A Remote Desktop Protocol Implementation
 * SDL Client: the floatbar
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
#include <cmath>
#include <string>
#include <tuple>
#include <utility>

#include <freerdp/client.h>
#include <freerdp/log.h>

#include "sdl_floatbar.hpp"
#include "sdl_context.hpp"
#include "sdl_utils.hpp"
#include "sdl_window.hpp"
#include "dialogs/res/sdl3_resource_manager.hpp"

#define TAG CLIENT_TAG("SDL.floatbar")

using sdl::floatbar::Action;
using sdl::floatbar::Button;
using sdl::floatbar::Cursor;
using sdl::floatbar::Model;

static Uint32 SDLCALL onTimer(WINPR_ATTR_UNUSED void* userdata, SDL_TimerID timerID,
                              WINPR_ATTR_UNUSED Uint32 interval)
{
	if (!sdl_push_user_event(SDL_EVENT_USER_FLOATBAR, static_cast<Sint32>(timerID)))
		WLog_WARN(TAG, "the floatbar's timer event was not pushed");
	return 0;
}

static float pixelDensity(const SdlWindow& window)
{
	const float density = SDL_GetWindowPixelDensity(window.window());
	return (density > 0) ? density : 1.0F;
}

SdlFloatbar::SdlFloatbar(SdlContext* sdl) : _sdl(sdl)
{
	WINPR_ASSERT(_sdl);
}

SdlFloatbar::~SdlFloatbar()
{
	cleanup();
}

void SdlFloatbar::cleanup()
{
	_model.reset();
	_cursor = Cursor::Session;
	_swallowed = 0;
	_finger.reset();
	schedule();
	SDL_DestroyCursor(_arrow);
	SDL_DestroyCursor(_resize);
	_arrow = nullptr;
	_resize = nullptr;
}

void SdlFloatbar::init(const rdpSettings* settings, const std::string& title, bool fullscreen)
{
	cleanup();

	const auto options =
	    sdl::floatbar::Options::from(freerdp_settings_get_uint32(settings, FreeRDP_Floatbar));
	if (!options.enabled || freerdp_settings_get_bool(settings, FreeRDP_RemoteApplicationMode))
		return;

	_arrow = SDL_CreateSystemCursor(SDL_SYSTEM_CURSOR_DEFAULT);
	_resize = SDL_CreateSystemCursor(SDL_SYSTEM_CURSOR_EW_RESIZE);

	_title = title;
	_model = std::make_unique<Model>(options,
	                                 freerdp_settings_get_bool(settings, FreeRDP_ToggleFullscreen),
	                                 fullscreen, SDL_GetTicks());
	schedule();
}

void SdlFloatbar::setFullscreen(bool fullscreen)
{
	if (!_model)
		return;
	_model->setFullscreen(fullscreen, SDL_GetTicks());
	updateCursor();
	schedule();
}

void SdlFloatbar::sync(const SdlWindow& window)
{
	if (!_model)
		return;
	_model->setScale(SDL_GetWindowDisplayScale(window.window()));
	int w = 0;
	int h = 0;
	if (SDL_GetWindowSizeInPixels(window.window(), &w, &h))
		_model->setParentWidth(static_cast<float>(w));
}

const Model* SdlFloatbar::model() const
{
	return _model.get();
}

const std::string& SdlFloatbar::title() const
{
	return _title;
}

bool SdlFloatbar::handleEvent(const SDL_MouseMotionEvent& ev)
{
	auto window = target(ev.windowID);
	if (!window)
		return false;
	const float d = pixelDensity(*window);
	return apply(*window, _model->motion(ev.x * d, ev.y * d, ev.state != 0, SDL_GetTicks()));
}

bool SdlFloatbar::handleEvent(const SDL_MouseButtonEvent& ev)
{
	auto window = target(ev.windowID);
	bool consumed = window && _model->hasPointer();
	if (window && (ev.button == SDL_BUTTON_LEFT))
	{
		const float d = pixelDensity(*window);
		const float x = ev.x * d;
		const float y = ev.y * d;
		if (!ev.down)
			consumed = apply(*window, _model->release(x, y, SDL_GetTicks()));
		else
			consumed =
			    apply(*window, (ev.clicks == 2) ? _model->secondPress(x, y) : _model->press(x, y));
	}

	const auto mask = SDL_BUTTON_MASK(ev.button);
	if (ev.down)
	{
		_swallowed = consumed ? (_swallowed | mask) : (_swallowed & ~mask);
		return consumed;
	}
	const bool swallowed = (_swallowed & mask) != 0;
	_swallowed &= ~mask;
	return swallowed;
}

bool SdlFloatbar::handleEvent(const SDL_MouseWheelEvent& ev)
{
	return target(ev.windowID) && _model->hasPointer();
}

bool SdlFloatbar::handleEvent(const SDL_TouchFingerEvent& ev)
{
	auto window = target(ev.windowID);
	if (!window)
		return false;
	if (_finger ? (*_finger != ev.fingerID) : (ev.type != SDL_EVENT_FINGER_DOWN))
		return false;

	int w = 0;
	int h = 0;
	if (!SDL_GetWindowSizeInPixels(window->window(), &w, &h))
		return false;
	const float x = ev.x * static_cast<float>(w);
	const float y = ev.y * static_cast<float>(h);
	const auto now = SDL_GetTicks();
	switch (ev.type)
	{
		case SDL_EVENT_FINGER_DOWN:
			std::ignore = apply(*window, _model->motion(x, y, false, now));
			if (!apply(*window, _model->press(x, y)))
				return false;
			_finger = ev.fingerID;
			return true;
		case SDL_EVENT_FINGER_MOTION:
			std::ignore = apply(*window, _model->motion(x, y, true, now));
			return true;
		case SDL_EVENT_FINGER_UP:
			std::ignore = apply(*window, _model->release(x, y, now));
			std::ignore = apply(*window, _model->leave(now));
			break;
		default:
			std::ignore = apply(*window, _model->cancel(now));
			break;
	}
	_finger.reset();
	return true;
}

void SdlFloatbar::pointerLeft(SDL_WindowID id)
{
	auto window = target(id);
	if (window && _model->hasPointer())
		std::ignore = apply(*window, _model->leave(SDL_GetTicks()));
}

void SdlFloatbar::update(SDL_TimerID timer)
{
	if (timer == _timer)
		_timer = 0;
	auto window = _model ? _sdl->floatbarWindow() : nullptr;
	if (!window)
		return;
	sync(*window);
	if (_model->tick(SDL_GetTicks()))
		_sdl->present(*window);
	schedule();
}

bool SdlFloatbar::ownsCursor() const
{
	return _model && (_cursor != Cursor::Session);
}

bool SdlFloatbar::applyCursor() const
{
	auto cursor = (_cursor == Cursor::ResizeHorizontal) ? _resize : _arrow;
	return cursor && SDL_SetCursor(cursor) && SDL_ShowCursor();
}

SdlWindow* SdlFloatbar::target(SDL_WindowID id)
{
	auto window = _model ? _sdl->floatbarWindow() : nullptr;
	/* a pointer the server hides and moves relatively is the session's alone */
	if (!window || (freerdp_client_use_relative_mouse_events(_sdl->common()) && !_sdl->hasCursor()))
		return nullptr;
	if (window->id() != id)
	{
		if (_model->hasPointer())
			std::ignore = apply(*window, _model->leave(SDL_GetTicks()));
		return nullptr;
	}
	sync(*window);
	return window;
}

bool SdlFloatbar::apply(SdlWindow& window, const sdl::floatbar::Result& result)
{
	if (result.redraw)
		_sdl->present(window);

	bool rc = true;
	switch (result.action)
	{
		case Action::Minimize:
			rc = _sdl->setMinimized();
			break;
		case Action::ToggleFullscreen:
			rc = _sdl->toggleFullscreen();
			break;
		case Action::Close:
			rc = _sdl->abortConnect();
			break;
		case Action::None:
		default:
			break;
	}
	if (!rc)
		WLog_WARN(TAG, "the floatbar's action failed");

	updateCursor();
	schedule();
	return result.consumed;
}

void SdlFloatbar::updateCursor()
{
	const auto cursor = _model ? _model->cursor() : Cursor::Session;
	if (cursor == std::exchange(_cursor, cursor))
		return;
	if (!_sdl->restoreCursor())
		WLog_WARN(TAG, "the cursor could not be set");
}

void SdlFloatbar::schedule()
{
	const auto now = SDL_GetTicks();
	const auto next = _model ? _model->nextTick(now) : std::nullopt;
	/* long overdue: its event got lost (dialogs take the events while they show) */
	if (_timer && (now > _timerDue + 250))
		_timer = 0;
	/* a pending timer that is due first stays: rearming it on each motion would starve it */
	if (_timer && next && (_timerDue <= now + *next))
		return;
	if (_timer)
		std::ignore = SDL_RemoveTimer(_timer);
	_timer = 0;
	if (!next)
		return;
	const auto delay = std::max<uint64_t>(*next, 1);
	_timerDue = now + delay;
	_timer = SDL_AddTimer(static_cast<Uint32>(delay), onTimer, nullptr);
}

static std::string iconName(const Model& bar, Button button)
{
	std::string name;
	switch (button)
	{
		case Button::Lock:
			name = bar.locked() ? "lock" : "unlock";
			break;
		case Button::Minimize:
			name = "minimize";
			break;
		case Button::Restore:
			name = bar.fullscreen() ? "restore" : "maximize";
			break;
		case Button::Close:
			name = "close";
			break;
		case Button::None:
		default:
			return {};
	}
	if (bar.hovered() == button)
		name += "_active";
	return name;
}

/* text cut to width pixels, with an ellipsis when it was cut */
static std::string fit(TTF_Font* font, const std::string& text, int width)
{
	int measured = 0;
	size_t length = 0;
	if (!TTF_MeasureString(font, text.c_str(), text.size(), width, &measured, &length) ||
	    (length >= text.size()))
		return text;

	std::string ellipsis = "\xE2\x80\xA6";
	int ellipsisWidth = 0;
	std::ignore =
	    TTF_GetStringSize(font, ellipsis.c_str(), ellipsis.size(), &ellipsisWidth, nullptr);
	/* a max_width of 0 measures without a limit */
	const int room = width - ellipsisWidth;
	if ((room <= 0) ||
	    !TTF_MeasureString(font, text.c_str(), text.size(), room, &measured, &length))
		return ellipsis;
	return text.substr(0, length) + ellipsis;
}

SdlFloatbarPainter::SdlFloatbarPainter(SDL_Renderer* renderer)
    : _renderer(renderer), _engine(TTF_CreateRendererTextEngine(renderer))
{
	WINPR_ASSERT(_renderer);
	if (!_engine)
		WLog_WARN(TAG, "TTF_CreateRendererTextEngine: %s", SDL_GetError());
}

SdlFloatbarPainter::~SdlFloatbarPainter()
{
	for (auto& entry : _icons)
		SDL_DestroyTexture(entry.second);
	if (_text)
		TTF_DestroyText(_text);
	if (_font)
		TTF_CloseFont(_font);
	if (_engine)
		TTF_DestroyRendererTextEngine(_engine);
}

void SdlFloatbarPainter::draw(const Model& bar, const std::string& title)
{
	if (!bar.active())
		return;

	SDL_BlendMode mode = SDL_BLENDMODE_NONE;
	SDL_Color color{};
	std::ignore = SDL_GetRenderDrawBlendMode(_renderer, &mode);
	std::ignore = SDL_GetRenderDrawColor(_renderer, &color.r, &color.g, &color.b, &color.a);
	std::ignore = SDL_SetRenderDrawBlendMode(_renderer, SDL_BLENDMODE_BLEND);

	const auto b = bar.bounds();
	drawBackground(b, bar.scale());
	drawTitle(bar, title);
	for (const auto button : bar.buttons())
	{
		const auto a = bar.buttonArea(button);
		const SDL_FRect dst{ b.x + a.x, b.y + a.y, a.w, a.h };
		auto texture = icon(iconName(bar, button));
		if (texture)
			std::ignore = SDL_RenderTexture(_renderer, texture, nullptr, &dst);
	}

	std::ignore = SDL_SetRenderDrawBlendMode(_renderer, mode);
	std::ignore = SDL_SetRenderDrawColor(_renderer, color.r, color.g, color.b, color.a);
}

/* wfreerdp's trapezoid: a vertical gradient with a shadow along the sides and the bottom */
void SdlFloatbarPainter::drawBackground(const sdl::floatbar::Rect& b, float scale)
{
	const SDL_FColor top{ 117 / 255.0F, 154 / 255.0F, 198 / 255.0F, 1.0F };
	const SDL_FColor bottom{ 6 / 255.0F, 55 / 255.0F, 120 / 255.0F, 1.0F };
	const float right = b.x + b.w;
	const float base = b.y + b.h;
	const std::array<SDL_Vertex, 4> vertices = { SDL_Vertex{ { b.x, b.y }, top, {} },
		                                         SDL_Vertex{ { right, b.y }, top, {} },
		                                         SDL_Vertex{ { right - b.h, base }, bottom, {} },
		                                         SDL_Vertex{ { b.x + b.h, base }, bottom, {} } };
	const std::array<int, 6> indices = { 0, 1, 2, 0, 2, 3 };
	std::ignore = SDL_RenderGeometry(_renderer, nullptr, vertices.data(), vertices.size(),
	                                 indices.data(), indices.size());

	const float s = scale;
	const std::array<SDL_FPoint, 4> outer = { SDL_FPoint{ b.x, b.y },
		                                      { b.x + b.h - s, base - s },
		                                      { right - b.h, base - s },
		                                      { right, b.y - s } };
	const std::array<SDL_FPoint, 4> inner = { SDL_FPoint{ b.x + s, b.y },
		                                      { b.x + b.h - s, base - (2 * s) },
		                                      { right - b.h, base - (2 * s) },
		                                      { right - s, b.y - s } };
	std::ignore = SDL_SetRenderDrawColor(_renderer, 71, 71, 71, 0xFF);
	std::ignore = SDL_RenderLines(_renderer, outer.data(), outer.size());
	std::ignore = SDL_SetRenderDrawColor(_renderer, 107, 141, 184, 0xFF);
	std::ignore = SDL_RenderLines(_renderer, inner.data(), inner.size());
}

void SdlFloatbarPainter::drawTitle(const Model& bar, const std::string& title)
{
	const auto b = bar.bounds();
	const auto area = bar.titleArea();
	if ((area.w <= 0) || !prepareTitle(title, area.w, bar.scale()))
		return;

	int w = 0;
	int h = 0;
	if (!TTF_GetTextSize(_text, &w, &h))
		return;
	const float x = b.x + area.x + ((area.w - static_cast<float>(w)) / 2);
	const float y = b.y + ((b.h - static_cast<float>(h)) / 2);
	std::ignore = TTF_DrawRendererText(_text, std::round(x), std::round(y));
}

bool SdlFloatbarPainter::prepareTitle(const std::string& title, float width, float scale)
{
	const auto key = title + "\n" + std::to_string(width) + "\n" + std::to_string(scale);
	if (_text && (key == _textKey))
		return true;
	if (!_engine)
		return false;

	constexpr float points = 12.0F;
	if (!_font)
	{
		if (_fontFailed)
			return false;
		auto ops = SDL3ResourceManager::get(SDLResourceManager::typeFonts(),
		                                    "OpenSans-VariableFont_wdth,wght.ttf");
		_font = ops ? TTF_OpenFontIO(ops, true, points * scale) : nullptr;
		if (!_font)
		{
			WLog_WARN(TAG, "the floatbar font could not be loaded: %s", SDL_GetError());
			_fontFailed = true;
			return false;
		}
	}
	else if (std::fabs(scale - _fontScale) > 0.001F)
		std::ignore = TTF_SetFontSize(_font, points * scale);
	_fontScale = scale;

	if (_text)
		TTF_DestroyText(_text);
	const auto shown = fit(_font, title, static_cast<int>(width));
	_text = TTF_CreateText(_engine, _font, shown.c_str(), shown.size());
	if (!_text)
		return false;
	std::ignore = TTF_SetTextColor(_text, 0xFF, 0xFF, 0xFF, 0xFF);
	_textKey = key;
	return true;
}

SDL_Texture* SdlFloatbarPainter::icon(const std::string& name)
{
	if (name.empty())
		return nullptr;
	auto it = _icons.find(name);
	if (it != _icons.end())
		return it->second;

	SDL_Texture* texture = nullptr;
	auto io =
	    SDL3ResourceManager::get(SDLResourceManager::typeImages(), "floatbar_" + name + ".bmp");
	auto surface = io ? SDL_LoadBMP_IO(io, true) : nullptr;
	if (surface)
	{
		texture = SDL_CreateTextureFromSurface(_renderer, surface);
		SDL_DestroySurface(surface);
	}
	if (!texture)
		WLog_WARN(TAG, "the floatbar icon %s could not be loaded: %s", name.c_str(),
		          SDL_GetError());
	_icons.emplace(name, texture);
	return texture;
}
