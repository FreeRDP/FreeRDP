/*
 RDP Session object

 Copyright 2013 Thincast Technologies GmbH, Authors: Martin Fleisz, Dorian Johnson

 This Source Code Form is subject to the terms of the Mozilla Public License, v. 2.0.
 If a copy of the MPL was not distributed with this file, You can obtain one at
 http://mozilla.org/MPL/2.0/.
 */

#import <Foundation/Foundation.h>
#import <UIKit/UIKit.h>
#import <CoreVideo/CoreVideo.h>

#include <freerdp/freerdp.h>
#include <freerdp/codec/region.h>

// forward declaration
@class RDPSession;
@class RDPCursor;
@class ComputerBookmark;
@class ConnectionParams;

// notification handler for session disconnect
extern NSString *TSXSessionDidDisconnectNotification;
extern NSString *TSXSessionDidFailToConnectNotification;

// parts of a decoded picture that the bitmap context does not have
typedef struct
{
	CVPixelBufferRef buffer; // nullptr if there is nothing to draw
	CGPoint origin;          // of the picture on the desktop
	RECTANGLE_16 *rects;     // relative to the picture
	UINT32 count;
} RDPSessionPicture;

void RDPSessionPictureRelease(RDPSessionPicture *picture);

// protocol for session notifications
@protocol RDPSessionDelegate <NSObject>
@optional
- (void)session:(RDPSession *)session didFailToConnect:(int)reason;
- (void)sessionWillConnect:(RDPSession *)session;
- (void)sessionDidConnect:(RDPSession *)session;
- (void)sessionWillDisconnect:(RDPSession *)session;
- (void)sessionDidDisconnect:(RDPSession *)session;
- (void)sessionWillReconnect:(RDPSession *)session;
- (void)sessionDidReconnect:(RDPSession *)session;
- (void)sessionDidActivateDisplayControl:(RDPSession *)session;
- (void)sessionBitmapContextWillChange:(RDPSession *)session;
- (void)sessionBitmapContextDidChange:(RDPSession *)session;
- (void)session:(RDPSession *)session needsRedrawInRect:(CGRect)rect;
- (void)sessionNeedsPictureRedraw:(RDPSession *)session;
- (void)session:(RDPSession *)session didSetRemoteCursor:(RDPCursor *)cursor;
- (void)session:(RDPSession *)session didMoveRemoteCursor:(CGPoint)position;
- (void)sessionDidHideRemoteCursor:(RDPSession *)session;
- (void)sessionDidSetDefaultRemoteCursor:(RDPSession *)session;
- (void)session:(RDPSession *)session didChangeRemoteClipboardText:(NSString *)text;
- (CGSize)sizeForFitScreenForSession:(RDPSession *)session;

- (void)session:(RDPSession *)session
    requestsAuthenticationWithParams:(NSMutableDictionary *)params;
- (void)session:(RDPSession *)session verifyCertificateWithParams:(NSMutableDictionary *)params;
- (void)session:(RDPSession *)session requestsClipboardTextWithParams:(NSMutableDictionary *)params;

@end

// rdp session
@interface RDPSession : NSObject
{
  @private
	freerdp *_freerdp;

	ComputerBookmark *_bookmark;

	ConnectionParams *_params;

	NSObject<RDPSessionDelegate> *_delegate;

	NSCondition *_ui_request_completed;

	NSString *_name;

	// flag if the session is suspended
	BOOL _suspended;

	// flag that specifies whether the RDP toolbar is visible
	BOOL _toolbar_visible;

	// the last decoded picture, set on the connection thread and drawn on the main thread
	NSLock *_picture_lock;
	CVPixelBufferRef _picture;
	CGPoint _picture_origin;
	REGION16 _picture_region; // where the picture replaces the bitmap context
	REGION16 _undrawn_region; // the part of it that the view has not drawn yet
}

@property(readonly) ConnectionParams *params;
@property(readonly) ComputerBookmark *bookmark;
@property(assign) id<RDPSessionDelegate> delegate;
@property(assign) BOOL toolbarVisible;
@property(readonly) CGContextRef bitmapContext;
@property(readonly) NSCondition *uiRequestCompleted;

// whether the view can draw decoded pictures, otherwise they go to the bitmap context
@property(assign) BOOL viewDrawsPictures;

// initialize a new session with the given bookmark
- (id)initWithBookmark:(ComputerBookmark *)bookmark;

#pragma mark - session control functions

// connect the session
- (void)connect;

// disconnect session
- (void)disconnect;

// suspends the session
- (void)suspend;

// resumes a previously suspended session
- (void)resume;

// returns YES if the session is started
- (BOOL)isSuspended;

// send input event to the server
- (void)sendInputEvent:(NSDictionary *)event;

// tell the server whether the local clipboard has text
- (void)sendClipboardHasText:(BOOL)hasText;

// ask the server to change the desktop size
- (void)sendMonitorLayoutWithSize:(CGSize)size;

// session needs a refresh of its view
- (void)setNeedsDisplayInRectAsValue:(NSValue *)rect_value;

// draw a decoded picture instead of the bitmap context, returns NO if that is not possible
- (BOOL)showPicture:(CVPixelBufferRef)picture
             origin:(CGPoint)origin
              rects:(const RECTANGLE_16 *)rects
              count:(UINT32)count;

// the bitmap context has all the content again
- (void)clearPicture;

// get what the picture replaces in a part of the desktop, and with undrawn also all that was not
// returned that way before; the caller releases the result
- (RDPSessionPicture)copyPictureInRect:(CGRect)rect undrawn:(BOOL)undrawn;

// handle cursor updated event
- (void)setRemoteCursor:(RDPCursor *)cursor;
- (void)setRemoteCursorPositionValue:(NSValue *)positionValue;
- (void)hideRemoteCursor;
- (void)setDefaultRemoteCursor;

// handle text copied on the server
- (void)setRemoteClipboardText:(NSString *)text;

// get a small session screenshot
- (UIImage *)getScreenshotWithSize:(CGSize)size;

// returns the session's current parameters
- (rdpSettings *)getSessionParams;

// returns the session's name (usually the label of the bookmark the session was created with)
- (NSString *)sessionName;

@end
