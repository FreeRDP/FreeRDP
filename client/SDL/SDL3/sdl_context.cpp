/**
 * FreeRDP: A Remote Desktop Protocol Implementation
 * SDL Client
 *
 * Copyright 2022 Armin Novak <armin.novak@thincast.com>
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
#include <cfloat>

#include "sdl_context.hpp"
#include "sdl_config.hpp"
#include "sdl_channels.hpp"
#include "sdl_input_mapping.hpp"
#include "sdl_monitor.hpp"
#include "sdl_display_offsets.hpp"
#include "sdl_pointer.hpp"
#include "sdl_touch.hpp"
#include "sdl_prefs.hpp"
#include "sdl_utils.hpp"

#include <sdl_common_utils.hpp>
#include <scoped_guard.hpp>

#include "dialogs/sdl_dialogs.hpp"
#include "sdl_render_service.hpp"

#include <freerdp/client/aad_helper.h>
#include <freerdp/client/geometry.h>
#include <freerdp/gdi/gdi.h>
#include <freerdp/client/monitor.h>

static constexpr auto sdl_allow_screensaver = "sdl-allow-screensaver";
static constexpr auto sdl_connection_dialog = "sdl-connection-dialog";
static constexpr auto sdl_info = "sdl-info";

SdlContext::SdlContext(rdpContext* context)
    : _context(context), _log(WLog_Get(CLIENT_TAG("SDL"))), _cursor(nullptr, sdl_Pointer_FreeCopy),
      _rdpThreadRunning(false), _primary(nullptr, SDL_DestroySurface), _disp(this), _input(this),
      _clip(this), _rail(this), _dialog(_log)
{
	WINPR_ASSERT(context);
	setMetadata();

	auto instance = _context->instance;
	WINPR_ASSERT(instance);

	instance->PreConnect = preConnect;
	instance->PostConnect = postConnect;
	instance->PostDisconnect = postDisconnect;
	instance->PostFinalDisconnect = postFinalDisconnect;
	instance->AuthenticateEx = sdl_authenticate_ex;
	instance->VerifyCertificateEx = sdl_verify_certificate_ex;
	instance->VerifyChangedCertificateEx = sdl_verify_changed_certificate_ex;
	instance->LogonErrorInfo = sdl_logon_error_info;
	instance->PresentGatewayMessage = sdl_present_gateway_message;
	instance->ChooseSmartcard = sdl_choose_smartcard;
	instance->RetryDialog = sdl_retry_dialog;
	instance->GetAccessToken = client_failsafe_get_access_token;

	/* TODO: Client display set up */

	_args.push_back({ sdl_allow_screensaver, COMMAND_LINE_VALUE_BOOL, nullptr, BoolValueFalse,
	                  nullptr, -1, nullptr,
	                  "Allow local screensaver to activate (default: on for RemoteApp)" });
	_args.push_back({ sdl_connection_dialog, COMMAND_LINE_VALUE_BOOL, nullptr, BoolValueTrue,
	                  nullptr, -1, nullptr, "the connection dialog with progress and errors" });
	_args.push_back({ sdl_info, COMMAND_LINE_VALUE_BOOL, nullptr, BoolValueFalse, nullptr, -1,
	                  nullptr,
	                  "the stats and info overlay from the start (its hotkey SDL_Info, default "
	                  "<modifier>+I, shows and hides it)" });

	/* Push a null element used as abort when iterating the array */
	_args.push_back({ nullptr, 0, nullptr, nullptr, nullptr, -1, nullptr, nullptr });

	const WINDOW_INFO_SOURCE source = { this, windowInfoGet, windowInfoSessionType };
	_context->windowInfoService = freerdp_client_window_info_service_new(&source);
	if (!_context->windowInfoService)
		WLog_Print(_log, WLOG_WARN, "no window info service: channels won't know our windows");
	_context->bitmapRenderService = sdl_render_service_new(this);
	if (!_context->bitmapRenderService)
		WLog_Print(_log, WLOG_WARN, "no bitmap render service: no redirected video");
}

SdlContext::~SdlContext()
{
	/* the channels, freed after us, may still hold the services */
	if (_context->windowInfoService)
	{
		freerdp_client_window_info_service_detach(_context->windowInfoService);
		_context->windowInfoService->Release();
		_context->windowInfoService = nullptr;
	}
	if (_context->bitmapRenderService)
	{
		sdl_render_service_detach(_context->bitmapRenderService);
		_context->bitmapRenderService->Release();
		_context->bitmapRenderService = nullptr;
	}
	/* renderers the channels didn't remove */
	std::scoped_lock lock(_rendererLock);
	for (auto& kv : _renderers)
	{
		if (kv.second.callback)
			kv.second.callback->Release();
	}
	_renderers.clear();
}

std::optional<bool> SdlContext::allowScreenSaver() const
{
	return _allowScreenSaver;
}

void SdlContext::setHasCursor(bool val)
{
	this->_cursor_visible = val;
}

bool SdlContext::hasCursor() const
{
	return _cursor_visible;
}

void SdlContext::setMetadata()
{
	auto wmclass = freerdp_settings_get_string(_context->settings, FreeRDP_WmClass);
	if (!wmclass || (strlen(wmclass) == 0))
		wmclass = SDL_CLIENT_UUID;

	SDL_SetAppMetadataProperty(SDL_PROP_APP_METADATA_IDENTIFIER_STRING, wmclass);
#if !defined(__APPLE__)
	/* On macOS SDL names the application menu (About, Hide, Quit) after this. Leave it unset
	 * so SDL takes CFBundleName from the bundle's Info.plist, the name the user sees in the
	 * Dock and Finder. */
	SDL_SetAppMetadataProperty(SDL_PROP_APP_METADATA_NAME_STRING, SDL_CLIENT_NAME);
#endif
	SDL_SetAppMetadataProperty(SDL_PROP_APP_METADATA_VERSION_STRING, SDL_CLIENT_VERSION);
	SDL_SetAppMetadataProperty(SDL_PROP_APP_METADATA_CREATOR_STRING, SDL_CLIENT_VENDOR);
	SDL_SetAppMetadataProperty(SDL_PROP_APP_METADATA_COPYRIGHT_STRING, SDL_CLIENT_COPYRIGHT);
	SDL_SetAppMetadataProperty(SDL_PROP_APP_METADATA_URL_STRING, SDL_CLIENT_URL);
	SDL_SetAppMetadataProperty(SDL_PROP_APP_METADATA_TYPE_STRING, SDL_CLIENT_TYPE);
}

int SdlContext::start()
{
	_thread = std::thread(rdpThreadRun, this);
	return 0;
}

int SdlContext::join()
{
	/* We do not want to use freerdp_abort_connect_context here.
	 * It would change the exit code and we do not want that. */
	HANDLE event = freerdp_abort_event(context());
	if (!SetEvent(event))
		return -1;

	_thread.join();
	return 0;
}

void SdlContext::cleanup()
{
	_rail.cleanup();
	std::unique_lock lock(_critical);
	_floatbar.cleanup();
	_windows.clear();
	_dialog.destroy();
	_primary.reset();
}

bool SdlContext::shallAbort(bool ignoreDialogs)
{
	std::unique_lock lock(_critical);
	if (freerdp_shall_disconnect_context(context()))
	{
		if (ignoreDialogs)
			return true;
		if (_rdpThreadRunning)
			return false;
		return !getDialog().isRunning();
	}
	return false;
}

/* Called before a connection is established.
 * Set all configuration options to support and load channels here. */
BOOL SdlContext::preConnect(freerdp* instance)
{
	WINPR_ASSERT(instance);
	WINPR_ASSERT(instance->context);

	auto sdl = get_context(instance->context);

	auto settings = instance->context->settings;
	WINPR_ASSERT(settings);

	if (!freerdp_settings_set_bool(settings, FreeRDP_CertificateCallbackPreferPEM, TRUE))
		return FALSE;

	/* Optional OS identifier sent to server */
	if (!freerdp_settings_set_uint32(settings, FreeRDP_OsMajorType, OSMAJORTYPE_UNIX))
		return FALSE;
	if (!freerdp_settings_set_uint32(settings, FreeRDP_OsMinorType, OSMINORTYPE_NATIVE_SDL))
		return FALSE;
	/* OrderSupport is initialized at this point.
	 * Only override it if you plan to implement custom order
	 * callbacks or deactivate certain features. */
	/* Register the channel listeners.
	 * They are required to set up / tear down channels if they are loaded. */
	if (PubSub_SubscribeChannelConnected(instance->context->pubSub,
	                                     sdl_OnChannelConnectedEventHandler) < 0)
		return FALSE;
	if (PubSub_SubscribeChannelDisconnected(instance->context->pubSub,
	                                        sdl_OnChannelDisconnectedEventHandler) < 0)
		return FALSE;
	if (PubSub_SubscribeUserNotification(instance->context->pubSub,
	                                     sdl_OnUserNotificationEventHandler) < 0)
		return FALSE;

	if (!freerdp_settings_get_bool(settings, FreeRDP_AuthenticationOnly))
	{
		UINT32 maxWidth = 0;
		UINT32 maxHeight = 0;

		if (!sdl_detect_monitors(sdl, &maxWidth, &maxHeight))
			return FALSE;

		/* The server takes the scale of a single monitor from the core data only, so put the
		 * display scale there too. Otherwise the session starts at 100% and is redone once the
		 * display channel sends the layout.
		 * Only when the session covers whole displays: a window of a fixed /size is sized in
		 * pixels, so at the display's scale everything in it would be twice as big. */
		const auto overrides = freerdp_settings_get_uint64(settings, FreeRDP_MonitorOverrideFlags);
		const bool coversDisplays = freerdp_settings_get_bool(settings, FreeRDP_Fullscreen) ||
		                            freerdp_settings_get_bool(settings, FreeRDP_UseMultimon);
		if (coversDisplays && ((overrides & FREERDP_MONITOR_OVERRIDE_DESKTOP_SCALE) == 0) &&
		    !freerdp_settings_get_bool(settings, FreeRDP_SmartSizing))
		{
			UINT32 scale = 0;
			for (UINT32 x = 0; x < freerdp_settings_get_uint32(settings, FreeRDP_MonitorCount); x++)
			{
				auto monitor = static_cast<const rdpMonitor*>(
				    freerdp_settings_get_pointer_array(settings, FreeRDP_MonitorDefArray, x));
				if (monitor && monitor->is_primary)
					scale = monitor->attributes.desktopScaleFactor;
			}
			if ((scale == 0) && !sdl->monitorIds().empty())
			{
				auto monitor = sdl->getDisplay(sdl->monitorIds().front());
				sdl->applyMonitorScaleOverride(monitor);
				scale = monitor.attributes.desktopScaleFactor;
			}
			if ((scale >= 100) && (scale <= 500))
			{
				if (!freerdp_settings_set_uint32(settings, FreeRDP_DesktopScaleFactor, scale))
					return FALSE;
				WLog_Print(sdl->getWLog(), WLOG_DEBUG, "core data scale %" PRIu32, scale);
			}

			/* With /multimon the server also takes each monitor's own scale from the monitor
			 * attributes ([MS-RDPBCGR] 2.2.1.3.10), unless an override forces one value on all. */
			if ((overrides == 0) &&
			    !freerdp_settings_set_bool(settings, FreeRDP_HasMonitorAttributes, TRUE))
				return FALSE;
		}

		if ((maxWidth != 0) && (maxHeight != 0) &&
		    !freerdp_settings_get_bool(settings, FreeRDP_SmartSizing))
		{
			WLog_Print(sdl->getWLog(), WLOG_INFO, "Update size to %ux%u", maxWidth, maxHeight);
			if (!freerdp_settings_set_uint32(settings, FreeRDP_DesktopWidth, maxWidth))
				return FALSE;
			if (!freerdp_settings_set_uint32(settings, FreeRDP_DesktopHeight, maxHeight))
				return FALSE;
		}

		/**
		 * If /f is specified in combination with /smart-sizing:widthxheight then
		 * we run the session in the /smart-sizing dimensions scaled to full screen
		 */

		const uint32_t sw = freerdp_settings_get_uint32(settings, FreeRDP_SmartSizingWidth);
		const uint32_t sh = freerdp_settings_get_uint32(settings, FreeRDP_SmartSizingHeight);
		const BOOL sm = freerdp_settings_get_bool(settings, FreeRDP_SmartSizing);
		if (sm && (sw > 0) && (sh > 0))
		{
			const BOOL mm = freerdp_settings_get_bool(settings, FreeRDP_UseMultimon);
			if (mm)
				WLog_Print(sdl->getWLog(), WLOG_WARN,
				           "/smart-sizing and /multimon are currently not supported, ignoring "
				           "/smart-sizing!");
			else
			{
				sdl->_windowWidth = freerdp_settings_get_uint32(settings, FreeRDP_DesktopWidth);
				sdl->_windowHeight = freerdp_settings_get_uint32(settings, FreeRDP_DesktopHeight);

				if (!freerdp_settings_set_uint32(settings, FreeRDP_DesktopWidth, sw))
					return FALSE;
				if (!freerdp_settings_set_uint32(settings, FreeRDP_DesktopHeight, sh))
					return FALSE;
			}
		}
	}
	else
	{
		/* Check +auth-only has a username and password. */
		if (!freerdp_settings_get_string(settings, FreeRDP_Password))
		{
			WLog_Print(sdl->getWLog(), WLOG_INFO,
			           "auth-only, but no password set. Please provide one.");
			return FALSE;
		}

		if (!freerdp_settings_set_bool(settings, FreeRDP_DeactivateClientDecoding, TRUE))
			return FALSE;

		WLog_Print(sdl->getWLog(), WLOG_INFO, "Authentication only. Don't connect SDL.");
	}

	if (!sdl->getInputChannelContext().initialize())
		return FALSE;

	sdl->_credentialsRead = false;

	/* Settings are consistent at this point, the dialog can be created. */
	auto prefs = SdlPref::instance();
	auto dialog = prefs->get_bool("SDL_ConnectionDialog", true);
	if (sdl->_connectionDialog && prefs->is_commandline_override_allowed())
		dialog = *sdl->_connectionDialog;
	if (dialog && !freerdp_settings_get_bool(settings, FreeRDP_AuthenticationOnly))
	{
		sdl->getDialog().create(instance->context);
		/* Name the server as the session window will (/t), when one was given. Through a
		 * local proxy the server name is only the proxy's address. */
		const char* title = freerdp_settings_get_string(settings, FreeRDP_WindowTitle);
		if (!title || (strlen(title) == 0))
			title = freerdp_settings_get_server_name(settings);
		sdl->getDialog().setTitle("Connecting to '%s'", title);
		sdl->getDialog().showInfo("The connection is being established\n\nPlease wait...");
	}

	/* TODO: Any code your client requires */
	return TRUE;
}

/* Called after a RDP connection was successfully established.
 * Settings might have changed during negotiation of client / server feature
 * support.
 *
 * Set up local framebuffers and paing callbacks.
 * If required, register pointer callbacks to change the local mouse cursor
 * when hovering over the RDP window
 */
BOOL SdlContext::postConnect(freerdp* instance)
{
	WINPR_ASSERT(instance);

	auto context = instance->context;
	WINPR_ASSERT(context);

	auto sdl = get_context(context);

	// Retry was successful, discard dialog
	sdl->getDialog().show(false);

	if (freerdp_settings_get_bool(context->settings, FreeRDP_AuthenticationOnly))
	{
		/* Check +auth-only has a username and password. */
		if (!freerdp_settings_get_string(context->settings, FreeRDP_Password))
		{
			WLog_Print(sdl->getWLog(), WLOG_INFO,
			           "auth-only, but no password set. Please provide one.");
			return FALSE;
		}

		WLog_Print(sdl->getWLog(), WLOG_INFO, "Authentication only. Don't connect to X.");
		return TRUE;
	}

	if (!sdl->waitForWindowsCreated())
		return FALSE;

	sdl->_sdlPixelFormat = SDL_PIXELFORMAT_BGRA32;
	if (!gdi_init(instance, PIXEL_FORMAT_BGRA32))
		return FALSE;

	if (!sdl->createPrimary())
		return FALSE;

	if (!sdl_register_pointer(instance->context->graphics))
		return FALSE;

	WINPR_ASSERT(context->update);

	context->update->BeginPaint = beginPaint;
	context->update->EndPaint = endPaint;
	context->update->PlaySound = playSound;
	context->update->DesktopResize = desktopResize;
	context->update->SetKeyboardIndicators = sdlInput::keyboard_set_indicators;
	context->update->SetKeyboardImeStatus = sdlInput::keyboard_set_ime_status;

	if (!sdl->setResizeable(false))
		return FALSE;
	if (!sdl->setFullscreen(freerdp_settings_get_bool(context->settings, FreeRDP_Fullscreen) ||
	                            freerdp_settings_get_bool(context->settings, FreeRDP_UseMultimon),
	                        true))
		return FALSE;
	sdl->setConnected(true);
	/* also after a reconnect: the overlay's rates and totals are this connection's */
	return sdl->_overlay.connected();
}

/* This function is called whether a session ends by failure or success.
 * Clean up everything allocated by pre_connect and post_connect.
 */
void SdlContext::postDisconnect(freerdp* instance)
{
	if (!instance)
		return;

	if (!instance->context)
		return;

	auto sdl = get_context(instance->context);
	sdl->setConnected(false);

	/* _primary is a surface over gdi->primary_buffer, which gdi_free() frees: drop it first,
	 * under the lock the main thread draws with (drawToWindow), as a desktop resize does.
	 * Without it a draw still queued when the session ends (e.g. the server closes the
	 * connection right after the first updates) copies from freed memory. */
	std::unique_lock lock(sdl->_critical);
	sdl->_primary.reset();
	gdi_free(instance);
}

void SdlContext::postFinalDisconnect(freerdp* instance)
{
	if (!instance)
		return;

	if (!instance->context)
		return;

	PubSub_UnsubscribeChannelConnected(instance->context->pubSub,
	                                   sdl_OnChannelConnectedEventHandler);
	PubSub_UnsubscribeChannelDisconnected(instance->context->pubSub,
	                                      sdl_OnChannelDisconnectedEventHandler);
	PubSub_UnsubscribeUserNotification(instance->context->pubSub,
	                                   sdl_OnUserNotificationEventHandler);
}

/* Create a SDL surface from the GDI buffer */
bool SdlContext::createPrimary()
{
	auto gdi = context()->gdi;
	WINPR_ASSERT(gdi);

	_primary = SDLSurfacePtr(
	    SDL_CreateSurfaceFrom(static_cast<int>(gdi->width), static_cast<int>(gdi->height),
	                          pixelFormat(), gdi->primary_buffer, static_cast<int>(gdi->stride)),
	    SDL_DestroySurface);
	if (!_primary)
		return false;

	SDL_SetSurfaceBlendMode(_primary.get(), SDL_BLENDMODE_NONE);
	SDL_Rect surfaceRect = { 0, 0, gdi->width, gdi->height };
	SDL_FillSurfaceRect(_primary.get(), &surfaceRect,
	                    SDL_MapSurfaceRGBA(_primary.get(), 0, 0, 0, 0xff));

	return true;
}

bool SdlContext::createWindows()
{
	auto settings = context()->settings;
	const auto& title = windowTitle();

	ScopeGuard guard1([&]() { _windowsCreatedEvent.set(); });

	UINT32 windowCount = freerdp_settings_get_uint32(settings, FreeRDP_MonitorCount);

	/* The monitor definitions are sorted (primary first), so they need not be in the same
	 * order as the monitor IDs. Match them by display, fall back to the index. */
	auto monitorFor = [&](UINT32 index, int64_t id)
	{
		for (UINT32 y = 0; y < windowCount; y++)
		{
			auto cur = static_cast<rdpMonitor*>(
			    freerdp_settings_get_pointer_array_writable(settings, FreeRDP_MonitorDefArray, y));
			if (cur && (static_cast<int64_t>(cur->orig_screen) == id))
				return cur;
		}
		return static_cast<rdpMonitor*>(
		    freerdp_settings_get_pointer_array_writable(settings, FreeRDP_MonitorDefArray, index));
	};

	Sint32 originX = 0;
	Sint32 originY = 0;
	for (UINT32 x = 0; x < windowCount; x++)
	{
		auto id = monitorId(x);
		if (id < 0)
			return false;

		auto monitor = monitorFor(x, id);

		originX = std::min<Sint32>(monitor->x, originX);
		originY = std::min<Sint32>(monitor->y, originY);
	}

	for (UINT32 x = 0; x < windowCount; x++)
	{
		auto id = monitorId(x);
		if (id < 0)
			return false;

		auto monitor = monitorFor(x, id);

		Uint32 w = WINPR_ASSERTING_INT_CAST(Uint32, monitor->width);
		Uint32 h = WINPR_ASSERTING_INT_CAST(Uint32, monitor->height);
		if (!(freerdp_settings_get_bool(settings, FreeRDP_UseMultimon) ||
		      freerdp_settings_get_bool(settings, FreeRDP_Fullscreen)))
		{
			if (_windowWidth > 0)
				w = _windowWidth;
			else
				w = freerdp_settings_get_uint32(settings, FreeRDP_DesktopWidth);

			if (_windowHeight > 0)
				h = _windowHeight;
			else
				h = freerdp_settings_get_uint32(settings, FreeRDP_DesktopHeight);
		}

		Uint32 flags = SDL_WINDOW_HIGH_PIXEL_DENSITY;

		if (freerdp_settings_get_bool(settings, FreeRDP_Fullscreen) &&
		    !freerdp_settings_get_bool(settings, FreeRDP_UseMultimon))
		{
			flags |= SDL_WINDOW_FULLSCREEN;
		}

		if (freerdp_settings_get_bool(settings, FreeRDP_UseMultimon))
		{
			flags |= SDL_WINDOW_BORDERLESS;
		}

		if (!freerdp_settings_get_bool(settings, FreeRDP_Decorations))
			flags |= SDL_WINDOW_BORDERLESS;

		/* RemoteApp: the desktop only shows when needed (drawToWindows). */
		if (freerdp_settings_get_bool(settings, FreeRDP_RemoteApplicationMode))
			flags |= SDL_WINDOW_HIDDEN;

		auto did = WINPR_ASSERTING_INT_CAST(SDL_DisplayID, id);
		auto window = SdlWindow::create(did, title, flags, w, h);

		if (freerdp_settings_get_bool(settings, FreeRDP_UseMultimon))
		{
			window.setOffsetX(originX - monitor->x);
			window.setOffsetY(originY - monitor->y);
			window.setLayoutPosition({ monitor->x, monitor->y });
		}

		_windows.insert({ window.id(), std::move(window) });
	}

	_windowFullscreen = freerdp_settings_get_bool(settings, FreeRDP_Fullscreen) &&
	                    !freerdp_settings_get_bool(settings, FreeRDP_UseMultimon);
	_floatbar.init(settings, title, _windowFullscreen);
	updateWindowInfo();
	return true;
}

#if defined(__EMSCRIPTEN__)
/* in sdl_monitors_emscripten.js */
extern "C" int freerdp_web_monitors_js(int32_t* edges, int max);

/* A browser has one canvas, so one window. The page may show it across several screens and
 * split it into monitors (sdl_monitors_emscripten.js): the server then places its windows,
 * panels and maximized windows on each, as on separate physical screens. canvas is the
 * window's monitor; returns the monitors it is split into, or none. */
static std::vector<rdpMonitor> sdl_web_monitors(const rdpMonitor& canvas)
{
	constexpr int max = 16;
	std::array<int32_t, 5 * max> edges{};
	const auto n = freerdp_web_monitors_js(edges.data(), max);
	if ((n < 2) || (n > max))
		return {};

	const auto at = [](int32_t edge, int32_t size)
	{ return static_cast<INT32>(static_cast<int64_t>(edge) * size / 10000); };
	std::vector<rdpMonitor> list;
	for (int i = 0; i < n; i++)
	{
		const int32_t* e = &edges.at(5 * static_cast<size_t>(i));
		const auto left = at(e[0], canvas.width);
		const auto top = at(e[1], canvas.height);
		const auto right = at(e[2], canvas.width);
		const auto bottom = at(e[3], canvas.height);
		if ((right <= left) || (bottom <= top))
			return {};

		rdpMonitor m = canvas;
		m.x = left;
		m.y = top;
		m.width = right - left;
		m.height = bottom - top;
		m.is_primary = (e[4] != 0);
		m.attributes.physicalWidth =
		    static_cast<UINT32>(static_cast<uint64_t>(canvas.attributes.physicalWidth) *
		                        static_cast<UINT32>(m.width) / static_cast<UINT32>(canvas.width));
		m.attributes.physicalHeight =
		    static_cast<UINT32>(static_cast<uint64_t>(canvas.attributes.physicalHeight) *
		                        static_cast<UINT32>(m.height) / static_cast<UINT32>(canvas.height));
		list.push_back(m);
	}
	return list;
}
#endif

bool SdlContext::updateWindowList()
{
	/* The windows only know their own size: keep the layout from connect. */
	if (freerdp_settings_get_bool(context()->settings, FreeRDP_UseMultimon))
		return true;

	/* No window (not created yet, or already gone): nothing to measure. An empty list would
	 * clear the monitor array, and the display channel's timer would then send a layout
	 * without any monitor. Keep the layout there is. */
	if (_windows.empty())
		return true;

	std::vector<rdpMonitor> list;
	list.reserve(_windows.size());
	for (const auto& win : _windows)
	{
		auto monitor = win.second.monitor(_windows.size() == 1);
		applyMonitorScaleOverride(monitor);
		list.push_back(monitor);
	}

#if defined(__EMSCRIPTEN__)
	if ((list.size() == 1) && (list.at(0).width > 0) && (list.at(0).height > 0))
	{
		auto split = sdl_web_monitors(list.at(0));
		if (!split.empty())
			list = std::move(split);
	}
#endif

	// /monitors: subset may exclude the SDL primary. The library requires
	// the array to mark one monitor as primary, so promote the first when
	// none of the kept windows cover the original primary.
	if (!list.empty() &&
	    std::none_of(list.cbegin(), list.cend(), [](const rdpMonitor& m) { return m.is_primary; }))
		list.at(0).is_primary = true;

	return freerdp_settings_set_monitor_def_array_sorted(context()->settings, list.data(),
	                                                     list.size());
}

bool SdlContext::updateWindow(SDL_WindowID id)
{
	/* In fullscreen the monitor kept the size measured with the probe window at startup and was
	 * never updated, so a session the server started at another size stayed that way. Only the
	 * window knows its real size, so ask it in fullscreen as well. */
	if (freerdp_settings_get_bool(_context->settings, FreeRDP_UseMultimon))
		return true;

	auto& w = _windows.at(id);
	auto m = w.monitor(true);
	applyMonitorScaleOverride(m);
	auto r = w.rect();
	m.width = r.w;
	m.height = r.h;
	/* The window may be on another display than the one it was created on. */
	m.attributes.desktopScaleFactor = static_cast<UINT32>(std::roundf(w.scale() * 100.0f));
	w.setMonitor(m);
	return true;
}

std::string SdlContext::windowTitle() const
{
	const char* prefix = "FreeRDP:";

	const auto windowTitle = freerdp_settings_get_string(context()->settings, FreeRDP_WindowTitle);
	if (windowTitle)
		return windowTitle;

	const auto name = freerdp_settings_get_server_name(context()->settings);
	const auto port = freerdp_settings_get_uint32(context()->settings, FreeRDP_ServerPort);
	const auto addPort = (port != 3389);

	std::stringstream ss;
	ss << prefix << " " << name;

	if (addPort)
		ss << ":" << port;

	return ss.str();
}

bool SdlContext::waitForWindowsCreated()
{
	{
		std::unique_lock<CriticalSection> lock(_critical);
		_windowsCreatedEvent.clear();
		if (!sdl_push_user_event(SDL_EVENT_USER_CREATE_WINDOWS, this))
			return false;
	}

	HANDLE handles[] = { _windowsCreatedEvent.handle(), freerdp_abort_event(context()) };

	const DWORD rc = WaitForMultipleObjects(ARRAYSIZE(handles), handles, FALSE, INFINITE);
	switch (rc)
	{
		case WAIT_OBJECT_0:
			return true;
		default:
			return false;
	}
}

/* This function is called when the library completed composing a new
 * frame. Read out the changed areas and blit them to your output device.
 * The image buffer will have the format specified by gdi_init
 */
BOOL SdlContext::endPaint(rdpContext* context)
{
	auto sdl = get_context(context);
	WINPR_ASSERT(sdl);

	auto gdi = context->gdi;
	WINPR_ASSERT(gdi);
	WINPR_ASSERT(gdi->primary);

	HGDI_DC hdc = gdi->primary->hdc;
	WINPR_ASSERT(hdc);
	if (!hdc->hwnd)
		return TRUE;

	HGDI_WND hwnd = hdc->hwnd;
	WINPR_ASSERT(hwnd->invalid || (hwnd->ninvalid == 0));

	if (hwnd->invalid->null)
		return TRUE;

	WINPR_ASSERT(hwnd->invalid);
	if (gdi->suppressOutput || hwnd->invalid->null)
		return TRUE;

	const INT32 ninvalid = hwnd->ninvalid;
	const GDI_RGN* cinvalid = hwnd->cinvalid;

	if (ninvalid < 1)
		return TRUE;

	std::vector<SDL_Rect> rects;
	for (INT32 x = 0; x < ninvalid; x++)
	{
		auto& rgn = cinvalid[x];
		rects.push_back({ rgn.x, rgn.y, rgn.w, rgn.h });
	}

	sdl->push(std::move(rects));
	return sdl_push_user_event(SDL_EVENT_USER_UPDATE);
}

void SdlContext::sdl_client_cleanup(int exit_code, const std::string& error_msg)
{
	rdpSettings* settings = context()->settings;
	WINPR_ASSERT(settings);

	_rdpThreadRunning = false;
	bool showError = false;
	if (freerdp_settings_get_bool(settings, FreeRDP_AuthenticationOnly))
		WLog_Print(getWLog(), WLOG_INFO, "Authentication only, exit status %s [%" PRId32 "]",
		           sdl::error::exitCodeToTag(exit_code), exit_code);
	else
	{
		switch (exit_code)
		{
			case sdl::error::SUCCESS:
			case sdl::error::DISCONNECT:
			case sdl::error::LOGOFF:
			case sdl::error::DISCONNECT_BY_USER:
			case sdl::error::SERVER_SHUTDOWN:
			case sdl::error::SERVER_REBOOT:
			case sdl::error::CONNECT_CANCELLED:
				break;
			default:
			{
				showError = true;
				getDialog().showError(error_msg);
			}
			break;
		}
	}

	if (!showError)
		getDialog().show(false);

	_exitCode = exit_code;
	std::ignore = sdl_push_user_event(SDL_EVENT_USER_QUIT);
	SDL_CleanupTLS();
}

int SdlContext::sdl_client_thread_connect(std::string& error_msg)
{
	auto instance = context()->instance;
	WINPR_ASSERT(instance);

	_rdpThreadRunning = true;
	BOOL rc = freerdp_connect(instance);

	rdpSettings* settings = context()->settings;
	WINPR_ASSERT(settings);

	int exit_code = sdl::error::SUCCESS;
	if (!rc)
	{
		UINT32 error = freerdp_get_last_error(context());
		exit_code = sdl::error::errorToExitCode(error);
	}

	if (freerdp_settings_get_bool(settings, FreeRDP_AuthenticationOnly))
	{
		DWORD code = freerdp_get_last_error(context());
		freerdp_abort_connect_context(context());
		WLog_Print(getWLog(), WLOG_ERROR, "Authentication only, %s [0x%08" PRIx32 "] %s",
		           freerdp_get_last_error_name(code), code, freerdp_get_last_error_string(code));
		return exit_code;
	}

	if (!rc)
	{
		DWORD code = freerdp_error_info(instance);
		if (exit_code == sdl::error::SUCCESS)
		{
			char* msg = nullptr;
			size_t len = 0;
			exit_code = error_info_to_error(&code, &msg, &len);
			if (msg)
				error_msg = msg;
			free(msg);
		}

		auto last = freerdp_get_last_error(context());
		if (error_msg.empty())
		{
			char* msg = nullptr;
			size_t len = 0;
			winpr_asprintf(&msg, &len, "%s [0x%08" PRIx32 "]\n%s",
			               freerdp_get_last_error_name(last), last,
			               freerdp_get_last_error_string(last));
			if (msg)
				error_msg = msg;
			free(msg);
		}

		if (exit_code == sdl::error::SUCCESS)
		{
			if (last == FREERDP_ERROR_AUTHENTICATION_FAILED)
				exit_code = sdl::error::AUTH_FAILURE;
			else if (code == ERRINFO_SUCCESS)
				exit_code = sdl::error::CONN_FAILED;
		}

		getDialog().show(false);
	}

	return exit_code;
}

int SdlContext::sdl_client_thread_run(std::string& error_msg)
{
	auto instance = context()->instance;
	WINPR_ASSERT(instance);

	int exit_code = sdl::error::SUCCESS;
	while (!freerdp_shall_disconnect_context(context()))
	{
		HANDLE handles[MAXIMUM_WAIT_OBJECTS] = {};
		/*
		 * win8 and server 2k12 seem to have some timing issue/race condition
		 * when a initial sync request is send to sync the keyboard indicators
		 * sending the sync event twice fixed this problem
		 */
		if (freerdp_focus_required(instance))
		{
			auto ctx = get_context(context());
			WINPR_ASSERT(ctx);

			auto& input = ctx->getInputChannelContext();
			if (!input.keyboard_focus_in())
				break;
			if (!input.keyboard_focus_in())
				break;
		}

		const DWORD nCount = freerdp_get_event_handles(context(), handles, ARRAYSIZE(handles));

		if (nCount == 0)
		{
			WLog_Print(getWLog(), WLOG_ERROR, "freerdp_get_event_handles failed");
			break;
		}

		const DWORD status = WaitForMultipleObjects(nCount, handles, FALSE, INFINITE);

		if (status == WAIT_FAILED)
		{
			WLog_Print(getWLog(), WLOG_ERROR, "WaitForMultipleObjects WAIT_FAILED");
			break;
		}

		if (!freerdp_check_event_handles(context()))
		{
			if (client_auto_reconnect(instance))
			{
				// Retry was successful, discard dialog
				getDialog().show(false);
				continue;
			}
			else
			{
				/*
				 * Indicate an unsuccessful connection attempt if reconnect
				 * did not succeed and no other error was specified.
				 */
				if (freerdp_error_info(instance) == 0)
					exit_code = sdl::error::errorToExitCode(freerdp_get_last_error(context()));
			}

			if (freerdp_get_last_error(context()) == FREERDP_ERROR_SUCCESS)
				WLog_Print(getWLog(), WLOG_ERROR, "WaitForMultipleObjects failed with %" PRIu32 "",
				           status);
			if (freerdp_get_last_error(context()) == FREERDP_ERROR_SUCCESS)
				WLog_Print(getWLog(), WLOG_ERROR, "Failed to check FreeRDP event handles");
			break;
		}
	}

	if (exit_code == sdl::error::SUCCESS)
	{
		DWORD code = 0;
		{
			char* emsg = nullptr;
			size_t elen = 0;
			exit_code = error_info_to_error(&code, &emsg, &elen);
			if (emsg)
				error_msg = emsg;
			free(emsg);
		}

		if ((code == ERRINFO_LOGOFF_BY_USER) &&
		    (freerdp_get_disconnect_ultimatum(context()) == Disconnect_Ultimatum_user_requested))
		{
			const char* msg = "Error info says user did not initiate but disconnect ultimatum says "
			                  "they did; treat this as a user logoff";

			char* emsg = nullptr;
			size_t elen = 0;
			winpr_asprintf(&emsg, &elen, "%s", msg);
			if (emsg)
				error_msg = emsg;
			free(emsg);

			/* This situation might be limited to Windows XP. */
			WLog_Print(getWLog(), WLOG_INFO, "%s", msg);
			exit_code = sdl::error::LOGOFF;
		}
	}

	if ((exit_code != sdl::error::SUCCESS) && error_msg.empty())
	{
		const auto last = freerdp_get_last_error(context());
		char* msg = nullptr;
		size_t len = 0;
		winpr_asprintf(&msg, &len, "%s [0x%08" PRIx32 "]\n%s", freerdp_get_last_error_name(last),
		               last, freerdp_get_last_error_string(last));
		if (msg)
			error_msg = msg;
		free(msg);
	}

	freerdp_disconnect(instance);

	return exit_code;
}

/* RDP main loop.
 * Connects RDP, loops while running and handles event and dispatch, cleans up
 * after the connection ends. */
DWORD SdlContext::rdpThreadRun(SdlContext* sdl)
{
	WINPR_ASSERT(sdl);

	std::string error_msg;
	int exit_code = sdl->sdl_client_thread_connect(error_msg);
	if (exit_code == sdl::error::SUCCESS)
		exit_code = sdl->sdl_client_thread_run(error_msg);
	sdl->sdl_client_cleanup(exit_code, error_msg);

	return static_cast<DWORD>(exit_code);
}

int SdlContext::error_info_to_error(DWORD* pcode, char** msg, size_t* len) const
{
	const DWORD code = freerdp_error_info(context()->instance);
	const char* name = freerdp_get_error_info_name(code);
	const char* str = freerdp_get_error_info_string(code);
	const int exit_code = sdl::error::errorToExitCode(code);

	winpr_asprintf(msg, len, "Terminate with %s due to ERROR_INFO %s [0x%08" PRIx32 "]: %s",
	               sdl::error::errorToExitCodeTag(code), name, code, str);
	SDL_LogDebug(SDL_LOG_CATEGORY_APPLICATION, "%s", *msg);
	if (pcode)
		*pcode = code;
	return exit_code;
}

void SdlContext::updateMonitorDataFromOffsets()
{
	for (auto& entry : _windows)
	{
		const auto& monitor = _displays.at(entry.first);
		entry.second.setMonitor(monitor);
	}
}

bool SdlContext::drawToWindow(SdlWindow& window, const std::vector<SDL_Rect>& rects)
{
	/* the lock first: postDisconnect() says "not connected", then frees the GDI and the
	 * surface over its buffer under this lock, so a session that ends during a draw is either
	 * seen as gone here or waits until the draw is done */
	std::unique_lock lock(_critical);
	if (!isConnected())
		return true;

	auto gdi = context()->gdi;
	auto surface = _primary.get();
	if (!gdi || !surface)
		return true;

	auto size = window.rect();

	if (useLocalScale())
	{
		window.setOffsetX(0);
		window.setOffsetY(0);
		if (gdi->width < size.w)
		{
			window.setOffsetX((size.w - gdi->width) / 2);
		}
		if (gdi->height < size.h)
		{
			window.setOffsetY((size.h - gdi->height) / 2);
		}

		_localScale = { static_cast<float>(size.w) / static_cast<float>(gdi->width),
			            static_cast<float>(size.h) / static_cast<float>(gdi->height) };
		if (!window.drawScaledRects(surface, _localScale, rects))
			return false;
	}
	else
	{
		SDL_Point offset{ 0, 0 };
		if (freerdp_settings_get_bool(context()->settings, FreeRDP_UseMultimon))
			offset = { window.offsetX(), window.offsetY() };
		if (!window.drawRects(surface, offset, rects))
			return false;
	}

	present(window);
	return true;
}

SdlWindow* SdlContext::overlayWindow()
{
	/* RemoteApp windows are the server's, so v1 has no overlay there */
	if (_rail.enabled() || _windows.empty())
		return nullptr;
	return &_windows.begin()->second;
}

bool SdlContext::toggleOverlay()
{
	return showOverlay(!_overlay.visible());
}

bool SdlContext::showOverlay(bool on)
{
	if (!_overlay.show(on))
		return false;
	if (on || !isConnected())
		return true;

	/* hidden: present the picture once without it, with a notification if there is one */
	auto window = overlayWindow();
	if (window)
		present(*window);
	return true;
}

bool SdlContext::updateOverlay()
{
	auto window = overlayWindow();
	if (!window || !isConnected())
		return true;

	int w = 0;
	int h = 0;
	if (!SDL_GetWindowSizeInPixels(window->window(), &w, &h))
		return true;
	if (_overlay.update(w, h, window->rendererName()))
		present(*window);
	return true;
}

SdlWindow* SdlContext::floatbarWindow()
{
	if (_rail.enabled() || _windows.empty())
		return nullptr;

	const auto settings = context()->settings;
	const auto count = freerdp_settings_get_uint32(settings, FreeRDP_MonitorCount);
	for (UINT32 x = 0; x < count; x++)
	{
		auto monitor = static_cast<const rdpMonitor*>(
		    freerdp_settings_get_pointer_array(settings, FreeRDP_MonitorDefArray, x));
		if (!monitor || !monitor->is_primary)
			continue;
		for (auto& window : _windows)
		{
			if (window.second.displayIndex() == monitor->orig_screen)
				return &window.second;
		}
	}
	return &_windows.begin()->second;
}

void SdlContext::updateFloatbar(SDL_TimerID timer)
{
	_floatbar.update(timer);
}

void SdlContext::present(SdlWindow& window)
{
	const SdlFloatbar* floatbar = nullptr;
	if (&window == floatbarWindow())
	{
		_floatbar.sync(window);
		floatbar = &_floatbar;
	}
	window.updateSurface((&window == overlayWindow()) ? &_overlay : nullptr, floatbar);
}

/* A window manager that leaves fullscreen on its own restores its saved geometry after telling
 * us: fit again on the moves and resizes that follow, until the window fits. */
void SdlContext::fitPendingWindows()
{
	for (auto& window : _windows)
		fitPending(window.second);
}

void SdlContext::fitPending(SdlWindow& window)
{
	if (_fitPending && !_windowFullscreen)
		_fitPending = window.fitToWorkArea();
}

bool SdlContext::minimizeAllWindows()
{
	for (auto& w : _windows)
		w.second.minimize();
	return true;
}

int SdlContext::exitCode() const
{
	return _exitCode;
}

SDL_PixelFormat SdlContext::pixelFormat() const
{
	return _sdlPixelFormat;
}

bool SdlContext::addDisplayWindow(SDL_DisplayID id)
{
	const auto flags =
	    SDL_WINDOW_HIGH_PIXEL_DENSITY | SDL_WINDOW_FULLSCREEN | SDL_WINDOW_BORDERLESS;
	auto title = sdl::utils::windowTitle(context()->settings);
	auto w = SdlWindow::create(id, title, flags);
	_windows.emplace(w.id(), std::move(w));
	return true;
}

bool SdlContext::removeDisplayWindow(SDL_DisplayID id)
{
	for (auto it = _windows.begin(); it != _windows.end();)
	{
		if (it->second.displayIndex() == id)
			it = _windows.erase(it);
		else
			++it;
	}
	return true;
}

static void logDisplayMode(wLog* log, SDL_DisplayID id, const char* what,
                           const SDL_DisplayMode* mode)
{
	if (!mode)
	{
		WLog_Print(log, WLOG_ERROR, "display %" PRIu32 " %s mode: none (%s)", id, what,
		           SDL_GetError());
		return;
	}
	WLog_Print(log, WLOG_ERROR,
	           "display %" PRIu32 " %s mode: %dx%d, pixel density %g, %g Hz, format %s", id, what,
	           mode->w, mode->h, static_cast<double>(mode->pixel_density),
	           static_cast<double>(mode->refresh_rate), SDL_GetPixelFormatName(mode->format));
}

/* What SDL knows of a display, when none could be measured */
static void logDisplay(wLog* log, SDL_DisplayID id)
{
	const char* name = SDL_GetDisplayName(id);
	WLog_Print(log, WLOG_ERROR, "display %" PRIu32 " '%s', primary %" PRIu32 ", content scale %g",
	           id, name ? name : "", SDL_GetPrimaryDisplay(),
	           static_cast<double>(SDL_GetDisplayContentScale(id)));
	SDL_Rect r = {};
	if (SDL_GetDisplayBounds(id, &r))
		WLog_Print(log, WLOG_ERROR, "display %" PRIu32 " bounds %d,%d %dx%d", id, r.x, r.y, r.w,
		           r.h);
	else
		WLog_Print(log, WLOG_ERROR, "display %" PRIu32 " bounds: none (%s)", id, SDL_GetError());
	if (SDL_GetDisplayUsableBounds(id, &r))
		WLog_Print(log, WLOG_ERROR, "display %" PRIu32 " usable bounds %d,%d %dx%d", id, r.x, r.y,
		           r.w, r.h);
	else
		WLog_Print(log, WLOG_ERROR, "display %" PRIu32 " usable bounds: none (%s)", id,
		           SDL_GetError());
	logDisplayMode(log, id, "desktop", SDL_GetDesktopDisplayMode(id));
	logDisplayMode(log, id, "current", SDL_GetCurrentDisplayMode(id));
}

bool SdlContext::detectDisplays()
{
	int count = 0;
	auto display = SDL_GetDisplays(&count);
	if (!display)
	{
		WLog_Print(getWLog(), WLOG_ERROR, "SDL_GetDisplays failed: %s", SDL_GetError());
		return false;
	}
	for (int x = 0; x < count; x++)
	{
		const auto id = display[x];
		addOrUpdateDisplay(id);
	}

	/* The monitor setup needs at least one display. */
	const bool none = _displays.empty();
	if (none)
	{
		WLog_Print(getWLog(), WLOG_ERROR, "none of the %d displays has a usable size", count);
		for (int x = 0; x < count; x++)
			logDisplay(getWLog(), display[x]);
	}
	SDL_free(display);
	return !none;
}

rdpMonitor SdlContext::getDisplay(SDL_DisplayID id) const
{
	return _displays.at(id);
}

std::vector<SDL_DisplayID> SdlContext::getDisplayIds() const
{
	std::vector<SDL_DisplayID> keys;
	keys.reserve(_displays.size());
	for (const auto& entry : _displays)
	{
		keys.push_back(entry.first);
	}
	return keys;
}

const SdlWindow* SdlContext::getWindowForId(SDL_WindowID id) const
{
	auto it = _windows.find(id);
	if (it == _windows.end())
		return nullptr;
	return &it->second;
}

SdlWindow* SdlContext::getWindowForId(SDL_WindowID id)
{
	auto it = _windows.find(id);
	if (it == _windows.end())
		return nullptr;
	return &it->second;
}

bool SdlContext::allWindowsHidden() const
{
	return std::all_of(_windows.begin(), _windows.end(),
	                   [](const auto& entry)
	                   {
		                   const auto flags = SDL_GetWindowFlags(entry.second.window());
		                   return (flags & (SDL_WINDOW_HIDDEN | SDL_WINDOW_MINIMIZED)) != 0;
	                   });
}

SdlWindow* SdlContext::getFirstWindow()
{
	if (_windows.empty())
		return nullptr;
	return &_windows.begin()->second;
}

bool SdlContext::setNotification(const std::string& message)
{
	{
		std::scoped_lock lock(_notificationLock);
		_notification = message;
	}

	return SDL_RunOnMainThread(
	    [](void* user) { static_cast<SdlContext*>(user)->updateNotification(); }, this, false);
}

void SdlContext::updateNotification()
{
	std::string message;
	{
		std::scoped_lock lock(_notificationLock);
		message = _notification;
	}

	/* Also over the session picture, where the user looks; RemoteApp windows are the
	 * server's, so there only the title shows it. */
	_overlay.setNotification(message);
	auto overlay = overlayWindow();
	if (overlay && isConnected())
		present(*overlay);

	if (message.empty())
	{
		/* Restore the title the window had before the first notification. */
		if (_notificationWindow != 0)
		{
			auto window = SDL_GetWindowFromID(_notificationWindow);
			if (window)
				std::ignore = SDL_SetWindowTitle(window, _notificationSavedTitle.c_str());
		}
		_notificationWindow = 0;
		_notificationSavedTitle.clear();
		return;
	}

	/* Save the title only for the first notification: a following one replaces the
	 * message, the saved title stays the one to restore. */
	if (_notificationWindow == 0)
	{
		auto window = getFirstWindow();
		if (!window)
			return;

		auto sdlWindow = window->window();
		_notificationWindow = SDL_GetWindowID(sdlWindow);
		_notificationSavedTitle = SDL_GetWindowTitle(sdlWindow);
	}

	auto window = SDL_GetWindowFromID(_notificationWindow);
	if (!window)
	{
		_notificationWindow = 0;
		_notificationSavedTitle.clear();
		return;
	}

	const auto title = _notificationSavedTitle + " - " + message;
	std::ignore = SDL_SetWindowTitle(window, title.c_str());
}

sdlDispContext& SdlContext::getDisplayChannelContext()
{
	return _disp;
}

sdlInput& SdlContext::getInputChannelContext()
{
	return _input;
}

sdlClip& SdlContext::getClipboardChannelContext()
{
	return _clip;
}

SdlRail& SdlContext::getRailChannelContext()
{
	return _rail;
}

SdlConnectionDialogWrapper& SdlContext::getDialog()
{
	return _dialog;
}

wLog* SdlContext::getWLog()
{
	return _log;
}

bool SdlContext::moveMouseTo(const SDL_FPoint& pos)
{
	auto window = SDL_GetMouseFocus();
	if (!window)
		return true;

	const auto id = SDL_GetWindowID(window);
	const auto spos = pixelToScreen(id, pos);
	SDL_WarpMouseInWindow(window, spos.x, spos.y);
	return true;
}

static bool onWindowEdge(SDL_WindowID id, float x, float y)
{
	int w = 0;
	int h = 0;
	auto* window = SDL_GetWindowFromID(id);
	if (!window || !SDL_GetWindowSize(window, &w, &h))
		return false;
	return (x <= 0.0f) || (y <= 0.0f) || (x >= static_cast<float>(w - 1)) ||
	       (y >= static_cast<float>(h - 1));
}

bool SdlContext::handleEvent(const SDL_MouseMotionEvent& ev)
{
	if (_floatbar.handleEvent(ev))
		return true;
	SDL_Event copy{};
	copy.motion = ev;
	/* SDL follows a release outside the window with a motion clamped to its edge: drop it. */
	if (_rail.enabled() && (ev.state == 0) && (ev.windowID == _lastRelease.window) &&
	    (ev.timestamp - _lastRelease.time < SDL_MS_TO_NS(2)) &&
	    onWindowEdge(ev.windowID, ev.x, ev.y))
		return true;
	/* WM owns the drag (#12447); backstop: button released but button-up swallowed by grab. */
	if (_rail.enabled() && _rail.suppressServerMotion(ev.windowID))
	{
		if (!(SDL_GetGlobalMouseState(nullptr, nullptr) & SDL_BUTTON_LMASK))
			_rail.completeLocalMoveIfPending();
		return true;
	}
	SDL_FPoint pos{};
	SDL_FPoint delta{ ev.xrel, ev.yrel };
	if (!screenToRdp(ev.windowID, { ev.x, ev.y }, pos, &delta))
		return true; /* Event for an untracked window (e.g. closed dialog) */
	copy.motion.x = pos.x;
	copy.motion.y = pos.y;
	copy.motion.xrel = delta.x;
	copy.motion.yrel = delta.y;

	if (_rail.enabled() && _rail.ownsWindow(ev.windowID))
	{
		_lastMotion = { ev.windowID, { ev.x, ev.y }, pos, _rail.pointerEpoch() };
		_rail.noteServerPointer(pos.x, pos.y);
	}
	return SdlTouch::handleEvent(this, copy.motion);
}

bool SdlContext::handleEvent(const SDL_MouseWheelEvent& ev)
{
	if (_floatbar.handleEvent(ev))
		return true;
	SDL_Event copy{};
	copy.wheel = ev;
	SDL_FPoint pos{};
	if (!screenToRdp(ev.windowID, { ev.mouse_x, ev.mouse_y }, pos))
		return true;
	copy.wheel.mouse_x = pos.x;
	copy.wheel.mouse_y = pos.y;
	return SdlTouch::handleEvent(this, copy.wheel);
}

static Uint32 SDLCALL fitLater(WINPR_ATTR_UNUSED void* userdata,
                               WINPR_ATTR_UNUSED SDL_TimerID timerID,
                               WINPR_ATTR_UNUSED Uint32 interval)
{
	std::ignore = sdl_push_user_event(SDL_EVENT_USER_WINDOW_FIT);
	return 0;
}

bool SdlContext::handleEvent(const SDL_WindowEvent& ev)
{
	if (!getDisplayChannelContext().handleEvent(ev))
		return false;

	auto window = getWindowForId(ev.windowID);
	if (!window)
	{
		/* RAIL windows aren't in _windows; handle their events here. */
		if (_rail.enabled() && _rail.ownsWindow(ev.windowID))
		{
			switch (ev.type)
			{
				case SDL_EVENT_WINDOW_MOUSE_ENTER:
					/* Re-enter fires on move-grab end. */
					if (!(SDL_GetGlobalMouseState(nullptr, nullptr) & SDL_BUTTON_LMASK))
						_rail.completeLocalMoveIfPending(); /* X11 */
					_rail.completeWaylandResize();          /* Wayland: compositor grab ended */
					/* Restore the cursor or the pointer stays hidden over RemoteApp windows. */
					return restoreCursor();
				case SDL_EVENT_WINDOW_MOUSE_LEAVE:
					/* Compositor took the pointer for the pending Wayland resize grab. */
					_rail.noteResizeGrab(ev.windowID);
					return true;
				case SDL_EVENT_WINDOW_EXPOSED:
					/* Force repaint for exposed windows; skip during local drag to avoid redundant
					 * frames. */
					if (!_rail.dragActive(ev.windowID))
						_rail.invalidateWindow(ev.windowID);
					return true;
				case SDL_EVENT_WINDOW_MAXIMIZED:
					/* Maximize must complete move first. */
					_rail.completeLocalMoveIfPending();
					_rail.handleMaximized(ev.windowID);
					return true;
				case SDL_EVENT_WINDOW_MINIMIZED:
					_rail.handleMinimized(ev.windowID);
					return true;
				case SDL_EVENT_WINDOW_RESTORED:
					_rail.handleRestored(ev.windowID);
					return true;
				case SDL_EVENT_WINDOW_ENTER_FULLSCREEN:
					/* The compositor applies the state with the next commit. */
					_rail.invalidateWindow(ev.windowID);
					return true;
				case SDL_EVENT_WINDOW_LEAVE_FULLSCREEN:
					_rail.handleLeaveFullscreen(ev.windowID);
					return true;
				case SDL_EVENT_WINDOW_CLOSE_REQUESTED:
					/* Send SC_CLOSE, don't abort the session. */
					_rail.handleClose(ev.windowID);
					return true;
				case SDL_EVENT_WINDOW_FOCUS_GAINED:
					_rail.handleFocus(ev.windowID, true);
					return true;
				case SDL_EVENT_WINDOW_FOCUS_LOST:
					_rail.handleFocus(ev.windowID, false);
					return true;
				case SDL_EVENT_WINDOW_DISPLAY_CHANGED:
					_rail.handleDisplayChanged(ev.windowID, static_cast<SDL_DisplayID>(ev.data1));
					return true;
				case SDL_EVENT_WINDOW_MOVED:
					_rail.notePopupMoved(ev.windowID);
					if (!_rail.dragActive(ev.windowID))
						_rail.syncGeometry(ev.windowID);
					return true;
				case SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED:
					/* No server frame during the drag: repaint synchronously each configure step;
					 * also report the new size to catch a compositor snap/tile. */
					_rail.noteDragResize(ev.windowID, ev.data1, ev.data2);
					_rail.syncGeometry(ev.windowID);
					_rail.noteResizeGrab(ev.windowID);
					std::ignore = drawToWindows({});
					return true;
				default:
					break;
			}
		}
		return true;
	}

	{
		const auto& r = window->rect();
		const auto& b = window->bounds();
		const auto& scale = window->scale();
		const auto& orientation = window->orientation();
		SDL_LogDebug(SDL_LOG_CATEGORY_APPLICATION,
		             "%s: [%u] %dx%d-%dx%d {%dx%d-%dx%d}{scale=%f,orientation=%s}",
		             sdl::utils::toString(ev.type).c_str(), ev.windowID, r.x, r.y, r.w, r.h, b.x,
		             b.y, b.w, b.h, static_cast<double>(scale),
		             sdl::utils::toString(orientation).c_str());
	}

	switch (ev.type)
	{
		case SDL_EVENT_WINDOW_MOUSE_ENTER:
			return restoreCursor();
		case SDL_EVENT_WINDOW_MOUSE_LEAVE:
			_floatbar.pointerLeft(ev.windowID);
			break;
		case SDL_EVENT_WINDOW_ENTER_FULLSCREEN:
		case SDL_EVENT_WINDOW_LEAVE_FULLSCREEN:
		{
			const bool enter = ev.type == SDL_EVENT_WINDOW_ENTER_FULLSCREEN;
			/* the window manager may change it too */
			_fullscreen = enter;
			_windowFullscreen = enter;
			/* an X11 window manager may add the frame later, without telling: check again */
			_fitPending =
			    !enter && !freerdp_settings_get_bool(context()->settings, FreeRDP_UseMultimon);
			if (_fitPending)
			{
				std::ignore = window->fitToWorkArea();
				std::ignore = SDL_AddTimer(300, fitLater, nullptr);
			}
			if (window == floatbarWindow())
				_floatbar.setFullscreen(enter);
			/* the scaling and the bar may have changed without a resize to follow */
			if (isConnected() && (!window->fill() || !drawToWindow(*window) || !restoreCursor()))
				return false;
		}
		break;
		case SDL_EVENT_WINDOW_DISPLAY_SCALE_CHANGED:
			if (!resizeToScale(window))
				return false;
			updateWindowInfo();
			if (isConnected())
			{
				if (!window->fill())
					return false;
				if (!drawToWindow(*window))
					return false;
				if (!restoreCursor())
					return false;
			}
			break;
		case SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED:
			fitPending(*window);
			if (!resizeToScale(window))
				return false;
			if (!window->fill())
				return false;
			if (!drawToWindow(*window))
				return false;
			if (!restoreCursor())
				return false;
			updateWindowInfo();
			break;
		case SDL_EVENT_WINDOW_RESTORED:
			/* SDL draws nothing into a hidden window on iOS and Android (an app in the
			 * background), the repaint of a resize it got meanwhile included: its picture from
			 * the client's own copy at once, the server's next frames follow */
			if (isConnected())
			{
				if (!window->fill())
					return false;
				if (!drawToWindow(*window))
					return false;
			}
			break;
		case SDL_EVENT_WINDOW_MOVED:
		{
			fitPending(*window);
			auto r = window->rect();
			auto id = window->id();
			SDL_LogDebug(SDL_LOG_CATEGORY_APPLICATION, "%u: %dx%d-%dx%d", id, r.x, r.y, r.w, r.h);
		}
		break;
		case SDL_EVENT_WINDOW_CLOSE_REQUESTED:
		{
			SDL_LogDebug(SDL_LOG_CATEGORY_APPLICATION, "Window closed, terminating RDP session...");
			std::ignore = abortConnect();
		}
		break;
		default:
			break;
	}
	return true;
}

bool SdlContext::handleEvent(const SDL_DisplayEvent& ev)
{
	if (!getDisplayChannelContext().handleEvent(ev))
		return false;
#if SDL_VERSION_ATLEAST(3, 3, 2)
	if (ev.type == SDL_EVENT_DISPLAY_USABLE_BOUNDS_CHANGED)
		_rail.noteUsableBoundsChanged(ev.displayID);
#endif

	if ((ev.type == SDL_EVENT_DISPLAY_ADDED) || (ev.type == SDL_EVENT_DISPLAY_REMOVED))
		_rail.noteDisplaysChanged();

	switch (ev.type)
	{
		case SDL_EVENT_DISPLAY_REMOVED: // Can't show details for this one...
			break;
		default:
		{
			SDL_Rect r = {};
			if (!SDL_GetDisplayBounds(ev.displayID, &r))
				return false;
			const auto name = SDL_GetDisplayName(ev.displayID);
			if (!name)
				return false;
			const auto orientation = SDL_GetCurrentDisplayOrientation(ev.displayID);
			const auto scale = SDL_GetDisplayContentScale(ev.displayID);
			const auto mode = SDL_GetCurrentDisplayMode(ev.displayID);
			if (!mode)
				return false;

			SDL_LogDebug(SDL_LOG_CATEGORY_APPLICATION,
			             "%s: [%u, %s] %dx%d-%dx%d {orientation=%s, scale=%f}%s",
			             sdl::utils::toString(ev.type).c_str(), ev.displayID, name, r.x, r.y, r.w,
			             r.h, sdl::utils::toString(orientation).c_str(), static_cast<double>(scale),
			             sdl::utils::toString(mode).c_str());
		}
		break;
	}
	return true;
}

bool SdlContext::handleEvent(const SDL_MouseButtonEvent& ev)
{
	if (_floatbar.handleEvent(ev))
		return true;
	SDL_Event copy = {};
	copy.button = ev;
	if (_rail.enabled())
	{
		/* Suppress X11 raw button during WM op. */
		const bool suppress = _rail.dragActive(ev.windowID);
		if (ev.type == SDL_EVENT_MOUSE_BUTTON_UP)
			_rail.completeLocalMoveIfPending();
		/* Backstop for a Wayland resize whose MOUSE_ENTER completion never arrived; a fresh press
		 * proves the old grab is over, so a no-op click grab is cancelled here too. */
		if (ev.type == SDL_EVENT_MOUSE_BUTTON_DOWN)
			_rail.completeWaylandResize(true);
		/* activate the clicked window before forwarding, so the click routes to it. */
		if (ev.type == SDL_EVENT_MOUSE_BUTTON_DOWN)
			_rail.ensureActive(ev.windowID);
		if (suppress)
			return true;
		if (ev.type == SDL_EVENT_MOUSE_BUTTON_UP)
		{
			_lastRelease = { ev.windowID, ev.timestamp };
		}
	}

	SDL_FPoint pos{};
	if (!screenToRdp(ev.windowID, { ev.x, ev.y }, pos))
		return true;
	copy.button.x = pos.x;
	copy.button.y = pos.y;

	if (_rail.enabled() && _rail.ownsWindow(ev.windowID))
	{
		/* The window may have moved since the last motion: keep the server's position. */
		if ((ev.windowID == _lastMotion.window) && (_lastMotion.epoch == _rail.pointerEpoch()) &&
		    (fabsf(ev.x - _lastMotion.local.x) < FLT_EPSILON) &&
		    (fabsf(ev.y - _lastMotion.local.y) < FLT_EPSILON))
		{
			copy.button.x = _lastMotion.server.x;
			copy.button.y = _lastMotion.server.y;
		}
		/* Record the forwarded left press: it is the anchor of any server modal move/size
		 * loop this press starts (the loop moves the window by release - anchor). */
		if ((ev.type == SDL_EVENT_MOUSE_BUTTON_DOWN) && (ev.button == SDL_BUTTON_LEFT))
			_rail.noteLeftPress(copy.button.x, copy.button.y);
	}
	return SdlTouch::handleEvent(this, copy.button);
}

bool SdlContext::handlePenEvent(const SDL_Event& ev)
{
	if (!SdlPen::available(this))
		return true;
	/* Same mapping as the mouse, so it covers desktop and RemoteApp windows. */
	SDL_FPoint pos{};
	if (!screenToRdp(ev.pmotion.windowID, { ev.pmotion.x, ev.pmotion.y }, pos))
		return true;
	return _pen.handleEvent(this, ev, pos);
}

bool SdlContext::handleEvent(const SDL_TouchFingerEvent& ev)
{
	/* SDL also reports the pen as a finger. Drop that when it is sent as a pen. */
	if ((ev.touchID == SDL_PEN_TOUCHID) && SdlPen::available(this))
		return true;
	if (_floatbar.handleEvent(ev))
		return true;
	if (!getWindowForId(ev.windowID))
		return true;
	/* Finger positions are normalized to the window size in points. */
	int w = 0;
	int h = 0;
	if (!SDL_GetWindowSize(SDL_GetWindowFromID(ev.windowID), &w, &h))
		return true;
	const auto fw = static_cast<float>(w);
	const auto fh = static_cast<float>(h);
	SDL_FPoint pos{};
	SDL_FPoint delta{ ev.dx * fw, ev.dy * fh };
	if (!screenToRdp(ev.windowID, { ev.x * fw, ev.y * fh }, pos, &delta))
		return true;
	SDL_Event copy{};
	copy.tfinger = ev;
	copy.tfinger.x = pos.x;
	copy.tfinger.y = pos.y;
	copy.tfinger.dx = delta.x;
	copy.tfinger.dy = delta.y;
	return SdlTouch::handleEvent(this, copy.tfinger);
}

void SdlContext::addOrUpdateDisplay(SDL_DisplayID id)
{
	auto monitor = SdlWindow::query(id, false);
	if ((monitor.width <= 0) || (monitor.height <= 0))
	{
		WLog_Print(getWLog(), WLOG_WARN, "display %" PRIu32 " has no usable size, skipped", id);
		return;
	}
	_displays.emplace(id, monitor);

	/* The logical bounds and the primary are read here, on the thread SDL display functions
	 * must be called from; updateDisplayOffsets() also runs when the selection is set during
	 * connect, on another thread. */
	_displayBounds.clear();
	for (const auto& entry : _displays)
	{
		SDL_Rect bounds{};
		std::ignore = SDL_GetDisplayBounds(entry.first, &bounds);
		_displayBounds.emplace(entry.first, bounds);
	}
	_primaryDisplay = SDL_GetPrimaryDisplay();
	updateDisplayOffsets();
	updateMonitorDataFromOffsets();
}

void SdlContext::updateDisplayOffsets()
{
	/* Update actual display rectangles from the logical display bounds and the known pixel
	 * width and height of each display. */
	_offsets.clear();
	for (const auto& entry : _displays)
	{
		SDL_Rect bounds{};
		const auto found = _displayBounds.find(entry.first);
		if (found != _displayBounds.end())
			bounds = found->second;

		SDL_Rect pixel{};
		pixel.w = entry.second.width;
		pixel.h = entry.second.height;
		_offsets.emplace(entry.first, std::pair{ bounds, pixel });
	}

	if (_offsets.empty())
		return;
	sdl_display_offsets::update(_offsets, _primaryDisplay, _monitorIds);
	for (auto& entry : _displays)
	{
		const auto& pixel = _offsets.at(entry.first).second;
		entry.second.x = pixel.x;
		entry.second.y = pixel.y;
	}
}

void SdlContext::deleteDisplay(SDL_DisplayID id)
{
	_displays.erase(id);
}

SDL_FPoint SdlContext::applyLocalScaling(const SDL_FPoint& val) const
{
	if (!useLocalScale())
		return val;

	auto rval = val;
	rval.x *= _localScale.x;
	rval.y *= _localScale.y;
	return rval;
}

bool SdlContext::screenToRdp(SDL_WindowID id, const SDL_FPoint& pos, SDL_FPoint& rpos,
                             SDL_FPoint* delta)
{
	if (_rail.enabled() && _rail.dragPointer(id, rpos))
		return true;
	const auto origin = inputOrigin();
	std::optional<size_t> source;
	const auto windows = inputWindows(id, origin, source);
	if (!source)
		return false;
	const SDL_FPoint local = _rail.enabled() ? _rail.hitPosition(id, pos) : pos;
	const auto mapped = sdl_window_to_input(windows, *source, local, origin);
	if (!mapped)
		return false;
	rpos = *mapped;
	if (delta)
		*delta = sdl_window_delta_to_input(windows.at(*source), *delta);
	return true;
}

SDL_Point SdlContext::inputOrigin() const
{
	auto settings = context()->settings;
	const auto count = freerdp_settings_get_uint32(settings, FreeRDP_MonitorCount);
	std::vector<SDL_Rect> layout;
	layout.reserve(count);
	for (UINT32 x = 0; x < count; x++)
	{
		const auto* monitor = static_cast<const rdpMonitor*>(
		    freerdp_settings_get_pointer_array(settings, FreeRDP_MonitorDefArray, x));
		if (monitor)
			layout.push_back({ monitor->x, monitor->y, monitor->width, monitor->height });
	}
	return sdl_layout_input_origin(layout);
}

SdlInputWindow SdlContext::inputWindowGeometry(SDL_Window* window, SDL_Renderer* renderer)
{
	SdlInputWindow input{};
	if (!window)
		return input;

	/* Wayland cannot report window positions; such windows keep their own mapping. */
	if (!sdl::utils::isWaylandDriver())
	{
		SDL_Rect bounds{};
		if (SDL_GetWindowPosition(window, &bounds.x, &bounds.y) &&
		    SDL_GetWindowSize(window, &bounds.w, &bounds.h))
		{
			/* A popup's position is relative to its parent. */
			const SDL_WindowFlags popup = SDL_WINDOW_TOOLTIP | SDL_WINDOW_POPUP_MENU;
			bool known = true;
			for (auto* w = window; known && ((SDL_GetWindowFlags(w) & popup) != 0);)
			{
				w = SDL_GetWindowParent(w);
				int px = 0;
				int py = 0;
				known = w && SDL_GetWindowPosition(w, &px, &py);
				bounds.x += px;
				bounds.y += py;
			}
			/* Unknown: the window keeps its own mapping. */
			if (known)
				input.local = bounds;
		}
	}

	/* Without a renderer, positions are used as they are. */
	if (renderer)
		input.density = SDL_GetWindowPixelDensity(window);
	return input;
}

std::vector<SdlInputWindow> SdlContext::inputWindows(SDL_WindowID id, const SDL_Point& origin,
                                                     std::optional<size_t>& source)
{
	source.reset();
	std::vector<SdlInputWindow> windows;
	windows.reserve(_windows.size());

	const auto multimon = freerdp_settings_get_bool(context()->settings, FreeRDP_UseMultimon);
	for (auto& entry : _windows)
	{
		auto& window = entry.second;
		const auto isSource = (entry.first == id);
		/* The RemoteApp desktop window is hidden unless needed. */
		if (!isSource && ((SDL_GetWindowFlags(window.window()) & SDL_WINDOW_HIDDEN) != 0))
			continue;

		auto input = inputWindowGeometry(window.window(), window.renderer());
		if (window.renderer() && useLocalScale())
			input.scale = _localScale;
		/* Without /multimon the single window is the only 'monitor': it shows the whole
		 * desktop, from the layout origin. */
		input.layout = multimon ? window.layoutPosition() : origin;
		if (isSource)
			source = windows.size();
		windows.push_back(input);
	}

	_rail.inputWindows(id, windows, source);
	return windows;
}

SDL_FPoint SdlContext::pixelToScreen(SDL_WindowID id, const SDL_FPoint& pos)
{
	auto w = getWindowForId(id);
	if (!w)
	{
		if (_rail.enabled() && _rail.ownsWindow(id))
			return pos;
		return {};
	}

	/* Ignore errors here, sometimes SDL has no renderer */
	auto renderer = w->renderer();
	if (!renderer)
		return pos;

	SDL_FPoint rpos{};
	if (!SDL_RenderCoordinatesToWindow(renderer, pos.x, pos.y, &rpos.x, &rpos.y))
		return {};
	return applyLocalScaling(rpos);
}

SDL_FRect SdlContext::pixelToScreen(SDL_WindowID id, const SDL_FRect& pos, bool round)
{
	const auto fpos = pixelToScreen(id, SDL_FPoint{ pos.x, pos.y });
	const auto size = pixelToScreen(id, SDL_FPoint{ pos.w, pos.h });
	SDL_FRect r{ fpos.x, fpos.y, size.x, size.y };
	if (round)
	{
		r.w = std::ceil(r.w);
		r.h = std::ceil(r.h);
		r.x = std::floor(r.x);
		r.y = std::floor(r.y);
	}
	return r;
}

bool SdlContext::handleEvent(const SDL_Event& ev)
{
	if ((ev.type >= SDL_EVENT_DISPLAY_FIRST) && (ev.type <= SDL_EVENT_DISPLAY_LAST))
	{
		const auto& dev = ev.display;
		return handleEvent(dev);
	}
	if ((ev.type >= SDL_EVENT_WINDOW_FIRST) && (ev.type <= SDL_EVENT_WINDOW_LAST))
	{
		const auto& wev = ev.window;
		return handleEvent(wev);
	}
	switch (ev.type)
	{
		case SDL_EVENT_RENDER_TARGETS_RESET:
		case SDL_EVENT_RENDER_DEVICE_RESET:
		case SDL_EVENT_WILL_ENTER_FOREGROUND:
			return redraw();
		default:
			break;
	}

	if (!isConnected())
		return true;

	switch (ev.type)
	{
		case SDL_EVENT_FINGER_DOWN:
		case SDL_EVENT_FINGER_UP:
		case SDL_EVENT_FINGER_MOTION:
		{
			const auto& cev = ev.tfinger;
			return handleEvent(cev);
		}
		case SDL_EVENT_PEN_DOWN:
		case SDL_EVENT_PEN_UP:
		case SDL_EVENT_PEN_MOTION:
		case SDL_EVENT_PEN_BUTTON_DOWN:
		case SDL_EVENT_PEN_BUTTON_UP:
		case SDL_EVENT_PEN_AXIS:
			return handlePenEvent(ev);
		case SDL_EVENT_PEN_PROXIMITY_OUT:
			/* Without this the server keeps the pen hovering and it fights with the mouse. */
			if (!SdlPen::available(this))
				return true;
			return sdl::utils::inputSent(context(), getWLog(),
			                             freerdp_client_pen_cancel_all(common()), "pen");
		case SDL_EVENT_MOUSE_MOTION:

		{
			const auto& cev = ev.motion;
			return handleEvent(cev);
		}
		case SDL_EVENT_MOUSE_BUTTON_DOWN:
		case SDL_EVENT_MOUSE_BUTTON_UP:
		{
			const auto& cev = ev.button;
			return handleEvent(cev);
		}
		case SDL_EVENT_MOUSE_WHEEL:
		{
			const auto& cev = ev.wheel;
			return handleEvent(cev);
		}
		case SDL_EVENT_CLIPBOARD_UPDATE:
		{
			const auto& cev = ev.clipboard;
			return getClipboardChannelContext().handleEvent(cev);
		}
		case SDL_EVENT_TEXT_EDITING_CANDIDATES:
		{
			const auto& cev = ev.edit_candidates;
			return getInputChannelContext().handleEvent(cev);
		}
		case SDL_EVENT_TEXT_EDITING:
		{
			const auto& cev = ev.edit;
			return getInputChannelContext().handleEvent(cev);
		}
		case SDL_EVENT_TEXT_INPUT:
		{
			const auto& cev = ev.text;
			return getInputChannelContext().handleEvent(cev);
		}

		case SDL_EVENT_KEY_DOWN:
		case SDL_EVENT_KEY_UP:
		{
			const auto& cev = ev.key;
			return getInputChannelContext().handleEvent(cev);
		}
		default:
			return true;
	}
}

COMMAND_LINE_ARGUMENT_A* SdlContext::args()
{
	return _args.data();
}

size_t SdlContext::argsCount() const
{
	if (_args.size() <= 1)
		return 0;
	return _args.size() - 1;
}

int SdlContext::argumentHandler(const COMMAND_LINE_ARGUMENT_A* arg, void* custom)
{
	auto sdl = static_cast<SdlContext*>(custom);
	if (!sdl)
		return -1;

	if (arg->Name)
	{
		if (strcmp(arg->Name, sdl_allow_screensaver) == 0)
		{
			sdl->_allowScreenSaver = (arg->Value != nullptr);
			if (arg->Value != nullptr)
			{
				if (!SDL_SetHint(SDL_HINT_VIDEO_ALLOW_SCREENSAVER, "1"))
				{
					SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
					             "SDL_SetHint(SDL_HINT_VIDEO_ALLOW_SCREENSAVER) failed with %s",
					             SDL_GetError());
					return -2;
				}
			}
		}
		else if (strcmp(arg->Name, sdl_connection_dialog) == 0)
			sdl->_connectionDialog = (arg->Value != nullptr);
		else if (strcmp(arg->Name, sdl_info) == 0)
		{
			if (!sdl->_overlay.show(arg->Value != nullptr))
				return -2;
		}
	}
	return 0;
}

void SdlContext::applyMonitorScaleOverride(rdpMonitor& monitor) const
{
	freerdp_client_apply_monitor_scale(context()->settings, &monitor);
}

CriticalSection& SdlContext::lock()
{
	return _critical;
}

std::vector<rdpPointer*>& SdlContext::pointers()
{
	return _valid_pointers;
}

bool SdlContext::contains(const rdpPointer* ptr) const
{
	for (const auto& cur : _valid_pointers)
	{
		if (cur == ptr)
			return true;
	}
	return false;
}

bool SdlContext::credentialsRead() const
{
	return _credentialsRead;
}

void SdlContext::setCredentialsRead()
{
	_credentialsRead = true;
}

SdlWheelAxis& SdlContext::wheelAxis(bool horizontal)
{
	return horizontal ? _wheelX : _wheelY;
}

bool SdlContext::resizeToScale(SdlWindow* window)
{
	if (freerdp_settings_get_bool(context()->settings, FreeRDP_SmartSizing) ||
	    freerdp_settings_get_bool(context()->settings, FreeRDP_Fullscreen))
		return true;
	if (!useLocalScale())
		return true;
	if (!window)
		return false;
	return window->resizeToScale();
}

bool SdlContext::useLocalScale() const
{
	const auto ssize = freerdp_settings_get_bool(context()->settings, FreeRDP_SmartSizing);
	if (ssize)
		return true;
	const auto dynResize =
	    freerdp_settings_get_bool(context()->settings, FreeRDP_DynamicResolutionUpdate);
	/* a session started in fullscreen is the monitor's size: scaled only in a window */
	const auto fs =
	    freerdp_settings_get_bool(context()->settings, FreeRDP_Fullscreen) && _windowFullscreen;
	const auto multimon = freerdp_settings_get_bool(context()->settings, FreeRDP_UseMultimon);
	return !dynResize && !fs && !multimon;
}

bool SdlContext::drawToWindows(const std::vector<SDL_Rect>& rects)
{
	/* RAIL damage is per-window (_gfxDamage), not in the rects queue: repaint every tick. */
	if (_rail.enabled())
	{
		for (auto& window : _windows)
		{
			if ((SDL_GetWindowFlags(window.second.window()) & SDL_WINDOW_HIDDEN) == 0)
				SDL_HideWindow(window.second.window());
		}

		std::unique_lock lock(_critical);
		_rail.paint(_primary.get(), pixelFormat(), rects);
		return true;
	}

	/* Non-RAIL mode (e.g. Non-Monitored Desktop during UAC / Consent UI): show the desktop window.
	 * Before the RemoteApp starts, only when the logon needs the user. */
	if (freerdp_settings_get_bool(context()->settings, FreeRDP_RemoteApplicationMode) &&
	    !_rail.desktopMayShow())
		return true;
	bool firstShow = false;
	for (auto& window : _windows)
	{
		if (SDL_GetWindowFlags(window.second.window()) & SDL_WINDOW_HIDDEN)
		{
			SDL_ShowWindow(window.second.window());
			SDL_RaiseWindow(window.second.window());
			firstShow = true;
		}
	}

	if (rects.empty() && !firstShow)
		return true;

	std::vector<SDL_Rect> drawRects = rects;
	{
		std::unique_lock lock(_critical);
		if ((drawRects.empty() || firstShow) && _primary)
			drawRects = { { 0, 0, _primary->w, _primary->h } };
	}

	for (auto& window : _windows)
	{
		if (!drawToWindow(window.second, drawRects))
			return false;
	}

	return true;
}

BOOL SdlContext::desktopResize(rdpContext* context)
{
	rdpGdi* gdi = nullptr;
	rdpSettings* settings = nullptr;
	auto sdl = get_context(context);

	WINPR_ASSERT(sdl);
	WINPR_ASSERT(context);

	settings = context->settings;
	WINPR_ASSERT(settings);

	std::unique_lock lock(sdl->_critical);
	gdi = context->gdi;
	if (!gdi_resize(gdi, freerdp_settings_get_uint32(settings, FreeRDP_DesktopWidth),
	                freerdp_settings_get_uint32(settings, FreeRDP_DesktopHeight)))
		return FALSE;
	return sdl->createPrimary();
}

/* This function is called to output a System BEEP */
BOOL SdlContext::playSound(rdpContext* context, const PLAY_SOUND_UPDATE* play_sound)
{
	/* TODO: Implement */
	WINPR_UNUSED(context);
	WINPR_UNUSED(play_sound);
	return TRUE;
}

/* This function is called whenever a new frame starts.
 * It can be used to reset invalidated areas. */
BOOL SdlContext::beginPaint(rdpContext* context)
{
	auto gdi = context->gdi;
	WINPR_ASSERT(gdi);
	WINPR_ASSERT(gdi->primary);

	HGDI_DC hdc = gdi->primary->hdc;
	WINPR_ASSERT(hdc);
	if (!hdc->hwnd)
		return TRUE;

	HGDI_WND hwnd = hdc->hwnd;
	WINPR_ASSERT(hwnd->invalid);
	hwnd->invalid->null = TRUE;
	hwnd->ninvalid = 0;

	return TRUE;
}

bool SdlContext::redraw(bool suppress) const
{
	if (!_connected)
		return true;

	/* RemoteApp desktop windows are placeholders, hiding one must not stop server output. */
	if (suppress && freerdp_settings_get_bool(context()->settings, FreeRDP_RemoteApplicationMode))
		return true;

	auto gdi = context()->gdi;
	WINPR_ASSERT(gdi);
	/* the connection being made again (an iPhone app back from the background, its connection
	 * gone meanwhile): nothing to tell, the new connection starts with the screen on; the
	 * drawing goes by the window's state */
	if (freerdp_get_state(context()) < CONNECTION_STATE_ACTIVE)
	{
		gdi->suppressOutput = suppress;
		return true;
	}
	/* only a hint to save the link: a connection that cannot take it is the connection loop's
	 * to reconnect or end, never this window event's */
	if (!gdi_send_suppress_output(gdi, suppress))
		WLog_Print(_log, WLOG_WARN, "the server could not be told to %s the screen's updates",
		           suppress ? "stop" : "resume");
	return true;
}

void SdlContext::setConnected(bool val)
{
	_connected = val;
}

bool SdlContext::isConnected() const
{
	return _connected;
}

/* Stop requested by the user. Overwrite any earlier error with CONNECT_CANCELLED,
 * otherwise an auto reconnect ignores the stop. */
bool SdlContext::abortConnect() const
{
	freerdp_set_last_error(context(), FREERDP_ERROR_CONNECT_CANCELLED);
	return freerdp_abort_connect_context(context());
}

rdpContext* SdlContext::context() const
{
	WINPR_ASSERT(_context);
	return _context;
}

rdpClientContext* SdlContext::common() const
{
	return reinterpret_cast<rdpClientContext*>(context());
}

bool SdlContext::setCursor(CursorType type)
{
	_cursorType = type;
	return restoreCursor();
}

bool SdlContext::setCursor(const rdpPointer* cursor)
{
	std::unique_lock lock(_critical);
	if (!contains(cursor))
		return true;

	_cursor = { sdl_Pointer_Copy(cursor), sdl_PointerFreeCopyAll };
	return setCursor(CURSOR_IMAGE);
}

rdpPointer* SdlContext::cursor() const
{
	return _cursor.get();
}

SDL_Window* SdlContext::cursorWindow() const
{
	/* A pen does not give a window the mouse focus. */
	if (auto window = SDL_GetMouseFocus())
		return window;
	return SDL_GetWindowFromID(_pen.window());
}

bool SdlContext::restoreCursor()
{
	if (_floatbar.ownsCursor() && _floatbar.applyCursor())
		return true;
	WLog_Print(getWLog(), WLOG_TRACE, "restore cursor: %d", _cursorType);
	switch (_cursorType)
	{
		case CURSOR_NULL:
			if (!SDL_HideCursor())
			{
				WLog_Print(getWLog(), WLOG_ERROR, "SDL_HideCursor failed");
				return false;
			}

			setHasCursor(false);
			return true;

		case CURSOR_DEFAULT:
		{
			auto def = SDL_GetDefaultCursor();
			if (!SDL_SetCursor(def))
			{
				WLog_Print(getWLog(), WLOG_ERROR, "SDL_SetCursor(default=%p) failed",
				           static_cast<void*>(def));
				return false;
			}
			if (!SDL_ShowCursor())
			{
				WLog_Print(getWLog(), WLOG_ERROR, "SDL_ShowCursor failed");
				return false;
			}
			setHasCursor(true);
			return true;
		}
		case CURSOR_IMAGE:
			setHasCursor(true);
			return sdl_Pointer_Set_Process(this);
		default:
			WLog_Print(getWLog(), WLOG_ERROR, "Unknown cursorType %s",
			           sdl::utils::toString(_cursorType).c_str());
			return false;
	}
}

void SdlContext::setMonitorIds(const std::vector<SDL_DisplayID>& ids)
{
	_monitorIds.clear();
	for (auto id : ids)
	{
		_monitorIds.push_back(id);
	}
	/* Only the selected displays are sent, so only they need to fit together. This runs during
	 * connect, outside the thread that owns the windows; they are not touched here and are
	 * created from the updated displays. */
	updateDisplayOffsets();
}

const std::vector<SDL_DisplayID>& SdlContext::monitorIds() const
{
	return _monitorIds;
}

int64_t SdlContext::monitorId(uint32_t index) const
{
	if (index >= _monitorIds.size())
	{
		return -1;
	}
	return _monitorIds.at(index);
}

void SdlContext::push(std::vector<SDL_Rect>&& rects)
{
	std::unique_lock lock(_queue_mux);
	_queue.emplace(std::move(rects));
}

std::vector<SDL_Rect> SdlContext::pop()
{
	std::unique_lock lock(_queue_mux);
	if (_queue.empty())
	{
		return {};
	}
	auto val = std::move(_queue.front());
	_queue.pop();
	return val;
}

bool SdlContext::setFullscreen(bool enter, bool forceOriginalDisplay)
{
	for (const auto& window : _windows)
	{
		if (!sdl_push_user_event(SDL_EVENT_USER_WINDOW_FULLSCREEN, &window.second, enter,
		                         forceOriginalDisplay))
			return false;
	}
	_fullscreen = enter;
	return true;
}

bool SdlContext::setMinimized()
{
	return sdl_push_user_event(SDL_EVENT_USER_WINDOW_MINIMIZE);
}

bool SdlContext::grabMouse() const
{
	return _grabMouse;
}

bool SdlContext::toggleGrabMouse()
{
	return setGrabMouse(!grabMouse());
}

bool SdlContext::setGrabMouse(bool enter)
{
	_grabMouse = enter;
	return true;
}

bool SdlContext::grabKeyboard() const
{
	return _grabKeyboard;
}

bool SdlContext::toggleGrabKeyboard()
{
	return setGrabKeyboard(!grabKeyboard());
}

bool SdlContext::setGrabKeyboard(bool enter)
{
	_grabKeyboard = enter;
	return true;
}

bool SdlContext::setResizeable(bool enable)
{
	const auto settings = context()->settings;
	const bool dyn = freerdp_settings_get_bool(settings, FreeRDP_DynamicResolutionUpdate);
	const bool smart = freerdp_settings_get_bool(settings, FreeRDP_SmartSizing);
	bool use = (dyn && enable) || smart;

	for (const auto& window : _windows)
	{
		if (!sdl_push_user_event(SDL_EVENT_USER_WINDOW_RESIZEABLE, &window.second, use))
			return false;
	}
	_resizeable = use;

	return true;
}

bool SdlContext::resizeable() const
{
	return _resizeable;
}

bool SdlContext::toggleResizeable()
{
	return setResizeable(!resizeable());
}

bool SdlContext::fullscreen() const
{
	return _fullscreen;
}

bool SdlContext::toggleFullscreen()
{
	return setFullscreen(!fullscreen());
}

/* ---- rdpContext::windowInfoService ---- */

static bool window_info_equal(const WTS_WINDOW_INFO& a, const WTS_WINDOW_INFO& b)
{
	const bool scale = fabsf(a.scale - b.scale) <= FLT_EPSILON;
	return (a.hwnd == b.hwnd) && (a.remoteWidth == b.remoteWidth) &&
	       (a.remoteHeight == b.remoteHeight) && (a.viewWidth == b.viewWidth) &&
	       (a.viewHeight == b.viewHeight) && (a.scrollX == b.scrollX) && (a.scrollY == b.scrollY) &&
	       scale;
}

/** @brief the handle for WTS_WINDOW_INFO::hwnd: the HWND, the X11 Window, nullptr on Wayland */
static HWND native_window(SDL_Window* window)
{
	if (!window)
		return nullptr;
	auto props = SDL_GetWindowProperties(window);
#if defined(_WIN32)
	return static_cast<HWND>(
	    SDL_GetPointerProperty(props, SDL_PROP_WINDOW_WIN32_HWND_POINTER, nullptr));
#else
	return reinterpret_cast<HWND>(
	    static_cast<uintptr_t>(SDL_GetNumberProperty(props, SDL_PROP_WINDOW_X11_WINDOW_NUMBER, 0)));
#endif
}

void SdlContext::updateWindowInfo()
{
	WTS_WINDOW_INFO info{};
	auto window = getFirstWindow();
	if (window && window->window())
	{
		auto settings = _context->settings;
		info.hwnd = native_window(window->window());
		info.remoteWidth =
		    static_cast<INT32>(freerdp_settings_get_uint32(settings, FreeRDP_DesktopWidth));
		info.remoteHeight =
		    static_cast<INT32>(freerdp_settings_get_uint32(settings, FreeRDP_DesktopHeight));
		int w = 0;
		int h = 0;
		if (SDL_GetWindowSizeInPixels(window->window(), &w, &h))
		{
			info.viewWidth = w;
			info.viewHeight = h;
		}
		/* session pixels to native pixels */
		const float density = SDL_GetWindowPixelDensity(window->window());
		const auto p0 = pixelToScreen(window->id(), SDL_FPoint{ 0, 0 });
		const auto p1 = pixelToScreen(window->id(), SDL_FPoint{ 1000, 1000 });
		const float scale = (p1.x - p0.x) * density / 1000.0f;
		info.scale = (scale > 0.0f) ? scale : 1.0f;
	}

	{
		std::scoped_lock lock(_windowInfoLock);
		if (window_info_equal(info, _desktopWindowInfo))
			return;
		_desktopWindowInfo = info;
	}
	if (!_rail.enabled())
		freerdp_client_window_info_service_changed(_context->windowInfoService, 0);
}

void SdlContext::railWindowInfoChanged(uint64_t remoteId)
{
	bool first = false;
	{
		std::scoped_lock lock(_windowInfoLock);
		first = _railWindowInfoPending.empty();
		_railWindowInfoPending.insert(remoteId);
	}
	if (first)
		std::ignore = sdl_push_user_event(SDL_EVENT_USER_WINDOW_INFO);
}

void SdlContext::flushWindowInfo()
{
	std::set<uint64_t> pending;
	{
		std::scoped_lock lock(_windowInfoLock);
		pending.swap(_railWindowInfoPending);
	}

	for (const auto id : pending)
	{
		WTS_WINDOW_INFO info{};
		SDL_Window* window = nullptr;
		/* RemoteApp windows are drawn 1:1: the same remote and view size, scale left at 0 */
		if (_rail.windowGeometry(id, window, info.viewWidth, info.viewHeight))
		{
			info.hwnd = native_window(window);
			info.remoteWidth = info.viewWidth;
			info.remoteHeight = info.viewHeight;
		}
		{
			std::scoped_lock lock(_windowInfoLock);
			if (info.viewWidth > 0)
				_railWindowInfo[id] = info;
			else
				_railWindowInfo.erase(id);
		}
		if (info.viewWidth > 0)
			freerdp_client_window_info_service_changed(_context->windowInfoService, id);
	}
}

HRESULT SdlContext::windowInfoGet(void* custom, UINT64 remoteHwnd, WTS_WINDOW_INFO* info)
{
	auto sdl = static_cast<SdlContext*>(custom);
	WINPR_ASSERT(sdl);
	WINPR_ASSERT(info);

	std::scoped_lock lock(sdl->_windowInfoLock);
	if (!sdl->_rail.enabled())
	{
		/* remoteHwnd only means something in RemoteApp */
		if (!sdl->_desktopWindowInfo.hwnd && (sdl->_desktopWindowInfo.viewWidth == 0))
			return E_UNEXPECTED; /* no window yet */
		*info = sdl->_desktopWindowInfo;
		return S_OK;
	}
	auto it = sdl->_railWindowInfo.find(remoteHwnd);
	if (it == sdl->_railWindowInfo.end())
		return E_INVALIDARG;
	*info = it->second;
	return S_OK;
}

UINT32 SdlContext::windowInfoSessionType(void* custom)
{
	auto sdl = static_cast<SdlContext*>(custom);
	WINPR_ASSERT(sdl);
	return sdl->_rail.enabled() ? WTS_RDP_SESSION_TYPE_REMOTEAPP : WTS_RDP_SESSION_TYPE_DESKTOP;
}

/* ---- mapped renderers (rdpContext::bitmapRenderService): the channels' calls come from their
 * threads, the textures are the main thread's ---- */

Uint64 SdlContext::rendererAdd(UINT64 mappingId, IWTSBitmapRendererCallback* callback)
{
	std::scoped_lock lock(_rendererLock);
	const auto id = _nextRenderer++;
	auto& r = _renderers[id];
	r.mappingId = mappingId;
	r.callback = callback;
	if (callback)
		callback->AddRef();
	return id;
}

bool SdlContext::rendererFrame(Uint64 id, const BYTE* data, UINT32 width, UINT32 height,
                               LONG stride)
{
	if ((width == 0) || (height == 0) || (stride <= 0))
		return false;

	{
		std::scoped_lock lock(_rendererLock);
		auto it = _renderers.find(id);
		if (it == _renderers.end())
			return false;
		auto& r = it->second;
		/* Render's buffer is the caller's for the call only */
		const size_t row = static_cast<size_t>(width) * 4;
		r.pixels.resize(row * height);
		for (UINT32 y = 0; y < height; y++)
		{
			const auto offset = row * y;
			const auto end = offset + row;
			const auto dataoffset = 1ull * y * static_cast<size_t>(stride);

			try
			{
				auto& ptr = r.pixels.at(offset);
				std::ignore = r.pixels.at(end - 1);
				memcpy(&ptr, &data[dataoffset], row);
			}
			catch (std::out_of_range& ex)
			{
				SDL_Log("failed to render: %s", ex.what());
				return false;
			}
		}
		r.pitch = static_cast<int>(row);
		r.width = static_cast<int>(width);
		r.height = static_cast<int>(height);
		r.dirty = true;
	}
	renderersChanged();
	return true;
}

void SdlContext::rendererRemove(Uint64 id)
{
	IWTSBitmapRendererCallback* callback = nullptr;
	{
		std::scoped_lock lock(_rendererLock);
		auto it = _renderers.find(id);
		if (it == _renderers.end())
			return;
		callback = it->second.callback;
		_renderers.erase(it);
	}
	if (callback)
		callback->Release();
	renderersChanged();
}

bool SdlContext::hasRenderers()
{
	std::scoped_lock lock(_rendererLock);
	return !_renderers.empty();
}

void SdlContext::renderersChanged()
{
	/* one pending event at a time: frames coming faster than we draw are coalesced */
	if (!_renderersPending.exchange(true))
		std::ignore = sdl_push_user_event(SDL_EVENT_USER_RENDERER);
}

bool SdlContext::presentRenderers()
{
	_renderersPending = false;
	if (!isConnected())
		return true;

	/* OnTargetSizeChanged() calls, made once _rendererLock is released */
	std::vector<std::pair<IWTSBitmapRendererCallback*, WTS_RECT>> targets;
	{
		std::scoped_lock lock(_rendererLock);

		/* a renderer is placed by its mapping's geometry (MS-RDPEGT), hidden without one */
		struct Placement
		{
			bool visible = false;
			SDL_Rect rect{};
			std::vector<SDL_Rect> region; /* the visible parts, empty: all of it */
		};
		std::map<Uint64, Placement> placements;
		rdpGdi* gdi = _context->gdi;
		GeometryClientContext* geometry = gdi ? gdi->geometry : nullptr;
		if (geometry && geometry->geometries)
		{
			HashTable_Lock(geometry->geometries);
			for (auto& kv : _renderers)
			{
				auto g = static_cast<const MAPPED_GEOMETRY*>(
				    HashTable_GetItemValue(geometry->geometries, &kv.second.mappingId));
				if (!g)
					continue;
				Placement p;
				p.rect = { static_cast<int>(g->topLevelLeft + g->left),
					       static_cast<int>(g->topLevelTop + g->top),
					       static_cast<int>(std::max<INT64>(0, g->right - g->left)),
					       static_cast<int>(std::max<INT64>(0, g->bottom - g->top)) };
				p.visible = (p.rect.w > 0) && (p.rect.h > 0);
				/* the region's rectangles are relative to the tracked rectangle */
				INT64 area = 0;
				for (UINT32 i = 0; g->geometry.rects && (i < g->geometry.nRectCount); i++)
				{
					const RDP_RECT& r = g->geometry.rects[i];
					const int left = std::max(0, static_cast<int>(r.x));
					const int top = std::max(0, static_cast<int>(r.y));
					const int right = std::min(p.rect.w, r.x + r.width);
					const int bottom = std::min(p.rect.h, r.y + r.height);
					if ((right <= left) || (bottom <= top))
						continue;
					area += static_cast<INT64>(right - left) * (bottom - top);
					p.region.push_back(
					    { p.rect.x + left, p.rect.y + top, right - left, bottom - top });
				}
				if (area >= static_cast<INT64>(p.rect.w) * p.rect.h)
					p.region.clear();
				placements[kv.first] = std::move(p);
			}
			HashTable_Unlock(geometry->geometries);
		}

		for (auto& kv : _renderers)
		{
			auto& r = kv.second;
			const auto& p = placements[kv.first];
			if (p.visible && r.callback && !SDL_RectsEqual(&p.rect, &r.target))
			{
				r.target = p.rect;
				r.callback->AddRef();
				targets.emplace_back(r.callback, WTS_RECT{ p.rect.x, p.rect.y, p.rect.x + p.rect.w,
				                                           p.rect.y + p.rect.h });
			}
		}

		for (auto& w : _windows)
		{
			auto& window = w.second;
			window.pruneVideoOverlays([this](Uint64 id) { return _renderers.count(id) != 0; });
			for (auto& kv : _renderers)
			{
				auto& r = kv.second;
				const auto& p = placements[kv.first];
				/* where the session is drawn in the window: as drawToWindow() does */
				SDL_Point offset{ 0, 0 };
				if (!useLocalScale() &&
				    freerdp_settings_get_bool(context()->settings, FreeRDP_UseMultimon))
					offset = { window.offsetX(), window.offsetY() };
				auto toWindow = [&](const SDL_Rect& rc)
				{
					if (useLocalScale())
						return SDL_FRect{ static_cast<float>(rc.x) * _localScale.x,
							              static_cast<float>(rc.y) * _localScale.y,
							              static_cast<float>(rc.w) * _localScale.x,
							              static_cast<float>(rc.h) * _localScale.y };
					return SDL_FRect{ static_cast<float>(rc.x + offset.x),
						              static_cast<float>(rc.y + offset.y), static_cast<float>(rc.w),
						              static_cast<float>(rc.h) };
				};
				const SDL_FRect dst = toWindow(p.rect);
				std::vector<SDL_FRect> clip;
				clip.reserve(p.region.size());
				for (const auto& rc : p.region)
					clip.push_back(toWindow(rc));
				const bool visible = p.visible && !r.pixels.empty();
				if (!window.setVideoOverlay(kv.first, r.dirty ? r.pixels.data() : nullptr, r.pitch,
				                            r.width, r.height, dst, clip, visible))
					continue;
			}
			present(window);
		}
		for (auto& kv : _renderers)
			kv.second.dirty = false;
	}

	for (auto& t : targets)
	{
		std::ignore = t.first->OnTargetSizeChanged(t.second);
		t.first->Release();
	}
	return true;
}
