/**
 * FreeRDP: A Remote Desktop Protocol Implementation
 * FreeRDP SDL pen input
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

#include <SDL3/SDL.h>

class SdlContext;

/* Forwards local pen input to the server as RDP pen input ([MS-RDPEI]). */
class SdlPen
{
  public:
	/* True if the input channel is loaded, which needs /multitouch. */
	[[nodiscard]] static bool available(SdlContext* sdl);

	/* Takes pen down, up, motion, button and axis events. pos is the pen position in remote
	 * input coordinates. */
	[[nodiscard]] bool handleEvent(SdlContext* sdl, const SDL_Event& ev, const SDL_FPoint& pos);

	/* The window of the last pen event, 0 if there was none. */
	[[nodiscard]] SDL_WindowID window() const
	{
		return _window;
	}

  private:
	struct State
	{
		float pressure = 0.0f;
		float tiltX = 0.0f;
		float tiltY = 0.0f;
		bool down = false;
		bool barrelAtPress = false;
	};
	std::map<SDL_PenID, State> _pens;
	SDL_WindowID _window = 0;
};
