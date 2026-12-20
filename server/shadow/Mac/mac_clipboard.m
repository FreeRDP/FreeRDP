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

/* Text, HTML and images, both ways. shadow_cliprdr.c does the clipboard
 * formats; this file speaks mime types: UTF-8 text, UTF-8 HTML and BMP files.
 *
 *   Mac copies       the pasteboard's change count moves -> session_changed
 *   client pastes    ClipboardRead -> the pasteboard's data -> session_data
 *   client copies    ClipboardOffer -> session_request for each type the Mac takes
 *                    ClipboardProvide -> once all answered, onto the pasteboard
 *
 * NSPasteboard sends no notification of a change, so the change count is
 * looked at a few times a second. A client's data is fetched as soon as it
 * copies, not when an application on the Mac pastes: data promised for later
 * is asked for through the run loop of an application, and this command line
 * tool runs none. So a client's image is fetched only when it copied no text:
 * a screenshot or a copied picture, not the picture of copied cells.
 *
 * Images travel as image/bmp: the clients only ever see CF_DIB, and WinPR
 * converts BMP files in every build, PNG only in some. On the Mac they are
 * PNG (or TIFF) on the pasteboard. */

#import <AppKit/AppKit.h>

#include <winpr/assert.h>
#include <winpr/crt.h>
#include <winpr/endian.h>

#include <freerdp/log.h>

#include "mac_clipboard.h"

#define TAG SERVER_TAG("shadow.mac")

/* how often to look at the pasteboard's change count */
#define MAC_CLIPBOARD_POLL_MS 250
#define MAC_CLIPBOARD_POLL_LEEWAY_MS 50

#define MAC_CLIPBOARD_MIME_TEXT "text/plain;charset=utf-8"
#define MAC_CLIPBOARD_MIME_HTML "text/html"
#define MAC_CLIPBOARD_MIME_IMAGE "image/bmp"

/* a BMP file: BITMAPFILEHEADER, then BITMAPINFOHEADER */
#define MAC_CLIPBOARD_BMP_FILE_HEADER 14
#define MAC_CLIPBOARD_BMP_INFO_HEADER 40
#define MAC_CLIPBOARD_BMP_HEADERS (MAC_CLIPBOARD_BMP_FILE_HEADER + MAC_CLIPBOARD_BMP_INFO_HEADER)
#define MAC_CLIPBOARD_BI_RGB 0
#define MAC_CLIPBOARD_BI_BITFIELDS 3

/* what the Mac takes from a client */
typedef enum
{
	MAC_CLIPBOARD_TEXT,
	MAC_CLIPBOARD_HTML,
	MAC_CLIPBOARD_IMAGE,
	MAC_CLIPBOARD_KINDS
} macClipboardKind;

static const char *const mac_clipboard_mimes[MAC_CLIPBOARD_KINDS] = { MAC_CLIPBOARD_MIME_TEXT,
	                                                                  MAC_CLIPBOARD_MIME_HTML,
	                                                                  MAC_CLIPBOARD_MIME_IMAGE };

struct mac_clipboard
{
	rdpShadowServer *server;
	dispatch_queue_t queue;
	dispatch_source_t timer;

	/* on the queue only: */
	NSInteger seen;    /* the change count last looked at */
	NSInteger written; /* the change count of the last data a client gave */
	UINT32 lastRequest;

	/* a client's copy being fetched: per kind the request waited for (0 for none)
	 * and what came */
	UINT32 requests[MAC_CLIPBOARD_KINDS];
	NSData *received[MAC_CLIPBOARD_KINDS];
};

/* The pasteboard's image as a top-down 32 bpp BMP file. A CF_DIB carries no
 * alpha a client would use, so the image is put on white. */
static NSData *mac_clipboard_image_to_bmp(NSPasteboard *pasteboard)
{
	WINPR_ASSERT(pasteboard);

	NSPasteboardType type =
	    [pasteboard availableTypeFromArray:@[NSPasteboardTypePNG, NSPasteboardTypeTIFF]];
	NSData *data = type ? [pasteboard dataForType:type] : nil;
	NSBitmapImageRep *rep = data ? [NSBitmapImageRep imageRepWithData:data] : nil;
	CGImageRef image = rep.CGImage;
	if (!image)
		return nil;

	const size_t width = CGImageGetWidth(image);
	const size_t height = CGImageGetHeight(image);
	if ((width == 0) || (height == 0) || (width > INT32_MAX) || (height > INT32_MAX))
		return nil;

	const UINT64 stride = 4ull * width;
	const UINT64 pixels = stride * height;
	if ((pixels / stride != height) ||
	    (pixels > SHADOW_CLIPBOARD_MAX_SIZE - MAC_CLIPBOARD_BMP_HEADERS))
	{
		WLog_WARN(TAG, "clipboard: the Mac's image is too large: %" PRIuz "x%" PRIuz, width,
		          height);
		return nil;
	}

	NSMutableData *bmp = [NSMutableData dataWithLength:MAC_CLIPBOARD_BMP_HEADERS + pixels];
	if (!bmp)
		return nil;

	BYTE *file = bmp.mutableBytes;
	file[0] = 'B';
	file[1] = 'M';
	winpr_Data_Write_UINT32(&file[2], (UINT32)bmp.length);
	winpr_Data_Write_UINT32(&file[10], MAC_CLIPBOARD_BMP_HEADERS);

	BYTE *info = &file[MAC_CLIPBOARD_BMP_FILE_HEADER];
	winpr_Data_Write_UINT32(&info[0], MAC_CLIPBOARD_BMP_INFO_HEADER);
	winpr_Data_Write_INT32(&info[4], (INT32)width);
	winpr_Data_Write_INT32(&info[8], -(INT32)height); /* top-down */
	winpr_Data_Write_UINT16(&info[12], 1);
	winpr_Data_Write_UINT16(&info[14], 32);
	winpr_Data_Write_UINT32(&info[16], MAC_CLIPBOARD_BI_RGB);
	winpr_Data_Write_UINT32(&info[20], (UINT32)pixels);

	/* B, G, R, A in memory, the first row at the top */
	CGColorSpaceRef space = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
	const CGBitmapInfo bitmapInfo = (CGBitmapInfo)((uint32_t)kCGImageAlphaPremultipliedFirst |
	                                               (uint32_t)kCGBitmapByteOrder32Little);
	CGContextRef context = space ? CGBitmapContextCreate(&file[MAC_CLIPBOARD_BMP_HEADERS], width,
	                                                     height, 8, stride, space, bitmapInfo)
	                             : NULL;
	CGColorSpaceRelease(space);
	if (!context)
		return nil;

	const CGRect all = CGRectMake(0, 0, (CGFloat)width, (CGFloat)height);
	CGContextSetRGBFillColor(context, 1.0, 1.0, 1.0, 1.0);
	CGContextFillRect(context, all);
	CGContextDrawImage(context, all, image);
	CGContextRelease(context);
	return bmp;
}

/* A client's image, a BMP file from WinPR, as PNG. A 32 bpp bitmap whose alpha
 * is all zero is opaque: Windows leaves it unset in most bitmaps. */
static NSData *mac_clipboard_bmp_to_png(NSData *bmp)
{
	WINPR_ASSERT(bmp);

	const BYTE *file = bmp.bytes;
	const size_t length = bmp.length;
	if ((length < MAC_CLIPBOARD_BMP_HEADERS) || (file[0] != 'B') || (file[1] != 'M'))
		return nil;

	const BYTE *info = &file[MAC_CLIPBOARD_BMP_FILE_HEADER];
	const UINT32 offBits = winpr_Data_Get_UINT32(&file[10]);
	const UINT32 infoSize = winpr_Data_Get_UINT32(&info[0]);
	const INT32 biWidth = winpr_Data_Get_INT32(&info[4]);
	const INT32 biHeight = winpr_Data_Get_INT32(&info[8]);
	const UINT16 bpp = winpr_Data_Get_UINT16(&info[14]);
	const UINT32 compression = winpr_Data_Get_UINT32(&info[16]);

	const BOOL plain = (compression == MAC_CLIPBOARD_BI_RGB) ||
	                   ((compression == MAC_CLIPBOARD_BI_BITFIELDS) && (bpp == 32));
	if ((infoSize < MAC_CLIPBOARD_BMP_INFO_HEADER) || !plain || ((bpp != 24) && (bpp != 32)) ||
	    (biWidth <= 0) || (biHeight == 0) || (biHeight == INT32_MIN))
	{
		WLog_WARN(TAG,
		          "clipboard: the client's image is a bitmap the Mac does not read (%" PRIu16
		          " bpp, compression %" PRIu32 ")",
		          bpp, compression);
		return nil;
	}

	const size_t width = (size_t)biWidth;
	const size_t height = (size_t)((biHeight < 0) ? -biHeight : biHeight);
	const BOOL bottomUp = biHeight > 0;
	const UINT64 srcStride = ((1ull * width * bpp + 31ull) / 32ull) * 4ull;
	const UINT64 dstStride = 4ull * width;
	/* checked first, it bounds the rest: srcStride is at most dstStride */
	if ((height > SHADOW_CLIPBOARD_MAX_SIZE / dstStride) || (offBits > length) ||
	    (srcStride * height > length - offBits))
		return nil;

	NSMutableData *pixels = [NSMutableData dataWithLength:dstStride * height];
	if (!pixels)
		return nil;

	BYTE *dst = pixels.mutableBytes;
	BOOL alpha = FALSE;
	for (size_t y = 0; y < height; y++)
	{
		const size_t row = bottomUp ? (height - 1 - y) : y;
		const BYTE *src = &file[offBits + row * srcStride];
		BYTE *out = &dst[y * dstStride];
		for (size_t x = 0; x < width; x++)
		{
			out[4 * x + 0] = src[0];
			out[4 * x + 1] = src[1];
			out[4 * x + 2] = src[2];
			out[4 * x + 3] = (bpp == 32) ? src[3] : 0xFF;
			if ((bpp == 32) && (src[3] != 0))
				alpha = TRUE;
			src += bpp / 8;
		}
	}

	CGBitmapInfo layout = kCGBitmapByteOrder32Little;
	layout |= alpha ? kCGImageAlphaFirst : kCGImageAlphaNoneSkipFirst;

	CGColorSpaceRef space = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
	CGDataProviderRef provider = CGDataProviderCreateWithCFData((__bridge CFDataRef)pixels);
	CGImageRef image = (space && provider)
	                       ? CGImageCreate(width, height, 8, 32, dstStride, space, layout, provider,
	                                       NULL, false, kCGRenderingIntentDefault)
	                       : NULL;
	CGDataProviderRelease(provider);
	CGColorSpaceRelease(space);
	if (!image)
		return nil;

	NSBitmapImageRep *rep = [[NSBitmapImageRep alloc] initWithCGImage:image];
	CGImageRelease(image);
	return [rep representationUsingType:NSBitmapImageFileTypePNG properties:@{}];
}

/* A client's HTML: UTF-8 (HTML Format always is), which the HTML itself rarely
 * says. Without it AppKit reads it as Latin-1. */
static NSData *mac_clipboard_html_for_mac(NSData *data)
{
	WINPR_ASSERT(data);

	NSString *html = [[NSString alloc] initWithData:data encoding:NSUTF8StringEncoding];
	if (!html)
	{
		WLog_WARN(TAG, "clipboard: the client's HTML is not UTF-8");
		return nil;
	}

	if ([html rangeOfString:@"charset" options:NSCaseInsensitiveSearch].location != NSNotFound)
		return data;

	NSMutableData *tagged =
	    [[@"<meta charset=\"utf-8\">" dataUsingEncoding:NSUTF8StringEncoding] mutableCopy];
	[tagged appendData:data];
	return tagged;
}

/* queue: forget the client's copy being fetched; answers to it are dropped */
static void mac_clipboard_drop_fetch(macClipboard *clipboard)
{
	WINPR_ASSERT(clipboard);

	for (size_t x = 0; x < MAC_CLIPBOARD_KINDS; x++)
	{
		clipboard->requests[x] = 0;
		clipboard->received[x] = nil;
	}
}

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

		/* the Mac's copy is newer than a client's still on its way */
		mac_clipboard_drop_fetch(clipboard);

		/* the types only: reading them does not count as reading the data */
		NSArray<NSPasteboardType> *types = pasteboard.types;
		const char *mimes[MAC_CLIPBOARD_KINDS] = WINPR_C_ARRAY_INIT;
		size_t offered = 0;
		if ([types containsObject:NSPasteboardTypeString])
			mimes[offered++] = MAC_CLIPBOARD_MIME_TEXT;
		if ([types containsObject:NSPasteboardTypeHTML])
			mimes[offered++] = MAC_CLIPBOARD_MIME_HTML;
		if ([types containsObject:NSPasteboardTypePNG] ||
		    [types containsObject:NSPasteboardTypeTIFF])
			mimes[offered++] = MAC_CLIPBOARD_MIME_IMAGE;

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
		NSPasteboard *pasteboard = [NSPasteboard generalPasteboard];
		NSData *data = nil;
		if (strcmp(mimeType, MAC_CLIPBOARD_MIME_IMAGE) == 0)
			data = mac_clipboard_image_to_bmp(pasteboard);
		else
		{
			NSPasteboardType type = (strcmp(mimeType, MAC_CLIPBOARD_MIME_HTML) == 0)
			                            ? NSPasteboardTypeHTML
			                            : NSPasteboardTypeString;
			NSString *text = [pasteboard stringForType:type];
			data = [text dataUsingEncoding:NSUTF8StringEncoding];
		}

		const BYTE *bytes = NULL;
		size_t size = 0;
		if (data && (data.length > 0) && (data.length <= SHADOW_CLIPBOARD_MAX_SIZE))
		{
			bytes = data.bytes;
			size = data.length;
		}
		else
			WLog_DBG(TAG, "clipboard: no %s on the Mac's pasteboard", mimeType);

		if (!shadow_clipboard_session_data(clipboard->server, bytes, size))
			WLog_DBG(TAG, "clipboard: no read was waiting");
	}
}

/* queue: every type of a client's copy answered: all of it onto the pasteboard at once */
static void mac_clipboard_write(macClipboard *clipboard)
{
	WINPR_ASSERT(clipboard);

	@autoreleasepool
	{
		NSData *text = nil;
		if (clipboard->received[MAC_CLIPBOARD_TEXT])
		{
			NSString *string =
			    [[NSString alloc] initWithData:clipboard->received[MAC_CLIPBOARD_TEXT]
			                          encoding:NSUTF8StringEncoding];
			if (string)
				text = clipboard->received[MAC_CLIPBOARD_TEXT];
			else
				WLog_WARN(TAG, "clipboard: the client's text is not UTF-8");
		}

		NSData *html = nil;
		if (clipboard->received[MAC_CLIPBOARD_HTML])
			html = mac_clipboard_html_for_mac(clipboard->received[MAC_CLIPBOARD_HTML]);

		NSData *png = nil;
		if (clipboard->received[MAC_CLIPBOARD_IMAGE])
		{
			png = mac_clipboard_bmp_to_png(clipboard->received[MAC_CLIPBOARD_IMAGE]);
			if (!png)
				WLog_WARN(TAG, "clipboard: cannot convert the client's image");
		}
		mac_clipboard_drop_fetch(clipboard);

		WLog_DBG(TAG,
		         "clipboard: for the Mac: %" PRIuz " bytes of text, %" PRIuz " of HTML, %" PRIuz
		         " of PNG",
		         (size_t)text.length, (size_t)html.length, (size_t)png.length);
		if (!text && !html && !png)
		{
			WLog_DBG(TAG, "clipboard: the client gave nothing the Mac takes");
			return;
		}

		NSPasteboardItem *item = [[NSPasteboardItem alloc] init];
		if (text)
			[item setData:text forType:NSPasteboardTypeString];
		if (html)
			[item setData:html forType:NSPasteboardTypeHTML];
		if (png)
			[item setData:png forType:NSPasteboardTypePNG];

		NSPasteboard *pasteboard = [NSPasteboard generalPasteboard];
		[pasteboard clearContents];
		if (![pasteboard writeObjects:@[item]])
			WLog_WARN(TAG, "clipboard: the pasteboard did not take the client's data");

		clipboard->written = pasteboard.changeCount;
		clipboard->seen = clipboard->written;
	}
}

/* queue: a client copied: ask for every type the Mac takes */
static void mac_clipboard_offer_now(macClipboard *clipboard, UINT32 wanted, BOOL other)
{
	WINPR_ASSERT(clipboard);

	mac_clipboard_drop_fetch(clipboard);
	if (wanted != 0)
	{
		for (size_t x = 0; x < MAC_CLIPBOARD_KINDS; x++)
		{
			if ((wanted & (1u << x)) == 0)
				continue;
			clipboard->lastRequest++;
			if (clipboard->lastRequest == 0)
				clipboard->lastRequest++;
			clipboard->requests[x] = clipboard->lastRequest;
		}

		/* the answers come through mac_clipboard_provide, maybe before this returns,
		 * but they run on this queue after it */
		for (size_t x = 0; x < MAC_CLIPBOARD_KINDS; x++)
		{
			if (clipboard->requests[x] == 0)
				continue;
			if (!shadow_clipboard_session_request(clipboard->server, clipboard->requests[x],
			                                      mac_clipboard_mimes[x]))
			{
				WLog_WARN(TAG, "clipboard: cannot ask the client for %s", mac_clipboard_mimes[x]);
				clipboard->requests[x] = 0;
			}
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

/* queue: a client's data for one type */
static void mac_clipboard_provide_now(macClipboard *clipboard, UINT32 request, NSData *data)
{
	WINPR_ASSERT(clipboard);

	/* an answer to an older copy, or one given up */
	if (request == 0)
		return;

	size_t kind = MAC_CLIPBOARD_KINDS;
	for (size_t x = 0; x < MAC_CLIPBOARD_KINDS; x++)
	{
		if (clipboard->requests[x] == request)
			kind = x;
	}
	if (kind == MAC_CLIPBOARD_KINDS)
		return;

	clipboard->requests[kind] = 0;
	clipboard->received[kind] = data;
	if (!data)
		WLog_DBG(TAG, "clipboard: the client gave no %s", mac_clipboard_mimes[kind]);

	for (size_t x = 0; x < MAC_CLIPBOARD_KINDS; x++)
	{
		if (clipboard->requests[x] != 0)
			return;
	}
	mac_clipboard_write(clipboard);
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

	mac_clipboard_drop_fetch(clipboard);
	clipboard->timer = nil;
	clipboard->queue = nil;
	free(clipboard);
}

BOOL mac_clipboard_offer(macClipboard *clipboard, const char *const *mimeTypes, size_t count)
{
	if (!clipboard)
		return FALSE;
	WINPR_ASSERT(mimeTypes || (count == 0));

	UINT32 wanted = 0;
	for (size_t x = 0; x < count; x++)
	{
		for (size_t y = 0; y < MAC_CLIPBOARD_KINDS; y++)
		{
			if (strcmp(mimeTypes[x], mac_clipboard_mimes[y]) == 0)
				wanted |= 1u << y;
		}
	}

	/* an image only when there is no text: Office offers a bitmap with every text
	 * copy, which would cross the network whether the Mac pastes it or not */
	if ((wanted & (1u << MAC_CLIPBOARD_TEXT)) != 0)
		wanted &= ~(1u << MAC_CLIPBOARD_IMAGE);

	/* none: the client left or has nothing: what it gave stays on the Mac */
	const BOOL other = (wanted == 0) && (count > 0);
	dispatch_async(clipboard->queue, ^{
		mac_clipboard_offer_now(clipboard, wanted, other);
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
