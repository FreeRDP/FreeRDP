//
//  RDPSessionToolbar.m
//  iFreeRDP
//
//  Created by byungho on 6/21/26.
//

#import "RDPSessionToolbar.h"
#import "RDPOverlayStyle.h"

// menu button position as a fraction of the movable area
static NSString *const kPositionKey = @"ui.session_toolbar_position";

static const CGFloat kButtonSize = 44.0;
static const CGFloat kPadding = 4.0; // between the capsule and its buttons
static const CGFloat kMargin = 10.0; // between the capsule and the safe area
static const NSTimeInterval kAnimationDuration = 0.25;

@implementation RDPSessionToolbar
{
	// subviews, retained by their superviews
	UIVisualEffectView *_background;
	UIView *_content;
	UIButton *_menu_button;
	UIButton *_keyboard_button;
	UIButton *_disconnect_button;

	BOOL _expanded;
	CGPoint _direction;
	CGPoint _anchor;
	CGFloat _obscured_height;
	CGPoint _drag_start_center;
}

@synthesize passthroughView = _passthroughView;

- (id)initWithTarget:(id)target
{
	const CGFloat size = kButtonSize + 2 * kPadding;
	self = [super initWithFrame:CGRectMake(0, 0, size, size)];
	if (self)
	{
		_background = RDPCreateGlassCapsuleView();
		[self addSubview:_background];
		_content = [[[UIView alloc] init] autorelease];
		[self addSubview:_content];

		_keyboard_button = [self addButton:@"keyboard"
		                             label:NSLocalizedString(@"Keyboard", @"Session toolbar button")
		                            target:target
		                            action:@selector(toggleKeyboard:)];
		_disconnect_button =
		    [self addButton:@"nosign"
		              label:NSLocalizedString(@"Disconnect", @"Session toolbar button")
		             target:target
		             action:@selector(disconnectSession:)];
		// added last, so the other buttons slide out from under it
		_menu_button = [self addButton:@"line.3.horizontal"
		                         label:NSLocalizedString(@"Menu", @"Session toolbar button")
		                        target:self
		                        action:@selector(toggleMenu:)];

		[self addGestureRecognizer:[[[UIPanGestureRecognizer alloc]
		                               initWithTarget:self
		                                       action:@selector(handlePan:)] autorelease]];

		// top right corner by default
		NSString *position = [[NSUserDefaults standardUserDefaults] stringForKey:kPositionKey];
		_anchor = position ? CGPointFromString(position) : CGPointMake(1.0, 0.0);
	}
	return self;
}

- (UIButton *)addButton:(NSString *)symbol
                  label:(NSString *)label
                 target:(id)target
                 action:(SEL)action
{
	UIButtonConfiguration *config = [UIButtonConfiguration plainButtonConfiguration];
	[config setImage:[UIImage systemImageNamed:symbol]];
	[config setPreferredSymbolConfigurationForImage:
	            [UIImageSymbolConfiguration configurationWithPointSize:18.0
	                                                            weight:UIImageSymbolWeightMedium]];
	[config setCornerStyle:UIButtonConfigurationCornerStyleCapsule];

	UIButton *btn = [UIButton buttonWithConfiguration:config primaryAction:nil];
	[btn setAccessibilityLabel:label];
	[btn setExclusiveTouch:YES];
	[btn addTarget:target action:action forControlEvents:UIControlEventTouchUpInside];

	// a selected button (keyboard shown) is drawn inverted
	[btn setConfigurationUpdateHandler:^(UIButton *button) {
		UIButtonConfiguration *updated = [[[button configuration] copy] autorelease];
		BOOL selected = [button isSelected];
		[[updated background]
		    setBackgroundColor:selected ? [UIColor labelColor] : [UIColor clearColor]];
		[updated setBaseForegroundColor:selected ? [UIColor systemBackgroundColor]
		                                         : [UIColor labelColor]];
		[button setConfiguration:updated];
	}];

	[_content addSubview:btn];
	return btn;
}

- (void)layoutSubviews
{
	[super layoutSubviews];

	[_background setFrame:[self bounds]];
	[_content setFrame:[self bounds]];
	RDPUpdateGlassCapsuleCorners(_background);

	// the menu button stays at the end the toolbar expands away from; collapsed buttons
	// hide underneath it
	const CGSize size = [self bounds].size;
	CGRect menuFrame =
	    CGRectMake(_direction.x < 0.0 ? size.width - kPadding - kButtonSize : kPadding,
	               _direction.y < 0.0 ? size.height - kPadding - kButtonSize : kPadding,
	               kButtonSize, kButtonSize);
	[_menu_button setFrame:menuFrame];

	NSArray *buttons = @[_keyboard_button, _disconnect_button];
	for (NSUInteger i = 0; i < [buttons count]; i++)
	{
		const CGFloat offset = _expanded ? (i + 1) * kButtonSize : 0.0;
		[buttons[i] setFrame:CGRectOffset(menuFrame, offset * _direction.x, offset * _direction.y)];
		[buttons[i] setAlpha:_expanded ? 1.0 : 0.0];
	}
}

// area the menu button's center can be placed in.
// on ios 27.1, it cover outside the safe area (except camera area)
- (CGRect)movableArea
{
	UIView *parent = [self superview];
	const CGFloat inset = kMargin + (kButtonSize + 2 * kPadding) * 0.5;
	UIEdgeInsets safe = [parent safeAreaInsets];
#if defined(__IPHONE_27_1) && (__IPHONE_OS_VERSION_MAX_ALLOWED >= __IPHONE_27_1)
	if (@available(iOS 27.1, *))
		safe.left = safe.right = 0.0;
#endif
	return UIEdgeInsetsInsetRect([parent bounds],
	                             UIEdgeInsetsMake(safe.top + inset, safe.left + inset,
	                                              safe.bottom + inset, safe.right + inset));
}

// frames of the regions covered by the camera (iOS 27.1+)
- (NSArray<NSValue *> *)occludedRegions
{
	NSMutableArray<NSValue *> *rects = [NSMutableArray array];
#if defined(__IPHONE_27_1) && (__IPHONE_OS_VERSION_MAX_ALLOWED >= __IPHONE_27_1)
	if (@available(iOS 27.1, *))
	{
		for (UIViewReservedRegion *region in [[self superview]
		         reservedRegionsOfKind:[UIViewReservedRegionKind occlusionRegionKind]])
			[rects addObject:[NSValue valueWithCGRect:[region frame]]];
	}
#endif
	return rects;
}

- (void)updatePositionAnimated:(BOOL)animated
{
	UIView *parent = [self superview];
	if (!parent)
		return;

	const CGFloat size = kButtonSize + 2 * kPadding;
	const CGRect bounds = [parent bounds];
	const UIEdgeInsets safe = [parent safeAreaInsets];
	CGRect area = [self movableArea];
	CGPoint menu = CGPointMake(CGRectGetMinX(area) + _anchor.x * area.size.width,
	                           CGRectGetMinY(area) + _anchor.y * area.size.height);

	// a region as tall as the screen (the camera side of a landscape iPhone) closes its band
	NSArray<NSValue *> *occluded = [self occludedRegions];
	for (NSValue *value in occluded)
	{
		const CGRect region = [value CGRectValue];
		if (CGRectGetHeight(region) < CGRectGetHeight(bounds))
			continue;
		if (CGRectGetMidX(region) < CGRectGetMidX(bounds))
			menu.x = MAX(menu.x, CGRectGetMaxX(region) + kMargin + size * 0.5);
		else
			menu.x = MIN(menu.x, CGRectGetMinX(region) - kMargin - size * 0.5);
	}

	// in a side band the rounded display corners are assumed no larger than the band
	CGFloat band = 0.0;
	if (menu.x < safe.left)
		band = safe.left;
	else if (menu.x > CGRectGetMaxX(bounds) - safe.right)
		band = safe.right;

	// expand along a band, otherwise towards the side with more room
	if (band > 0.0)
		_direction = CGPointMake(0.0, menu.y < CGRectGetMidY(bounds) ? 1.0 : -1.0);
	else
		_direction = CGPointMake(menu.x > CGRectGetMidX(bounds) ? -1.0 : 1.0, 0.0);

	const CGFloat extra = _expanded ? 2 * kButtonSize : 0.0;
	CGRect frame = CGRectMake(menu.x - size * 0.5, menu.y - size * 0.5,
	                          size + fabs(_direction.x) * extra, size + fabs(_direction.y) * extra);
	if (_direction.x < 0.0)
		frame.origin.x -= extra;
	if (_direction.y < 0.0)
		frame.origin.y -= extra;

	// stay above the keyboard; the anchor is kept, so the toolbar returns once it is gone
	const CGFloat top = MAX(safe.top, band) + kMargin;
	const CGFloat bottom =
	    CGRectGetMaxY(bounds) - MAX(MAX(safe.bottom, band), _obscured_height) - kMargin;
	frame.origin.y = MAX(MIN(frame.origin.y, bottom - frame.size.height), top);

	// move below the camera, or above it when there is no room
	for (NSValue *value in occluded)
	{
		const CGRect region = [value CGRectValue];
		if (!CGRectIntersectsRect(frame, region))
			continue;
		frame.origin.y = (CGRectGetMaxY(region) + frame.size.height <= bottom)
		                     ? CGRectGetMaxY(region)
		                     : CGRectGetMinY(region) - frame.size.height;
	}

	void (^update)(void) = ^{
		[self setFrame:frame];
		[self layoutIfNeeded];
	};
	if (animated)
		[UIView animateWithDuration:kAnimationDuration
		                      delay:0.0
		                    options:UIViewAnimationOptionBeginFromCurrentState
		                 animations:update
		                 completion:nil];
	else
		update();
}

- (void)setObscuredHeight:(CGFloat)height animated:(BOOL)animated
{
	_obscured_height = height;
	[self updatePositionAnimated:animated];
}

- (void)setKeyboardActive:(BOOL)active
{
	[_keyboard_button setSelected:active];
}

- (void)toggleMenu:(id)sender
{
	(void)sender;
	_expanded = !_expanded;
	[self updatePositionAnimated:YES];
}

- (void)handlePan:(UIPanGestureRecognizer *)gesture
{
	UIView *parent = [self superview];
	switch ([gesture state])
	{
		case UIGestureRecognizerStateBegan:
			_drag_start_center = [self center];
			break;

		case UIGestureRecognizerStateChanged:
		{
			CGPoint translation = [gesture translationInView:parent];
			[self setCenter:CGPointMake(_drag_start_center.x + translation.x,
			                            _drag_start_center.y + translation.y)];
			break;
		}

		case UIGestureRecognizerStateEnded:
		case UIGestureRecognizerStateCancelled:
		{
			// remember where the menu button was dropped and snap into the movable area
			CGRect area = [self movableArea];
			CGPoint menu = [self convertPoint:[_menu_button center] toView:parent];
			if (area.size.width > 0.0)
				_anchor.x = MIN(MAX((menu.x - CGRectGetMinX(area)) / area.size.width, 0.0), 1.0);
			if (area.size.height > 0.0)
				_anchor.y = MIN(MAX((menu.y - CGRectGetMinY(area)) / area.size.height, 0.0), 1.0);

			[[NSUserDefaults standardUserDefaults] setObject:NSStringFromCGPoint(_anchor)
			                                          forKey:kPositionKey];
			[self updatePositionAnimated:YES];
			break;
		}

		default:
			break;
	}
}

// check if this event is a trackpad or mouse event
- (BOOL)isPointerEvent:(UIEvent *)event
{
	return ([event type] == UIEventTypeHover) || ([event buttonMask] != 0);
}

- (UIView *)hitTest:(CGPoint)point withEvent:(UIEvent *)event
{
	if (event != nil && _passthroughView != nil && [self isPointerEvent:event])
	{
		CGPoint converted = [self convertPoint:point toView:_passthroughView];
		return [_passthroughView hitTest:converted withEvent:event];
	}

	return [super hitTest:point withEvent:event];
}

@end
