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
#pragma once

#include <map>
#include <memory>
#include <optional>
#include <sstream>
#include <vector>
#include <set>
#include <mutex>
#include <queue>
#include <thread>
#include <atomic>

#include <freerdp/freerdp.h>
#include <freerdp/client/window_info_service.h>
#include <freerdp/client/rdpgfx.h>

#include <SDL3/SDL.h>

#include <sdl_common_utils.hpp>

#include "sdl_input_mapping.hpp"
#include "sdl_window.hpp"
#include "sdl_disp.hpp"
#include "sdl_clip.hpp"
#include "sdl_input.hpp"
#include "sdl_pen.hpp"
#include "sdl_rail.hpp"
#include "sdl_overlay.hpp"
#include "sdl_wheel.hpp"
#include "sdl_server_layout.hpp"

#include "dialogs/sdl_connection_dialog_wrapper.hpp"

class SdlContext
{
  public:
	enum CursorType
	{
		CURSOR_NULL,
		CURSOR_DEFAULT,
		CURSOR_IMAGE
	};

	explicit SdlContext(rdpContext* context);
	SdlContext(const SdlContext& other) = delete;
	~SdlContext();
	SdlContext(SdlContext&& other) = delete;

	SdlContext& operator=(const SdlContext& other) = delete;
	SdlContext& operator=(SdlContext&& other) = delete;

	[[nodiscard]] bool redraw(bool suppress = false) const;

	void setConnected(bool val);
	[[nodiscard]] bool isConnected() const;
	[[nodiscard]] bool abortConnect() const;
	void cleanup();

	[[nodiscard]] bool resizeable() const;
	[[nodiscard]] bool toggleResizeable();
	[[nodiscard]] bool setResizeable(bool enable);

	[[nodiscard]] bool fullscreen() const;
	[[nodiscard]] bool toggleFullscreen();
	[[nodiscard]] bool setFullscreen(bool enter, bool forceOriginalDisplay = false);

	[[nodiscard]] bool setMinimized();

	/** The stats and info overlay, SDL's thread */
	[[nodiscard]] bool toggleOverlay();
	[[nodiscard]] bool showOverlay(bool on);
	[[nodiscard]] bool updateOverlay();

	[[nodiscard]] bool grabMouse() const;
	[[nodiscard]] bool toggleGrabMouse();
	[[nodiscard]] bool setGrabMouse(bool enter);

	[[nodiscard]] bool grabKeyboard() const;
	[[nodiscard]] bool toggleGrabKeyboard();
	[[nodiscard]] bool setGrabKeyboard(bool enter);

	[[nodiscard]] rdpContext* context() const;
	[[nodiscard]] rdpClientContext* common() const;

	[[nodiscard]] bool setCursor(CursorType type);
	[[nodiscard]] bool setCursor(const rdpPointer* cursor);
	[[nodiscard]] rdpPointer* cursor() const;
	[[nodiscard]] bool restoreCursor();
	/* The window the cursor belongs to: under the mouse, else the last one the pen was in. */
	[[nodiscard]] SDL_Window* cursorWindow() const;

	void setMonitorIds(const std::vector<SDL_DisplayID>& ids);
	[[nodiscard]] const std::vector<SDL_DisplayID>& monitorIds() const;
	[[nodiscard]] int64_t monitorId(uint32_t index) const;

	void push(std::vector<SDL_Rect>&& rects);
	[[nodiscard]] std::vector<SDL_Rect> pop();

	void setHasCursor(bool val);
	[[nodiscard]] std::optional<bool> allowScreenSaver() const;
	[[nodiscard]] bool hasCursor() const;

	void setMetadata();

	[[nodiscard]] int start();
	[[nodiscard]] int join();
	[[nodiscard]] bool shallAbort(bool ignoreDialogs = false);

	[[nodiscard]] bool createWindows();

	/** The server's monitor layout (GFX Reset Graphics): wrapGfx() on the channel's thread when
	 * the GFX channel connects, after the common handler set up gdi; unwrapGfx() when it closes.
	 * takeServerLayout() on SDL's thread, on SDL_EVENT_USER_SERVER_LAYOUT. */
	void wrapGfx(RdpgfxClientContext* gfx);
	void unwrapGfx();
	void takeServerLayout();

	/** main thread: recomputes what rdpContext::windowInfoService tells about the session
	 *  window after it was created, resized or rescaled, and tells the subscriber */
	void updateWindowInfo();
	/** any thread: a RemoteApp window (`remoteId`) was created, moved, resized or deleted; its
	 *  window info is refreshed on the main thread (flushWindowInfo) */
	void railWindowInfoChanged(uint64_t remoteId);
	/** main thread: refreshes the RemoteApp windows' info railWindowInfoChanged() queued */
	void flushWindowInfo();

	/** main thread: draws the mapped renderers (rdpContext::bitmapRenderService) where the
	 *  Geometry Tracking channel puts them */
	[[nodiscard]] bool presentRenderers();
	[[nodiscard]] bool hasRenderers();

	/* rdpContext::bitmapRenderService's renderers (sdl_render_service.cpp), any thread */
	[[nodiscard]] Uint64 rendererAdd(UINT64 mappingId, IWTSBitmapRendererCallback* callback);
	[[nodiscard]] bool rendererFrame(Uint64 id, const BYTE* data, UINT32 width, UINT32 height,
	                                 LONG stride);
	void rendererRemove(Uint64 id);

	[[nodiscard]] bool updateWindowList();
	[[nodiscard]] bool updateWindow(SDL_WindowID id);

	[[nodiscard]] bool drawToWindows(const std::vector<SDL_Rect>& rects = {});
	[[nodiscard]] bool drawToWindow(SdlWindow& window, const std::vector<SDL_Rect>& rects = {});
	[[nodiscard]] bool minimizeAllWindows();
	[[nodiscard]] int exitCode() const;
	[[nodiscard]] SDL_PixelFormat pixelFormat() const;

	[[nodiscard]] const SdlWindow* getWindowForId(SDL_WindowID id) const;
	[[nodiscard]] SdlWindow* getWindowForId(SDL_WindowID id);
	[[nodiscard]] bool allWindowsHidden() const;
	[[nodiscard]] SdlWindow* getFirstWindow();

	/** Shows message in the title of the first session window, or restores that title when
	 * message is empty.  Can be called from any thread, the title changes on the main thread.
	 */
	[[nodiscard]] bool setNotification(const std::string& message);

	[[nodiscard]] bool addDisplayWindow(SDL_DisplayID id);
	[[nodiscard]] bool removeDisplayWindow(SDL_DisplayID id);
	[[nodiscard]] bool detectDisplays();
	[[nodiscard]] rdpMonitor getDisplay(SDL_DisplayID id) const;
	[[nodiscard]] std::vector<SDL_DisplayID> getDisplayIds() const;
	void applyMonitorScaleOverride(rdpMonitor& monitor) const;

	[[nodiscard]] sdlDispContext& getDisplayChannelContext();
	[[nodiscard]] sdlInput& getInputChannelContext();
	[[nodiscard]] sdlClip& getClipboardChannelContext();
	[[nodiscard]] SdlRail& getRailChannelContext();

	[[nodiscard]] SdlConnectionDialogWrapper& getDialog();

	[[nodiscard]] wLog* getWLog();

	[[nodiscard]] bool moveMouseTo(const SDL_FPoint& pos);

	/* Map a position relative to window id, in points, to mouse input coordinates, the same way
	 * for desktop and RemoteApp windows; see sdl_window_to_input. During capture the window
	 * under the position is used, while the event keeps its window ID for input focus and
	 * capture ownership. delta, if given, is a relative motion, mapped with window id's scale.
	 * Returns false if id is not a session window. */
	[[nodiscard]] bool screenToRdp(SDL_WindowID id, const SDL_FPoint& pos, SDL_FPoint& rpos,
	                               SDL_FPoint* delta = nullptr);

	/* Mouse input origin: top left of the bounding box of the monitor layout sent to the server. */
	[[nodiscard]] SDL_Point inputOrigin() const;
	/* The session's windows for pointer mapping: desktop and RemoteApp windows alike. source is
	 * set to the index of window id, or left empty if id is not a session window. Hidden windows
	 * other than id are left out. */
	[[nodiscard]] std::vector<SdlInputWindow> inputWindows(SDL_WindowID id, const SDL_Point& origin,
	                                                       std::optional<size_t>& source);
	/* Local bounds and pixel density of an SDL window, for pointer mapping. */
	[[nodiscard]] static SdlInputWindow inputWindowGeometry(SDL_Window* window,
	                                                        SDL_Renderer* renderer);

	[[nodiscard]] SDL_FPoint pixelToScreen(SDL_WindowID id, const SDL_FPoint& pos);
	[[nodiscard]] SDL_FRect pixelToScreen(SDL_WindowID id, const SDL_FRect& pos,
	                                      bool round = false);

	[[nodiscard]] bool handleEvent(const SDL_Event& ev);

	[[nodiscard]] COMMAND_LINE_ARGUMENT_A* args();
	[[nodiscard]] size_t argsCount() const;

	[[nodiscard]] static int argumentHandler(const COMMAND_LINE_ARGUMENT_A* arg, void* custom);

	[[nodiscard]] CriticalSection& lock();

	[[nodiscard]] std::vector<rdpPointer*>& pointers();
	[[nodiscard]] bool contains(const rdpPointer* ptr) const;

	[[nodiscard]] bool credentialsRead() const;
	void setCredentialsRead();

	/* the wheel rotation not yet sent, one axis each */
	[[nodiscard]] SdlWheelAxis& wheelAxis(bool horizontal);

  private:
	/** The window that shows the overlay, nullptr for none (RemoteApp) */
	[[nodiscard]] SdlWindow* overlayWindow();
	[[nodiscard]] bool resizeToScale(SdlWindow* window);
	[[nodiscard]] bool useLocalScale() const;

	[[nodiscard]] static BOOL preConnect(freerdp* instance);
	[[nodiscard]] static BOOL postConnect(freerdp* instance);
	static void postDisconnect(freerdp* instance);
	static void postFinalDisconnect(freerdp* instance);
	[[nodiscard]] static BOOL getAccessToken(freerdp* instance, AccessTokenType tokenType,
	                                         char** token, size_t count, ...);
	[[nodiscard]] static BOOL desktopResize(rdpContext* context);
	[[nodiscard]] static BOOL playSound(rdpContext* context, const PLAY_SOUND_UPDATE* play_sound);
	[[nodiscard]] static BOOL beginPaint(rdpContext* context);
	[[nodiscard]] static BOOL endPaint(rdpContext* context);
	[[nodiscard]] static DWORD WINAPI rdpThreadRun(SdlContext* sdl);

	[[nodiscard]] SDL_FPoint applyLocalScaling(const SDL_FPoint& val) const;

	[[nodiscard]] bool handleEvent(const SDL_WindowEvent& ev);
	[[nodiscard]] bool handleEvent(const SDL_DisplayEvent& ev);
	[[nodiscard]] bool handleEvent(const SDL_MouseButtonEvent& ev);
	[[nodiscard]] bool handleEvent(const SDL_MouseMotionEvent& ev);
	[[nodiscard]] bool handleEvent(const SDL_MouseWheelEvent& ev);
	[[nodiscard]] bool handleEvent(const SDL_TouchFingerEvent& ev);
	[[nodiscard]] bool handlePenEvent(const SDL_Event& ev);

	void addOrUpdateDisplay(SDL_DisplayID id);
	void deleteDisplay(SDL_DisplayID id);

	[[nodiscard]] bool createPrimary();
	[[nodiscard]] std::string windowTitle() const;
	[[nodiscard]] bool waitForWindowsCreated();

	void sdl_client_cleanup(int exit_code, const std::string& error_msg);
	[[nodiscard]] int sdl_client_thread_connect(std::string& error_msg);
	[[nodiscard]] int sdl_client_thread_run(std::string& error_msg);

	[[nodiscard]] int error_info_to_error(DWORD* pcode, char** msg, size_t* len) const;

	void updateDisplayOffsets();
	void updateMonitorDataFromOffsets();

	WINPR_ATTR_NODISCARD static UINT resetGraphics(RdpgfxClientContext* gfx,
	                                               const RDPGFX_RESET_GRAPHICS_PDU* resetGraphics);
	/* gdi's handler, called first; set on the channel's thread before the channel runs */
	pcRdpgfxResetGraphics _gdiResetGraphics = nullptr;
	sdl_server_layout::Inbox _serverLayoutInbox;
	/* SDL's thread only: the newest layout taken, none before the first or after the session */
	std::optional<sdl_server_layout::Layout> _serverLayout;

	rdpContext* _context = nullptr;
	wLog* _log = nullptr;

	std::atomic<bool> _connected = false;
	bool _cursor_visible = true;
	std::unique_ptr<rdpPointer, void (*)(rdpPointer*)> _cursor;
	CursorType _cursorType = CURSOR_NULL;
	std::vector<SDL_DisplayID> _monitorIds;
	std::mutex _queue_mux;
	std::queue<std::vector<SDL_Rect>> _queue;
	/* SDL */
	bool _fullscreen = false;
	bool _resizeable = false;
	bool _grabMouse = false;
	bool _grabKeyboard = false;

	/* RemoteApp pointer state */
	struct
	{
		SDL_WindowID window = 0;
		SDL_FPoint local = {};
		SDL_FPoint server = {};
		uint32_t epoch = 0;
	} _lastMotion; /* last motion forwarded to the server */
	struct
	{
		SDL_WindowID window = 0;
		Uint64 time = 0;
	} _lastRelease;
	int _exitCode = -1;
	std::atomic<bool> _rdpThreadRunning = false;
	SDL_PixelFormat _sdlPixelFormat = SDL_PIXELFORMAT_UNKNOWN;

	CriticalSection _critical;

	using SDLSurfacePtr = std::unique_ptr<SDL_Surface, decltype(&SDL_DestroySurface)>;

	SDLSurfacePtr _primary;
	SDL_FPoint _localScale{ 1.0f, 1.0f };

	sdlDispContext _disp;
	sdlInput _input;
	sdlClip _clip;
	SdlRail _rail;

	SdlConnectionDialogWrapper _dialog;

	void updateNotification();
	std::mutex _notificationLock;
	std::string _notification; /* under _notificationLock */
	/* main thread only: the window showing the notification, and its title before that */
	SDL_WindowID _notificationWindow = 0;
	std::string _notificationSavedTitle;

	SdlPen _pen;
	std::map<SDL_DisplayID, rdpMonitor> _displays;
	std::map<SDL_WindowID, SdlWindow> _windows;

	/* the mapped renderers: what they were last given, under _rendererLock */
	struct MappedRenderer
	{
		UINT64 mappingId = 0; /* MS-RDPEGT */
		std::vector<Uint8> pixels;
		int pitch = 0;
		int width = 0;
		int height = 0;
		bool dirty = false;
		IWTSBitmapRendererCallback* callback = nullptr; /* a reference */
		SDL_Rect target{};                              /* last OnTargetSizeChanged */
	};
	void renderersChanged();
	std::mutex _rendererLock;
	std::map<Uint64, MappedRenderer> _renderers;
	Uint64 _nextRenderer = 1;
	std::atomic<bool> _renderersPending = false;
	/* rdpContext::windowInfoService: answered from these snapshots (channel threads), which
	 * the main thread refreshes. _windowInfoLock is a leaf lock. */
	static HRESULT windowInfoGet(void* custom, UINT64 remoteHwnd, WTS_WINDOW_INFO* info);
	static UINT32 windowInfoSessionType(void* custom);
	std::mutex _windowInfoLock;
	WTS_WINDOW_INFO _desktopWindowInfo{};
	std::map<uint64_t, WTS_WINDOW_INFO> _railWindowInfo;
	std::set<uint64_t> _railWindowInfoPending;

	std::map<SDL_DisplayID, std::pair<SDL_Rect, SDL_Rect>> _offsets;
	std::map<SDL_DisplayID, SDL_Rect> _displayBounds;
	SDL_DisplayID _primaryDisplay = 0;

	uint32_t _windowWidth = 0;
	uint32_t _windowHeight = 0;
	WinPREvent _windowsCreatedEvent;
	std::thread _thread;
	std::vector<COMMAND_LINE_ARGUMENT_A> _args;
	std::optional<bool> _connectionDialog;
	std::optional<bool> _allowScreenSaver;
	SdlOverlay _overlay{ this };
	std::vector<rdpPointer*> _valid_pointers;
	bool _credentialsRead = false;
	SdlWheelAxis _wheelX;
	SdlWheelAxis _wheelY;
};
