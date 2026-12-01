/**
 * FreeRDP: A Remote Desktop Protocol Implementation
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

#ifndef FREERDP_SERVER_SHADOW_MAC_CLIPBOARD_H
#define FREERDP_SERVER_SHADOW_MAC_CLIPBOARD_H

#include <winpr/wtypes.h>

#include <freerdp/server/shadow.h>

/* The general pasteboard as the session's side of shadow_cliprdr.c: a C
 * interface, so that the rest of the subsystem stays plain C. Every pasteboard
 * access runs on a queue of its own, so the hooks below may be called from any
 * thread and return at once. */
typedef struct mac_clipboard macClipboard;

#ifdef __cplusplus
extern "C"
{
#endif

	void mac_clipboard_free(macClipboard* clipboard);

	/* Starts watching the pasteboard: what it holds now and every later copy on
	 * the Mac are announced with shadow_clipboard_session_changed(). */
	WINPR_ATTR_MALLOC(mac_clipboard_free, 1)
	macClipboard* mac_clipboard_new(rdpShadowServer* server);

	/* The ClipboardOffer, ClipboardRead and ClipboardProvide hooks */
	WINPR_ATTR_NODISCARD
	BOOL mac_clipboard_offer(macClipboard* clipboard, const char* const* mimeTypes, size_t count);

	WINPR_ATTR_NODISCARD
	BOOL mac_clipboard_read(macClipboard* clipboard, const char* mimeType);

	WINPR_ATTR_NODISCARD
	BOOL mac_clipboard_provide(macClipboard* clipboard, UINT32 request, const BYTE* data,
	                           size_t size);

#ifdef __cplusplus
}
#endif

#endif /* FREERDP_SERVER_SHADOW_MAC_CLIPBOARD_H */
