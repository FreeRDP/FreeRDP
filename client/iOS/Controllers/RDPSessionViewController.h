/*
 RDP Session View Controller

 Copyright 2013 Thincast Technologies GmbH, Author: Martin Fleisz

 This Source Code Form is subject to the terms of the Mozilla Public License, v. 2.0.
 If a copy of the MPL was not distributed with this file, You can obtain one at
 http://mozilla.org/MPL/2.0/.
 */

#import <UIKit/UIKit.h>
#import "RDPSession.h"
#import "RDPKeyboard.h"
#import "RDPSessionView.h"
#import "RDPCursor.h"
#import "AdvancedKeyboardView.h"
#import "RDPKeyboardToolbarView.h"

@class RDPSessionToolbar;

typedef enum
{
	RDPScrollAxisUndecided,
	RDPScrollAxisVertical,
	RDPScrollAxisHorizontal
} RDPScrollAxis;

@interface RDPSessionViewController
    : UIViewController <RDPSessionDelegate, AdvancedKeyboardDelegate, RDPKeyboardDelegate,
                        UIScrollViewDelegate, UITextFieldDelegate, UIGestureRecognizerDelegate,
                        UIPointerInteractionDelegate>
{
	// scrollview that hosts the rdp session view
	IBOutlet UIScrollView *_session_scrollview;

	// rdp session view
	IBOutlet RDPSessionView *_session_view;

	// rdp session toolbar
	RDPSessionToolbar *_session_toolbar;
	BOOL _session_toolbar_visible;

	// dummy text field used to display the keyboard
	IBOutlet UITextField *_dummy_textfield;

	// dummy text field that has already been sent to the remote session
	NSString *_sent_text;

	// connecting view and the controls within that view
	IBOutlet UIView *_connecting_view;
	IBOutlet UILabel *_lbl_connecting;
	IBOutlet UIActivityIndicatorView *_connecting_indicator_view;
	IBOutlet UIButton *_cancel_connect_button;

	// extended keyboard toolbar
	RDPKeyboardToolbarView *_keyboard_toolbar;

	// rdp session
	RDPSession *_session;
	BOOL _session_initilized;

	// keyboard extension view
	AdvancedKeyboardView *_advanced_keyboard_view;

	// height of the system keyboard per orientation
	CGFloat _keyboard_height_portrait;
	CGFloat _keyboard_height_landscape;
	CGSize _last_session_viewport_size;

	// iphone duo: the session also fills the home indicator area in portrait
	BOOL _has_hinge;
	// iphone duo: unfolded (hinge partially or fully open)
	BOOL _hinge_open;

	// sent but not applied by the server yet
	CGSize _requested_remote_size;

	CGPoint _prev_long_press_position;
	CGPoint _cursor_view_position;
	CGPoint _last_mouse_pan_location;
	BOOL _has_cursor_view_position;
	BOOL _has_user_moved_cursor;
	BOOL _mouse_pan_active;
	BOOL _long_press_active;
	BOOL _mouse_drag_active;
	BOOL _pointer_is_indirect;

	// last local clipboard change already sent to the server
	NSInteger _pasteboard_change_count;

	// keeps the session running for a moment when app switched background
	UIBackgroundTaskIdentifier _background_task;

	// parts of wheel units that are not sent yet, and the direction the current scroll is kept to
	CGPoint _scroll_remainder;
	RDPScrollAxis _scroll_axis;

	// after the fingers left the trackpad the content keeps moving, in points per second
	CADisplayLink *_scroll_link;
	CGPoint _scroll_velocity;
	CGPoint _scroll_start_position;
}

- (id)initWithNibName:(NSString *)nibNameOrNil
               bundle:(NSBundle *)nibBundleOrNil
              session:(RDPSession *)session;

@end
