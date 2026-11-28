/**
 * FreeRDP: A Remote Desktop Protocol Implementation
 * SDL Client: the events a dummy window leaves behind
 *
 * Copyright 2026 Cong Zhang <congzhangzh@gmail.com>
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

namespace sdl::probe
{
	/* After a dummy window was made to measure a display: let SDL handle what it caused, and drop
	 * only window and display events. Never the whole queue: a quit (a termination signal while
	 * the client starts) or input queued meanwhile must reach the event loop. */
	static inline void flushEvents()
	{
		SDL_PumpEvents();
		SDL_FlushEvents(SDL_EVENT_WINDOW_FIRST, SDL_EVENT_WINDOW_LAST);
		SDL_FlushEvents(SDL_EVENT_DISPLAY_FIRST, SDL_EVENT_DISPLAY_LAST);
	}
} // namespace sdl::probe
