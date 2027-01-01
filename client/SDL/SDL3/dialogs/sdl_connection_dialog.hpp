/**
 * FreeRDP: A Remote Desktop Protocol Implementation
 * SDL Client helper dialogs
 *
 * Copyright 2023 Armin Novak <armin.novak@thincast.com>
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
#include <mutex>
#include <string>

#include <SDL3/SDL.h>

#include "sdl_connection_dialog_wrapper.hpp"
#include "sdl_ui.hpp"

/** The window that tells how the connection is coming along and what went wrong with it.
 * It does not run a loop of its own: the main loop hands it every event. */
class SDLConnectionDialog
{
  public:
	explicit SDLConnectionDialog(rdpContext* context);
	SDLConnectionDialog(const SDLConnectionDialog& other) = delete;
	SDLConnectionDialog(const SDLConnectionDialog&& other) = delete;
	~SDLConnectionDialog();

	SDLConnectionDialog& operator=(const SDLConnectionDialog& other) = delete;
	SDLConnectionDialog& operator=(SDLConnectionDialog&& other) = delete;

	WINPR_ATTR_FORMAT_ARG(2, 3)
	[[nodiscard]] bool setTitle(WINPR_FORMAT_ARG const char* fmt, ...);
	WINPR_ATTR_FORMAT_ARG(2, 3)
	[[nodiscard]] bool showInfo(WINPR_FORMAT_ARG const char* fmt, ...);
	WINPR_ATTR_FORMAT_ARG(2, 3)
	[[nodiscard]] bool showWarn(WINPR_FORMAT_ARG const char* fmt, ...);
	WINPR_ATTR_FORMAT_ARG(2, 3)
	[[nodiscard]] bool showError(WINPR_FORMAT_ARG const char* fmt, ...);

	[[nodiscard]] bool show();
	[[nodiscard]] bool hide();

	[[nodiscard]] bool running() const;
	[[nodiscard]] bool wait(bool ignoreRdpContextQuit = false);

	[[nodiscard]] bool handle(const SDL_Event& event);

	[[nodiscard]] bool visible() const;

	/** SDL's thread: take the window away while another dialog asks something, and bring it
	 * back afterwards if the connection still has something to show. What the session says
	 * meanwhile is kept, so a connection that is made while the other dialog closes does not
	 * get its progress back. */
	void suspend();
	void resume();

  private:
	[[nodiscard]] bool createWindow();
	void destroyWindow();

	[[nodiscard]] bool updateMsg(SdlConnectionDialogWrapper::MsgType type);
	void setModal();
	void resize();
	/** Draw a frame. @return true when the button was pressed */
	[[nodiscard]] bool draw();
	void abort();

	[[nodiscard]] bool show(SdlConnectionDialogWrapper::MsgType type, const char* fmt, va_list ap);
	[[nodiscard]] bool show(SdlConnectionDialogWrapper::MsgType type);

	[[nodiscard]] static std::string print(const char* fmt, va_list ap);
	[[nodiscard]] bool setTimer(Uint32 timeoutMS = 15000);
	void resetTimer();

	[[nodiscard]] static Uint32 timeout(void* pvthis, SDL_TimerID timerID, Uint32 intervalMS);
	[[nodiscard]] static Uint32 tick(void* unused, SDL_TimerID timerID, Uint32 intervalMS);

	rdpContext* _context = nullptr;
	mutable std::mutex _mux;
	std::string _title;
	std::string _msg;
	SdlConnectionDialogWrapper::MsgType _type_active = SdlConnectionDialogWrapper::MSG_NONE;
	SDL_TimerID _timer = 0;
	SDL_TimerID _ticker = 0;
	bool _running = false;
	bool _wanted = false;
	int _suspended = 0;
	std::unique_ptr<sdl::ui::Window> _window;
	SDL_Window* _parent = nullptr;
	Uint64 _since = 0;
};
