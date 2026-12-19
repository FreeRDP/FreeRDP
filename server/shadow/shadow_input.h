/**
 * FreeRDP: A Remote Desktop Protocol Implementation
 *
 * Copyright 2014 Marc-Andre Moreau <marcandre.moreau@gmail.com>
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

#ifndef FREERDP_SERVER_SHADOW_INPUT_H
#define FREERDP_SERVER_SHADOW_INPUT_H

#include <freerdp/input.h>
#include <freerdp/server/shadow.h>

#ifdef __cplusplus
extern "C"
{
#endif

	/** @brief Returns the toggle keys whose local state differs from the state a
	 *  client synchronizes to, as a bitmask of enum KBD_SYNC_FLAGS. Reserved
	 *  bits are ignored. */
	WINPR_ATTR_NODISCARD
	static inline UINT32 shadow_input_toggle_key_diff(UINT32 clientState, UINT32 localState)
	{
		const UINT32 mask =
		    KBD_SYNC_SCROLL_LOCK | KBD_SYNC_NUM_LOCK | KBD_SYNC_CAPS_LOCK | KBD_SYNC_KANA_LOCK;
		return (clientState ^ localState) & mask;
	}

	void shadow_input_register_callbacks(rdpInput* input);

	/** @brief Releases the keys the client holds down and no other client does, so that none
	 *  stays down on the shared desktop when the client is gone */
	WINPR_ATTR_NODISCARD
	FREERDP_LOCAL BOOL shadow_input_release_keys(rdpShadowClient* client);

	/** @brief Releases the mouse buttons the client holds down and no other client does, as
	 *  shadow_input_release_keys does keys */
	WINPR_ATTR_NODISCARD
	FREERDP_LOCAL BOOL shadow_input_release_buttons(rdpShadowClient* client);

#ifdef __cplusplus
}
#endif

#endif /* FREERDP_SERVER_SHADOW_INPUT_H */
