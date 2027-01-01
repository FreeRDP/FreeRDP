/*
 RDP Session object

 Copyright 2013 Thincast Technologies GmbH, Authors: Martin Fleisz, Dorian Johnson

 This Source Code Form is subject to the terms of the Mozilla Public License, v. 2.0.
 If a copy of the MPL was not distributed with this file, You can obtain one at
 http://mozilla.org/MPL/2.0/.
 */

#import "ios_freerdp.h"
#import "ios_freerdp_ui.h"
#import "ios_freerdp_events.h"

#import <VideoToolbox/VideoToolbox.h>

#import "RDPSession.h"
#import "RDPCursor.h"
#import "TSXTypes.h"
#import "Bookmark.h"
#import "ConnectionParams.h"

NSString *TSXSessionDidDisconnectNotification = @"TSXSessionDidDisconnect";
NSString *TSXSessionDidFailToConnectNotification = @"TSXSessionDidFailToConnect";

void RDPSessionPictureRelease(RDPSessionPicture *picture)
{
	CVPixelBufferRelease(picture->buffer);
	free(picture->rects);
	*picture = (RDPSessionPicture)WINPR_C_ARRAY_INIT;
}

@interface RDPSession (Private)
- (void)runSession;
- (void)runSessionFinished:(NSNumber *)result;
- (mfInfo *)mfi;

// The connection thread calls these on the main thread.
- (void)sessionWillConnect;
- (void)sessionDidConnect;
- (void)sessionDidDisconnect;
- (void)sessionDidFailToConnect:(int)reason;
- (void)sessionWillReconnect;
- (void)sessionDidReconnect;
- (void)sessionDidActivateDisplayControl;
- (void)sessionBitmapContextWillChange;
- (void)sessionBitmapContextDidChange;
- (void)sessionNeedsPictureRedraw;
@end

@implementation RDPSession

@synthesize delegate = _delegate, params = _params, toolbarVisible = _toolbar_visible,
            uiRequestCompleted = _ui_request_completed, bookmark = _bookmark;

+ (void)initialize
{
	ios_init_freerdp();
}

static BOOL addArgument(int *argc, char ***argv, const char *fmt, ...)
{
	va_list ap = WINPR_C_ARRAY_INIT;
	char *arg = nullptr;
	char **tmp = realloc(*argv, (*argc + 1) * sizeof(char *));

	if (!tmp)
		return FALSE;

	*argv = tmp;
	*argc = *argc + 1;
	va_start(ap, fmt);
	const BOOL rc = vasprintf(&arg, fmt, ap) >= 0;
	va_end(ap);
	(*argv)[*argc - 1] = arg;
	return rc;
}

static BOOL addFlag(int *argc, char ***argv, const char *str, BOOL flag)
{
	return addArgument(argc, argv, "%s%s", flag ? "+" : "-", str);
}

static void freeArguments(int argc, char **argv)
{
	for (int i = 0; i < argc; i++)
		free(argv[i]);

	free(argv);
}

// Designated initializer.
- (id)initWithBookmark:(ComputerBookmark *)bookmark
{
	int status;
	char **argv = nullptr;
	int argc = 0;

	if (!(self = [super init]))
		return nil;

	_picture_lock = [[NSLock alloc] init];
	region16_init(&_picture_region);
	region16_init(&_undrawn_region);

	if (!bookmark)
		[NSException raise:NSInvalidArgumentException
		            format:@"%s: params may not be nil.", __func__];

	_bookmark = [bookmark retain];
	_params = [[bookmark params] copy];
	_name = [[bookmark label] retain];
	_delegate = nil;
	_toolbar_visible = YES;
	_freerdp = ios_freerdp_new();
	_ui_request_completed = [[NSCondition alloc] init];
	BOOL connected_via_3g = ![bookmark conntectedViaWLAN];

	if (!addArgument(&argc, &argv, "iFreeRDP"))
		goto out_free;

	if (!addArgument(&argc, &argv, "/gdi:sw"))
		goto out_free;

	if (!addArgument(&argc, &argv, "/relax-order-checks"))
		goto out_free;
	// Screen Size is set on connect (we need a valid delegate in case the user choose an automatic
	// screen size)

	// Other simple numeric settings
	if ([_params hasValueForKey:@"colors"])
		if (!addArgument(&argc, &argv, "/bpp:%d",
		                 [_params intForKey:@"colors" with3GEnabled:connected_via_3g]))
			goto out_free;

	if ([_params hasValueForKey:@"port"])
		if (!addArgument(&argc, &argv, "/port:%d", [_params intForKey:@"port"]))
			goto out_free;

	if ([_params boolForKey:@"console"])
		if (!addArgument(&argc, &argv, "/admin"))
			goto out_free;

	if (!addArgument(&argc, &argv, "/v:%s", [_params UTF8StringForKey:@"hostname"]))
		goto out_free;

	// String settings
	if ([[_params StringForKey:@"username"] length])
	{
		if (!addArgument(&argc, &argv, "/u:%s", [_params UTF8StringForKey:@"username"]))
			goto out_free;
	}

	if ([[_params StringForKey:@"password"] length])
	{
		if (!addArgument(&argc, &argv, "/p:%s", [_params UTF8StringForKey:@"password"]))
			goto out_free;
	}

	if ([[_params StringForKey:@"domain"] length])
	{
		if (!addArgument(&argc, &argv, "/d:%s", [_params UTF8StringForKey:@"domain"]))
			goto out_free;
	}

	if ([[_params StringForKey:@"working_directory"] length])
	{
		if (!addArgument(&argc, &argv, "/shell-dir:%s",
		                 [_params UTF8StringForKey:@"working_directory"]))
			goto out_free;
	}

	if ([[_params StringForKey:@"remote_program"] length])
	{
		if (!addArgument(&argc, &argv, "/shell:%s", [_params UTF8StringForKey:@"remote_program"]))
			goto out_free;
	}

	// RemoteFX
	if ([_params boolForKey:@"perf_remotefx" with3GEnabled:connected_via_3g])
		if (!addArgument(&argc, &argv, "/rfx"))
			goto out_free;

	if ([_params boolForKey:@"perf_gfx" with3GEnabled:connected_via_3g])
		if (!addArgument(&argc, &argv, "/gfx"))
			goto out_free;

	if ([_params boolForKey:@"perf_h264" with3GEnabled:connected_via_3g])
		if (!addArgument(&argc, &argv, "/gfx:AVC444,AVC420"))
			goto out_free;

	if (![_params boolForKey:@"perf_remotefx" with3GEnabled:connected_via_3g] &&
	    ![_params boolForKey:@"perf_gfx" with3GEnabled:connected_via_3g] &&
	    ![_params boolForKey:@"perf_h264" with3GEnabled:connected_via_3g])
		if (!addArgument(&argc, &argv, "/nsc"))
			goto out_free;

	if (!addArgument(&argc, &argv, "/cache:bitmap:on,glyph:on"))
		goto out_free;

	if (!addFlag(&argc, &argv, "wallpaper",
	             [_params boolForKey:@"perf_show_desktop" with3GEnabled:connected_via_3g]))
		goto out_free;

	if (!addFlag(&argc, &argv, "window-drag",
	             [_params boolForKey:@"perf_window_dragging" with3GEnabled:connected_via_3g]))
		goto out_free;

	if (!addFlag(&argc, &argv, "menu-anims",
	             [_params boolForKey:@"perf_menu_animation" with3GEnabled:connected_via_3g]))
		goto out_free;

	if (!addFlag(&argc, &argv, "themes",
	             [_params boolForKey:@"perf_windows_themes" with3GEnabled:connected_via_3g]))
		goto out_free;

	if (!addFlag(&argc, &argv, "fonts",
	             [_params boolForKey:@"perf_font_smoothing" with3GEnabled:connected_via_3g]))
		goto out_free;

	if (!addFlag(&argc, &argv, "aero",
	             [_params boolForKey:@"perf_desktop_composition" with3GEnabled:connected_via_3g]))
		goto out_free;

	if ([_params hasValueForKey:@"width"])
		if (!addArgument(&argc, &argv, "/w:%d", [_params intForKey:@"width"]))
			goto out_free;

	if ([_params hasValueForKey:@"height"])
		if (!addArgument(&argc, &argv, "/h:%d", [_params intForKey:@"height"]))
			goto out_free;

	if (!addArgument(&argc, &argv, "/disp"))
		goto out_free;

	// security
	switch ([_params intForKey:@"security"])
	{
		case TSXProtocolSecurityNLA:
			if (!addArgument(&argc, &argv, "/sec:NLA"))
				goto out_free;

			break;

		case TSXProtocolSecurityTLS:
			if (!addArgument(&argc, &argv, "/sec:TLS"))
				goto out_free;

			break;

		case TSXProtocolSecurityRDP:
			if (!addArgument(&argc, &argv, "/sec:RDP"))
				goto out_free;

			break;

		default:
			break;
	}

	// sound (TSXAudioPlaybackOptions match AUDIO_MODE_*)
	const int audio_mode = [_params intForKey:@"audio_mode"];
	if (!addArgument(&argc, &argv, "/audio-mode:%d", audio_mode))
		goto out_free;

	if (audio_mode == TSXAudioPlaybackLocal)
		if (!addArgument(&argc, &argv, "/sound"))
			goto out_free;

	// ts gateway settings
	if ([_params boolForKey:@"enable_tsg_settings"])
	{
		if (!addArgument(&argc, &argv, "/gateway:g:%s:%d,u:%s,d:%s,p:%s",
		                 [_params UTF8StringForKey:@"tsg_hostname"],
		                 [_params intForKey:@"tsg_port"],
		                 [_params UTF8StringForKey:@"tsg_username"],
		                 [_params UTF8StringForKey:@"tsg_domain"],
		                 [_params UTF8StringForKey:@"tsg_password"]))
			goto out_free;
	}

	// Remote keyboard layout
	if (!addArgument(&argc, &argv, "/kbd:layout:%d", 0x409))
		goto out_free;

	// send characters without a US scancode (e.g. Korean) as unicode input
	if (!addArgument(&argc, &argv, "/kbd:unicode:on"))
		goto out_free;

	if (!addArgument(&argc, &argv, "/auto-reconnect"))
		goto out_free;

	status =
	    freerdp_client_settings_parse_command_line(_freerdp->context->settings, argc, argv, FALSE);

	if (0 != status)
		goto out_free;

	freeArguments(argc, argv);
	[self mfi]->session = self;
	return self;
out_free:
	freeArguments(argc, argv);
	[self release];
	return nil;
}

- (void)dealloc
{
	[self setDelegate:nil];
	[_bookmark release];
	[_name release];
	[_params release];
	[_ui_request_completed release];
	ios_freerdp_free(_freerdp);
	CVPixelBufferRelease(_picture);
	region16_uninit(&_picture_region);
	region16_uninit(&_undrawn_region);
	[_picture_lock release];
	[super dealloc];
}

- (CGContextRef)bitmapContext
{
	return [self mfi]->bitmap_context;
}

#pragma mark -
#pragma mark Connecting and disconnecting

- (void)connect
{
	// Set Screen Size to automatic if width or height are still 0
	rdpSettings *settings = _freerdp->context->settings;

	if (freerdp_settings_get_uint32(settings, FreeRDP_DesktopWidth) == 0 ||
	    freerdp_settings_get_uint32(settings, FreeRDP_DesktopHeight) == 0)
	{
		CGSize size = CGSizeZero;

		if ([[self delegate] respondsToSelector:@selector(sizeForFitScreenForSession:)])
			size = [[self delegate] sizeForFitScreenForSession:self];

		if (!CGSizeEqualToSize(CGSizeZero, size))
		{
			[_params setInt:size.width forKey:@"width"];
			[_params setInt:size.height forKey:@"height"];
			(void)freerdp_settings_set_uint32(settings, FreeRDP_DesktopWidth, size.width);
			(void)freerdp_settings_set_uint32(settings, FreeRDP_DesktopHeight, size.height);
		}
	}

	// TODO: This is a hack to ensure connections to RDVH with 16bpp don't have an odd screen
	// resolution width
	//       Otherwise this could result in screen corruption ..
	if (freerdp_settings_get_uint32(settings, FreeRDP_ColorDepth) <= 16)
	{
		const UINT32 w = freerdp_settings_get_uint32(settings, FreeRDP_DesktopWidth) & (~1);
		(void)freerdp_settings_set_uint32(settings, FreeRDP_DesktopWidth, w);
	}

	[self performSelectorInBackground:@selector(runSession) withObject:nil];
}

- (void)disconnect
{
	mfInfo *mfi = [self mfi];
	ios_events_send(mfi, [NSDictionary dictionaryWithObject:@"disconnect" forKey:@"type"]);

	if (mfi->connection_state == TSXConnectionConnecting)
	{
		mfi->unwanted = YES;

		// disconnect
		freerdp_abort_connect_context(_freerdp->context);
		[self sessionDidDisconnect];
		return;
	}
}

- (TSXConnectionState)connectionState
{
	return [self mfi]->connection_state;
}

// suspends the session
- (void)suspend
{
	if (!_suspended)
	{
		_suspended = YES;
		//        instance->update->SuppressOutput(instance->context, 0, nullptr);
	}
}

// resumes a previously suspended session
- (void)resume
{
	if (_suspended)
	{
		/*        RECTANGLE_16 rec;
		        rec.left = 0;
		        rec.top = 0;
		        rec.right =  freerdp_settings_get_uint32(instance->settings, FreeRDP_DesktopWidth);
		        rec.bottom = freerdp_settings_get_uint32(instance->settings, FreeRDP_DesktopHeight);
		*/
		_suspended = NO;
		//        instance->update->SuppressOutput(instance->context, 1, &rec);
		//        [delegate sessionScreenSettingsChanged:self];
	}
}

// returns YES if the session is started
- (BOOL)isSuspended
{
	return _suspended;
}

#pragma mark -
#pragma mark Input events

- (void)sendInputEvent:(NSDictionary *)eventDescriptor
{
	if ([self mfi]->connection_state == TSXConnectionConnected)
		ios_events_send([self mfi], eventDescriptor);
}

- (void)sendClipboardHasText:(BOOL)hasText
{
	// not sendInputEvent: the first check runs in sessionDidConnect, before the state is
	// connected; the event waits in the pipe until the run loop starts
	ios_events_send([self mfi],
	                [NSDictionary dictionaryWithObjectsAndKeys:@"clipboard", @"type",
	                                                           [NSNumber numberWithBool:hasText],
	                                                           @"has_text", nil]);
}

- (void)sendMonitorLayoutWithSize:(CGSize)size
{
	NSNumber *width = [NSNumber numberWithUnsignedInt:(UINT32)size.width];
	NSNumber *height = [NSNumber numberWithUnsignedInt:(UINT32)size.height];
	[self sendInputEvent:[NSDictionary dictionaryWithObjectsAndKeys:@"resize", @"type", width,
	                                                                @"width", height, @"height",
	                                                                nil]];
}

#pragma mark -
#pragma mark Server events (main thread)

- (void)setNeedsDisplayInRectAsValue:(NSValue *)rect_value
{
	if ([[self delegate] respondsToSelector:@selector(session:needsRedrawInRect:)])
		[[self delegate] session:self needsRedrawInRect:[rect_value CGRectValue]];
}

- (BOOL)showPicture:(CVPixelBufferRef)picture
             origin:(CGPoint)origin
              rects:(const RECTANGLE_16 *)rects
              count:(UINT32)count
{
	const OSType format = CVPixelBufferGetPixelFormatType(picture);
	if (![self viewDrawsPictures] || !CVPixelBufferGetIOSurface(picture) ||
	    ((format != kCVPixelFormatType_420YpCbCr8BiPlanarFullRange) &&
	     (format != kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange)))
		return NO;

	BOOL shown = YES;
	[_picture_lock lock];
	for (UINT32 i = 0; shown && (i < count); i++)
		shown = region16_union_rect(&_picture_region, &_picture_region, &rects[i]) &&
		        region16_union_rect(&_undrawn_region, &_undrawn_region, &rects[i]);
	if (shown)
	{
		CVPixelBufferRetain(picture);
		CVPixelBufferRelease(_picture);
		_picture = picture;
		_picture_origin = origin;
	}
	[_picture_lock unlock];

	if (shown)
		[self performSelectorOnMainThread:@selector(sessionNeedsPictureRedraw)
		                       withObject:nil
		                    waitUntilDone:NO];
	return shown;
}

- (void)clearPicture
{
	[_picture_lock lock];
	CVPixelBufferRelease(_picture);
	_picture = nullptr;
	region16_clear(&_picture_region);
	region16_clear(&_undrawn_region);
	[_picture_lock unlock];
}

- (RDPSessionPicture)copyPictureInRect:(CGRect)rect undrawn:(BOOL)undrawn
{
	RDPSessionPicture result = WINPR_C_ARRAY_INIT;
	REGION16 region;
	region16_init(&region);

	[_picture_lock lock];
	if (_picture)
	{
		BOOL rc = YES;
		const CGRect bounds = CGRectMake(0, 0, MIN(CVPixelBufferGetWidth(_picture), UINT16_MAX),
		                                 MIN(CVPixelBufferGetHeight(_picture), UINT16_MAX));
		const CGRect part = CGRectIntersection(
		    CGRectIntegral(CGRectOffset(rect, -_picture_origin.x, -_picture_origin.y)), bounds);
		if (!CGRectIsEmpty(part))
		{
			const RECTANGLE_16 area = { .left = (UINT16)CGRectGetMinX(part),
			                            .top = (UINT16)CGRectGetMinY(part),
			                            .right = (UINT16)CGRectGetMaxX(part),
			                            .bottom = (UINT16)CGRectGetMaxY(part) };
			rc = region16_intersect_rect(&region, &_picture_region, &area);
		}

		UINT32 count = 0;
		const RECTANGLE_16 *rects = region16_rects(&_undrawn_region, &count);
		for (UINT32 i = 0; rc && undrawn && (i < count); i++)
			rc = region16_union_rect(&region, &region, &rects[i]);

		rects = region16_rects(&region, &count);
		if (rc && (count > 0))
			result.rects = rectangles_clone(rects, count);
		if (result.rects)
		{
			result.buffer = CVPixelBufferRetain(_picture);
			result.origin = _picture_origin;
			result.count = count;
			if (undrawn)
				region16_clear(&_undrawn_region);
		}
	}
	[_picture_lock unlock];

	region16_uninit(&region);
	return result;
}

- (void)setRemoteCursor:(RDPCursor *)cursor
{
	if ([[self delegate] respondsToSelector:@selector(session:didSetRemoteCursor:)])
		[[self delegate] session:self didSetRemoteCursor:cursor];
}

- (void)setRemoteCursorPositionValue:(NSValue *)positionValue
{
	if ([[self delegate] respondsToSelector:@selector(session:didMoveRemoteCursor:)])
		[[self delegate] session:self didMoveRemoteCursor:[positionValue CGPointValue]];
}

- (void)hideRemoteCursor
{
	if ([[self delegate] respondsToSelector:@selector(sessionDidHideRemoteCursor:)])
		[[self delegate] sessionDidHideRemoteCursor:self];
}

- (void)setDefaultRemoteCursor
{
	if ([[self delegate] respondsToSelector:@selector(sessionDidSetDefaultRemoteCursor:)])
		[[self delegate] sessionDidSetDefaultRemoteCursor:self];
}

- (void)setRemoteClipboardText:(NSString *)text
{
	if ([[self delegate] respondsToSelector:@selector(session:didChangeRemoteClipboardText:)])
		[[self delegate] session:self didChangeRemoteClipboardText:text];
}

#pragma mark -
#pragma mark interface functions

// Draw what the bitmap context lacks, with the desktop scaled to size. The y axis points up.
- (void)drawPictureInContext:(CGContextRef)context size:(CGSize)size
{
	const CGFloat width = CGBitmapContextGetWidth([self mfi]->bitmap_context);
	const CGFloat height = CGBitmapContextGetHeight([self mfi]->bitmap_context);
	RDPSessionPicture picture = [self copyPictureInRect:CGRectMake(0, 0, width, height) undrawn:NO];
	CGImageRef image = nullptr;
	if (picture.buffer &&
	    (VTCreateCGImageFromCVPixelBuffer(picture.buffer, nullptr, &image) == noErr))
	{
		CGContextSaveGState(context);
		CGContextTranslateCTM(context, 0, size.height);
		CGContextScaleCTM(context, size.width / width, -size.height / height);
		CGContextTranslateCTM(context, picture.origin.x, picture.origin.y);
		for (UINT32 i = 0; i < picture.count; i++)
		{
			const RECTANGLE_16 *rect = &picture.rects[i];
			CGContextAddRect(context, CGRectMake(rect->left, rect->top, rect->right - rect->left,
			                                     rect->bottom - rect->top));
		}
		CGContextClip(context);
		CGContextTranslateCTM(context, 0, CGImageGetHeight(image));
		CGContextScaleCTM(context, 1.0, -1.0);
		CGContextDrawImage(
		    context, CGRectMake(0, 0, CGImageGetWidth(image), CGImageGetHeight(image)), image);
		CGContextRestoreGState(context);
	}
	CGImageRelease(image);
	RDPSessionPictureRelease(&picture);
}

- (UIImage *)getScreenshotWithSize:(CGSize)size
{
	NSAssert([self mfi]->bitmap_context != nil,
	         @"Screenshot requested while having no valid RDP drawing context");
	CGImageRef cgImage = CGBitmapContextCreateImage([self mfi]->bitmap_context);
	UIGraphicsBeginImageContext(size);
	CGContextTranslateCTM(UIGraphicsGetCurrentContext(), 0, size.height);
	CGContextScaleCTM(UIGraphicsGetCurrentContext(), 1.0, -1.0);
	CGContextDrawImage(UIGraphicsGetCurrentContext(), CGRectMake(0, 0, size.width, size.height),
	                   cgImage);
	[self drawPictureInContext:UIGraphicsGetCurrentContext() size:size];
	UIImage *viewImage = UIGraphicsGetImageFromCurrentImageContext();
	UIGraphicsEndImageContext();
	CGImageRelease(cgImage);
	return viewImage;
}

- (rdpSettings *)getSessionParams
{
	return _freerdp->context->settings;
}

- (NSString *)sessionName
{
	return _name;
}

@end

#pragma mark -
@implementation RDPSession (Private)

- (mfInfo *)mfi
{
	return MFI_FROM_INSTANCE(_freerdp);
}

// Blocks until rdp session finishes.
- (void)runSession
{
	NSAutoreleasePool *pool = [[NSAutoreleasePool alloc] init];
	// Run the session
	[self performSelectorOnMainThread:@selector(sessionWillConnect)
	                       withObject:nil
	                    waitUntilDone:YES];
	int result_code = ios_run_freerdp(_freerdp);
	[self mfi]->connection_state = TSXConnectionDisconnected;
	[self performSelectorOnMainThread:@selector(runSessionFinished:)
	                       withObject:[NSNumber numberWithInt:result_code]
	                    waitUntilDone:YES];
	[pool release];
}

// Main thread.
- (void)runSessionFinished:(NSNumber *)result
{
	int result_code = [result intValue];

	switch (result_code)
	{
		case MF_EXIT_CONN_CANCELED:
			[self sessionDidDisconnect];
			break;

		case MF_EXIT_LOGON_TIMEOUT:
		case MF_EXIT_CONN_FAILED:
			[self sessionDidFailToConnect:result_code];
			break;

		case MF_EXIT_SUCCESS:
		default:
			[self sessionDidDisconnect];
			break;
	}
}

#pragma mark -
#pragma mark Session management (main thread)

- (void)sessionWillConnect
{
	if ([[self delegate] respondsToSelector:@selector(sessionWillConnect:)])
		[[self delegate] sessionWillConnect:self];
}

- (void)sessionWillReconnect
{
	if ([[self delegate] respondsToSelector:@selector(sessionWillReconnect:)])
		[[self delegate] sessionWillReconnect:self];
}

- (void)sessionDidReconnect
{
	if ([[self delegate] respondsToSelector:@selector(sessionDidReconnect:)])
		[[self delegate] sessionDidReconnect:self];
}

- (void)sessionDidActivateDisplayControl
{
	if ([[self delegate] respondsToSelector:@selector(sessionDidActivateDisplayControl:)])
		[[self delegate] sessionDidActivateDisplayControl:self];
}

- (void)sessionDidConnect
{
	if ([[self delegate] respondsToSelector:@selector(sessionDidConnect:)])
		[[self delegate] sessionDidConnect:self];
}

- (void)sessionDidFailToConnect:(int)reason
{
	[[NSNotificationCenter defaultCenter]
	    postNotificationName:TSXSessionDidFailToConnectNotification
	                  object:self];

	if ([[self delegate] respondsToSelector:@selector(session:didFailToConnect:)])
		[[self delegate] session:self didFailToConnect:reason];
}

- (void)sessionDidDisconnect
{
	[[NSNotificationCenter defaultCenter] postNotificationName:TSXSessionDidDisconnectNotification
	                                                    object:self];

	if ([[self delegate] respondsToSelector:@selector(sessionDidDisconnect:)])
		[[self delegate] sessionDidDisconnect:self];
}

- (void)sessionBitmapContextWillChange
{
	if ([[self delegate] respondsToSelector:@selector(sessionBitmapContextWillChange:)])
		[[self delegate] sessionBitmapContextWillChange:self];
}

- (void)sessionBitmapContextDidChange
{
	if ([[self delegate] respondsToSelector:@selector(sessionBitmapContextDidChange:)])
		[[self delegate] sessionBitmapContextDidChange:self];
}

- (void)sessionNeedsPictureRedraw
{
	if ([[self delegate] respondsToSelector:@selector(sessionNeedsPictureRedraw:)])
		[[self delegate] sessionNeedsPictureRedraw:self];
}

- (void)sessionRequestsAuthenticationWithParams:(NSMutableDictionary *)params
{
	if ([[self delegate] respondsToSelector:@selector(session:requestsAuthenticationWithParams:)])
		[[self delegate] session:self requestsAuthenticationWithParams:params];
}

- (void)sessionVerifyCertificateWithParams:(NSMutableDictionary *)params
{
	if ([[self delegate] respondsToSelector:@selector(session:verifyCertificateWithParams:)])
		[[self delegate] session:self verifyCertificateWithParams:params];
}

- (void)sessionRequestsClipboardTextWithParams:(NSMutableDictionary *)params
{
	if ([[self delegate] respondsToSelector:@selector(session:requestsClipboardTextWithParams:)])
		[[self delegate] session:self requestsClipboardTextWithParams:params];
}

@end
