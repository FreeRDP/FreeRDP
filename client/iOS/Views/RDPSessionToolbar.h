//
//  RDPSessionToolbar.h
//  iFreeRDP
//
//  Created by byungho on 6/21/26.
//

#ifndef RDPSessionToolbar_h
#define RDPSessionToolbar_h

#import <UIKit/UIKit.h>

// Floating session toolbar: a menu button that expands into the keyboard and disconnect buttons.
@interface RDPSessionToolbar : UIView

@property(nonatomic, assign) UIView *passthroughView;

// the buttons send toggleKeyboard: and disconnectSession: to target
- (id)initWithTarget:(id)target;

// places the toolbar in its superview; call when the superview's layout changes
- (void)updatePositionAnimated:(BOOL)animated;

// keeps the toolbar above this height at the bottom of the superview (the keyboard)
- (void)setObscuredHeight:(CGFloat)height animated:(BOOL)animated;

// highlights the keyboard button while the keyboard is shown
- (void)setKeyboardActive:(BOOL)active;

@end

#endif /* RDPSessionToolbar_h */
