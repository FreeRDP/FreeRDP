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
#include <cassert>

#include <algorithm>
#include <atomic>
#include <thread>

#include "sdl_connection_dialog.hpp"
#include "sdl_ui_dialog.hpp"
#include "../sdl_utils.hpp"
#include "../sdl_context.hpp"

using sdl::ui::ButtonStyle;
using sdl::ui::DialogButton;
using sdl::ui::dialogButtonHeight;
using sdl::ui::dialogButtons;
using sdl::ui::dialogHeader;
using sdl::ui::dialogHeaderHeight;
using sdl::ui::Icon;
using sdl::ui::maxDialogHeight;
using sdl::ui::Tone;
using sdl::ui::Ui;
using sdl::ui::Window;
using sdl::ui::withAlpha;
namespace metrics = sdl::ui::metrics;

namespace
{
	constexpr float dialogWidth = 460.0f;
	constexpr float headerGap = 22.0f;
	constexpr Uint32 tickMs = 33;
	constexpr int buttonId = 1;

	/* a frame of the progress animation is on its way to the main loop */
	std::atomic<bool> s_tickQueued{ false };
} // namespace

/* "Please wait..." comes after an empty line, which is too much air in a small window */
static std::string compact(const std::string& msg)
{
	std::string out;
	bool lastBreak = true;
	for (const char c : msg)
	{
		if (c == '\r')
			continue;
		if (c == '\n')
		{
			if (!lastBreak)
				out += c;
			lastBreak = true;
			continue;
		}
		out += c;
		lastBreak = false;
	}
	while (!out.empty() && (out.back() == '\n'))
		out.pop_back();
	return out;
}

SDLConnectionDialog::SDLConnectionDialog(rdpContext* context) : _context(context)
{
	/* Nothing to hide yet: there is no window and no timer. Off the main thread hide()
	 * would only queue a discard event that can arrive after the first message was shown
	 * and tear it down again. */
}

SDLConnectionDialog::~SDLConnectionDialog()
{
	resetTimer();
	destroyWindow();
}

bool SDLConnectionDialog::setTitle(const char* fmt, ...)
{
	std::scoped_lock lock(_mux);
	va_list ap = {};
	va_start(ap, fmt);
	_title = print(fmt, ap);
	va_end(ap);

	return show(SdlConnectionDialogWrapper::MSG_NONE);
}

bool SDLConnectionDialog::showInfo(const char* fmt, ...)
{
	va_list ap = {};
	va_start(ap, fmt);
	auto rc = show(SdlConnectionDialogWrapper::MSG_INFO, fmt, ap);
	va_end(ap);
	return rc;
}

bool SDLConnectionDialog::showWarn(const char* fmt, ...)
{
	va_list ap = {};
	va_start(ap, fmt);
	auto rc = show(SdlConnectionDialogWrapper::MSG_WARN, fmt, ap);
	va_end(ap);
	return rc;
}

bool SDLConnectionDialog::showError(const char* fmt, ...)
{
	va_list ap = {};
	va_start(ap, fmt);
	auto rc = show(SdlConnectionDialogWrapper::MSG_ERROR, fmt, ap);
	va_end(ap);
	if (!rc)
		return rc;
	return setTimer();
}

bool SDLConnectionDialog::show()
{
	std::scoped_lock lock(_mux);
	return show(_type_active);
}

bool SDLConnectionDialog::hide()
{
	std::scoped_lock lock(_mux);
	return show(SdlConnectionDialogWrapper::MSG_DISCARD);
}

bool SDLConnectionDialog::running() const
{
	std::scoped_lock lock(_mux);
	return _running;
}

bool SDLConnectionDialog::updateMsg(SdlConnectionDialogWrapper::MsgType type)
{
	switch (type)
	{
		case SdlConnectionDialogWrapper::MSG_INFO:
		case SdlConnectionDialogWrapper::MSG_WARN:
		case SdlConnectionDialogWrapper::MSG_ERROR:
			_type_active = type;
			_wanted = true;
			if ((_suspended == 0) && !createWindow())
				return false;
			break;
		case SdlConnectionDialogWrapper::MSG_DISCARD:
			_wanted = false;
			resetTimer();
			destroyWindow();
			break;
		default:
			if (_window && _window->valid())
			{
				SDL_SetWindowTitle(_window->handle(), _title.c_str());
				if (draw())
					abort();
			}
			break;
	}
	return true;
}

void SDLConnectionDialog::setModal()
{
	if (!_window || !_window->valid())
		return;

	auto sdl = get_context(_context);
	auto first = sdl->getFirstWindow();
	if (!first)
		return;

	/* The session window comes after the dialog. Attach to it once it is there. */
	auto parent = first->window();
	if (!parent || (parent == _parent))
		return;
	_parent = parent;
	_window->setParent(parent);
	SDL_RaiseWindow(_window->handle());
}

void SDLConnectionDialog::resize()
{
	auto& ui = _window->ui();
	const float width = dialogWidth - 2.0f * metrics::padding;
	const float h = metrics::padding + dialogHeaderHeight(ui, _title, compact(_msg), width) +
	                headerGap + dialogButtonHeight + metrics::padding;
	_window->setSize(dialogWidth, std::min(h, maxDialogHeight()));
}

bool SDLConnectionDialog::draw()
{
	if (!_window || !_window->valid())
		return false;

	bool pressed = false;
	_window->frame(
	    [&](Ui& ui)
	    {
		    auto& p = ui.painter();
		    const auto& t = ui.theme();
		    const float x = metrics::padding;
		    const float width = ui.width() - 2.0f * metrics::padding;
		    const auto msg = compact(_msg);

		    Icon icon = Icon::None;
		    Tone tone = Tone::Accent;
		    const char* label = "Cancel";
		    switch (_type_active)
		    {
			    case SdlConnectionDialogWrapper::MSG_WARN:
				    icon = Icon::Warning;
				    tone = Tone::Warning;
				    break;
			    case SdlConnectionDialogWrapper::MSG_ERROR:
				    icon = Icon::Error;
				    tone = Tone::Danger;
				    label = "Close";
				    break;
			    default:
				    break;
		    }

		    float y = metrics::padding;
		    const float h = dialogHeader(ui, x, y, width, icon, tone, _title, msg);
		    if (icon == Icon::None)
		    {
			    /* still working: a ring that turns once a second */
			    const SDL_FPoint center = { x + 20.0f, y + 20.0f };
			    const SDL_FRect tile = { x, y, 40.0f, 40.0f };
			    p.fillRoundRect(tile, 10.0f, t.accentSubtle);
			    p.strokeRoundRect({ center.x - 10.0f, center.y - 10.0f, 20.0f, 20.0f }, 10.0f, 2.5f,
			                      withAlpha(t.accentText, 0x40));
			    const float turns = static_cast<float>((ui.now() - _since) % 1000) / 1000.0f;
			    p.spinner(center, 10.0f, 2.5f, turns, t.accentText);
		    }
		    y += h + headerGap;

		    const std::vector<DialogButton> buttons = { { buttonId, label,
			                                              ButtonStyle::Secondary } };
		    if (dialogButtons(ui, x, y, width, buttons))
			    pressed = true;
		    if (ui.takeKey(SDLK_ESCAPE) || ui.takeKey(SDLK_RETURN) || ui.takeKey(SDLK_KP_ENTER))
			    pressed = true;
	    });
	return pressed;
}

void SDLConnectionDialog::abort()
{
	freerdp_abort_connect_context(_context);
	std::ignore = sdl_push_quit();
}

bool SDLConnectionDialog::wait(bool ignoreRdpContext)
{
	while (running())
	{
		if (!ignoreRdpContext)
		{
			if (freerdp_shall_disconnect_context(_context))
				return false;
		}
		std::this_thread::yield();
	}
	return true;
}

bool SDLConnectionDialog::handle(const SDL_Event& event)
{
	switch (event.type)
	{
		case SDL_EVENT_USER_RETRY_DIALOG:
		{
			std::scoped_lock lock(_mux);
			s_tickQueued = false;
			auto type = static_cast<SdlConnectionDialogWrapper::MsgType>(event.user.code);
			return updateMsg(type);
		}
		case SDL_EVENT_QUIT:
		{
			std::scoped_lock lock(_mux);
			resetTimer();
			destroyWindow();
			return false;
		}
		default:
			break;
	}

	std::scoped_lock lock(_mux);
	if (!_window || !_window->valid())
		return false;

	const bool isWindowEvent =
	    (event.type >= SDL_EVENT_WINDOW_FIRST) && (event.type <= SDL_EVENT_WINDOW_LAST);
	if (isWindowEvent)
		setModal();

	if (!_window->dispatch(event))
		return false;

	if (event.type == SDL_EVENT_WINDOW_CLOSE_REQUESTED)
	{
		abort();
		return true;
	}

	/* the frame takes the input in, the one after it shows what the input changed */
	bool pressed = draw();
	if (!pressed && (_window->ui().timeout() == 0))
		pressed = draw();
	if (pressed)
		abort();
	return true;
}

bool SDLConnectionDialog::visible() const
{
	std::scoped_lock lock(_mux);
	if (!_window || !_window->valid())
		return false;

	auto flags = SDL_GetWindowFlags(_window->handle());
	return (flags & (SDL_WINDOW_HIDDEN | SDL_WINDOW_MINIMIZED)) == 0;
}

void SDLConnectionDialog::suspend()
{
	std::scoped_lock lock(_mux);
	_suspended++;
	destroyWindow();
}

void SDLConnectionDialog::resume()
{
	std::scoped_lock lock(_mux);
	if (_suspended > 0)
		_suspended--;
	if ((_suspended == 0) && _wanted)
		std::ignore = createWindow();
}

bool SDLConnectionDialog::createWindow()
{
	const bool fresh = !_window || !_window->valid();
	if (fresh)
	{
		_parent = nullptr;
		_since = SDL_GetTicks();
		_window = std::make_unique<Window>(_title, dialogWidth, 160.0f);
		if (!_window->valid())
		{
			_window.reset();
			return false;
		}
	}

	SDL_SetWindowTitle(_window->handle(), _title.c_str());
	resize();
	setModal();
	if (fresh)
		_window->show();

	/* only a connection in progress moves */
	const bool moving = (_type_active == SdlConnectionDialogWrapper::MSG_INFO);
	if (moving && (_ticker == 0))
		_ticker = SDL_AddTimer(tickMs, &SDLConnectionDialog::tick, nullptr);
	else if (!moving && (_ticker != 0))
	{
		SDL_RemoveTimer(_ticker);
		_ticker = 0;
	}

	std::ignore = draw();
	return true;
}

void SDLConnectionDialog::destroyWindow()
{
	if (_ticker != 0)
		SDL_RemoveTimer(_ticker);
	_ticker = 0;
	_window.reset();
	_parent = nullptr;
}

bool SDLConnectionDialog::show(SdlConnectionDialogWrapper::MsgType type, const char* fmt,
                               va_list ap)
{
	std::scoped_lock lock(_mux);
	_msg = print(fmt, ap);
	return show(type);
}

bool SDLConnectionDialog::show(SdlConnectionDialogWrapper::MsgType type)
{
	if (SDL_IsMainThread())
		return updateMsg(type);
	else
		return sdl_push_user_event(SDL_EVENT_USER_RETRY_DIALOG, type);
}

std::string SDLConnectionDialog::print(const char* fmt, va_list ap)
{
	int size = -1;
	std::string res;

	do
	{
		res.resize(128);
		if (size > 0)
			res.resize(WINPR_ASSERTING_INT_CAST(uint32_t, size));

		va_list copy = {};
		va_copy(copy, ap);
		WINPR_PRAGMA_DIAG_PUSH
		WINPR_PRAGMA_DIAG_IGNORED_FORMAT_NONLITERAL
		size = vsnprintf(res.data(), res.size(), fmt, copy);
		WINPR_PRAGMA_DIAG_POP
		va_end(copy);

	} while ((size > 0) && (static_cast<size_t>(size) > res.size()));

	return res;
}

bool SDLConnectionDialog::setTimer(Uint32 timeoutMS)
{
	std::scoped_lock lock(_mux);
	resetTimer();

	_timer = SDL_AddTimer(timeoutMS, &SDLConnectionDialog::timeout, this);
	_running = true;
	return true;
}

void SDLConnectionDialog::resetTimer()
{
	if (_running)
		SDL_RemoveTimer(_timer);
	_running = false;
}

Uint32 SDLConnectionDialog::timeout(void* pvthis, [[maybe_unused]] SDL_TimerID timerID,
                                    [[maybe_unused]] Uint32 intervalMS)
{
	auto self = static_cast<SDLConnectionDialog*>(pvthis);
	std::ignore = self->hide();
	self->_running = false;
	return 0;
}

Uint32 SDLConnectionDialog::tick([[maybe_unused]] void* unused,
                                 [[maybe_unused]] SDL_TimerID timerID, Uint32 intervalMS)
{
	/* One frame at a time: when the main thread is busy the ticks do not pile up. */
	if (!s_tickQueued.exchange(true))
		std::ignore =
		    sdl_push_user_event(SDL_EVENT_USER_RETRY_DIALOG, SdlConnectionDialogWrapper::MSG_NONE);
	return intervalMS;
}
