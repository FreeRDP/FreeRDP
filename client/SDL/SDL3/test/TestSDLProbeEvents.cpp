/**
 * FreeRDP: A Remote Desktop Protocol Implementation
 * SDL Client: a display probe keeps the events that are not its own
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
#include <cstdio>
#include <vector>

#include "../sdl_probe_events.hpp"

static bool push(Uint32 type)
{
	SDL_Event ev = {};
	ev.type = type;
	return SDL_PushEvent(&ev);
}

/* On macOS the client measures a display with a dummy window and then cleared the whole event
 * queue: a quit pushed by a termination signal during start-up was lost, and the client
 * connected anyway. The probe now drops only window and display events. */
int main()
{
	if (!SDL_Init(SDL_INIT_EVENTS))
	{
		(void)fprintf(stderr, "SDL_Init: %s\n", SDL_GetError());
		return 1;
	}

	const Uint32 user = SDL_RegisterEvents(1);
	const std::vector<Uint32> pushed = {
		SDL_EVENT_QUIT,          SDL_EVENT_WINDOW_SHOWN,           SDL_EVENT_KEY_DOWN,
		SDL_EVENT_DISPLAY_ADDED, SDL_EVENT_WINDOW_CLOSE_REQUESTED, user
	};
	for (const auto type : pushed)
	{
		if (!push(type))
		{
			(void)fprintf(stderr, "SDL_PushEvent(0x%x): %s\n", type, SDL_GetError());
			SDL_Quit();
			return 1;
		}
	}

	sdl::probe::flushEvents();

	std::vector<Uint32> left;
	SDL_Event ev = {};
	while (SDL_PeepEvents(&ev, 1, SDL_GETEVENT, SDL_EVENT_FIRST, SDL_EVENT_LAST) == 1)
		left.push_back(ev.type);
	SDL_Quit();

	const std::vector<Uint32> want = { SDL_EVENT_QUIT, SDL_EVENT_KEY_DOWN, user };
	if (left != want)
	{
		(void)fprintf(stderr, "left in the queue:");
		for (const auto type : left)
			(void)fprintf(stderr, " 0x%x", type);
		(void)fprintf(stderr, "; want the quit (0x%x), the key (0x%x), the user event (0x%x)\n",
		              SDL_EVENT_QUIT, SDL_EVENT_KEY_DOWN, user);
		return 1;
	}
	return 0;
}
