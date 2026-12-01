/**
 * FreeRDP: A Remote Desktop Protocol Implementation
 *
 * The session's side of the shadow clipboard on macOS: the general pasteboard.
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

/* Text both ways, and HTML from the Mac to the clients. shadow_cliprdr.c does
 * the clipboard formats; this file speaks UTF-8 in mime types.
 *
 *   Mac copies       the pasteboard's change count moves -> session_changed
 *   client pastes    ClipboardRead -> the pasteboard's string -> session_data
 *   client copies    ClipboardOffer -> session_request for its text
 *                    ClipboardProvide -> the text onto the pasteboard
 *
 * NSPasteboard sends no notification of a change, so the change count is
 * looked at a few times a second. A client's text is fetched as soon as it
 * copies, not when an application on the Mac pastes: data promised for later
 * is asked for through the run loop of an application, and this command line
 * tool runs none. */

#import <AppKit/AppKit.h>

#include <winpr/assert.h>
#include <winpr/crt.h>

#include <freerdp/log.h>

#include "mac_clipboard.h"

#define TAG SERVER_TAG("shadow.mac")

/* how often to look at the pasteboard's change count */
#define MAC_CLIPBOARD_POLL_MS 250
#define MAC_CLIPBOARD_POLL_LEEWAY_MS 50

#define MAC_CLIPBOARD_MIME_TEXT "text/plain;charset=utf-8"
#define MAC_CLIPBOARD_MIME_HTML "text/html"

struct mac_clipboard
{
	rdpShadowServer *server;
	dispatch_queue_t queue;
	dispatch_source_t timer;

	/* on the queue only: */
	NSInteger seen;    /* the change count last looked at */
	NSInteger written; /* the change count of the last text a client gave */
	UINT32 lastRequest;
	UINT32 request; /* the client text waited for, 0 for none */
};

/* queue: a copy on the Mac, announced to the clients */
static void mac_clipboard_poll(macClipboard *clipboard)
{
	WINPR_ASSERT(clipboard);

	@autoreleasepool
	{
		NSPasteboard *pasteboard = [NSPasteboard generalPasteboard];
		const NSInteger count = pasteboard.changeCount;
		if (count == clipboard->seen)
			return;
		clipboard->seen = count;

		/* what a client copied, coming back */
		if (count == clipboard->written)
			return;

		/* the types only: reading them does not count as reading the data */
		NSArray<NSPasteboardType> *types = pasteboard.types;
		const char *mimes[2] = WINPR_C_ARRAY_INIT;
		size_t offered = 0;
		if ([types containsObject:NSPasteboardTypeString])
			mimes[offered++] = MAC_CLIPBOARD_MIME_TEXT;
		if ([types containsObject:NSPasteboardTypeHTML])
			mimes[offered++] = MAC_CLIPBOARD_MIME_HTML;

		WLog_DBG(TAG, "clipboard: the Mac offers %" PRIuz " mime types", offered);
		if (!shadow_clipboard_session_changed(clipboard->server, mimes, offered))
			WLog_DBG(TAG, "clipboard: cannot announce the Mac's clipboard");
	}
}

/* queue: a client pastes */
static void mac_clipboard_read_now(macClipboard *clipboard, const char *mimeType)
{
	WINPR_ASSERT(clipboard);
	WINPR_ASSERT(mimeType);

	@autoreleasepool
	{
		NSPasteboardType type = (strcmp(mimeType, MAC_CLIPBOARD_MIME_HTML) == 0)
		                            ? NSPasteboardTypeHTML
		                            : NSPasteboardTypeString;
		NSString *text = [[NSPasteboard generalPasteboard] stringForType:type];
		NSData *utf8 = [text dataUsingEncoding:NSUTF8StringEncoding];

		const BYTE *data = NULL;
		size_t size = 0;
		if (utf8 && (utf8.length > 0) && (utf8.length <= SHADOW_CLIPBOARD_MAX_SIZE))
		{
			data = utf8.bytes;
			size = utf8.length;
		}
		else
			WLog_DBG(TAG, "clipboard: no %s on the Mac's pasteboard", mimeType);

		if (!shadow_clipboard_session_data(clipboard->server, data, size))
			WLog_DBG(TAG, "clipboard: no read was waiting");
	}
}

/* queue: a client copied */
static void mac_clipboard_offer_now(macClipboard *clipboard, BOOL text, BOOL other)
{
	WINPR_ASSERT(clipboard);

	clipboard->request = 0;
	if (text)
	{
		clipboard->lastRequest++;
		if (clipboard->lastRequest == 0)
			clipboard->lastRequest++;
		clipboard->request = clipboard->lastRequest;

		/* the answer comes through mac_clipboard_provide, maybe before this returns */
		if (!shadow_clipboard_session_request(clipboard->server, clipboard->request,
		                                      MAC_CLIPBOARD_MIME_TEXT))
		{
			WLog_WARN(TAG, "clipboard: cannot ask the client for its text");
			clipboard->request = 0;
		}
	}
	else if (other)
	{
		/* something the Mac cannot take: what it held is no longer what was copied last */
		@autoreleasepool
		{
			NSPasteboard *pasteboard = [NSPasteboard generalPasteboard];
			clipboard->written = [pasteboard clearContents];
			clipboard->seen = clipboard->written;
		}
	}
}

/* queue: a client's text */
static void mac_clipboard_provide_now(macClipboard *clipboard, UINT32 request, NSData *data)
{
	WINPR_ASSERT(clipboard);

	/* an answer to an older copy, or one given up */
	if ((request == 0) || (request != clipboard->request))
		return;
	clipboard->request = 0;

	if (!data)
	{
		WLog_DBG(TAG, "clipboard: the client gave no text");
		return;
	}

	@autoreleasepool
	{
		NSString *text = [[NSString alloc] initWithData:data encoding:NSUTF8StringEncoding];
		if (!text)
		{
			WLog_WARN(TAG, "clipboard: the client's text is not UTF-8");
			return;
		}

		NSPasteboard *pasteboard = [NSPasteboard generalPasteboard];
		[pasteboard clearContents];
		if (![pasteboard setString:text forType:NSPasteboardTypeString])
			WLog_WARN(TAG, "clipboard: the pasteboard did not take the client's text");

		clipboard->written = pasteboard.changeCount;
		clipboard->seen = clipboard->written;
	}
}

static void mac_clipboard_log_access(void)
{
	if (@available(macOS 15.4, *))
	{
		switch ([NSPasteboard generalPasteboard].accessBehavior)
		{
			case NSPasteboardAccessBehaviorAlwaysAllow:
				break;
			case NSPasteboardAccessBehaviorAlwaysDeny:
				WLog_WARN(TAG, "clipboard: macOS denies this program the pasteboard: the clients "
				               "cannot paste what the Mac copied. Allow it in System Settings > "
				               "Privacy & Security");
				break;
			default:
				WLog_INFO(TAG, "clipboard: the first paste of the Mac's clipboard on a client "
				               "may make macOS ask whether this program may read the pasteboard");
				break;
		}
	}
}

macClipboard *mac_clipboard_new(rdpShadowServer *server)
{
	WINPR_ASSERT(server);

	macClipboard *clipboard = calloc(1, sizeof(macClipboard));
	if (!clipboard)
		return NULL;

	clipboard->server = server;
	clipboard->seen = -1;
	clipboard->written = -1;

	clipboard->queue = dispatch_queue_create("freerdp.shadow.mac.clipboard", NULL);
	if (!clipboard->queue)
		goto fail;

	clipboard->timer = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, clipboard->queue);
	if (!clipboard->timer)
		goto fail;

	dispatch_source_set_timer(clipboard->timer, dispatch_time(DISPATCH_TIME_NOW, 0),
	                          MAC_CLIPBOARD_POLL_MS * NSEC_PER_MSEC,
	                          MAC_CLIPBOARD_POLL_LEEWAY_MS * NSEC_PER_MSEC);
	dispatch_source_set_event_handler(clipboard->timer, ^{
		mac_clipboard_poll(clipboard);
	});

	mac_clipboard_log_access();
	dispatch_resume(clipboard->timer);
	return clipboard;

fail:
	mac_clipboard_free(clipboard);
	return NULL;
}

void mac_clipboard_free(macClipboard *clipboard)
{
	if (!clipboard)
		return;

	if (clipboard->timer)
		dispatch_source_cancel(clipboard->timer);

	/* what is on the queue still uses the clipboard: let it finish */
	if (clipboard->queue)
		dispatch_sync(clipboard->queue, ^{
		              });

	clipboard->timer = nil;
	clipboard->queue = nil;
	free(clipboard);
}

BOOL mac_clipboard_offer(macClipboard *clipboard, const char *const *mimeTypes, size_t count)
{
	if (!clipboard)
		return FALSE;
	WINPR_ASSERT(mimeTypes || (count == 0));

	BOOL text = FALSE;
	for (size_t x = 0; x < count; x++)
	{
		if (strcmp(mimeTypes[x], MAC_CLIPBOARD_MIME_TEXT) == 0)
			text = TRUE;
	}

	/* none: the client left or has nothing: the text it gave stays on the Mac */
	const BOOL other = !text && (count > 0);
	dispatch_async(clipboard->queue, ^{
		mac_clipboard_offer_now(clipboard, text, other);
	});
	return TRUE;
}

BOOL mac_clipboard_read(macClipboard *clipboard, const char *mimeType)
{
	if (!clipboard)
		return FALSE;
	WINPR_ASSERT(mimeType);

	char *mime = _strdup(mimeType);
	if (!mime)
		return FALSE;

	dispatch_async(clipboard->queue, ^{
		mac_clipboard_read_now(clipboard, mime);
		free(mime);
	});
	return TRUE;
}

BOOL mac_clipboard_provide(macClipboard *clipboard, UINT32 request, const BYTE *data, size_t size)
{
	if (!clipboard)
		return FALSE;

	/* the data is only valid during the call */
	NSData *copy = nil;
	if (data)
	{
		copy = [NSData dataWithBytes:data length:size];
		if (!copy)
			return FALSE;
	}

	dispatch_async(clipboard->queue, ^{
		mac_clipboard_provide_now(clipboard, request, copy);
	});
	return TRUE;
}
