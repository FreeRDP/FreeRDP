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

#pragma once

#include <map>
#include <memory>
#include <optional>
#include <string>

#include <SDL3/SDL.h>
#include <SDL3_ttf/SDL_ttf.h>

#include <freerdp/settings.h>

#include "sdl_floatbar_model.hpp"

class SdlContext;
class SdlWindow;

/** The bar of /floatbar on the primary monitor's window, drawn over the session. SDL's thread
 * only. */
class SdlFloatbar
{
  public:
	explicit SdlFloatbar(SdlContext* sdl);
	SdlFloatbar(const SdlFloatbar& other) = delete;
	SdlFloatbar(SdlFloatbar&& other) = delete;
	~SdlFloatbar();
	SdlFloatbar& operator=(const SdlFloatbar& other) = delete;
	SdlFloatbar& operator=(SdlFloatbar&& other) = delete;

	void init(const rdpSettings* settings, const std::string& title, bool fullscreen);
	/** before SDL_Quit */
	void cleanup();
	void setFullscreen(bool fullscreen);
	void sync(const SdlWindow& window);

	/** nullptr when there is no bar */
	[[nodiscard]] const sdl::floatbar::Model* model() const;
	[[nodiscard]] const std::string& title() const;

	/** @return true when the event was the bar's and not the session's */
	[[nodiscard]] bool handleEvent(const SDL_MouseMotionEvent& ev);
	[[nodiscard]] bool handleEvent(const SDL_MouseButtonEvent& ev);
	[[nodiscard]] bool handleEvent(const SDL_MouseWheelEvent& ev);
	[[nodiscard]] bool handleEvent(const SDL_TouchFingerEvent& ev);
	void pointerLeft(SDL_WindowID id);

	/** on SDL_EVENT_USER_FLOATBAR from timer */
	void update(SDL_TimerID timer);

	[[nodiscard]] bool ownsCursor() const;
	[[nodiscard]] bool applyCursor() const;

  private:
	[[nodiscard]] SdlWindow* target(SDL_WindowID id);
	[[nodiscard]] bool apply(SdlWindow& window, const sdl::floatbar::Result& result);
	void updateCursor();
	void schedule();

	SdlContext* _sdl;
	std::unique_ptr<sdl::floatbar::Model> _model;
	std::string _title;
	SDL_TimerID _timer = 0;
	Uint64 _timerDue = 0;
	/* buttons whose press was the bar's: their release is too */
	SDL_MouseButtonFlags _swallowed = 0;
	/* the finger whose touch began on the bar: its gesture is the bar's */
	std::optional<SDL_FingerID> _finger;
	sdl::floatbar::Cursor _cursor = sdl::floatbar::Cursor::Session;
	SDL_Cursor* _arrow = nullptr;
	SDL_Cursor* _resize = nullptr;
};

/** Draws the floatbar with one window's renderer; the window owns it and frees it before its
 * renderer. */
class SdlFloatbarPainter
{
  public:
	explicit SdlFloatbarPainter(SDL_Renderer* renderer);
	SdlFloatbarPainter(const SdlFloatbarPainter& other) = delete;
	SdlFloatbarPainter(SdlFloatbarPainter&& other) = delete;
	~SdlFloatbarPainter();
	SdlFloatbarPainter& operator=(const SdlFloatbarPainter& other) = delete;
	SdlFloatbarPainter& operator=(SdlFloatbarPainter&& other) = delete;

	void draw(const sdl::floatbar::Model& bar, const std::string& title);

  private:
	void drawBackground(const sdl::floatbar::Rect& b, float scale);
	void drawTitle(const sdl::floatbar::Model& bar, const std::string& title);
	[[nodiscard]] bool prepareTitle(const std::string& title, float width, float scale);
	[[nodiscard]] SDL_Texture* icon(const std::string& name);

	SDL_Renderer* _renderer;
	TTF_TextEngine* _engine = nullptr;
	TTF_Font* _font = nullptr;
	TTF_Text* _text = nullptr;
	std::string _textKey;
	float _fontScale = 0;
	bool _fontFailed = false;
	std::map<std::string, SDL_Texture*> _icons;
};
