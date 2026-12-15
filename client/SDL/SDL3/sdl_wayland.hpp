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
#pragma once

#include <SDL3/SDL.h>

/* Native Wayland helpers for RAIL client interactive move/resize. */

/* Bind the seat/pointer early (at window creation) or the first move's press serial is missed. */
void sdl_wayland_move_prepare(SDL_Window* window);

/* Begin an interactive move using the latest button-press serial; call while the button is held. */
bool sdl_wayland_begin_move(SDL_Window* window);

/* Begin a compositor-interactive resize; `xdgEdge` is an XDG_TOPLEVEL_RESIZE_EDGE_* value. */
bool sdl_wayland_begin_resize(SDL_Window* window, uint32_t xdgEdge);

/* Set the xdg_toplevel app_id, so compositors can tell apart the applications of a RemoteApp. */
bool sdl_wayland_set_app_id(SDL_Window* window, const char* appId);

/* Ask the compositor to maximize the window, even if SDL sees it as maximized already. */
bool sdl_wayland_set_maximized(SDL_Window* window);

struct SdlWaylandProbe;

[[nodiscard]] SdlWaylandProbe* sdl_wayland_probe_create(SDL_Window* window);
void sdl_wayland_probe_destroy(SdlWaylandProbe* probe);

/* In points. */
void sdl_wayland_probe_place(SdlWaylandProbe* probe, int x, int y);

/* 0 if not known. With changed: whether the outputs changed since the last such call; if
 * they did not, 0 without a lookup. */
[[nodiscard]] SDL_DisplayID sdl_wayland_probe_display(SdlWaylandProbe* probe,
                                                      bool* changed = nullptr);

/* Check whether Wayland border insets are supported (SDL >= 3.5.0). */
[[nodiscard]] bool sdl_wayland_has_border_insets();

/* Set Wayland border insets outside xdg window geometry for resize margins (SDL >= 3.5.0). */
[[nodiscard]] bool sdl_wayland_set_border_insets(SDL_Window* window, int left, int right, int top,
                                                 int bottom);
