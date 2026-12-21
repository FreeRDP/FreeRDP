/**
 * FreeRDP: A Remote Desktop Protocol Implementation
 *
 * Copyright 2026 Cong Zhang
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

#import <AppKit/AppKit.h>

#include <math.h>

#include <winpr/assert.h>

#include "mac_cursor.h"

BOOL mac_cursor_get(macCursorImage *image, double scale, UINT32 maxSize)
{
	WINPR_ASSERT(image);
	memset(image, 0, sizeof(*image));

	@autoreleasepool
	{
		/* the cursor of whatever application is in front, not only ours */
		NSCursor *cursor = [NSCursor currentSystemCursor];
		NSImage *picture = cursor.image;
		if (!picture)
			return FALSE;

		const NSSize size = picture.size;
		const NSPoint hot = cursor.hotSpot;
		if ((size.width < 1.0) || (size.height < 1.0) || (maxSize < 1))
			return FALSE;

		/* the image has the cursor's size at a pointer size of 1: WindowServer
		 * draws it larger itself. The clients get it as large as it is shown,
		 * or as large as they can take. */
		const double fit = (double)maxSize / fmax(size.width, size.height);
		scale = fmin(fmax(scale, 1.0), fit);
		const double width = fmin(fmax(ceil(size.width * scale), 1.0), (double)maxSize);
		const double height = fmin(fmax(ceil(size.height * scale), 1.0), (double)maxSize);

		/* the representation that suits the size drawn: on a Retina display or
		 * for a larger pointer that is a 2x or larger one, scaled down to it */
		NSRect rect = NSMakeRect(0, 0, width, height);
		CGImageRef cgImage = [picture CGImageForProposedRect:&rect context:nil hints:nil];
		if (!cgImage)
			return FALSE;

		const size_t w = (size_t)width;
		const size_t h = (size_t)height;
		BYTE *pixels = calloc(w * h, 4);
		if (!pixels)
			return FALSE;

		/* premultiplied ARGB in a little-endian word: B, G, R, A in memory */
		CGColorSpaceRef space = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
		const CGBitmapInfo bitmapInfo = (CGBitmapInfo)((uint32_t)kCGImageAlphaPremultipliedFirst |
		                                               (uint32_t)kCGBitmapByteOrder32Little);
		CGContextRef context = CGBitmapContextCreate(pixels, w, h, 8, w * 4, space, bitmapInfo);
		CGColorSpaceRelease(space);
		if (!context)
		{
			free(pixels);
			return FALSE;
		}
		CGContextDrawImage(context, CGRectMake(0, 0, width, height), cgImage);
		CGContextRelease(context);

		image->width = (UINT32)w;
		image->height = (UINT32)h;
		const double xHot = fmin(fmax(hot.x * scale, 0.0), width - 1.0);
		const double yHot = fmin(fmax(hot.y * scale, 0.0), height - 1.0);
		image->xHot = (UINT32)xHot;
		image->yHot = (UINT32)yHot;
		image->pixels = pixels;
	}
	return TRUE;
}

double mac_cursor_scale(void)
{
	CFStringRef domain = CFSTR("com.apple.universalaccess");

	/* System Settings writes it: read what is stored now, not what this
	 * process read before */
	(void)CFPreferencesAppSynchronize(domain);

	double scale = 1.0;
	CFPropertyListRef value = CFPreferencesCopyAppValue(CFSTR("mouseDriverCursorSize"), domain);
	if (value)
	{
		if ((CFGetTypeID(value) != CFNumberGetTypeID()) ||
		    !CFNumberGetValue((CFNumberRef)value, kCFNumberDoubleType, &scale))
			scale = 1.0;
		CFRelease(value);
	}

	if (!isfinite(scale) || (scale < 1.0))
		return 1.0;
	return fmin(scale, 4.0);
}

void mac_cursor_image_free(macCursorImage *image)
{
	if (!image)
		return;
	free(image->pixels);
	image->pixels = NULL;
}
