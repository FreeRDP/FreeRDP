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

#include <freerdp/config.h>

#include <algorithm>
#include <cmath>

#include <freerdp/client.h>

#include "sdl_pen.hpp"
#include "sdl_context.hpp"

bool SdlPen::available(SdlContext* sdl)
{
	WINPR_ASSERT(sdl);
	return sdl->common()->rdpei != nullptr;
}

bool SdlPen::handleEvent(SdlContext* sdl, const SDL_Event& ev, const SDL_FPoint& pos)
{
	WINPR_ASSERT(sdl);
	auto* common = sdl->common();

	/* Every event handled here starts with the same members as the motion event. */
	const SDL_PenID which = ev.pmotion.which;
	const SDL_PenInputFlags input = ev.pmotion.pen_state;
	const auto device = static_cast<INT32>(which);
	const bool eraser = (input & SDL_PEN_INPUT_ERASER_TIP) != 0;
	const bool barrel = (input & SDL_PEN_INPUT_BUTTON_1) != 0;
	State& pen = _pens[which];
	_window = ev.pmotion.windowID;

	if (!freerdp_client_is_pen(common, device))
	{
		UINT32 flags = FREERDP_PEN_REGISTER | FREERDP_PEN_HAS_PRESSURE;
		if (eraser)
			flags |= FREERDP_PEN_IS_INVERTED;
		/* the last argument is the maximum pressure, SDL reports 0.0 to 1.0 */
		if (!freerdp_client_handle_pen(common, flags, device, 1.0))
			return false;
		WLog_Print(sdl->getWLog(), WLOG_INFO, "registered %s %" PRIu32, eraser ? "eraser" : "pen",
		           which);
	}

	UINT32 action = FREERDP_PEN_MOTION;
	bool sendBarrel = barrel;
	switch (ev.type)
	{
		case SDL_EVENT_PEN_DOWN:
			action = FREERDP_PEN_PRESS;
			pen.down = true;
			pen.barrelAtPress = barrel;
			break;
		case SDL_EVENT_PEN_UP:
			action = FREERDP_PEN_RELEASE;
			/* a release only counts if its barrel flag matches the one of the press */
			sendBarrel = pen.barrelAtPress;
			pen.down = false;
			break;
		case SDL_EVENT_PEN_AXIS:
			switch (ev.paxis.axis)
			{
				case SDL_PEN_AXIS_PRESSURE:
					pen.pressure = std::clamp(ev.paxis.value, 0.0f, 1.0f);
					break;
				case SDL_PEN_AXIS_XTILT:
					pen.tiltX = std::clamp(ev.paxis.value, -90.0f, 90.0f);
					break;
				case SDL_PEN_AXIS_YTILT:
					pen.tiltY = std::clamp(ev.paxis.value, -90.0f, 90.0f);
					break;
				default:
					return true;
			}
			/* while hovering the next motion event carries the new values */
			if (!pen.down)
				return true;
			break;
		default:
			break;
	}

	UINT32 flags =
	    action | FREERDP_PEN_HAS_PRESSURE | FREERDP_PEN_HAS_TILTX | FREERDP_PEN_HAS_TILTY;
	if (sendBarrel)
		flags |= FREERDP_PEN_BARREL_PRESSED;
	if (eraser && pen.down)
		flags |= FREERDP_PEN_ERASER_PRESSED;

	return sdl::utils::inputSent(
	    sdl->context(), sdl->getWLog(),
	    freerdp_client_handle_pen(common, flags, device, static_cast<INT32>(pos.x),
	                              static_cast<INT32>(pos.y), static_cast<double>(pen.pressure),
	                              static_cast<int>(std::lround(pen.tiltX)),
	                              static_cast<int>(std::lround(pen.tiltY))),
	    "pen");
}
