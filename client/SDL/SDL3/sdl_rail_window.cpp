/**
 * FreeRDP: A Remote Desktop Protocol Implementation
 * SDL3 Client RAIL window
 *
 * Copyright 2026 Ibrahim Sevinc <ibrahim.sevinc.mail@gmail.com>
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
#include <iterator>
#include <map>
#include <string>
#include <utility>

#include <freerdp/codec/color.h>
#include <freerdp/log.h>
#include <freerdp/window.h>

#include "sdl_rail_platform.hpp"
#include "sdl_rail_window.hpp"
#include "sdl_rail_window_style.hpp"
#include "sdl_utils.hpp"
#include "sdl_wayland.hpp"
#include "sdl_window.hpp"

#define TAG CLIENT_TAG("sdl.rail.window")

/* Timeout bounding stale anchored frame while awaiting server surface update. */
static constexpr uint64_t kAwaitServerFrameMs = 1000;

/* Maximum timeout waiting for server restore geometry order. */
static constexpr uint64_t kAwaitRestoreRectMs = 500;

/* Reports kept to recognize late echoes. */
static constexpr size_t kMaxReported = 16;

/* Unanswered reports are sent again after this. */
static constexpr uint64_t kReportConfirmMs = 1000;

static void armDeadline(uint64_t& until, uint64_t ms)
{
	until = SDL_GetTicks() + ms;
	if (!sdl_push_update_after(WINPR_ASSERTING_INT_CAST(Uint32, ms + 1)))
		WLog_WARN(TAG, "SDL_AddTimer failed: %s", SDL_GetError());
}

/* SDL reports several displays in a row while a window maps or spans monitors. */
static constexpr uint64_t kDisplaySettleMs = 500;

/* A Wayland popup moved again within this time is still being dragged by its app. */
static constexpr uint64_t kMoveActiveMs = 250;

/* Longest a Wayland popup frame waits for the configure of its move. */
static constexpr uint64_t kPlaceWaitMs = 50;

/* Check for real per-pixel alpha in region. */
static bool regionHasAlpha(const uint8_t* base, uint32_t stride, const SDL_Rect& r)
{
	for (int y = r.y; y < r.y + r.h; y++)
	{
		const uint8_t* row = base + static_cast<size_t>(y) * stride;
		for (int x = r.x; x < r.x + r.w; x++)
			if (row[static_cast<size_t>(x) * 4 + 3] != 0)
				return true;
	}
	return false;
}

static bool regionIsBlank(const uint8_t* base, uint32_t stride, const SDL_Rect& r)
{
	for (int y = r.y; y < r.y + r.h; y++)
	{
		const auto* row = reinterpret_cast<const uint32_t*>(base + static_cast<size_t>(y) * stride);
		for (int x = r.x; x < r.x + r.w; x++)
			if (row[x] != 0)
				return false;
	}
	return true;
}

SdlRailWindow::SdlRailWindow(uint64_t id, const SDL_Rect& rect) : _id(id), _windowRect(rect)
{
}

/* Out of line: SdlWindow is only forward-declared in the header. */
SdlRailWindow::~SdlRailWindow() = default;

uint64_t SdlRailWindow::id() const
{
	return _id;
}

SDL_WindowID SdlRailWindow::sdlId() const
{
	return _win ? _win->id() : 0;
}

SDL_Window* SdlRailWindow::window() const
{
	return _win ? _win->window() : nullptr;
}

SDL_Renderer* SdlRailWindow::renderer() const
{
	return _win ? _win->renderer() : nullptr;
}

void SdlRailWindow::updateWindowRect(const SDL_Rect& rect)
{
	std::unique_lock lock(_gfxLock);
	/* Minimized, Windows parks the window off screen; keep the rect to restore to. */
	if (_minState.server)
		return;
	_awaitRestoreUntil = 0; /* Server geometry received. */
	if (_localMoveActive)
	{
		if (!_localMoveIsResize &&
		    (!_onDesktop || (rect.x != _onDesktopPos.x) || (rect.y != _onDesktopPos.y)))
			_localMoveServerPos = { rect.x, rect.y };
		/* Adopt server size change during local move. */
		if (!_localMoveIsResize && ((rect.w != _windowRect.w) || (rect.h != _windowRect.h)))
		{
			WLog_DBG(TAG, "size adopted mid-move id=0x%08" PRIx32 " %dx%d -> %dx%d at %d,%d",
			         static_cast<uint32_t>(_id), _windowRect.w, _windowRect.h, rect.w, rect.h,
			         rect.x, rect.y);
			_windowRect.w = rect.w;
			_windowRect.h = rect.h;
			/* Record server re-anchor position. */
			_localMoveServerPos = { rect.x, rect.y };
			_localMoveSizeChanged = true;
			_midMoveRestore = true;
			_painted = false;
		}
		return;
	}
	/* Accept post-move geometry echoes. */
	if (SDL_RectsEqual(&rect, &_windowRect))
	{
		_reported.clear();
		return;
	}
	/* The echo of an older report can arrive after a newer one was sent. */
	const auto echo = std::find_if(_reported.begin(), _reported.end(),
	                               [&](const SDL_Rect& r) { return SDL_RectsEqual(&r, &rect); });
	if (echo != _reported.end())
	{
		WLog_DBG(TAG, "late echo id=0x%08" PRIx32 " %dx%d ignored", static_cast<uint32_t>(_id),
		         rect.w, rect.h);
		_reported.erase(_reported.begin(), echo + 1);
		return;
	}
	_reported.clear();
	/* A resize recreates the render target, so the content needs a full re-copy. */
	if ((rect.w != _windowRect.w) || (rect.h != _windowRect.h))
		_painted = false;
	_windowRect = rect;
	/* Mark dirty even if frozen/maximized so pending restore rect applies upon unfreeze. */
	_geometryDirty = true;
}

void SdlRailWindow::setLocalMoveActive(bool active)
{
	std::unique_lock lock(_gfxLock);
	_localMoveActive = active;
	if (active)
	{
		_localMoveIsResize = false; /* default to move; setResizeAnchor marks a resize */
		_localMoveSizeChanged = false;
		_midMoveRestore = false;
		_onDesktop = false;
		_localMoveServerPos = { _windowRect.x, _windowRect.y };
	}
}

void SdlRailWindow::setResizeAnchor(bool right, bool bottom)
{
	std::unique_lock lock(_gfxLock);
	_resizeAnchorRight = right;
	_resizeAnchorBottom = bottom;
	_localMoveIsResize = true;
}

bool SdlRailWindow::localMoveActive() const
{
	std::unique_lock lock(_gfxLock);
	return _localMoveActive;
}

bool SdlRailWindow::localMoveSizeChanged() const
{
	std::unique_lock lock(_gfxLock);
	return _localMoveSizeChanged;
}

SDL_Point SdlRailWindow::localMoveServerPos() const
{
	std::unique_lock lock(_gfxLock);
	return _localMoveServerPos;
}

bool SdlRailWindow::takeMidMoveRestore(SDL_Rect& rect)
{
	std::unique_lock lock(_gfxLock);
	if (!_midMoveRestore || !_localMoveActive)
		return false;
	_midMoveRestore = false;
	rect = { _localMoveServerPos.x, _localMoveServerPos.y, _windowRect.w, _windowRect.h };
	return true;
}

void SdlRailWindow::setMovedOnDesktop(SDL_Point pos)
{
	std::unique_lock lock(_gfxLock);
	_onDesktop = true;
	_onDesktopPos = pos;
}

bool SdlRailWindow::insetsPending(SDL_Point outer, SDL_Point size) const
{
	std::unique_lock lock(_gfxLock);
	const SDL_Rect band = bandInsets();
	return !SDL_RectsEqual(&band, &_appliedInsets) && (outer.x == size.x + band.x + band.w) &&
	       (outer.y == size.y + band.y + band.h);
}

bool SdlRailWindow::frameMarginsSettled() const
{
	std::unique_lock lock(_gfxLock);
	const SDL_Rect& m = _frameMargins;
	return !styleResizable() || (m.x != 0) || (m.w != 0) || (m.h != 0);
}

void SdlRailWindow::adoptLocalGeometry(const SDL_Rect& rect, bool keepDirty)
{
	adoptGeometry(rect, keepDirty, true);
}

void SdlRailWindow::adoptServerPosition(const SDL_Rect& rect)
{
	adoptGeometry(rect, false, false);
}

void SdlRailWindow::adoptGeometry(const SDL_Rect& rect, bool keepDirty, bool updateSize)
{
	/* Adopt local geometry so the server's echoing WINDOW_ORDER is a no-op (not a size snap). */
	std::unique_lock lock(_gfxLock);
	/* A completed local move settles geometry via the completion path, not the reporter. */
	_geomApplyPending = false;
	/* Translate visible offset by move delta. */
	if (_visOffsetSet)
	{
		_visOffset.x += rect.x - _windowRect.x;
		_visOffset.y += rect.y - _windowRect.y;
	}
	if (!SDL_RectsEqual(&rect, &_windowRect))
	{
		if (_reported.size() >= kMaxReported)
			_reported.erase(_reported.begin());
		_reported.push_back(rect);
		armDeadline(_reportCheckAt, kReportConfirmMs);
	}
	_windowRect = rect;
	/* Margins that changed during the drag are still to be applied. */
	bool bandChanged = false;
	if (updateSize)
	{
		const SDL_Rect band = bandInsets();
		bandChanged = !effectivelyMaximized() && !SDL_RectsEqual(&band, &_appliedInsets);
	}
	_geometryDirty = keepDirty || bandChanged || (updateSize && _insetsNeedResize);
	if (updateSize && !keepDirty)
	{
		SDL_Point outer{};
		outer.x = rect.w + _appliedInsets.x + _appliedInsets.w;
		outer.y = rect.h + _appliedInsets.y + _appliedInsets.h;
		recordSizeBaseline(outer);
	}
	/* A resize drag ends here; the server surface still has the pre-drag size. */
	_awaitingFrameUntil =
	    (_localMoveActive && _localMoveIsResize) ? (SDL_GetTicks() + kAwaitServerFrameMs) : 0;
	_localMoveActive = false;
	_needsFullBlit = true;
	/* Repaint real content (clear placeholder). */
	if (_hasGfx)
		_gfxDamage.assign(1, SDL_Rect{ 0, 0, static_cast<int>(_gfxW), static_cast<int>(_gfxH) });
}

SDL_Rect SdlRailWindow::windowRect() const
{
	std::unique_lock lock(_gfxLock);
	return _windowRect;
}

void SdlRailWindow::markDeleted()
{
	std::unique_lock lock(_gfxLock);
	_deleted = true;
}

void SdlRailWindow::releaseWindow()
{
	std::unique_lock lock(_gfxLock);
	if (!_win)
		return;
	WLog_DBG(TAG, "release id=0x%08" PRIx32 " %s%s", static_cast<uint32_t>(_id), role(),
	         _deleted ? "" : " (SDL parent gone, re-created on next pass)");
	_probe.reset();
	_win.reset();
	_appIdDirty = !_appId.empty();
	/* Back to the "never created" state: create() + first frame + map run again. */
	_mapped = false;
	_painted = false;
	_gfxPresented = false;
	_needsFullBlit = true;
	_geometryDirty = true;
	_parentApplied = false;
	_fullscreen = false;
	_appliedInsets = { 0, 0, 0, 0 };
	_borderInsets = { 0, 0, 0, 0 };
	_insetsNeedResize = false;
	_extentsApplied = { 0, 0, 0, 0 };
	_density = 1.0f;
	_sizePixels = {};
	_sizePoints = {};
	_sizeBandPoints = {};
	_shownAt = 0;
	_userDragged = false;
	_lastWinW = _lastWinH = _lastGfxW = _lastGfxH = 0;
}

bool SdlRailWindow::isDeleted() const
{
	std::unique_lock lock(_gfxLock);
	return _deleted;
}

bool SdlRailWindow::geomApplyPending() const
{
	std::unique_lock lock(_gfxLock);
	return _geomApplyPending;
}

void SdlRailWindow::clearGeomApplyPending()
{
	std::unique_lock lock(_gfxLock);
	_geomApplyPending = false;
}

void SdlRailWindow::armLoopEnd()
{
	std::unique_lock lock(_gfxLock);
	_loopEnd.pending = true;
}

bool SdlRailWindow::loopEndPending() const
{
	std::unique_lock lock(_gfxLock);
	return _loopEnd.pending;
}

void SdlRailWindow::deferMaximize()
{
	std::unique_lock lock(_gfxLock);
	_loopEnd.maximize = true;
}

void SdlRailWindow::clearLoopEnd()
{
	std::unique_lock lock(_gfxLock);
	_loopEnd = {};
}

SdlRailWindow::LoopEndActions SdlRailWindow::takeLoopEnd()
{
	std::unique_lock lock(_gfxLock);
	const LoopEndActions actions{ _loopEnd.maximize };
	_loopEnd = {};
	return actions;
}

bool SdlRailWindow::takeWmOverride(SDL_Rect& outer)
{
	std::unique_lock lock(_gfxLock);
	if (!_wmRefused)
		return false;
	outer = _wmRefusedOuter;
	_wmRefused = false;
	return true;
}

/* True if no two rects share a pixel. Sweeps from top to bottom, the rects crossing the current
 * row kept by their left edge. */
[[nodiscard]]
static bool rectsAreDisjoint(const std::vector<SDL_Rect>& rects)
{
	struct Edge
	{
		int y;
		bool top;
		const SDL_Rect* rect;
	};
	std::vector<Edge> edges;
	edges.reserve(rects.size() * 2);
	for (const auto& r : rects)
	{
		if (SDL_RectEmpty(&r))
			continue;
		edges.push_back({ r.y, true, &r });
		edges.push_back({ r.y + r.h, false, &r });
	}
	/* A rect ends before the one below it starts. */
	std::sort(edges.begin(), edges.end(), [](const Edge& a, const Edge& b)
	          { return (a.y != b.y) ? (a.y < b.y) : (!a.top && b.top); });

	std::map<int, int> row; /* left -> right */
	for (const auto& e : edges)
	{
		const int left = e.rect->x;
		const int right = e.rect->x + e.rect->w;
		if (!e.top)
		{
			row.erase(left);
			continue;
		}
		const auto next = row.lower_bound(left);
		if ((next != row.end()) && (next->first < right))
			return false;
		if ((next != row.begin()) && (std::prev(next)->second > left))
			return false;
		row.emplace_hint(next, left, right);
	}
	return true;
}

void SdlRailWindow::setVisibilityRects(std::vector<SDL_Rect> rects)
{
	/* The rects of a region do not overlap and painting relies on that: each rect is blitted on
	 * its own, so overlapping ones cost their number times the window area per frame. */
	if (!rectsAreDisjoint(rects))
	{
		SDL_Rect extents{};
		for (const auto& r : rects)
		{
			SDL_Rect u{};
			if (SDL_GetRectUnion(&extents, &r, &u))
				extents = u;
		}
		rects.assign(1, extents);
	}
	std::unique_lock lock(_gfxLock);
	_visRects = std::move(rects);
	_visDirty = true;
}

void SdlRailWindow::setVisibleOffset(SDL_Point offset)
{
	std::unique_lock lock(_gfxLock);
	/* Freeze visible offset during local move. */
	if (_localMoveActive)
		return;
	if (_visOffsetSet && (offset.x == _visOffset.x) && (offset.y == _visOffset.y))
		return;
	_visOffset = offset;
	_visOffsetSet = true;
	_visDirty = true;
}

void SdlRailWindow::setMinMaxSize(SDL_Point minSize, SDL_Point maxSize)
{
	std::unique_lock lock(_gfxLock);
	_minSize = { std::max(0, minSize.x), std::max(0, minSize.y) };
	_maxSize = { std::max(0, maxSize.x), std::max(0, maxSize.y) };
	_minMaxDirty = true;
	/* Re-apply geometry on min/max change. */
	_geometryDirty = true;
}

void SdlRailWindow::setResizeMargins(int left, int top, int right, int bottom)
{
	std::unique_lock lock(_gfxLock);
	const SDL_Rect m = { left, top, right, bottom };
	if (SDL_RectsEqual(&m, &_resizeMargins))
		return;
	_resizeMargins = m;
	/* Margins usually arrive after the first frame; the window must regrow to cover them. */
	if (!railMaximized())
		_geometryDirty = true;
}

SDL_Rect SdlRailWindow::resizeMargins() const
{
	std::unique_lock lock(_gfxLock);
	return _resizeMargins;
}

void SdlRailWindow::setFrameMargins(const SDL_Rect& m)
{
	std::unique_lock lock(_gfxLock);
	_frameMargins = m;
}

SDL_Rect SdlRailWindow::frameMargins() const
{
	std::unique_lock lock(_gfxLock);
	return _frameMargins;
}

/* The server places a ClientWindowMove rect as the full window rect, invisible frame
 * included, but sends that frame as margins only for windows with a sizing frame. */
SDL_Rect SdlRailWindow::moveFrame(const SDL_Rect& sessionMargins) const
{
	std::unique_lock lock(_gfxLock);
	if ((_style & WS_THICKFRAME) != 0)
		return _frameMargins;
	if (_moveFrameKnown)
		return _moveFrame;
	/* The style has no WS_CAPTION bits: a system menu stands for the caption, which usually
	 * comes with the frame of resizable windows. learnMoveFrame checks. */
	if ((_style & WS_SYSMENU) != 0)
		return sessionMargins;
	return {};
}

void SdlRailWindow::noteMoveSent(const SDL_Rect& sent, const SDL_Rect& frame, bool correction)
{
	std::unique_lock lock(_gfxLock);
	/* The server may still be placing the window itself: look at a few answers. */
	_sentAnswers = ((_style & WS_THICKFRAME) == 0) ? 3 : 0;
	_sentMove = sent;
	_sentFrame = frame;
	_sentCorrection = correction;
}

/* The answer to a ClientWindowMove is the visible rect: the difference is the frame.
 * True if the window has to be sent again, as intended, with that frame. */
bool SdlRailWindow::learnMoveFrame(const SDL_Rect& answer, SDL_Rect& intended)
{
	static constexpr int kMaxFrame = 64;
	std::unique_lock lock(_gfxLock);
	if (_sentAnswers == 0)
		return false;
	_sentAnswers--;
	const SDL_Rect& s = _sentMove;
	const int right = s.x + s.w - answer.x - answer.w;
	const int bottom = s.y + s.h - answer.y - answer.h;
	const SDL_Rect f = { answer.x - s.x, answer.y - s.y, right, bottom };
	/* Same left and right, not deeper at the top: anything else moved or sized the window. */
	const bool frame = (f.x >= 0) && (f.x == f.w) && (f.x <= kMaxFrame) && (f.y >= 0) &&
	                   (f.y <= f.h) && (f.h <= kMaxFrame);
	if (!frame)
		return false;
	_sentAnswers = 0;
	_moveFrame = f;
	_moveFrameKnown = true;
	if (_sentCorrection || SDL_RectsEqual(&f, &_sentFrame))
		return false;
	const SDL_Rect& sf = _sentFrame;
	intended = { s.x + sf.x, s.y + sf.y, s.w - sf.x - sf.w, s.h - sf.y - sf.h };
	return true;
}

bool SdlRailWindow::takeUnconfirmedReport(SDL_Rect& rect)
{
	std::unique_lock lock(_gfxLock);
	if ((_reportCheckAt == 0) || (SDL_GetTicks() < _reportCheckAt))
		return false;
	_reportCheckAt = 0;
	if (_reported.empty())
		return false;
	rect = _reported.back();
	_reported.clear();
	return true;
}

SDL_DisplayID SdlRailWindow::display(bool* changed) const
{
	const SDL_DisplayID display = sdl_wayland_probe_display(_probe.get(), changed);
	if (!_win || (changed && !*changed))
		return 0;
	return (display != 0) ? display : SDL_GetDisplayForWindow(_win->window());
}

/* Wayland: SDL names the last output the window entered, its resize band included. */
void SdlRailWindow::placeProbe()
{
	if (!_win || _isPopup || railPlatformCaps().supportsWindowPositions)
		return;
	SDL_Point size{};
	if (!SDL_GetWindowSize(_win->window(), &size.x, &size.y))
		return;
	if (!_probe)
		_probe.reset(sdl_wayland_probe_create(_win->window()));
	sdl_wayland_probe_place(_probe.get(), size.x / 2, size.y / 2);
}

void SdlRailWindow::noteDisplayChange()
{
	std::unique_lock lock(_gfxLock);
	armDeadline(_displayCheckAt, kDisplaySettleMs);
}

bool SdlRailWindow::takeDisplayChange(bool now)
{
	std::unique_lock lock(_gfxLock);
	if ((_displayCheckAt == 0) || (!now && (SDL_GetTicks() < _displayCheckAt)))
		return false;
	_displayCheckAt = 0;
	return true;
}

bool SdlRailWindow::reportPending() const
{
	std::unique_lock lock(_gfxLock);
	return !_reported.empty();
}

bool SdlRailWindow::visible() const
{
	std::unique_lock lock(_gfxLock);
	return _visible;
}

bool SdlRailWindow::deferMaximizeUntilEcho()
{
	std::unique_lock lock(_gfxLock);
	if (_reported.empty())
		return false;
	_maximizeAfterEcho = true;
	return true;
}

bool SdlRailWindow::takeMaximizeAfterEcho()
{
	std::unique_lock lock(_gfxLock);
	if (!_maximizeAfterEcho || !_reported.empty())
		return false;
	_maximizeAfterEcho = false;
	return true;
}

void SdlRailWindow::setOwner(uint64_t ownerId)
{
	std::unique_lock lock(_gfxLock);
	_ownerId = ownerId;
}

uint64_t SdlRailWindow::owner() const
{
	std::unique_lock lock(_gfxLock);
	return _ownerId;
}

bool SdlRailWindow::isPopup() const
{
	std::unique_lock lock(_gfxLock);
	return _isPopup;
}

bool SdlRailWindow::isFullscreen() const
{
	std::unique_lock lock(_gfxLock);
	return _fullscreen;
}

/* UWP applications starting in full screen mode create their main window as a tool-window popup
 * covering the display and only later give it its real style. The popup classification is made
 * once, so such a window would stay a fullscreen toplevel after the application left full
 * screen: the compositor neither moves nor resizes it and local moves are refused for popups. */
bool SdlRailWindow::takeLeftFullscreen()
{
	std::unique_lock lock(_gfxLock);
	if (!_win || !_fullscreen || !_isPopup || _deleted || isFullDisplaySize())
		return false;
	WLog_DBG(TAG,
	         "id=0x%08" PRIx32 " left full screen (%dx%d style=0x%08" PRIx32 " ex=0x%08" PRIx32
	         "), app window from now on",
	         static_cast<uint32_t>(_id), _windowRect.w, _windowRect.h, _style, _exStyle);
	_isPopup = false;
	_layered = false;
	_overlay = false;
	return true;
}

bool SdlRailWindow::activatable() const
{
	std::unique_lock lock(_gfxLock);
	return (!_isPopup || _fullscreen) && ((_exStyle & WS_EX_NOACTIVATE) == 0);
}

bool SdlRailWindow::isLayered() const
{
	std::unique_lock lock(_gfxLock);
	return _layered;
}

void SdlRailWindow::setShadowAnchored(bool anchored)
{
	std::unique_lock lock(_gfxLock);
	_shadowAnchored = anchored;
}

void SdlRailWindow::setFrame(bool frame)
{
	std::unique_lock lock(_gfxLock);
	_frame = frame;
}

bool SdlRailWindow::isFrame() const
{
	std::unique_lock lock(_gfxLock);
	return _frame;
}

bool SdlRailWindow::hasSizingBorder() const
{
	std::unique_lock lock(_gfxLock);
	return (_style & WS_THICKFRAME) != 0;
}

bool SdlRailWindow::styleResizable() const
{
	/* Once resizable, keep band eligibility to avoid oscillation. */
	return _everResizable;
}

/* SDL sizes and positions are in points, the server's in pixels. */
static float windowDensity(SDL_Window* window)
{
	WINPR_ASSERT(window);
	int w = 0;
	int h = 0;
	int pw = 0;
	int ph = 0;
	if (!SDL_GetWindowSize(window, &w, &h) || !SDL_GetWindowSizeInPixels(window, &pw, &ph) ||
	    (w <= 0) || (h <= 0) || (pw <= 0) || (ph <= 0))
		return 1.0f;
	if ((pw == w) && (ph == h))
		return 1.0f;
	/* The pixel density is quantized by the window width: prefer the display scale if it fits. */
	const float ds = SDL_GetWindowDisplayScale(window);
	if ((ds > 0.0f) && (std::fabs(static_cast<float>(w) * ds - static_cast<float>(pw)) <= 0.6f) &&
	    (std::fabs(static_cast<float>(h) * ds - static_cast<float>(ph)) <= 0.6f))
		return ds;
	return static_cast<float>(pw) / static_cast<float>(w);
}

static int toPoints(int pixels, float density)
{
	return static_cast<int>(std::lroundf(static_cast<float>(pixels) / density));
}

/* Minimum grabbable width for each outside-band resize edge. */
static constexpr int kMinGrip = 4;

SDL_Rect SdlRailWindow::bandMargins(bool restored) const
{
	if (!_visible || _isPopup || _layered || !styleResizable() ||
	    (!restored && effectivelyMaximized()))
		return { 0, 0, 0, 0 };
	/* Enforce minimum grip margins for resizable windows. */
	const SDL_Rect& m = _resizeMargins;
	return { std::max(m.x, kMinGrip), std::max(m.y, kMinGrip), std::max(m.w, kMinGrip),
		     std::max(m.h, kMinGrip) };
}

SDL_Rect SdlRailWindow::bandInsets() const
{
	/* NativeFrame: the OS adds the band outside the client area, not part of our geometry. */
	const auto band = railPlatformCaps().band;
	if ((band == RailBandMechanism::None) || (band == RailBandMechanism::NativeFrame))
		return { 0, 0, 0, 0 };
	const SDL_Rect m = bandMargins();
	if (band != RailBandMechanism::BorderInsets)
		return m;
	/* SDL applies no insets while the compositor reports the window as maximized or fullscreen. */
	const SDL_WindowFlags noInsets = SDL_WINDOW_MAXIMIZED | SDL_WINDOW_FULLSCREEN;
	if (_win && ((SDL_GetWindowFlags(_win->window()) & noInsets) != 0))
		return { 0, 0, 0, 0 };
	return borderBand(m);
}

/* Caller holds _gfxLock. */
SDL_Rect SdlRailWindow::borderBand(const SDL_Rect& m) const
{
	/* SDL takes the insets in whole points. Widen each side to the next width that is whole
	 * pixels too, else the content sits between two pixels. */
	float density = 1.0f;
	if (_win)
		density = windowDensity(_win->window());
	else if (const SDL_DisplayMode* mode = SDL_GetCurrentDisplayMode(SDL_GetPrimaryDisplay()))
		density = (mode->pixel_density > 0.0f) ? mode->pixel_density : 1.0f;
	const auto snap = [density](int pixels)
	{
		if (pixels <= 0)
			return 0;
		const auto first =
		    std::max(1, static_cast<int>(std::ceil(static_cast<float>(pixels) / density - 0.01f)));
		for (int points = first; points < first + 12; points++)
		{
			const float width = static_cast<float>(points) * density;
			if (std::fabs(width - std::round(width)) < 0.01f)
				return static_cast<int>(std::lroundf(width));
		}
		return static_cast<int>(std::lroundf(static_cast<float>(first) * density));
	};
	return { snap(m.x), snap(m.y), snap(m.w), snap(m.h) };
}

SDL_FPoint SdlRailWindow::hitPosition(const SDL_FPoint& pos) const
{
	std::unique_lock lock(_gfxLock);
	if (!_win || _isPopup)
		return pos;
	/* The part of the band outside the server's own resize margin. */
	const SDL_Rect& b = _appliedInsets;
	const SDL_Rect& m = _resizeMargins;
	SDL_Rect dead{};
	dead.x = std::max(0, b.x - m.x);
	dead.y = std::max(0, b.y - m.y);
	dead.w = std::max(0, b.w - m.w);
	dead.h = std::max(0, b.h - m.h);
	int w = 0;
	int h = 0;
	const bool none = (dead.x == 0) && (dead.y == 0) && (dead.w == 0) && (dead.h == 0);
	if (none || !SDL_GetWindowSizeInPixels(_win->window(), &w, &h))
		return pos;
	const float density = windowDensity(_win->window());
	const SDL_FPoint px = { pos.x * density, pos.y * density };
	const auto fw = static_cast<float>(w);
	const auto fh = static_cast<float>(h);
	if ((px.x < 0.0f) || (px.y < 0.0f) || (px.x >= fw) || (px.y >= fh))
		return pos;
	const float x =
	    std::clamp(px.x, static_cast<float>(dead.x), fw - 1.0f - static_cast<float>(dead.w));
	const float y =
	    std::clamp(px.y, static_cast<float>(dead.y), fh - 1.0f - static_cast<float>(dead.h));
	return { x / density, y / density };
}

/* Add edge insets (x=L y=T w=R h=B) to a server rect to get its outer (band-inclusive) rect. */
static SDL_Rect addInsets(const SDL_Rect& r, const SDL_Rect& i)
{
	return { r.x - i.x, r.y - i.y, r.w + i.x + i.w, r.h + i.y + i.h };
}

/* Inverse of addInsets: strip the insets back off an outer rect to recover the server rect.
 */
static SDL_Rect stripInsets(const SDL_Rect& r, const SDL_Rect& i)
{
	return { r.x + i.x, r.y + i.y, r.w - i.x - i.w, r.h - i.y - i.h };
}

/* SDL gives a popup the scale of its parent only when it is created. */
float SdlRailWindow::pixelDensity() const
{
	SDL_Window* window = _win->window();
	if (_isPopup && !_mapped)
	{
		if (SDL_Window* parent = SDL_GetWindowParent(window))
			window = parent;
	}
	return windowDensity(window);
}

/* Time until a new window has its final scale. */
static constexpr Uint64 kDensitySettleMs = 1000;

static int toPixels(int points, float density)
{
	/* Match SDL's Wayland PointToPixel: round 1/120 halfway cases away from zero. */
	return static_cast<int>(std::lroundf(static_cast<float>(points) * density + 5e-4f));
}

static SDL_Point bandPoints(const SDL_Rect& insets, float density)
{
	SDL_Point pt{};
	pt.x = toPoints(insets.x, density) + toPoints(insets.w, density);
	pt.y = toPoints(insets.y, density) + toPoints(insets.h, density);
	return pt;
}

/* Caller holds _gfxLock. */
void SdlRailWindow::recordSizeBaseline(const SDL_Point& outerPixels)
{
	if (!_win)
		return;
	SDL_Point points{};
	if (!SDL_GetWindowSize(_win->window(), &points.x, &points.y))
		return;
	const float density = pixelDensity();
	if (std::fabs(density - _density) > 0.001f)
		_minMaxDirty = true;
	_density = density;
	_sizePixels = outerPixels;
	_sizePoints = points;
	_sizeBandPoints = bandPoints(_appliedInsets, density);
	/* The server has this size now, e.g. after a user resize of a floating window. */
	_askedPoints = points;
}

/* Caller holds _gfxLock. */
SDL_Point SdlRailWindow::sizeInPoints(const SDL_Point& pixels)
{
	_density = pixelDensity();
	_sizePixels = pixels;
	_sizeBandPoints = bandPoints(_appliedInsets, _density);
	_sizePoints.x = std::max(1, toPoints(pixels.x, _density));
	_sizePoints.y = std::max(1, toPoints(pixels.y, _density));
	return _sizePoints;
}

SDL_Point SdlRailWindow::localSize() const
{
	std::unique_lock lock(_gfxLock);
	SDL_Point points{};
	SDL_Point pixels{};
	if (!_win || !SDL_GetWindowSize(_win->window(), &points.x, &points.y) ||
	    !SDL_GetWindowSizeInPixels(_win->window(), &pixels.x, &pixels.y))
		return {};
	const bool changed = std::fabs(pixelDensity() - _density) > 0.001f;
	const bool sameW = !changed && (points.x == _sizePoints.x);
	const bool sameH = !changed && (points.y == _sizePoints.y);
	/* A side we set keeps the size we set: rounding to points loses up to a pixel. */
	return { sameW ? _sizePixels.x : pixels.x, sameH ? _sizePixels.y : pixels.y };
}

bool SdlRailWindow::hasDensityChange() const
{
	std::unique_lock lock(_gfxLock);
	if (!_win)
		return false;
	return std::fabs(pixelDensity() - _density) > 0.001f;
}

SdlRailWindow::ScaleAction SdlRailWindow::applyScaleChange(bool serverScales, SDL_Point& outerSize,
                                                           bool& resizeAroundContent)
{
	std::unique_lock lock(_gfxLock);
	outerSize = {};
	resizeAroundContent = false;
	if (!_win || _fullscreen)
		return ScaleAction::None;
	SDL_Point points{};
	if (!SDL_GetWindowSize(_win->window(), &points.x, &points.y))
		return ScaleAction::None;
	const float density = pixelDensity();
	if (std::fabs(density - _density) <= 0.001f)
		return ScaleAction::None;

	const bool sameW = (points.x == _sizePoints.x);
	const bool sameH = (points.y == _sizePoints.y);
	/* The compositor tells the scale of a new window only after it is shown. */
	const bool settled =
	    _userDragged || ((_shownAt != 0) && (SDL_GetTicks() - _shownAt >= kDensitySettleMs));
	/* A window without a sizing border keeps its size, even with a maximize box. */
	const bool fixedW = (_minSize.x > 0) && (_minSize.x == _maxSize.x);
	const bool fixedH = (_minSize.y > 0) && (_minSize.y == _maxSize.y);
	const bool fixed = ((_style & WS_THICKFRAME) == 0) || (fixedW && fixedH);
	if (!settled || serverScales || _isPopup || fixed)
	{
		if (sameW && sameH)
		{
			_geometryDirty = true;
			_minMaxDirty = true;
			return ScaleAction::Reapply;
		}
		return ScaleAction::None;
	}

	/* The resize band is not part of the server's window. */
	const SDL_WindowFlags noInsets = SDL_WINDOW_MAXIMIZED | SDL_WINDOW_FULLSCREEN;
	const bool noBand = (SDL_GetWindowFlags(_win->window()) & noInsets) != 0;
	const SDL_Point oldBand = noBand ? SDL_Point{ 0, 0 } : _sizeBandPoints;
	const int contentPtW = std::max(1, points.x - oldBand.x);
	const int contentPtH = std::max(1, points.y - oldBand.y);
	const auto clampAxis = [](int content, int minTrack, int maxTrack, int margin)
	{
		if (maxTrack > 0)
			content = std::min(content, std::max(1, maxTrack - margin));
		if (minTrack > 0)
			content = std::max({ content, 1, minTrack - margin });
		return std::max(1, content);
	};
	const int marginW = _resizeMargins.x + _resizeMargins.w;
	const int marginH = _resizeMargins.y + _resizeMargins.h;
	const int contentW = clampAxis(toPixels(contentPtW, density), _minSize.x, _maxSize.x, marginW);
	const int contentH = clampAxis(toPixels(contentPtH, density), _minSize.y, _maxSize.y, marginH);

	const int bandW = _appliedInsets.x + _appliedInsets.w;
	const int bandH = _appliedInsets.y + _appliedInsets.h;
	outerSize.x = contentW + bandW;
	outerSize.y = contentH + bandH;

	SDL_Point outerPoints{};
	outerPoints.x = std::max(1, toPoints(outerSize.x, density));
	outerPoints.y = std::max(1, toPoints(outerSize.y, density));
	resizeAroundContent = !noBand && ((outerPoints.x != points.x) || (outerPoints.y != points.y) ||
	                                  _insetsNeedResize);

	_density = density;
	_sizePixels = outerSize;
	_sizePoints = resizeAroundContent ? outerPoints : points;
	_sizeBandPoints = bandPoints(_appliedInsets, density);
	_minMaxDirty = true;
	return ScaleAction::Report;
}

void SdlRailWindow::syncDensityBaseline()
{
	std::unique_lock lock(_gfxLock);
	if (!_win)
		return;
	SDL_Point pixels{};
	if (!SDL_GetWindowSizeInPixels(_win->window(), &pixels.x, &pixels.y))
		return;
	recordSizeBaseline(pixels);
	if (_insetsNeedResize)
		_geometryDirty = true;
}

void SdlRailWindow::noteUserDrag()
{
	std::unique_lock lock(_gfxLock);
	_userDragged = true;
}

/* Caller holds _gfxLock. */
bool SdlRailWindow::isFullDisplaySize() const
{
	SDL_Rect disp{};
	return railDisplayRect(SDL_GetPrimaryDisplay(), false, disp) && (_windowRect.w >= disp.w) &&
	       (_windowRect.h >= disp.h);
}

/* Server rect inflated by the FRESH band insets (the target the window should become); caller
 * holds _gfxLock. Used by reconcile/create to size the window. */
SDL_Rect SdlRailWindow::targetOuterRect() const
{
	SDL_Rect r = addInsets(_windowRect, bandInsets());
	r.x += _localShift.x;
	r.y += _localShift.y;
	return r;
}

/* The insets baked into the window ON SCREEN (not the freshly recomputed target). */
SDL_Rect SdlRailWindow::insets() const
{
	std::unique_lock lock(_gfxLock);
	return _appliedInsets;
}

/* On-screen outer geometry: _windowRect inflated by the applied insets. */
SDL_Rect SdlRailWindow::outerRect() const
{
	std::unique_lock lock(_gfxLock);
	SDL_Rect r = addInsets(_windowRect, _appliedInsets);
	r.x += _localShift.x;
	r.y += _localShift.y;
	return r;
}

SDL_Rect SdlRailWindow::serverRect(const SDL_Rect& outer) const
{
	SDL_Rect r = stripInsets(outer, insets());
	r.x -= _localShift.x;
	r.y -= _localShift.y;
	return r;
}

void SdlRailWindow::setLocalShift(const SDL_Point& shift)
{
	std::unique_lock lock(_gfxLock);
	_localShift = shift;
}

/* Surface blit offset within the local window (content anchor when maximized). */
SDL_Point SdlRailWindow::blitOffset() const
{
	if (!effectivelyMaximized())
		return { _appliedInsets.x, _appliedInsets.y };
	/* Use frame margins as origin only when surface matches frame-inclusive geometry. */
	const bool frameInSurface =
	    ((_frameMargins.x > 0) || (_frameMargins.y > 0)) &&
	    (static_cast<int>(_gfxW) == _windowRect.w + _frameMargins.x + _frameMargins.w) &&
	    (static_cast<int>(_gfxH) == _windowRect.h + _frameMargins.y + _frameMargins.h);
	SDL_Point content = { 0, 0 };
	if (frameInSurface)
		content = { _frameMargins.x, _frameMargins.y };
	else if (_visOffsetSet)
		content = { _visOffset.x - _windowRect.x, _visOffset.y - _windowRect.y };
	return { -std::clamp(content.x, 0, static_cast<int>(_gfxW)),
		     -std::clamp(content.y, 0, static_cast<int>(_gfxH)) };
}

/* Shows a held popup frame whose configure never came. */
static Uint32 placeWaitTimer([[maybe_unused]] void* userdata, [[maybe_unused]] SDL_TimerID timerID,
                             [[maybe_unused]] Uint32 interval)
{
	if (!sdl_push_user_event(SDL_EVENT_USER_UPDATE))
		WLog_WARN(TAG, "could not wake the paint loop for a held popup");
	return 0;
}

/* Wayland input is relative to where a popup is shown. mutter shows a move at our first commit
 * after its configure, KWin also before it: hold frames until the configure. */
void SdlRailWindow::notePlaced()
{
	std::unique_lock lock(_gfxLock);
	placeRequested();
}

/* Caller holds _gfxLock. */
void SdlRailWindow::placeRequested()
{
	_pendingRel = _requestedRel;
	_placeInFlight = false;
}

/* Caller holds _gfxLock. True while a move waits for its configure. */
bool SdlRailWindow::holdForPlacement()
{
	if (!_placeInFlight)
		return false;
	if (SDL_GetTicks() - _requestedAt < kPlaceWaitMs)
		return true;
	placeRequested(); /* no configure came */
	return false;
}

/* Caller holds _gfxLock. */
void SdlRailWindow::placePopup(const SDL_Rect& vis, const SDL_Rect& parentRect)
{
	const SDL_Point rel = { vis.x - parentRect.x, vis.y - parentRect.y };
	const bool wayland = !railPlatformCaps().supportsWindowPositions;
	_placedParent = { parentRect.x, parentRect.y };
	const bool moved = (rel.x != _requestedRel.x) || (rel.y != _requestedRel.y);
	if (wayland)
	{
		_requestedRel = rel;
		_requestedAt = SDL_GetTicks();
	}
	const float density = pixelDensity();
	if (!SDL_SetWindowPosition(_win->window(), toPoints(rel.x, density), toPoints(rel.y, density)))
	{
		WLog_VRB(TAG, "popup reposition unsupported id=0x%08" PRIx32 ": %s",
		         static_cast<uint32_t>(_id), SDL_GetError());
		return;
	}
	if (!wayland)
		return;
	_needsFullBlit = true; /* Wayland applies move on next surface commit */
	if (!moved || !_mapped)
		return;
	_placeInFlight = true;
	if (SDL_AddTimer(static_cast<Uint32>(kPlaceWaitMs + 1), placeWaitTimer, nullptr) == 0)
		WLog_WARN(TAG, "popup placement timer failed: %s", SDL_GetError());
}

/* Caller holds _gfxLock. Called after a present. */
void SdlRailWindow::commitPlacement()
{
	if (!_pendingRel)
		return;
	_placedRel = _pendingRel;
	_pendingRel.reset();
}

bool SdlRailWindow::placedRel(SDL_Point& rel) const
{
	std::unique_lock lock(_gfxLock);
	/* Only while moving: a resting popup may sit elsewhere (off screen), map it as on X11. */
	if (!_placedRel || (SDL_GetTicks() - _requestedAt >= kMoveActiveMs))
		return false;
	rel = *_placedRel;
	return true;
}

SDL_Point SdlRailWindow::serverOrigin() const
{
	std::unique_lock lock(_gfxLock);
	/* Derive server coordinate from blit offset to match on-screen pixels. */
	const SDL_Point dst = blitOffset();
	return { _windowRect.x - dst.x, _windowRect.y - dst.y };
}

void SdlRailWindow::setStyle(uint32_t style, uint32_t exStyle)
{
	std::unique_lock lock(_gfxLock);
	const bool wasTopmost = _topmost;
	_style = style;
	_exStyle = exStyle;
	_topmost = (exStyle & WS_EX_TOPMOST) != 0;
	if (_topmost != wasTopmost)
		_topmostDirty = true;
	if (!_everResizable && ((style & (WS_THICKFRAME | WS_MAXIMIZEBOX)) != 0))
	{
		_everResizable = true;
		_styleDirty = true;
	}
	/* Classify popup and layered window types once on creation. */
	if (!_popupClassified)
	{
		const auto classification = classifySdlRailWindowStyle(style, exStyle, _ownerId != 0);
		_isPopup = classification.popup;
		_layered = classification.layered;
		_overlay = classification.overlay;
		_popupClassified = true;
	}
}

void SdlRailWindow::setTitle(const std::string& title)
{
	std::unique_lock lock(_gfxLock);
	_title = title;
	_titleDirty = true;
}

void SdlRailWindow::setAppId(const std::string& appId)
{
	std::unique_lock lock(_gfxLock);
	_appId = appId;
	_appIdDirty = !appId.empty();
}

void SdlRailWindow::setVisible(bool visible)
{
	std::unique_lock lock(_gfxLock);
	_visible = visible;
}

void SdlRailWindow::setIcon(const SdlRailIcon& icon, bool big)
{
	std::unique_lock lock(_gfxLock);
	if (_hasBigIcon && !big)
		return;
	_hasBigIcon = big;
	_icon = icon;
	_iconDirty = true;
}
/* Caller holds _gfxLock. */
bool SdlRailWindow::create(SDL_Window* parent, const SDL_Rect& parentRect)
{
	if (_win)
		return true;

	const RailPlatformCaps& caps = railPlatformCaps();

	/* Local window = server rect + band insets (the outside resize band is part of our window). */
	const SDL_Rect vis = targetOuterRect();
	_appliedInsets = bandInsets(); /* the insets baked into the window we are about to create */
	/* Realize full-display popups as fullscreen toplevels on Wayland. */
	const bool fullscreen = _isPopup && !caps.supportsWindowPositions && isFullDisplaySize();
	if (_isPopup && parent && !fullscreen)
	{
		/* SDL popups position parent-relative (works on Wayland too, via xdg_popup). */
		const SDL_Point rel = { vis.x - parentRect.x, vis.y - parentRect.y };
		_requestedRel = rel;
		_placedParent = { parentRect.x, parentRect.y };
		const float density = windowDensity(parent);
		const SDL_Rect points = { toPoints(rel.x, density), toPoints(rel.y, density),
			                      std::max(1, toPoints(vis.w, density)),
			                      std::max(1, toPoints(vis.h, density)) };
		_win = std::make_unique<SdlWindow>(
		    SdlWindow::createPopup(parent, points, caps.supportsTransparentWindows, _overlay));
	}
	else if (_isPopup && !caps.supportsWindowPositions && !fullscreen)
	{
		/* No owner yet: a Wayland popup needs a parent; retry once an app window exists. */
		WLog_VRB(TAG, "popup create deferred id=0x%08" PRIx32 ": no parent yet",
		         static_cast<uint32_t>(_id));
		return false;
	}
	else
	{
		/* Transparent hides the band ring; a native frame needs a framed window. */
		Uint32 flags = SDL_WINDOW_HIDDEN | SDL_WINDOW_HIGH_PIXEL_DENSITY;
		if (_isPopup || (caps.band != RailBandMechanism::NativeFrame))
			flags |= SDL_WINDOW_BORDERLESS;
		if (caps.supportsTransparentWindows)
			flags |= SDL_WINDOW_TRANSPARENT;
		if ((_exStyle & WS_EX_NOACTIVATE) != 0)
			flags |= SDL_WINDOW_NOT_FOCUSABLE;
		/* SDL takes the app_id from this hint when it creates the window, so the compositor
		 * sees the right one from the first map. */
		const char* hint = SDL_GetHint(SDL_HINT_APP_ID);
		const std::string previous = hint ? hint : "";
		if (!_appId.empty())
			SDL_SetHint(SDL_HINT_APP_ID, _appId.c_str());
		/* The window's own density is known once it exists, start with the display's. */
		const SDL_DisplayMode* mode = SDL_GetCurrentDisplayMode(SDL_GetPrimaryDisplay());
		const float density = (mode && (mode->pixel_density > 0.0f)) ? mode->pixel_density : 1.0f;
		const SDL_Rect points = { vis.x, vis.y, std::max(1, toPoints(vis.w, density)),
			                      std::max(1, toPoints(vis.h, density)) };
		_win = std::make_unique<SdlWindow>(
		    SdlWindow::create(SDL_GetPrimaryDisplay(), _title, flags, points));
		if (!_appId.empty())
		{
			if (hint)
				SDL_SetHint(SDL_HINT_APP_ID, previous.c_str());
			else
				SDL_ResetHint(SDL_HINT_APP_ID);
		}
	}
	if (!_win || !_win->window() || !_win->renderer())
	{
		_win.reset();
		WLog_WARN(TAG, "create failed id=0x%08" PRIx32 " %s", static_cast<uint32_t>(_id), role());
		return false;
	}
	_win->resizeable(styleResizable());
	{
		const SDL_Point points = sizeInPoints({ vis.w, vis.h });
		SDL_Point current{};
		if (SDL_GetWindowSize(_win->window(), &current.x, &current.y) &&
		    ((current.x != points.x) || (current.y != points.y)))
			std::ignore = _win->resize(points);
		_askedPoints = points;
		_unseenPixels = { 0, 0 };
	}
	if (fullscreen)
	{
		/* Cover the whole output (panel included) - the Wayland-correct way to reach 0,0. */
		_fullscreen = true;
		SDL_SetWindowFullscreen(_win->window(), true);
		WLog_DBG(TAG, "fullscreen id=0x%08" PRIx32 " %dx%d (WS_POPUP spans display)",
		         static_cast<uint32_t>(_id), _windowRect.w, _windowRect.h);
	}

	/* Backend setup, then the geometry again: dropping the Win32 caption grew the client area.
	 * Wayland: the first configure has the band already. */
	if (!_isPopup)
	{
		railPlatformPrepareWindow(_win->window());
		std::ignore = railPlatformSetWindowRect(_win->window(), vis);
	}
	/* The window was created with the band, nothing to resize. */
	pushBorderInsets();
	_insetsNeedResize = false;

	WLog_DBG(TAG,
	         "create id=0x%08" PRIx32 " sdl=%" PRIu32 " %s vis=%dx%d+%d+%d margins=L%d,T%d,R%d,B%d "
	         "transparent=%d",
	         static_cast<uint32_t>(_id), static_cast<uint32_t>(_win->id()), role(), vis.w, vis.h,
	         vis.x, vis.y, _resizeMargins.x, _resizeMargins.y, _resizeMargins.w, _resizeMargins.h,
	         caps.supportsTransparentWindows ? 1 : 0);
	return true;
}

bool SdlRailWindow::reconcile(SDL_Window* parent, const SDL_Rect& parentRect)
{
	std::unique_lock lock(_gfxLock);

	/* Hidden windows get no local SDL window. Layered windows (e.g. docks) need GFX content and
	 * vis-rects to show; this hides empty DWM snap overlays. */
	const bool popupReady = !_isPopup || _hasGfx;
	/* Suppress server shadow frames and unparented full-display overlays. */
	const bool unplaceable =
	    _frame || (_overlay && !railPlatformCaps().supportsWindowPositions && isFullDisplaySize());
	/* Layered window is shown only when anchored to an adjoining visible popup or overlay. */
	const bool drawable =
	    _visible && (_windowRect.w > 0) && (_windowRect.h > 0) && popupReady && !unplaceable &&
	    !(_overlay && _bornInMoveLoop) &&
	    (!_layered || (_hasGfx && !_visRects.empty() && (_shadowAnchored || _overlay)));

	if (!drawable)
	{
		/* Log standalone layered windows suppressed by popup shadow heuristic. */
		if (_layered && _hasGfx && !_visRects.empty() && !_shadowAnchored && !_overlay &&
		    !_shadowSuppressLogged)
		{
			_shadowSuppressLogged = true;
			WLog_DBG(TAG,
			         "shadow-rule suppressed id=0x%08" PRIx32 " %dx%d style=0x%08" PRIx32
			         " ex=0x%08" PRIx32,
			         static_cast<uint32_t>(_id), _windowRect.w, _windowRect.h, _style, _exStyle);
		}
		if (_win)
		{
			if ((SDL_GetWindowFlags(_win->window()) & SDL_WINDOW_HIDDEN) == 0)
			{
				WLog_DBG(TAG, "hide id=0x%08" PRIx32 " %s", static_cast<uint32_t>(_id), role());
				SDL_HideWindow(_win->window());
				_appIdDirty = !_appId.empty(); /* SDL destroys the Wayland toplevel on hide */
				_shownAt = 0;
				_userDragged = false;
			}
			_mapped = false;
			_clampedFrom = { 0, 0, 0, 0 };
		}
		if (_isPopup && !_visible)
		{
			_gfxPresented = false;
			_hasGfx = false;
		}
		return false;
	}

	if (!_win)
	{
		if (!create(parent, parentRect))
			return false;
		_geometryDirty = false;
		/* Shown + raised in paint() after the first frame (created hidden). */
	}

	/* create() returned false on failure, so _win is non-null from here down. */
	if (_topmostDirty)
	{
		_topmostDirty = false;
		/* X11 only; Wayland has no protocol for this, the call still returns true. */
		if (!_isPopup && !_layered)
			std::ignore = SDL_SetWindowAlwaysOnTop(_win->window(), _topmost);
	}

	/* Resizability first: SDL refuses to maximize a non-resizable window. */
	if (_styleDirty)
	{
		_win->resizeable(styleResizable());
		_styleDirty = false;
		/* Insets refresh on geometry updates to avoid flicker. */
	}

	/* State first: maximized/minimized gates the geometry apply below. */
	/* Hold geometry sync until server sends restored rect to prevent re-maximizing. */
	/* SDL sees a tile as maximized already and would not ask. */
	const auto maximize =
	    railPlatformCaps().supportsMaximizedState ? SDL_MaximizeWindow : sdl_wayland_set_maximized;
	if (applyServerState(_maxState, "maximize", maximize))
	{
		armDeadline(_awaitRestoreUntil, kAwaitRestoreRectMs);
		/* Restored by the server's move loop before its move start was handled. */
		_restoredInDrag =
		    (SDL_GetGlobalMouseState(nullptr, nullptr) & SDL_BUTTON_LMASK) ? SDL_GetTicks() : 0;
	}
	/* Still minimized after our SC_RESTORE: ask once more, then follow the server. */
	if ((_localRestoreUntil != 0) && (SDL_GetTicks() >= _localRestoreUntil))
	{
		_localRestoreUntil = 0;
		if (_minState.server && !_minState.rail && !_restoreRetried)
		{
			_restoreRetried = true;
			_restoreRetry = true;
			armDeadline(_localRestoreUntil, kAwaitRestoreRectMs);
		}
		else if (_minState.server != _minState.rail)
			_minState.dirty = true;
	}
	std::ignore = applyServerState(_minState, "minimize", SDL_MinimizeWindow);
	const bool restorePending = restoreRectPending();

	/* Update insets across maximize transitions outside active drag grab. */
	const bool maxed = effectivelyMaximized();
	const SDL_Rect band = bandInsets();
	if ((maxed != _wasMaximized) && !_localMoveActive && !restorePending)
	{
		setAppliedInsets(band);
		if (!maxed)
			_geometryDirty = true;
		_wasMaximized = maxed;
	}

	/* X11: set frame extents before the resize (KWin needs that), not while restoring. */
	if ((railPlatformCaps().band == RailBandMechanism::FrameExtents) && !restorePending &&
	    !SDL_RectsEqual(&band, &_extentsApplied) && railPlatformSetBand(_win->window(), band))
	{
		_extentsApplied = band;
	}
	const bool wmOwnsGeometry =
	    _localMoveActive || geometryFrozen() || _fullscreen || restorePending;
	/* Clamp min size hints to target bounds so stale hints do not block programmatic resize.
	 * Defer size hints and programmatic resize during active WM move/resize grab. */
	if ((_minMaxDirty || _geometryDirty) && !wmOwnsGeometry)
	{
		const SDL_Rect vis = targetOuterRect();
		const int bandW = band.x + band.w;
		const int bandH = band.y + band.h;
		/* Convert server track size hints (which include server margins) to outer window bounds. */
		const SDL_Rect& m = _resizeMargins;
		const int padW = bandW - m.x - m.w;
		const int padH = bandH - m.y - m.h;
		const auto toOuter = [](int track, int pad)
		{ return (track > 0) ? std::max(1, track + pad) : 0; };
		const float density = pixelDensity();
		const int minW = toOuter(_minSize.x, padW);
		const int minH = toOuter(_minSize.y, padH);
		int minPtW = toPoints(std::clamp(minW, 0, vis.w), density);
		int minPtH = toPoints(std::clamp(minH, 0, vis.h), density);
		/* The usable area below is in points already. */
		int maxW = toPoints(toOuter(_maxSize.x, padW), density);
		int maxH = toPoints(toOuter(_maxSize.y, padH), density);
		/* Wayland: cap to the usable area - an oversized window cannot be dragged into reach. */
		SDL_Rect usable{};
		if (!railPlatformCaps().supportsWindowPositions &&
		    SDL_GetDisplayUsableBounds(SDL_GetPrimaryDisplay(), &usable))
		{
			const int capW = usable.w + bandW;
			const int capH = usable.h + bandH;
			if ((maxW == 0) || (maxW > capW))
				maxW = capW;
			if ((maxH == 0) || (maxH > capH))
				maxH = capH;
		}
		if ((maxW > 0) && (minPtW > maxW))
			minPtW = maxW;
		if ((maxH > 0) && (minPtH > maxH))
			minPtH = maxH;
		/* SDL rejects a minimum above the current maximum. */
		int curMaxW = 0;
		int curMaxH = 0;
		SDL_GetWindowMaximumSize(_win->window(), &curMaxW, &curMaxH);
		const bool raiseMaxFirst =
		    ((curMaxW > 0) && (minPtW > curMaxW)) || ((curMaxH > 0) && (minPtH > curMaxH));
		if (raiseMaxFirst)
			SDL_SetWindowMaximumSize(_win->window(), maxW, maxH);
		SDL_SetWindowMinimumSize(_win->window(), minPtW, minPtH);
		if (!raiseMaxFirst)
			SDL_SetWindowMaximumSize(_win->window(), maxW, maxH);
		_minMaxDirty = false;
	}

	/* Skip geometry apply when maximized, minimized or WM-dragged. */
	if (_geometryDirty && !wmOwnsGeometry)
	{
		const SDL_Rect vis = targetOuterRect();
		/* Record applied insets so server coordinate mapping strips the exact offset. */
		setAppliedInsets(band);
		const SDL_Point points = sizeInPoints({ vis.w, vis.h });
		int cw = 0;
		int ch = 0;
		if (!SDL_GetWindowSize(_win->window(), &cw, &ch))
			return false;
		bool applied = false;
		bool placed = false; /* railPlatformSetWindowRect set position and size at once */
		/* Apply position and size if changed. */
		if (_isPopup && parent)
		{
			/* SDL sends the size of a popup with its position. */
			if (((cw != points.x) || (ch != points.y)) && _win->resize(points))
			{
				cw = points.x;
				ch = points.y;
			}
			placePopup(vis, parentRect);
			applied = true;
		}
		else if (railPlatformCaps().supportsWindowPositions &&
		         !(_isPopup && SDL_GetWindowParent(_win->window())))
		{
			int cx = 0;
			int cy = 0;
			SDL_GetWindowPosition(_win->window(), &cx, &cy);
			if ((cx != vis.x) || (cy != vis.y))
			{
				placed = railPlatformSetWindowRect(_win->window(), vis);
				if (!placed)
					SDL_SetWindowPosition(_win->window(), vis.x, vis.y);
				applied = true;
			}
		}
		const bool differs = (cw != points.x) || (ch != points.y);
		/* A tile keeps the compositor's size, SDL does not even ask for another: report that
		 * size back, once for each answer of the server. */
		bool kept = false;
		if (!railPlatformCaps().supportsWindowPositions && !_isPopup && differs &&
		    ((SDL_GetWindowFlags(_win->window()) & SDL_WINDOW_MAXIMIZED) != 0) &&
		    !effectivelyMaximized())
		{
			kept = true;
			SDL_Point local{};
			if (SDL_GetWindowSizeInPixels(_win->window(), &local.x, &local.y))
			{
				const SDL_Rect pair = { local.x, local.y, vis.w, vis.h };
				if (!SDL_RectsEqual(&pair, &_tileKept))
				{
					_tileKept = pair;
					_wmRefusedOuter = { vis.x, vis.y, local.x, local.y };
					_wmRefused = true;
				}
			}
		}
		/* Also commits updated Wayland insets. */
		/* SDL would resize a tile: keep the compositor's size until it is reported. */
		bool unseen = false;
		if (!differs)
			_unseenPixels = { 0, 0 };
		else if (!kept && !_isPopup && !railPlatformCaps().supportsMaximizedState &&
		         ((cw != _askedPoints.x) || (ch != _askedPoints.y)))
		{
			/* SDL may send no size event for it: send one. */
			SDL_Event ev{};
			ev.type = SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED;
			ev.window.windowID = SDL_GetWindowID(_win->window());
			if (SDL_GetWindowSizeInPixels(_win->window(), &ev.window.data1, &ev.window.data2) &&
			    ((ev.window.data1 != _unseenPixels.x) || (ev.window.data2 != _unseenPixels.y)))
			{
				_unseenPixels = { ev.window.data1, ev.window.data2 };
				std::ignore = SDL_PushEvent(&ev);
			}
			unseen = true;
		}
		if (!kept && !unseen && (differs || _insetsNeedResize))
		{
			if (!placed && !railPlatformSetWindowRect(_win->window(), vis))
				std::ignore = _win->resize(points);
			_insetsNeedResize = false;
			/* What SDL made of it: a size limit can change it. */
			if (differs && !SDL_GetWindowSize(_win->window(), &_askedPoints.x, &_askedPoints.y))
				_askedPoints = points;
			applied = true;
			/* Settle window resize via SDL_SyncWindow before reading back geometry to avoid
			 * adopting transient dimensions while configure events are in flight. */
			if (railPlatformCaps().supportsWindowPositions && !_isPopup && !_localMoveActive &&
			    !_loopEnd.pending)
			{
				const bool settled = SDL_SyncWindow(_win->window());
				int aw = 0;
				int ah = 0;
				if (!SDL_GetWindowSize(_win->window(), &aw, &ah))
					return false;
				if (settled && ((aw != vis.w) || (ah != vis.h)))
				{
					/* Adopt WM size while preserving server origin. */
					_wmRefusedOuter = { vis.x, vis.y, aw, ah };
					_wmRefused = true;
					applied = false; /* Geometry refused by WM; do not await echo. */
				}
			}
		}
		/* Held back: look again once it is reported. */
		_geometryDirty = unseen;
		/* Echo filtering is only tracked for top-level app windows. */
		_geomApplyPending = applied && !_isPopup;
	}
	/* Make dialog transient for owner. */
	/* Attach only to a shown owner: SDL hides child windows with their parent. */
	if (!_isPopup && parent && !_parentApplied &&
	    ((SDL_GetWindowFlags(parent) & SDL_WINDOW_HIDDEN) == 0))
	{
		if (SDL_SetWindowParent(_win->window(), parent))
		{
			_parentApplied = true;
			/* Reattached after the owner was shown again: the owner was mapped on top. */
			if (((SDL_GetWindowFlags(_win->window()) & SDL_WINDOW_HIDDEN) == 0) &&
			    !railPlatformRaiseOwned(_win->window()))
				WLog_WARN(TAG, "raising dialog id=0x%08" PRIx32 " failed",
				          static_cast<uint32_t>(_id));
		}
	}
	if (_titleDirty)
	{
		if (!_isPopup)
			SDL_SetWindowTitle(_win->window(), _title.c_str());
		_titleDirty = false;
	}
	if (_appIdDirty)
	{
		/* The app_id can arrive after the window was created, and SDL sets its own on every show:
		 * apply ours again, retrying until the xdg_toplevel exists. */
		if ((_isPopup && !_fullscreen) || !sdl::utils::isWaylandDriver() ||
		    sdl_wayland_set_app_id(_win->window(), _appId.c_str()))
			_appIdDirty = false;
	}
	if (_iconDirty)
	{
		if (!_isPopup && !_icon.bgra.empty())
		{
			SDL_Surface* s = SDL_CreateSurfaceFrom(
			    static_cast<int>(_icon.w), static_cast<int>(_icon.h), SDL_PIXELFORMAT_BGRA32,
			    _icon.bgra.data(), static_cast<int>(_icon.w * 4));
			if (s)
			{
				if (!SDL_SetWindowIcon(_win->window(), s))
					WLog_WARN(TAG, "SDL_SetWindowIcon failed for window 0x%08" PRIx32 ": %s",
					          static_cast<uint32_t>(_id), SDL_GetError());
				SDL_DestroySurface(s);
			}
		}
		_iconDirty = false;
	}

	/* Defer show until first frame; this runs every reconcile, so skip the call once visible. */
	if (!_minState.rail && _gfxPresented &&
	    (SDL_GetWindowFlags(_win->window()) & SDL_WINDOW_HIDDEN))
	{
		/* If transient-for owner was closed or hidden, show dialog standalone. */
		SDL_Window* owner = _isPopup ? nullptr : SDL_GetWindowParent(_win->window());
		if (owner && ((SDL_GetWindowFlags(owner) & SDL_WINDOW_HIDDEN) != 0))
		{
			if (SDL_SetWindowParent(_win->window(), nullptr))
				_parentApplied = false; /* reattach once the owner is shown again */
			else
				WLog_WARN(TAG, "detaching dialog id=0x%08" PRIx32 " failed: %s",
				          static_cast<uint32_t>(_id), SDL_GetError());
		}
		if (SDL_ShowWindow(_win->window()) && (_shownAt == 0))
			_shownAt = SDL_GetTicks();
	}
	return true;
}

bool SdlRailWindow::takeSurfaceChange(uint32_t surfaceId)
{
	std::unique_lock lock(_gfxLock);
	if (_surfaceId == surfaceId)
		return false;
	_surfaceId = surfaceId;
	return true;
}

void SdlRailWindow::updateGfxSurface(const void* data, uint32_t stride, uint32_t width,
                                     uint32_t height, const RECTANGLE_16* damage, uint32_t nbDamage,
                                     WINPR_ATTR_UNUSED uint32_t format)
{
	std::unique_lock lock(_gfxLock);
	/* The copies below are byte-for-byte; gdi_CreateSurface yields nothing else. */
	WINPR_ASSERT((format == PIXEL_FORMAT_BGRA32) || (format == PIXEL_FORMAT_BGRX32));
	/* Deep-copy GDI pixels to prevent UAF. */
	const size_t bytes = static_cast<size_t>(stride) * height;
	if (!data || (bytes == 0) || (width == 0) || (height == 0))
	{
		if (_hasGfx)
			WLog_DBG(TAG, "gfx cleared id=0x%08" PRIx32 " (surface unmapped)",
			         static_cast<uint32_t>(_id));
		_gfxBuffer.clear();
		_hasGfx = false;
		_gfxDamage.clear();
		_gfxStride = stride;
		_gfxW = width;
		_gfxH = height;
		_gfxVisOrigin = { 0, 0 };
		return;
	}

	const auto* src = static_cast<const uint8_t*>(data);
	/* Geometry/stride change, first frame, or no damage rects: full copy + repaint. */
	const bool full = !_hasGfx || (_gfxBuffer.size() != bytes) || (_gfxStride != stride) ||
	                  (_gfxW != width) || (_gfxH != height) || (nbDamage == 0);
	if (full)
	{
		const SDL_Rect bounds{ 0, 0, static_cast<int>(width), static_cast<int>(height) };
		/* Check _hasGfx first to avoid redundant full-surface blank checks once content exists. */
		if (!_hasGfx && regionIsBlank(src, stride, bounds))
			return;
		_gfxBuffer.assign(src, src + bytes);
		_gfxDamage.assign(1, SDL_Rect{ 0, 0, static_cast<int>(width), static_cast<int>(height) });
		_needsFullBlit = true;
		/* Blend real alpha, force opaque otherwise. */
		_gfxHasAlpha = honorsAlpha() &&
		               regionHasAlpha(_gfxBuffer.data(), stride,
		                              { 0, 0, static_cast<int>(width), static_cast<int>(height) });
	}
	else
	{
		const SDL_Rect bounds{ 0, 0, static_cast<int>(width), static_cast<int>(height) };
		for (uint32_t i = 0; i < nbDamage; i++)
		{
			const SDL_Rect r{ damage[i].left, damage[i].top, damage[i].right - damage[i].left,
				              damage[i].bottom - damage[i].top };
			SDL_Rect clip{};
			if (!SDL_GetRectIntersection(&r, &bounds, &clip))
				continue;
			std::ignore = freerdp_image_copy_no_overlap(
			    _gfxBuffer.data(), PIXEL_FORMAT_BGRA32, stride, static_cast<UINT32>(clip.x),
			    static_cast<UINT32>(clip.y), static_cast<UINT32>(clip.w),
			    static_cast<UINT32>(clip.h), src, PIXEL_FORMAT_BGRA32, stride,
			    static_cast<UINT32>(clip.x), static_cast<UINT32>(clip.y), nullptr,
			    FREERDP_FLIP_NONE);
			_gfxDamage.push_back(clip);
			/* Alpha may first appear in a later incremental frame (e.g. a menu fading in). */
			if (honorsAlpha() && !_gfxHasAlpha && regionHasAlpha(_gfxBuffer.data(), stride, clip))
				_gfxHasAlpha = true;
		}
		/* A hidden window accumulates rects without ever painting; collapse to one full repaint. */
		if (_gfxDamage.size() > 32)
			_gfxDamage.assign(1,
			                  SDL_Rect{ 0, 0, static_cast<int>(width), static_cast<int>(height) });
	}
	if ((_gfxW != width) || (_gfxH != height))
	{
		_resizeAnchorRight = false;
		_resizeAnchorBottom = false;
		_needsFullBlit = true;
		/* Invalidate surface origin until visibility rect matching new dimensions arrives. */
		_gfxVisOrigin = { 0, 0 };
	}
	_hasGfx = true;
	_gfxStride = stride;
	_gfxW = width;
	_gfxH = height;
	WLog_VRB(TAG, "gfx id=0x%08" PRIx32 " %ux%u full=%d nDamage=%u", static_cast<uint32_t>(_id),
	         width, height, full ? 1 : 0, nbDamage);
}

void SdlRailWindow::invalidateAll()
{
	std::unique_lock lock(_gfxLock);
	_needsFullBlit = true;
	if (_hasGfx)
		_gfxDamage.assign(1, SDL_Rect{ 0, 0, static_cast<int>(_gfxW), static_cast<int>(_gfxH) });
}

void SdlRailWindow::setServerState(StateSync& s, bool m)
{
	std::unique_lock lock(_gfxLock);
	if (m != s.server)
	{
		s.server = m;
		s.dirty = true;
	}
}

void SdlRailWindow::setServerMaximized(bool m)
{
	setServerState(_maxState, m);
}

void SdlRailWindow::setServerMinimized(bool m)
{
	{
		std::unique_lock lock(_gfxLock);
		/* Late minimize of a window the user already restored. */
		if (m && (_localRestoreUntil != 0) && (SDL_GetTicks() < _localRestoreUntil))
		{
			_minState.server = true;
			return;
		}
		if (!m)
			_localRestoreUntil = 0;
	}
	setServerState(_minState, m);
}

void SdlRailWindow::noteLocalRestore()
{
	std::unique_lock lock(_gfxLock);
	_restoreRetried = false;
	armDeadline(_localRestoreUntil, kAwaitRestoreRectMs);
}

bool SdlRailWindow::takeRestoreRetry()
{
	std::unique_lock lock(_gfxLock);
	return std::exchange(_restoreRetry, false);
}

bool SdlRailWindow::applyServerState(StateSync& s, const char* what, bool (*enter)(SDL_Window*))
{
	if (!s.dirty)
		return false;
	bool restored = false;
	if (s.server && !s.rail)
	{
		/* Apply server maximize/minimize state. */
		s.rail = true;
		WLog_DBG(TAG, "%s id=0x%08" PRIx32 "", what, static_cast<uint32_t>(_id));
		enter(_win->window());
	}
	else if (!s.server && s.rail)
	{
		restored = true;
		s.rail = false;
		WLog_DBG(TAG, "restore id=0x%08" PRIx32 " (%s)", static_cast<uint32_t>(_id), what);
		/* Restored on the server while fullscreen here: SDL would keep it fullscreen. */
		if (!_isPopup && !railPlatformCaps().supportsWindowPositions &&
		    ((SDL_GetWindowFlags(_win->window()) & SDL_WINDOW_FULLSCREEN) != 0) &&
		    !SDL_SetWindowFullscreen(_win->window(), false))
			WLog_WARN(TAG, "leaving fullscreen failed for id=0x%08" PRIx32 ": %s",
			          static_cast<uint32_t>(_id), SDL_GetError());
		SDL_RestoreWindow(_win->window());
	}
	else
	{
		s.dirty = false;
		return false;
	}
	/* Settle WM state before reading window properties. */
	(void)SDL_SyncWindow(_win->window());
	s.dirty = false;
	return restored;
}

void SdlRailWindow::syncBorderInsets(bool ignoreLocalMove)
{
	std::unique_lock lock(_gfxLock);
	if (!_win || (!ignoreLocalMove && _localMoveActive) ||
	    (railPlatformCaps().band != RailBandMechanism::BorderInsets))
		return;
	setAppliedInsets(bandInsets());
}

/* Caller holds _gfxLock. SDL gets the band of the restored window and leaves it out itself
 * while the window is maximized; it then has the right size again with the restore. */
void SdlRailWindow::pushBorderInsets()
{
	if (!_win || (railPlatformCaps().band != RailBandMechanism::BorderInsets))
		return;
	/* The margins of a maximized window are not those of the restored one: wait for them. */
	if (effectivelyMaximized() || _maxState.server || _maxState.dirty || restoreRectPending())
		return;
	const SDL_Rect band = borderBand(bandMargins(true));
	const float density = pixelDensity();
	SDL_Rect points{};
	points.x = toPoints(band.x, density);
	points.y = toPoints(band.y, density);
	points.w = toPoints(band.w, density);
	points.h = toPoints(band.h, density);
	if (SDL_RectsEqual(&points, &_borderInsets))
		return;
	if (!railPlatformSetBand(_win->window(), band))
	{
		WLog_WARN(TAG, "id=0x%08" PRIx32 " setting the border insets failed",
		          static_cast<uint32_t>(_id));
		return;
	}
	_borderInsets = points;
	_insetsNeedResize = true;
}

void SdlRailWindow::setAppliedInsets(const SDL_Rect& insets)
{
	pushBorderInsets();
	if (SDL_RectsEqual(&insets, &_appliedInsets))
		return;
	_appliedInsets = insets;
	_needsFullBlit = true;
}

bool SdlRailWindow::insetsStale() const
{
	std::unique_lock lock(_gfxLock);
	return _wasMaximized != effectivelyMaximized();
}

/* Caller holds _gfxLock. */
bool SdlRailWindow::restoreRectPending() const
{
	return (_awaitRestoreUntil != 0) && (SDL_GetTicks() < _awaitRestoreUntil);
}

bool SdlRailWindow::takeRestoredInDrag(Uint64 press)
{
	std::unique_lock lock(_gfxLock);
	const Uint64 at = std::exchange(_restoredInDrag, 0);
	return (at != 0) && (press != 0) && (at >= press);
}

bool SdlRailWindow::restoreApplied() const
{
	std::unique_lock lock(_gfxLock);
	return !effectivelyMaximized() && !_maxState.dirty && !_maxState.server &&
	       !restoreRectPending() && !_wasMaximized && !_geometryDirty && !_localMoveActive;
}

bool SdlRailWindow::effectivelyMaximized() const
{
	if (!railPlatformCaps().supportsMaximizedState)
		return _maxState.rail;
	return _maxState.rail ||
	       (_win && (SDL_GetWindowFlags(_win->window()) & SDL_WINDOW_MAXIMIZED) != 0);
}

bool SdlRailWindow::paint(SDL_Surface* primary, SDL_PixelFormat fallbackFormat,
                          const std::vector<SDL_Rect>& damage, SDL_Window* parent,
                          const SDL_Rect& parentRect)
{
	if (!reconcile(parent, parentRect))
		return false;
	/* A subsurface position is applied with the next commit of the window. */
	placeProbe();

	/* SDL moves a popup with its parent: put it back where the server has it. */
	if (_isPopup && parent && _mapped && railPlatformCaps().supportsWindowPositions)
	{
		std::unique_lock lock(_gfxLock);
		if ((parentRect.x != _placedParent.x) || (parentRect.y != _placedParent.y))
			placePopup(targetOuterRect(), parentRect);
	}

	auto ok = false;
	auto legacy = false;
	{
		std::unique_lock lock(_gfxLock);
		if (_hasGfx)
			ok = paintGfx(fallbackFormat);
		else
			legacy = true;
	}
	if (legacy)
		ok = paintLegacy(primary, damage);

	/* Map in the same pass as the first frame, else the window defers a frame (menu lag). */
	if (_gfxPresented && !_mapped && !_minState.rail)
	{
		_mapped = true;
		WLog_DBG(TAG, "map id=0x%08" PRIx32 " %s", static_cast<uint32_t>(_id), role());
		if (SDL_ShowWindow(_win->window()))
		{
			std::unique_lock lock(_gfxLock);
			if (_shownAt == 0)
				_shownAt = SDL_GetTicks();
		}
		/* Reassert target position after show to override stale events. */
		if (_isPopup && parent)
		{
			std::unique_lock lock(_gfxLock);
			const SDL_Rect vis = targetOuterRect();
			placePopup(vis, parentRect);
		}
		if (((!_isPopup && !_layered) || _fullscreen) && ((_exStyle & WS_EX_NOACTIVATE) == 0))
			_win->raise(); /* Bring app and fullscreen windows to front. */
	}
	return ok;
}

/* Caller holds _gfxLock. Blits the window-mapped GFX surface via the shared SdlWindow path. */
bool SdlRailWindow::paintGfx(SDL_PixelFormat format)
{
	if (holdForPlacement())
		return true;
	/* Blit using applied insets to preserve resize borders. */
	const SDL_Rect bi = _appliedInsets;
	int ww = 0;
	int wh = 0;
	if (!SDL_GetWindowSizeInPixels(_win->window(), &ww, &wh))
		return false;

	const int cw = ww - bi.x - bi.w; /* content area inside the insets */
	const int ch = wh - bi.y - bi.h;
	const int gw =
	    static_cast<int>(_gfxW); /* GFX surface size as int (used across the blit paths) */
	const int gh = static_cast<int>(_gfxH);
	/* Only adopt visibility origin rects that match current surface dimensions. */
	if ((_visRects.size() == 1) && (_visRects.at(0).w == gw) && (_visRects.at(0).h == gh))
		_gfxVisOrigin = { _visRects.at(0).x, _visRects.at(0).y };
	/* Server surface caught up with the content area: the drag is fully settled. */
	if (!_localMoveActive && (cw == gw) && (ch == gh))
	{
		_resizeAnchorRight = false;
		_resizeAnchorBottom = false;
		_awaitingFrameUntil = 0;
	}
	/* Timeout safety net for server resize frame anchoring. */
	if ((_awaitingFrameUntil != 0) && (SDL_GetTicks() > _awaitingFrameUntil))
	{
		WLog_DBG(TAG, "resize frame timeout id=0x%08" PRIx32 " win=%dx%d gfx=%dx%d",
		         static_cast<uint32_t>(_id), cw, ch, gw, gh);
		_awaitingFrameUntil = 0;
		/* Adopt server surface dimensions if resize was clamped. */
		if ((cw != gw) || (ch != gh))
		{
			if (_resizeAnchorRight)
				_windowRect.x += _windowRect.w - gw;
			if (_resizeAnchorBottom)
				_windowRect.y += _windowRect.h - gh;
			_windowRect.w = gw;
			_windowRect.h = gh;
			_resizeAnchorRight = false;
			_resizeAnchorBottom = false;
			_geometryDirty = true;
			_needsFullBlit = true;
		}
	}

	/* Keep stale frame anchored while awaiting server GFX surface. */
	const bool awaitingServerResize = (_awaitingFrameUntil != 0) && ((cw != gw) || (ch != gh));
	const bool localResize = awaitingServerResize ||
	                         (_localMoveActive && (_localMoveIsResize || (cw != gw) || (ch != gh)));

	/* Window or surface size changed outside a drag: repaint once even without damage. */
	const bool winResized = (ww != _lastWinW) || (wh != _lastWinH);
	const bool gfxResized = (gw != _lastGfxW) || (gh != _lastGfxH);
	const bool serverResize =
	    !_localMoveActive && !awaitingServerResize &&
	    (winResized || gfxResized || _needsFullBlit || _pendingRel.has_value());

	/* Skip undamaged frames. */
	if (!localResize && !serverResize && _gfxDamage.empty() && !(_layered && _visDirty))
	{
		WLog_VRB(TAG, "paintGfx skip id=0x%08" PRIx32 " no-damage no-resize",
		         static_cast<uint32_t>(_id));
		return true;
	}

	/* Gate popup mapping until initial content is presented to prevent black flash. */
	if (_isPopup && !_gfxPresented && (_gfxW > 0) && (_gfxH > 0))
	{
		const uint32_t first = *reinterpret_cast<const uint32_t*>(_gfxBuffer.data());
		/* BGRA32 as a host word: alpha on top, so mask it off and test the colour alone. */
		bool uniform = (first & 0x00FFFFFFu) == 0;
		for (uint32_t y = 0; uniform && (y < _gfxH); y++)
		{
			const auto* row = reinterpret_cast<const uint32_t*>(
			    _gfxBuffer.data() + static_cast<size_t>(y) * _gfxStride);
			for (uint32_t x = 0; x < _gfxW; x++)
				if (row[x] != first)
				{
					uniform = false;
					break;
				}
		}
		if (uniform)
		{
			/* Disarm repaint triggers while popup surface remains blank. */
			_gfxDamage.clear();
			_needsFullBlit = false;
			_lastWinW = ww;
			_lastWinH = wh;
			_lastGfxW = gw;
			_lastGfxH = gh;
			return true;
		}
	}

	/* RAIL content is mostly opaque (ignore alpha). Exception: layered app windows. */
	SDL_PixelFormat contentFormat = format;
	if (format == SDL_PIXELFORMAT_BGRA32)
	{
		const bool blend = railPlatformCaps().supportsTransparentWindows;
		if (!blend || (_isPopup && !_layered && !_gfxHasAlpha))
			contentFormat = SDL_PIXELFORMAT_BGRX32;
	}

	SDL_Surface* s = SDL_CreateSurfaceFrom(gw, gh, contentFormat, _gfxBuffer.data(),
	                                       static_cast<int>(_gfxStride));
	if (!s)
	{
		WLog_WARN(TAG, "paintGfx id=0x%08" PRIx32 " SDL_CreateSurfaceFrom failed: %s",
		          static_cast<uint32_t>(_id), SDL_GetError());
		return false;
	}

	/* Content blits at the inset offset; the ring outside it is the transparent resize band. */
	if (localResize)
	{
		/* Crop frame rows during mid-drag restore until new surface arrives. */
		const SDL_Point crop = { std::clamp(_gfxVisOrigin.x, 0, gw),
			                     std::clamp(_gfxVisOrigin.y, 0, gh) };
		/* Anchor the stale frame to the fixed corner. */
		const SDL_Point off = { (_resizeAnchorRight ? (ww - bi.w - gw) : bi.x) - crop.x,
			                    (_resizeAnchorBottom ? (wh - bi.h - gh) : bi.y) - crop.y };
		/* Show dashes only during active drag; on release, keep the clean anchored frame. */
		const bool showDashes = _localMoveActive && _localMoveIsResize;
		/* Only fill revealed area during resize, not move drag. */
		const bool fillRevealed = showDashes || awaitingServerResize;
		std::ignore =
		    _win->paintResizeFrame(s, off, !_gfxDamage.empty(), bi, fillRevealed, showDashes);
	}
	else
	{
		/* Render accumulated damage or re-blit full surface on bare resize. */
		const SDL_Rect full = { 0, 0, gw, gh };
		const SDL_Point dst = blitOffset();
		const bool maxed = effectivelyMaximized();
		if (_layered && !_visRects.empty() && !maxed)
		{
			/* Layered shadow cutout: draw only inside visibility rects. */
			const bool logClip = _visDirty;
			/* Consume full-blit request on resize. */
			if (_visDirty || serverResize)
			{
				/* Wipe so newly-excluded regions don't keep stale pixels. */
				std::ignore = _win->fill(static_cast<Uint8>(0), 0, 0, 0);
				_gfxDamage.assign(1, full);
				_visDirty = false;
				_needsFullBlit = false;
			}
			const SDL_Point off = { _visOffsetSet ? (_visOffset.x - _windowRect.x) : 0,
				                    _visOffsetSet ? (_visOffset.y - _windowRect.y) : 0 };
			if (logClip)
				WLog_VRB(TAG,
				         "clip id=0x%08" PRIx32 " off=%d,%d nVis=%zu vis0=%dx%d+%d+%d win=%dx%d "
				         "gfx=%ux%u",
				         static_cast<uint32_t>(_id), off.x, off.y, _visRects.size(),
				         _visRects.at(0).w, _visRects.at(0).h, _visRects.at(0).x, _visRects.at(0).y,
				         ww, wh, _gfxW, _gfxH);
			const std::vector<SDL_Rect>& damageRects = _gfxDamage;
			std::vector<SDL_Rect> draw;
			draw.reserve(damageRects.size() * _visRects.size());
			for (const auto& d : damageRects)
			{
				for (auto v : _visRects)
				{
					v.x += off.x;
					v.y += off.y;
					SDL_Rect part{};
					if (SDL_GetRectIntersection(&d, &v, &part))
						draw.push_back(part);
				}
			}
			if (!draw.empty()) /* empty vector would mean "draw everything" to drawRects */
				std::ignore = _win->drawRects(s, dst, draw);
		}
		else if (_gfxDamage.empty() || serverResize)
		{
			/* Clear target and redraw surface on size change. */
			if (serverResize)
			{
				const bool transparentWin =
				    (SDL_GetWindowFlags(_win->window()) & SDL_WINDOW_TRANSPARENT) != 0;
				/* Wipe surface to avoid black border artifacts on opaque windows. */
				std::ignore = _win->fill(static_cast<Uint8>(0), 0, 0,
				                         static_cast<Uint8>(transparentWin ? 0x00 : 0xFF));
				_needsFullBlit = false;
			}
			std::ignore = _win->drawRects(s, dst, { full });
		}
		else
		{
			std::ignore = _win->drawRects(s, dst, _gfxDamage);
		}

		_win->updateSurface();
		_gfxPresented = true; /* First frame rendered; paint() may map the window. */
		commitPlacement();
	}
	SDL_DestroySurface(s);
	WLog_VRB(TAG, "paintGfx id=0x%08" PRIx32 " mode=%s win=%dx%d dmg=%zu",
	         static_cast<uint32_t>(_id),
	         localResize ? "resize" : (serverResize ? "server-resize" : "gfx"), ww, wh,
	         _gfxDamage.size());
	_gfxDamage.clear();
	/* Preserve size baseline during local resize. */
	if (!localResize)
	{
		_lastWinW = ww;
		_lastWinH = wh;
		_lastGfxW = gw;
		_lastGfxH = gh;
	}
	return true;
}

bool SdlRailWindow::paintLegacy(SDL_Surface* primary, const std::vector<SDL_Rect>& damage)
{
	SDL_Rect rect{};
	SDL_Rect bi{};
	std::vector<SDL_Rect> vis;
	bool full = false;
	{
		std::unique_lock lock(_gfxLock);
		/* Layered decorations have no meaningful content in the shared primary. */
		if (!primary || _layered || (_windowRect.w <= 0) || (_windowRect.h <= 0) ||
		    holdForPlacement())
			return true;

		/* Damage-driven: re-copy only server-updated regions, keep the last frame elsewhere. */
		full = !_painted || _pendingRel.has_value();
		if (!full && damage.empty())
		{
			WLog_VRB(TAG, "paintLegacy skip id=0x%08" PRIx32 " no-damage",
			         static_cast<uint32_t>(_id));
			return true;
		}

		rect = _windowRect;
		bi = _appliedInsets;
		vis = _visRects;
	}

	if (vis.empty())
		vis.push_back({ 0, 0, rect.w, rect.h });

	/* Paint only the visible sub-rects (stacked windows don't bleed through), clamped and 1:1. */
	const SDL_Rect bounds = { 0, 0, primary->w, primary->h };
	bool blitted = false;
	for (const auto& v : vis)
	{
		SDL_Rect src = { rect.x + v.x, rect.y + v.y, v.w, v.h };
		SDL_Rect clipped{};
		if (!SDL_GetRectIntersection(&src, &bounds, &clipped))
			continue;

		if (full)
		{
			SDL_Rect dst = { clipped.x - rect.x + bi.x, clipped.y - rect.y + bi.y, clipped.w,
				             clipped.h };
			if (_win->blit(primary, clipped, dst))
				blitted = true;
			continue;
		}
		for (const auto& d : damage)
		{
			SDL_Rect part{};
			if (!SDL_GetRectIntersection(&clipped, &d, &part))
				continue;
			SDL_Rect dst = { part.x - rect.x + bi.x, part.y - rect.y + bi.y, part.w, part.h };
			if (_win->blit(primary, part, dst))
				blitted = true;
		}
	}
	if (blitted)
	{
		{
			std::unique_lock lock(_gfxLock);
			_painted = true;
		}
		_win->updateSurface();
		{
			std::unique_lock lock(_gfxLock);
			commitPlacement();
		}
		WLog_VRB(TAG, "paintLegacy id=0x%08" PRIx32 " full=%d visRects=%zu",
		         static_cast<uint32_t>(_id), full ? 1 : 0, vis.size());
		/* Defer mapping until GFX frame arrives to avoid desktop flash. */
	}
	return true;
}
