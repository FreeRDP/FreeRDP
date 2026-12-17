/**
 * FreeRDP: A Remote Desktop Protocol Implementation
 * SDL3 Client - native Wayland interactive window move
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
#include "sdl_wayland.hpp"
#include "sdl_utils.hpp"

#include <algorithm>
#include <cstring>
#include <utility>
#include <vector>

#include <winpr/platform.h>
#include <freerdp/log.h>

#if defined(WITH_SDL_WAYLAND_NATIVE)

#include <sys/mman.h>
#include <unistd.h>

#include <wayland-client.h>
#include "xdg-shell-client-protocol.h"

/* Dedicated seat/pointer on private queue to track configure serials independently of SDL. */
struct WlMoveCtx
{
	wl_display* display = nullptr;
	wl_event_queue* queue = nullptr;
	wl_registry* registry = nullptr;
	wl_seat* seat = nullptr;
	wl_pointer* pointer = nullptr;
	wl_compositor* compositor = nullptr;
	wl_subcompositor* subcompositor = nullptr;
	wl_shm* shm = nullptr;
	wl_buffer* probeBuffer = nullptr;
	uint32_t buttonSerial = 0;
	bool initTried = false;
};
static WlMoveCtx g_wl;

static void pointer_enter(WINPR_ATTR_UNUSED void* data, WINPR_ATTR_UNUSED wl_pointer* pointer,
                          WINPR_ATTR_UNUSED uint32_t serial, WINPR_ATTR_UNUSED wl_surface* surface,
                          WINPR_ATTR_UNUSED wl_fixed_t sx, WINPR_ATTR_UNUSED wl_fixed_t sy)
{
}
static void pointer_leave(WINPR_ATTR_UNUSED void* data, WINPR_ATTR_UNUSED wl_pointer* pointer,
                          WINPR_ATTR_UNUSED uint32_t serial, WINPR_ATTR_UNUSED wl_surface* surface)
{
}
static void pointer_motion(WINPR_ATTR_UNUSED void* data, WINPR_ATTR_UNUSED wl_pointer* pointer,
                           WINPR_ATTR_UNUSED uint32_t time, WINPR_ATTR_UNUSED wl_fixed_t sx,
                           WINPR_ATTR_UNUSED wl_fixed_t sy)
{
}
static void pointer_button(WINPR_ATTR_UNUSED void* data, WINPR_ATTR_UNUSED wl_pointer* pointer,
                           uint32_t serial, WINPR_ATTR_UNUSED uint32_t time,
                           WINPR_ATTR_UNUSED uint32_t button, uint32_t state)
{
	if (state == WL_POINTER_BUTTON_STATE_PRESSED)
		g_wl.buttonSerial = serial;
}
static void pointer_axis(WINPR_ATTR_UNUSED void* data, WINPR_ATTR_UNUSED wl_pointer* pointer,
                         WINPR_ATTR_UNUSED uint32_t time, WINPR_ATTR_UNUSED uint32_t axis,
                         WINPR_ATTR_UNUSED wl_fixed_t value)
{
}
static void pointer_frame(WINPR_ATTR_UNUSED void* data, WINPR_ATTR_UNUSED wl_pointer* pointer)
{
}
static void pointer_axis_source(WINPR_ATTR_UNUSED void* data, WINPR_ATTR_UNUSED wl_pointer* pointer,
                                WINPR_ATTR_UNUSED uint32_t axisSource)
{
}
static void pointer_axis_stop(WINPR_ATTR_UNUSED void* data, WINPR_ATTR_UNUSED wl_pointer* pointer,
                              WINPR_ATTR_UNUSED uint32_t time, WINPR_ATTR_UNUSED uint32_t axis)
{
}
static void pointer_axis_discrete(WINPR_ATTR_UNUSED void* data,
                                  WINPR_ATTR_UNUSED wl_pointer* pointer,
                                  WINPR_ATTR_UNUSED uint32_t axis,
                                  WINPR_ATTR_UNUSED int32_t discrete)
{
}

/* Zero-initialized pointer listener for seat versions <= 5. */
static const wl_pointer_listener& pointerListener()
{
	static const wl_pointer_listener listener = []
	{
		wl_pointer_listener l = {};
		l.enter = pointer_enter;
		l.leave = pointer_leave;
		l.motion = pointer_motion;
		l.button = pointer_button;
		l.axis = pointer_axis;
		l.frame = pointer_frame;
		l.axis_source = pointer_axis_source;
		l.axis_stop = pointer_axis_stop;
		l.axis_discrete = pointer_axis_discrete;
		return l;
	}();
	return listener;
}

static void seat_capabilities(WINPR_ATTR_UNUSED void* data, wl_seat* seat, uint32_t caps)
{
	if (((caps & WL_SEAT_CAPABILITY_POINTER) != 0) && !g_wl.pointer)
	{
		g_wl.pointer = wl_seat_get_pointer(seat);
		if (g_wl.pointer)
			wl_pointer_add_listener(g_wl.pointer, &pointerListener(), nullptr);
	}
}
static void seat_name(WINPR_ATTR_UNUSED void* data, WINPR_ATTR_UNUSED wl_seat* seat,
                      WINPR_ATTR_UNUSED const char* name)
{
}
static const wl_seat_listener s_seat_listener = { seat_capabilities, seat_name };

static void registry_global(WINPR_ATTR_UNUSED void* data, wl_registry* reg, uint32_t name,
                            const char* iface, uint32_t version)
{
	if (!g_wl.seat && (strcmp(iface, wl_seat_interface.name) == 0))
	{
		const uint32_t v = (version < 5) ? version : 5;
		g_wl.seat = static_cast<wl_seat*>(wl_registry_bind(reg, name, &wl_seat_interface, v));
		if (g_wl.seat)
			wl_seat_add_listener(g_wl.seat, &s_seat_listener, nullptr);
	}
	/* Versions 6 and later send surface events the probe has no handler for. */
	else if (!g_wl.compositor && (strcmp(iface, wl_compositor_interface.name) == 0))
	{
		const uint32_t v = (version < 4) ? version : 4;
		g_wl.compositor =
		    static_cast<wl_compositor*>(wl_registry_bind(reg, name, &wl_compositor_interface, v));
	}
	else if (!g_wl.subcompositor && (strcmp(iface, wl_subcompositor_interface.name) == 0))
		g_wl.subcompositor = static_cast<wl_subcompositor*>(
		    wl_registry_bind(reg, name, &wl_subcompositor_interface, 1));
	else if (!g_wl.shm && (strcmp(iface, wl_shm_interface.name) == 0))
		g_wl.shm = static_cast<wl_shm*>(wl_registry_bind(reg, name, &wl_shm_interface, 1));
}
static void registry_global_remove(WINPR_ATTR_UNUSED void* data, WINPR_ATTR_UNUSED wl_registry* reg,
                                   WINPR_ATTR_UNUSED uint32_t name)
{
}
static const wl_registry_listener s_registry_listener = { registry_global, registry_global_remove };

static bool ensure_init(SDL_Window* window)
{
	if (g_wl.pointer)
		return true;
	if (g_wl.initTried)
		return false;
	g_wl.initTried = true;

	auto props = SDL_GetWindowProperties(window);
	g_wl.display = static_cast<wl_display*>(
	    SDL_GetPointerProperty(props, SDL_PROP_WINDOW_WAYLAND_DISPLAY_POINTER, nullptr));
	if (!g_wl.display)
		return false;

	g_wl.queue = wl_display_create_queue(g_wl.display);
	if (!g_wl.queue)
		return false;

	auto wrapped = static_cast<wl_display*>(wl_proxy_create_wrapper(g_wl.display));
	if (!wrapped)
		return false;
	wl_proxy_set_queue(reinterpret_cast<wl_proxy*>(wrapped), g_wl.queue);
	g_wl.registry = wl_display_get_registry(wrapped);
	wl_proxy_wrapper_destroy(wrapped);
	if (!g_wl.registry)
		return false;

	wl_registry_add_listener(g_wl.registry, &s_registry_listener, nullptr);
	/* First roundtrip delivers globals (seat), second the seat capabilities (pointer). */
	wl_display_roundtrip_queue(g_wl.display, g_wl.queue);
	wl_display_roundtrip_queue(g_wl.display, g_wl.queue);
	return g_wl.pointer != nullptr;
}

void sdl_wayland_move_prepare(SDL_Window* window)
{
	if (window && sdl::utils::isWaylandDriver())
		(void)ensure_init(window);
}

static bool sdl_wayland_begin_interactive(SDL_Window* window, bool move, uint32_t xdgEdge)
{
	if (!window || !sdl::utils::isWaylandDriver())
		return false;
	if (!ensure_init(window))
		return false;

	/* Drain queue so buttonSerial reflects the triggering press. */
	wl_display_roundtrip_queue(g_wl.display, g_wl.queue);

	auto props = SDL_GetWindowProperties(window);
	auto toplevel = static_cast<xdg_toplevel*>(
	    SDL_GetPointerProperty(props, SDL_PROP_WINDOW_WAYLAND_XDG_TOPLEVEL_POINTER, nullptr));
	if (!toplevel || !g_wl.seat || (g_wl.buttonSerial == 0))
		return false;

	if (move)
		xdg_toplevel_move(toplevel, g_wl.seat, g_wl.buttonSerial);
	else
		xdg_toplevel_resize(toplevel, g_wl.seat, g_wl.buttonSerial, xdgEdge);
	wl_display_flush(g_wl.display);
	return true;
}

bool sdl_wayland_begin_move(SDL_Window* window)
{
	return sdl_wayland_begin_interactive(window, true, 0);
}

bool sdl_wayland_begin_resize(SDL_Window* window, uint32_t xdgEdge)
{
	return sdl_wayland_begin_interactive(window, false, xdgEdge);
}

bool sdl_wayland_set_app_id(SDL_Window* window, const char* appId)
{
	if (!window || !appId || !sdl::utils::isWaylandDriver())
		return false;

	auto toplevel = static_cast<xdg_toplevel*>(SDL_GetPointerProperty(
	    SDL_GetWindowProperties(window), SDL_PROP_WINDOW_WAYLAND_XDG_TOPLEVEL_POINTER, nullptr));
	if (!toplevel)
		return false;

	xdg_toplevel_set_app_id(toplevel, appId);
	return true;
}

bool sdl_wayland_set_maximized(SDL_Window* window)
{
	if (!window || !sdl::utils::isWaylandDriver())
		return false;

	auto toplevel = static_cast<xdg_toplevel*>(SDL_GetPointerProperty(
	    SDL_GetWindowProperties(window), SDL_PROP_WINDOW_WAYLAND_XDG_TOPLEVEL_POINTER, nullptr));
	if (!toplevel)
		return false;

	xdg_toplevel_set_maximized(toplevel);
	return true;
}

bool sdl_wayland_has_border_insets()
{
#if SDL_VERSION_ATLEAST(3, 5, 0)
	/* libdecor ignores the insets. */
	return (SDL_GetVersion() >= SDL_VERSIONNUM(3, 5, 0)) &&
	       !SDL_GetHintBoolean(SDL_HINT_VIDEO_WAYLAND_ALLOW_LIBDECOR, true);
#else
	return false;
#endif
}

bool sdl_wayland_set_border_insets(WINPR_ATTR_UNUSED SDL_Window* window, WINPR_ATTR_UNUSED int left,
                                   WINPR_ATTR_UNUSED int right, WINPR_ATTR_UNUSED int top,
                                   WINPR_ATTR_UNUSED int bottom)
{
#if SDL_VERSION_ATLEAST(3, 5, 0)
	WINPR_ASSERT(window);
	/* Insets are excluded from the xdg toplevel window geometry. */
	const auto props = SDL_GetWindowProperties(window);
	return SDL_SetNumberProperty(props, SDL_PROP_WINDOW_WAYLAND_BORDER_INSET_LEFT_NUMBER, left) &&
	       SDL_SetNumberProperty(props, SDL_PROP_WINDOW_WAYLAND_BORDER_INSET_RIGHT_NUMBER, right) &&
	       SDL_SetNumberProperty(props, SDL_PROP_WINDOW_WAYLAND_BORDER_INSET_TOP_NUMBER, top) &&
	       SDL_SetNumberProperty(props, SDL_PROP_WINDOW_WAYLAND_BORDER_INSET_BOTTOM_NUMBER, bottom);
#else
	return false;
#endif
}

#else /* !WITH_SDL_WAYLAND_NATIVE */

void sdl_wayland_move_prepare(WINPR_ATTR_UNUSED SDL_Window* window)
{
}

bool sdl_wayland_begin_move(WINPR_ATTR_UNUSED SDL_Window* window)
{
	return false;
}

bool sdl_wayland_begin_resize(WINPR_ATTR_UNUSED SDL_Window* window,
                              WINPR_ATTR_UNUSED uint32_t xdgEdge)
{
	return false;
}

bool sdl_wayland_set_app_id(WINPR_ATTR_UNUSED SDL_Window* window,
                            WINPR_ATTR_UNUSED const char* appId)
{
	return false;
}

bool sdl_wayland_has_border_insets()
{
	return false;
}

bool sdl_wayland_set_border_insets(WINPR_ATTR_UNUSED SDL_Window* window, WINPR_ATTR_UNUSED int left,
                                   WINPR_ATTR_UNUSED int right, WINPR_ATTR_UNUSED int top,
                                   WINPR_ATTR_UNUSED int bottom)
{
	return false;
}

bool sdl_wayland_set_maximized(WINPR_ATTR_UNUSED SDL_Window* window)
{
	return false;
}

#endif

/* SDL tells the wl_output of a display since 3.4. */
#if defined(WITH_SDL_WAYLAND_NATIVE) && SDL_VERSION_ATLEAST(3, 4, 0)

#define TAG CLIENT_TAG("sdl.wayland")

struct SdlWaylandProbe
{
	wl_surface* surface = nullptr;
	wl_subsurface* subsurface = nullptr;
	std::vector<wl_output*> outputs;
	SDL_DisplayID display = 0;
	int x = -1;
	int y = -1;
	bool changed = false;
};

static void probe_changed(SdlWaylandProbe* probe)
{
	probe->changed = true;
	if (!sdl_push_user_event(SDL_EVENT_USER_UPDATE))
		WLog_WARN(TAG, "sdl_push_user_event failed");
}

static void probe_enter(void* data, WINPR_ATTR_UNUSED wl_surface* surface, wl_output* output)
{
	auto* probe = static_cast<SdlWaylandProbe*>(data);
	auto& outputs = probe->outputs;
	if (!output || (std::find(outputs.begin(), outputs.end(), output) != outputs.end()))
		return;
	outputs.push_back(output);
	probe_changed(probe);
}

static void probe_leave(void* data, WINPR_ATTR_UNUSED wl_surface* surface, wl_output* output)
{
	auto* probe = static_cast<SdlWaylandProbe*>(data);
	auto& outputs = probe->outputs;
	const auto it = std::find(outputs.begin(), outputs.end(), output);
	if (it == outputs.end())
		return;
	outputs.erase(it);
	probe_changed(probe);
}

static const wl_surface_listener& probeListener()
{
	static const wl_surface_listener listener = []
	{
		wl_surface_listener l = {};
		l.enter = probe_enter;
		l.leave = probe_leave;
		return l;
	}();
	return listener;
}

/* wl_shm, not a single pixel buffer: wlroots never presents that one. */
static wl_buffer* probe_buffer()
{
	if (g_wl.probeBuffer || !g_wl.shm)
		return g_wl.probeBuffer;

	const int32_t size = 4;
	const int fd = memfd_create("freerdp-rail-probe", MFD_CLOEXEC);
	if (fd < 0)
		return nullptr;
	if (ftruncate(fd, size) == 0)
	{
		if (auto* pool = wl_shm_create_pool(g_wl.shm, fd, size))
		{
			g_wl.probeBuffer =
			    wl_shm_pool_create_buffer(pool, 0, 1, 1, size, WL_SHM_FORMAT_ARGB8888);
			wl_shm_pool_destroy(pool);
		}
	}
	close(fd);
	return g_wl.probeBuffer;
}

SdlWaylandProbe* sdl_wayland_probe_create(SDL_Window* window)
{
	if (!window || !sdl::utils::isWaylandDriver())
		return nullptr;
	if (!ensure_init(window) && !g_wl.display)
		return nullptr;
	if (!g_wl.compositor || !g_wl.subcompositor)
		return nullptr;

	auto* parent = static_cast<wl_surface*>(SDL_GetPointerProperty(
	    SDL_GetWindowProperties(window), SDL_PROP_WINDOW_WAYLAND_SURFACE_POINTER, nullptr));
	auto* buffer = probe_buffer();
	if (!parent || !buffer)
		return nullptr;

	auto* probe = new SdlWaylandProbe();
	probe->surface = wl_compositor_create_surface(g_wl.compositor);
	if (probe->surface)
		probe->subsurface =
		    wl_subcompositor_get_subsurface(g_wl.subcompositor, probe->surface, parent);
	if (!probe->subsurface)
	{
		sdl_wayland_probe_destroy(probe);
		return nullptr;
	}
	/* SDL's queue is dispatched while the client is idle too. */
	wl_proxy_set_queue(reinterpret_cast<wl_proxy*>(probe->surface), nullptr);
	wl_surface_add_listener(probe->surface, &probeListener(), probe);
	wl_subsurface_set_desync(probe->subsurface);

	if (auto* region = wl_compositor_create_region(g_wl.compositor))
	{
		wl_surface_set_input_region(probe->surface, region);
		wl_region_destroy(region);
	}
	wl_surface_attach(probe->surface, buffer, 0, 0);
	wl_surface_commit(probe->surface);
	wl_display_flush(g_wl.display);
	return probe;
}

void sdl_wayland_probe_destroy(SdlWaylandProbe* probe)
{
	if (!probe)
		return;
	if (probe->subsurface)
		wl_subsurface_destroy(probe->subsurface);
	if (probe->surface)
		wl_surface_destroy(probe->surface);
	if (g_wl.display)
		wl_display_flush(g_wl.display);
	delete probe;
}

void sdl_wayland_probe_place(SdlWaylandProbe* probe, int x, int y)
{
	if (!probe || !probe->subsurface || ((x == probe->x) && (y == probe->y)))
		return;
	probe->x = x;
	probe->y = y;
	wl_subsurface_set_position(probe->subsurface, x, y);
	wl_display_flush(g_wl.display);
}

SDL_DisplayID sdl_wayland_probe_display(SdlWaylandProbe* probe, bool* changed)
{
	if (changed)
	{
		*changed = probe && std::exchange(probe->changed, false);
		if (!*changed)
			return 0;
	}
	if (!probe)
		return 0;
	int count = 0;
	SDL_DisplayID* displays = SDL_GetDisplays(&count);
	if (!displays)
		return 0;

	SDL_DisplayID found = 0;
	bool known = false;
	const wl_output* output = probe->outputs.empty() ? nullptr : probe->outputs.back();
	for (int i = 0; i < count; i++)
	{
		const auto props = SDL_GetDisplayProperties(displays[i]);
		if (output && (SDL_GetPointerProperty(props, SDL_PROP_DISPLAY_WAYLAND_WL_OUTPUT_POINTER,
		                                      nullptr) == output))
			found = displays[i];
		if (displays[i] == probe->display)
			known = true;
	}
	SDL_free(displays);

	/* An occluded probe can be on no output: keep the last display. */
	if (found != 0)
		probe->display = found;
	else if (!known)
		probe->display = 0;
	return probe->display;
}

#else

struct SdlWaylandProbe
{
};

SdlWaylandProbe* sdl_wayland_probe_create(WINPR_ATTR_UNUSED SDL_Window* window)
{
	return nullptr;
}

void sdl_wayland_probe_destroy(WINPR_ATTR_UNUSED SdlWaylandProbe* probe)
{
}

void sdl_wayland_probe_place(WINPR_ATTR_UNUSED SdlWaylandProbe* probe, WINPR_ATTR_UNUSED int x,
                             WINPR_ATTR_UNUSED int y)
{
}

SDL_DisplayID sdl_wayland_probe_display(WINPR_ATTR_UNUSED SdlWaylandProbe* probe, bool* changed)
{
	if (changed)
		*changed = false;
	return 0;
}

#endif
