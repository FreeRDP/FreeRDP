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
#pragma once

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include <SDL3/SDL.h>

#include <freerdp/types.h>

#include "sdl_wayland.hpp"

class SdlWindow;

/* A decoded RAIL window icon (BGRA32 pixels). */
struct SdlRailIcon
{
	uint32_t w = 0;
	uint32_t h = 0;
	std::vector<uint8_t> bgra;
};

/**
 * A single RemoteApp window, backed by a borderless SDL window.
 *
 * Geometry is server-authoritative: `_windowRect` mirrors the server's WINDOW_ORDER
 * offset/size and the local SDL window is moved/resized to follow it.
 */
class SdlRailWindow
{
  public:
	SdlRailWindow(uint64_t id, const SDL_Rect& rect);
	SdlRailWindow(SdlRailWindow&&) = delete;
	SdlRailWindow(const SdlRailWindow&) = delete;
	SdlRailWindow& operator=(const SdlRailWindow&) = delete;
	SdlRailWindow& operator=(SdlRailWindow&&) = delete;
	~SdlRailWindow();

	[[nodiscard]] uint64_t id() const;
	[[nodiscard]] SDL_WindowID sdlId() const;
	[[nodiscard]] SDL_Window* window() const;
	[[nodiscard]] SDL_Renderer* renderer() const;

	/* --- state setters, safe to call from the RDP thread (no SDL window calls) --- */

	/* Server-driven geometry (from WINDOW_ORDER). */
	void updateWindowRect(const SDL_Rect& rect);
	/* Server-reported window rect. */
	[[nodiscard]] SDL_Rect windowRect() const;

	/* Local move/resize state. */
	void setLocalMoveActive(bool active);
	[[nodiscard]] bool localMoveActive() const;
	/* True if the server resized the window during the current/last local move (drag-restore). */
	[[nodiscard]] bool localMoveSizeChanged() const;
	/* Where the server re-anchored its window mid-move (valid when localMoveSizeChanged()). */
	[[nodiscard]] SDL_Point localMoveServerPos() const;
	void setBornInMoveLoop()
	{
		_bornInMoveLoop = true;
	}
	/* Drag-restore rect of the current move, once. */
	[[nodiscard]] bool takeMidMoveRestore(SDL_Rect& rect);
	/* The client moved the server's window there mid-move: not a move of the drag. */
	void setMovedOnDesktop(SDL_Point pos);
	/* The outer size is the server size plus margins that are not applied yet. */
	[[nodiscard]] bool insetsPending(SDL_Point outer, SDL_Point size) const;
	/* False while a resizable window has no margins yet. */
	[[nodiscard]] bool frameMarginsSettled() const;
	void adoptLocalGeometry(const SDL_Rect& rect, bool keepDirty = false);
	/* No SDL calls: safe from the RDP thread. */
	void adoptServerPosition(const SDL_Rect& rect);
	/* Resize anchor corner during local resize. */
	void setResizeAnchor(bool right, bool bottom);

	/* Deferred destroy: mark here (RDP thread), erased on the main thread in SdlRail::paint. */
	void markDeleted();
	/* Drop the local SDL window only (its SDL parent is going away); the server state is kept
	 * and the next reconcile re-creates the window under a new parent. Main thread. */
	void releaseWindow();
	[[nodiscard]] bool isDeleted() const;

	/* In-flight local state application flag. */
	[[nodiscard]] bool geomApplyPending() const;
	[[nodiscard]] bool reportPending() const;
	[[nodiscard]] bool visible() const;
	void clearGeomApplyPending();

	/* Deferred completion of server modal move/size loop. */
	void armLoopEnd(); /* completion: now awaiting the END order */
	[[nodiscard]] bool loopEndPending() const;
	void deferMaximize(); /* WM snap-to-top mid-drag: SC_MAXIMIZE on close */
	void clearLoopEnd(); /* a fresh drag of this window supersedes the pending close */
	struct LoopEndActions
	{
		bool maximize = false;
	};
	[[nodiscard]] LoopEndActions takeLoopEnd(); /* END order: drain queued actions and reset */

	/* Adopt WM-refused geometry. */
	[[nodiscard]] bool takeWmOverride(SDL_Rect& outer);
	/* True once for each server rect that was moved back onto the desktop. */
	[[nodiscard]] bool noteDesktopClamp(const SDL_Rect& from)
	{
		if (SDL_RectsEqual(&from, &_clampedFrom))
			return false;
		_clampedFrom = from;
		return true;
	}
	void noteFullscreenLeft()
	{
		_fullscreenLeft = true;
	}
	[[nodiscard]] bool takeFullscreenLeft()
	{
		return std::exchange(_fullscreenLeft, false);
	}

	/* Visible sub-rects (window-relative); only these are painted so windows on top don't bleed. */
	void setVisibilityRects(std::vector<SDL_Rect> rects);
	/* Server visible-region origin offset. */
	void setVisibleOffset(SDL_Point offset);

	/* Server min/max tracking size (RAIL MinMaxInfo); applied in reconcile. */
	void setMinMaxSize(SDL_Point minSize, SDL_Point maxSize);

	/* Server outside resize margins. */
	void setResizeMargins(int left, int top, int right, int bottom);
	[[nodiscard]] SDL_Rect resizeMargins() const; /* x=left y=top w=right h=bottom */
	/* Raw server frame margins. */
	void setFrameMargins(const SDL_Rect& m);
	[[nodiscard]] SDL_Rect frameMargins() const;
	/* Frame to add around a ClientWindowMove rect. */
	[[nodiscard]] SDL_Rect moveFrame(const SDL_Rect& sessionMargins) const;
	void noteMoveSent(const SDL_Rect& sent, const SDL_Rect& frame, bool correction);
	[[nodiscard]] bool learnMoveFrame(const SDL_Rect& answer, SDL_Rect& intended);
	[[nodiscard]] bool takeUnconfirmedReport(SDL_Rect& rect);
	/* With changed: 0 unless the display may have changed. */
	[[nodiscard]] SDL_DisplayID display(bool* changed = nullptr) const;
	void noteDisplayChange();
	[[nodiscard]] bool takeDisplayChange(bool now);
	/** Local window size in server pixels; SDL sizes are in points. */
	[[nodiscard]] SDL_Point localSize() const;
	[[nodiscard]] bool hasDensityChange() const;
	enum class ScaleAction
	{
		None,
		Reapply,
		Report,
	};
	/* Call after the syncGeometry guards. */
	[[nodiscard]] ScaleAction applyScaleChange(bool serverScales, SDL_Point& outerSize,
	                                           bool& resizeAroundContent);
	void syncDensityBaseline();
	void noteUserDrag();
	[[nodiscard]] bool deferMaximizeUntilEcho();
	[[nodiscard]] bool takeMaximizeAfterEcho();

	/* Owning window id (WINDOW_ORDER_FIELD_OWNER); popups position relative to it. */
	void setOwner(uint64_t ownerId);
	[[nodiscard]] uint64_t owner() const;
	/* Popup = caption-less transient (menu/dropdown/tooltip); created as an SDL popup. */
	[[nodiscard]] bool isPopup() const;
	[[nodiscard]] bool hasSizingBorder() const;
	/* Full-screen popup treated as a top-level window. */
	[[nodiscard]] bool isFullscreen() const;
	/* True once when a full-display popup shown as a fullscreen toplevel no longer covers the
	 * display (the application left its full screen mode). It is an application window from
	 * then on; the caller releases its SDL window so that it is created again as one. */
	[[nodiscard]] bool takeLeftFullscreen();
	/* App window or fullscreen popup without WS_EX_NOACTIVATE (e.g. on-screen keyboards). */
	[[nodiscard]] bool activatable() const;
	/* Layered decoration (drop shadow); realized only while anchored to a visible popup. */
	[[nodiscard]] bool isLayered() const;
	/* Mark shadow anchored to an active popup. */
	void setShadowAnchored(bool anchored);
	void setFrame(bool frame);
	[[nodiscard]] bool isFrame() const;
	/* Local window insets for resize bands. */
	[[nodiscard]] SDL_Rect insets() const;
	/** A position over the band outside the server's resize margin, moved onto that margin. */
	[[nodiscard]] SDL_FPoint hitPosition(const SDL_FPoint& pos) const;
	/* Server rect inflated by insets() = the local SDL window's on-screen geometry. */
	[[nodiscard]] SDL_Rect outerRect() const;
	/* Server coordinate for window-local (0,0), aligned with blit anchor. */
	[[nodiscard]] SDL_Point serverOrigin() const;
	/* Wayland popup placement, see notePlaced(). */
	void notePlaced();
	[[nodiscard]] bool placedRel(SDL_Point& rel) const;
	void placePopup(const SDL_Rect& vis, const SDL_Rect& parentRect);
	void commitPlacement();
	/* Inverse of outerRect(): strip insets() off a local outer rect to recover the server rect. */
	[[nodiscard]] SDL_Rect serverRect(const SDL_Rect& outer) const;
	void setLocalShift(const SDL_Point& shift);

	void setStyle(uint32_t style, uint32_t exStyle);
	void setTitle(const std::string& title);
	/* Application ID reported by the server (RAIL Get AppID); used as the window's app_id. */
	void setAppId(const std::string& appId);
	void setVisible(bool visible);
	/* Window icon (WindowIcon/WindowCachedIcon orders); applied in reconcile. Once a big icon
	 * has arrived, small ones are ignored. */
	void setIcon(const SdlRailIcon& icon, bool big);

	/* --- main thread only (SDL window ops) --- */

	/* Window-mapped GFX surface (RDP thread): deep-copies the damaged gdi pixels for paint(). */
	[[nodiscard]] bool takeSurfaceChange(uint32_t surfaceId);
	void updateGfxSurface(const void* data, uint32_t stride, uint32_t width, uint32_t height,
	                      const RECTANGLE_16* damage, uint32_t nbDamage, uint32_t format);
	/* Mark the whole window dirty for re-blit (e.g. on expose). */
	void invalidateAll();

	/* Maximize/minimize sync: local state (rail) vs server-reported state (RDP thread). */
	[[nodiscard]] bool railMaximized() const
	{
		return _maxState.rail;
	}
	void setRailMaximized(bool m)
	{
		std::unique_lock lock(_gfxLock);
		_maxState.rail = m;
	}
	void setServerMaximized(bool m);
	[[nodiscard]] bool railMinimized() const
	{
		return _minState.rail;
	}
	void setRailMinimized(bool m)
	{
		std::unique_lock lock(_gfxLock);
		_minState.rail = m;
	}
	void setServerMinimized(bool m);
	void noteLocalRestore();
	[[nodiscard]] bool takeRestoreRetry();
	/* Max or min pins the geometry (server/WM owns it): the client geometry apply is skipped. */
	/* Re-arm geometry apply after server drag-restore. */
	void markGeometryDirty()
	{
		std::unique_lock lock(_gfxLock);
		_geometryDirty = true;
	}

	[[nodiscard]] bool geometryFrozen() const
	{
		return _maxState.rail || _maxState.server || _minState.rail || _minState.server;
	}
	/* A server restore has been applied but its rect has not arrived: geometry is unknown. */
	[[nodiscard]] bool awaitingRestoreRect() const
	{
		std::unique_lock lock(_gfxLock);
		return restoreRectPending();
	}
	/* Insets have not yet been updated for the current maximized state. */
	[[nodiscard]] bool insetsStale() const;
	/** SDL changes its insets with the window state: follow before the size is read. */
	void syncBorderInsets(bool ignoreLocalMove = false);
	/* Local or live-WM maximized (railMaximized may lag the SDL flag during a snap). */
	[[nodiscard]] bool effectivelyMaximized() const;
	/* Server restore fully applied to the local window (state, insets, geometry). Main thread. */
	[[nodiscard]] bool restoreApplied() const;
	/* The server restored the window while the button of this press was held; clears the mark. */
	bool takeRestoredInDrag(Uint64 press);
	/* Transition in flight (local intent vs server state). WM resizes only trusted outside. */
	[[nodiscard]] bool stateTransitionPending() const
	{
		/* _maxState/_minState are written under _gfxLock on the RDP thread. */
		std::unique_lock lock(_gfxLock);
		return _maxState.dirty || _minState.dirty || (_maxState.rail != _maxState.server) ||
		       (_minState.rail != _minState.server);
	}

	/* Create/move/show the local SDL window to match pending state; popups use parent+rect. */
	bool reconcile(SDL_Window* parent, const SDL_Rect& parentRect);
	/* Render: GFX surface if mapped, else the shared desktop region. `damage` = updated rects. */
	bool paint(SDL_Surface* primary, SDL_PixelFormat fallbackFormat,
	           const std::vector<SDL_Rect>& damage, SDL_Window* parent, const SDL_Rect& parentRect);

  private:
	/* One maximize/minimize state pair: local (sent to server), server-reported, pending apply. */
	struct StateSync
	{
		/* Atomic flags accessed lock-free by railMaximized()/geometryFrozen(). */
		std::atomic<bool> rail{ false };
		std::atomic<bool> server{ false };
		bool dirty = false;
	};
	void setServerState(StateSync& s, bool m);
	/* Caller holds _gfxLock and checked _win. True when it left the state (restore branch). */
	bool applyServerState(StateSync& s, const char* what, bool (*enter)(SDL_Window*));
	/* Caller holds _gfxLock. */
	[[nodiscard]] bool restoreRectPending() const;
	void adoptGeometry(const SDL_Rect& rect, bool keepDirty, bool updateSize);
	void recordSizeBaseline(const SDL_Point& outerPixels); /* caller holds _gfxLock */
	void setAppliedInsets(const SDL_Rect& insets);         /* caller holds _gfxLock */
	[[nodiscard]] bool styleResizable() const; /* caller holds _gfxLock */
	/* Popups whose GFX surface may carry per-pixel alpha (paintGfx). */
	[[nodiscard]] bool honorsAlpha() const
	{
		return _isPopup && !_layered;
	}
	/* Window role for logging. */
	[[nodiscard]] const char* role() const
	{
		if (_overlay)
			return _layered ? "overlay-layered" : "overlay";
		return _layered ? "layered" : (_isPopup ? "popup" : "app");
	}
	[[nodiscard]] bool isFullDisplaySize() const; /* caller holds _gfxLock */
	/* Band eligibility margins. */
	[[nodiscard]] SDL_Rect bandMargins(bool restored = false) const;
	[[nodiscard]] SDL_Rect borderBand(const SDL_Rect& margins) const;
	void pushBorderInsets();
	[[nodiscard]] SDL_Rect bandInsets() const;      /* caller holds _gfxLock */
	[[nodiscard]] SDL_Point blitOffset() const;     /* caller holds _gfxLock */
	[[nodiscard]] SDL_Rect targetOuterRect() const; /* caller holds _gfxLock */
	bool create(SDL_Window* parent, const SDL_Rect& parentRect);
	bool paintGfx(SDL_PixelFormat format);
	bool paintLegacy(SDL_Surface* primary, const std::vector<SDL_Rect>& damage);
	void placeRequested();
	[[nodiscard]] bool holdForPlacement();

	uint64_t _id;
	std::unique_ptr<SdlWindow> _win; /* local window+renderer (lazy, main thread) */
	/* Destroyed before _win. */
	std::unique_ptr<SdlWaylandProbe, void (*)(SdlWaylandProbe*)> _probe{
		nullptr, sdl_wayland_probe_destroy
	};
	SDL_Rect _windowRect;            /* server offset/size */
	SDL_Point _localShift = { 0, 0 }; /* Offset applied to local window coordinates */
	uint32_t _style = 0;
	uint32_t _exStyle = 0;
	/* The shadow-rule suppression report in reconcile is once per window. */
	bool _shadowSuppressLogged = false;
	bool _everResizable = false; /* latched: ever had a resizable style */
	uint64_t _ownerId = 0;
	SDL_Rect _resizeMargins = { 0, 0, 0, 0 }; /* x=left y=top w=right h=bottom */
	SDL_Rect _frameMargins = { 0, 0, 0, 0 };  /* raw server margins, for ClientWindowMove */
	SDL_Rect _moveFrame = { 0, 0, 0, 0 };
	bool _moveFrameKnown = false;
	SDL_Rect _sentMove = { 0, 0, 0, 0 }; /* last ClientWindowMove, until answered */
	SDL_Rect _sentFrame = { 0, 0, 0, 0 };
	unsigned _sentAnswers = 0; /* answers still to look at */
	bool _sentCorrection = false;
	/* Insets applied to active SDL window; stripped to recover server coordinates. */
	SDL_Rect _appliedInsets = { 0, 0, 0, 0 };
	bool _wasMaximized = false; /* refresh insets on the maximize rising edge */
	SDL_Point _minSize = { 0, 0 };
	SDL_Point _maxSize = { 0, 0 };
	bool _minMaxDirty = false;
	bool _isPopup = false;
	bool _fullscreen = false;      /* full-display popup as fullscreen toplevel (Wayland) */
	bool _layered = false;         /* caption-less WS_EX_LAYERED decoration (drop shadow) */
	bool _overlay = false;         /* layered tool window: drag image / drag feedback */
	Uint64 _restoredInDrag = 0;    /* see takeRestoredInDrag */
	bool _bornInMoveLoop = false;  /* created while the server moved a window (snap layouts bar) */
	bool _popupClassified = false; /* isPopup/_layered frozen after the first (creation) style */
	bool _shadowAnchored = false;  /* a visible popup adjoins this shadow (see setShadowAnchored) */
	bool _frame = false;           /* companion shadow frame */
	bool _parentApplied = false;   /* transient-for owner applied (owned non-popup dialogs) */
	StateSync _maxState;           /* maximize sync */
	StateSync _minState;           /* minimize sync */
	std::string _title = "RdpRailWindow";
	SdlRailIcon _icon;
	bool _iconDirty = false;
	bool _hasBigIcon = false;
	bool _visible = false;
	bool _geometryDirty = true;
	bool _titleDirty = false;
	std::string _appId;
	bool _appIdDirty = false;
	bool _topmost = false;
	bool _topmostDirty = false;
	bool _styleDirty = false;   /* resizability needs re-applying (style change) */
	bool _painted = false;      /* full copy done; afterwards only damage regions are re-copied */
	bool _gfxPresented = false; /* presented own GFX content once: gate the first map on it */
	bool _mapped = false;       /* shown at least once (one-shot show+raise) */
	bool _localMoveActive = false; /* WM move/resize in progress: ignore server geometry + input */
	bool _midMoveRestore = false;  /* not taken yet */
	bool _onDesktop = false;       /* see setMovedOnDesktop */
	SDL_Point _onDesktopPos = { 0, 0 };
	bool _localMoveIsResize = false;          /* local move is a resize vs a move */
	bool _localMoveSizeChanged = false;       /* server resized mid-move (drag-restore) */
	SDL_Point _localMoveServerPos = { 0, 0 }; /* the re-anchored server origin (see above) */
	/* Deferred server-modal-loop close for THIS window (see armLoopEnd()). */
	struct
	{
		bool pending = false;
		bool maximize = false;
	} _loopEnd;
	bool _geomApplyPending = false; /* a client-issued geometry/state apply is still settling */
	std::vector<SDL_Rect> _reported; /* rects sent to the server and not echoed yet */
	uint64_t _reportCheckAt = 0;     /* when to resend */
	uint64_t _displayCheckAt = 0;    /* when to follow the display */
	bool _maximizeAfterEcho = false; /* SC_MAXIMIZE once _reported is answered */
	bool _wmRefused = false;        /* WM refused resize; adopt its geometry (takeWmOverride) */
	SDL_Rect _wmRefusedOuter = { 0, 0, 0, 0 };
	SDL_Rect _tileKept = { 0, 0, 0, 0 }; /* local size and server size last reported for a tile */
	SDL_Rect _clampedFrom = { 0, 0, 0, 0 };
	/* Left fullscreen: the maximized state may have changed. */
	bool _fullscreenLeft = false;
	bool _resizeAnchorRight = false;  /* anchor stale frame to the right edge (left-side resize) */
	bool _resizeAnchorBottom = false; /* anchor stale frame to the bottom edge (top-side resize) */
	/* Size last asked of SDL, and a size the compositor gave that is not reported yet. */
	SDL_Point _askedPoints = { 0, 0 };
	SDL_Point _unseenPixels = { 0, 0 };
	/* Timeout deadline for anchored frames during resize completion. */
	uint64_t _awaitingFrameUntil = 0;
	/* Deadline for the server's post-restore rect; 0 when none is awaited. */
	uint64_t _awaitRestoreUntil = 0;
	/* A server minimize before this is stale. */
	uint64_t _localRestoreUntil = 0;
	bool _restoreRetried = false;
	bool _restoreRetry = false;
	SDL_Rect _borderInsets = { 0, 0, 0, 0 }; /* Wayland insets given to SDL, in points */
	bool _insetsNeedResize = false; /* Pending Wayland resize to commit updated border insets */
	/* Content origin offset inside current GFX surface. */
	SDL_Point _gfxVisOrigin = { 0, 0 };
	SDL_Rect _extentsApplied = { 0, 0, 0, 0 }; /* X11 extents sent to the WM */

	/* Guard for state shared between RDP and main threads. */
	mutable std::mutex _gfxLock;
	std::vector<SDL_Rect> _visRects;
	SDL_Point _visOffset = { 0, 0 }; /* server-absolute origin of _visRects */
	bool _visOffsetSet = false;      /* until VIS_OFFSET arrives, rects are window-relative */
	bool _visDirty = false;          /* rects/offset changed: wipe + full reclip (layered app) */
	bool _deleted = false;
	std::vector<uint8_t> _gfxBuffer; /* owned deep-copy of the gdi surface (avoids UAF) */
	uint32_t _gfxStride = 0;
	uint32_t _surfaceId = 0;
	uint32_t _gfxW = 0;
	uint32_t _gfxH = 0;
	bool _hasGfx = false;
	/* Popup surface has real per-pixel alpha (blend); all-zero undefined alpha stays opaque. */
	bool _gfxHasAlpha = false;
	/* Regions changed since last paint. Guarded by _gfxLock. */
	std::vector<SDL_Rect> _gfxDamage;
	/* Pixel dimensions at last presentation. */
	int _lastWinW = 0;
	int _lastWinH = 0;
	int _lastGfxW = 0;
	int _lastGfxH = 0;
	bool _needsFullBlit = true;
	SDL_Point _requestedRel = { 0, 0 };
	/* Caller holds _gfxLock. */
	void placeProbe();
	[[nodiscard]] SDL_Point sizeInPoints(const SDL_Point& pixels);
	[[nodiscard]] float pixelDensity() const;
	float _density = 1.0f;   /* pixels per point when the size was last applied */
	SDL_Point _sizePixels{}; /* the size we applied, in server pixels ... */
	SDL_Point _sizePoints{}; /* ... and in points */
	SDL_Point _sizeBandPoints{};
	Uint64 _shownAt = 0;
	bool _userDragged = false; /* moved or sized by the user: its scale is known */
	SDL_Point _placedParent = { 0, 0 }; /* parent position the popup was placed against */
	Uint64 _requestedAt = 0;
	std::optional<SDL_Point> _pendingRel; /* configured, shown with our next commit */
	std::optional<SDL_Point> _placedRel;  /* committed, input is mapped with it */
	bool _placeInFlight = false;
};
