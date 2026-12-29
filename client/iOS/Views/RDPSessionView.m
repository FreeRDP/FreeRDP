/*
 RDP Session View

 Copyright 2013 Thincast Technologies GmbH, Author: Martin Fleisz

 This Source Code Form is subject to the terms of the Mozilla Public License, v. 2.0.
 If a copy of the MPL was not distributed with this file, You can obtain one at
 http://mozilla.org/MPL/2.0/.
 */

#import "RDPSessionView.h"
#import "RDPCursor.h"
#import "RDPKeyboard.h"

#include <winpr/wtypes.h>
#include <freerdp/locale/keyboard.h>

#import <CoreVideo/CoreVideo.h>
#import <Metal/Metal.h>
#import <QuartzCore/CAMetalLayer.h>

@class RDPSessionView;

@interface RDPSessionDisplayLinkTarget : NSObject
{
	RDPSessionView *_view;
}
- (id)initWithView:(RDPSessionView *)view;
- (void)displayLinkDidFire:(CADisplayLink *)displayLink;
- (void)clearView;
@end

@interface RDPSessionView ()
{
	id<MTLDevice> _metalDevice;
	id<MTLCommandQueue> _commandQueue;
	id<MTLRenderPipelineState> _pipelineState;
	id<MTLRenderPipelineState> _picturePipelineState;
	CVMetalTextureCacheRef _pictureTextureCache;
	id<MTLCommandBuffer> _lastCommandBuffer;
	id<MTLTexture> _desktopTexture;
	CADisplayLink *_displayLink;
	RDPSessionDisplayLinkTarget *_displayLinkTarget;
	CGRect _pendingDirtyRect;
	BOOL _hasPendingDirtyRect;
	BOOL _hasPendingPicture;
	CGSize _drawableSize;
	UIImageView *_cursorImageView;
	CGPoint _cursorPosition;
	CGPoint _cursorHotspot;
	NSMutableSet<NSNumber *> *_downKeys; // hardware keys sent down and not yet up
	NSTimer *_repeatTimer;
	int _repeatVK;
}

- (void)configureMetal;
- (void)configureDesktopTexture;
- (void)scheduleRender;
- (BOOL)encodePicture:(const RDPSessionPicture *)picture
        commandBuffer:(id<MTLCommandBuffer>)commandBuffer;
- (void)renderDisplayLink:(CADisplayLink *)displayLink;
@end

@implementation RDPSessionDisplayLinkTarget

- (id)initWithView:(RDPSessionView *)view
{
	self = [super init];
	if (self)
		_view = view;
	return self;
}

- (void)displayLinkDidFire:(CADisplayLink *)displayLink
{
	[_view renderDisplayLink:displayLink];
}

- (void)clearView
{
	_view = nil;
}

@end

@implementation RDPSessionView

+ (Class)layerClass
{
	return [CAMetalLayer class];
}

- (void)setSession:(RDPSession *)session
{
	_session = session;
	[_session setViewDrawsPictures:(_picturePipelineState != nil)];
	[self configureDesktopTexture];
	[self setNeedsDisplayInRemoteRect:[self bounds]];
}

- (void)awakeFromNib
{
	[super awakeFromNib];
	// The view is kept at the remote desktop's native size. UIScrollView applies
	// the final device-size transform without creating a Retina-sized drawable.
	[self setContentScaleFactor:1.0f];
	[self setOpaque:YES];
	[self setBackgroundColor:[UIColor blackColor]];
	[self setClipsToBounds:YES];
	_session = nil;
	_pendingDirtyRect = CGRectNull;
	_hasPendingDirtyRect = NO;
	_hasPendingPicture = NO;
	_drawableSize = CGSizeZero;
	_cursorPosition = CGPointZero;
	_cursorHotspot = CGPointZero;
	_downKeys = [[NSMutableSet alloc] init];
	_cursorImageView = [[UIImageView alloc] initWithFrame:CGRectZero];
	[_cursorImageView setUserInteractionEnabled:NO];
	[_cursorImageView setContentMode:UIViewContentModeTopLeft];
	[[_cursorImageView layer] setMagnificationFilter:kCAFilterNearest];
	[[_cursorImageView layer] setMinificationFilter:kCAFilterNearest];
	[_cursorImageView setHidden:YES];
	[self addSubview:_cursorImageView];
	[self configureMetal];
}

- (void)updateRemoteCursorFrame
{
	UIImage *image = [_cursorImageView image];
	if (!image)
		return;

	[_cursorImageView setFrame:CGRectMake(_cursorPosition.x - _cursorHotspot.x,
	                                      _cursorPosition.y - _cursorHotspot.y, [image size].width,
	                                      [image size].height)];
	[self bringSubviewToFront:_cursorImageView];
}

- (void)setRemoteCursor:(RDPCursor *)cursor
{
	if (!cursor || ![cursor image])
	{
		[self hideRemoteCursor];
		return;
	}

	_cursorHotspot = [cursor hotspot];
	[_cursorImageView setImage:[cursor image]];
	[_cursorImageView setHidden:NO];
	[self updateRemoteCursorFrame];
}

- (void)setRemoteCursorPosition:(CGPoint)position
{
	_cursorPosition = position;
	[self updateRemoteCursorFrame];
}

- (void)showRemoteCursor
{
	if ([_cursorImageView image])
		[_cursorImageView setHidden:NO];
}

- (void)hideRemoteCursor
{
	[_cursorImageView setHidden:YES];
}

- (void)setDefaultRemoteCursor
{
	[self setRemoteCursor:[RDPCursor defaultCursor]];
}

- (void)configureMetal
{
	_metalDevice = [MTLCreateSystemDefaultDevice() retain];
	if (!_metalDevice)
		return;

	CAMetalLayer *metalLayer = (CAMetalLayer *)[self layer];
	[metalLayer setDevice:_metalDevice];
	[metalLayer setPixelFormat:MTLPixelFormatBGRA8Unorm];
	[metalLayer setFramebufferOnly:YES];
	[metalLayer setOpaque:YES];
	[metalLayer setContentsScale:1.0f];

	_commandQueue = [_metalDevice newCommandQueue];
	NSString *shaderSource =
	    @"#include <metal_stdlib>\n"
	     "using namespace metal;\n"
	     "struct VertexOut { float4 position [[position]]; float2 texCoord; };\n"
	     "vertex VertexOut desktopVertex(uint vertexID [[vertex_id]]) {\n"
	     "  const float2 positions[4] = { float2(-1.0, 1.0), float2(-1.0, -1.0), "
	     "float2(1.0, 1.0), float2(1.0, -1.0) };\n"
	     "  const float2 texCoords[4] = { float2(0.0, 0.0), float2(0.0, 1.0), "
	     "float2(1.0, 0.0), float2(1.0, 1.0) };\n"
	     "  VertexOut out; out.position = float4(positions[vertexID], 0.0, 1.0); "
	     "out.texCoord = texCoords[vertexID]; return out;\n"
	     "}\n"
	     "fragment float4 desktopFragment(VertexOut in [[stage_in]], "
	     "texture2d<float> desktop [[texture(0)]]) {\n"
	     "  constexpr sampler textureSampler(address::clamp_to_edge, filter::linear);\n"
	     "  float4 color = desktop.sample(textureSampler, in.texCoord);\n"
	     "  return float4(color.rgb, 1.0);\n"
	     "}\n"
	     // Parts of a 4:2:0 picture at 1:1 on the desktop texture, converted like FreeRDP does it:
	     // BT.709, full range, one chroma sample for 2x2 pixels.
	     // target: the origin of the picture on the desktop, the size of the desktop
	     "vertex float4 pictureVertex(uint vertexID [[vertex_id]], "
	     "uint instanceID [[instance_id]], constant ushort4 *rects [[buffer(0)]], "
	     "constant float4 &target [[buffer(1)]]) {\n"
	     "  float4 rect = float4(rects[instanceID]);\n"
	     "  float2 corner = float2((vertexID & 2) ? rect.z : rect.x, "
	     "(vertexID & 1) ? rect.w : rect.y);\n"
	     "  float2 position = (target.xy + corner) / target.zw * 2.0 - 1.0;\n"
	     "  return float4(position.x, -position.y, 0.0, 1.0);\n"
	     "}\n"
	     "fragment float4 pictureFragment(float4 position [[position]], "
	     "constant float4 &target [[buffer(1)]], "
	     "texture2d<float, access::read> luma [[texture(0)]], "
	     "texture2d<float, access::read> chroma [[texture(1)]]) {\n"
	     "  uint2 pixel = uint2(position.xy - target.xy);\n"
	     "  float y = luma.read(pixel).r;\n"
	     "  float2 uv = chroma.read(pixel / 2).rg - 128.0 / 255.0;\n"
	     "  float3 color = float3(y + 1.5748 * uv.y, y - 0.1873 * uv.x - 0.4681 * uv.y, "
	     "y + 1.8556 * uv.x);\n"
	     "  return float4(saturate(color), 1.0);\n"
	     "}\n";

	NSError *error = nil;
	id<MTLLibrary> library = [_metalDevice newLibraryWithSource:shaderSource
	                                                    options:nil
	                                                      error:&error];
	if (!library)
	{
		NSLog(@"Failed to create iFreeRDP Metal shader library: %@", error);
		return;
	}

	id<MTLFunction> vertexFunction = [library newFunctionWithName:@"desktopVertex"];
	id<MTLFunction> fragmentFunction = [library newFunctionWithName:@"desktopFragment"];
	MTLRenderPipelineDescriptor *descriptor =
	    [[[MTLRenderPipelineDescriptor alloc] init] autorelease];
	[descriptor setVertexFunction:vertexFunction];
	[descriptor setFragmentFunction:fragmentFunction];
	[[descriptor colorAttachments][0] setPixelFormat:MTLPixelFormatBGRA8Unorm];
	_pipelineState = [_metalDevice newRenderPipelineStateWithDescriptor:descriptor error:&error];
	[vertexFunction release];
	[fragmentFunction release];

	if (!_pipelineState)
	{
		NSLog(@"Failed to create iFreeRDP Metal pipeline: %@", error);
		[library release];
		return;
	}

	// Without this one the session converts the pictures itself.
	vertexFunction = [library newFunctionWithName:@"pictureVertex"];
	fragmentFunction = [library newFunctionWithName:@"pictureFragment"];
	[descriptor setVertexFunction:vertexFunction];
	[descriptor setFragmentFunction:fragmentFunction];
	if (CVMetalTextureCacheCreate(kCFAllocatorDefault, nullptr, _metalDevice, nullptr,
	                              &_pictureTextureCache) == kCVReturnSuccess)
		_picturePipelineState = [_metalDevice newRenderPipelineStateWithDescriptor:descriptor
		                                                                     error:&error];
	if (!_picturePipelineState)
		NSLog(@"Failed to create iFreeRDP Metal picture pipeline: %@", error);
	[vertexFunction release];
	[fragmentFunction release];
	[library release];

	_displayLinkTarget = [[RDPSessionDisplayLinkTarget alloc] initWithView:self];
	_displayLink = [[CADisplayLink displayLinkWithTarget:_displayLinkTarget
	                                            selector:@selector(displayLinkDidFire:)] retain];
	[_displayLink setPreferredFramesPerSecond:60];
	[_displayLink setPaused:YES];
	[_displayLink addToRunLoop:[NSRunLoop mainRunLoop] forMode:NSRunLoopCommonModes];
}

- (void)configureDesktopTexture
{
	[_desktopTexture release];
	_desktopTexture = nil;

	CGContextRef bitmapContext = (_session != nil) ? [_session bitmapContext] : nil;
	if (!_metalDevice || !bitmapContext)
		return;

	NSUInteger width = CGBitmapContextGetWidth(bitmapContext);
	NSUInteger height = CGBitmapContextGetHeight(bitmapContext);
	if ((width == 0) || (height == 0))
		return;

	MTLTextureDescriptor *descriptor =
	    [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
	                                                       width:width
	                                                      height:height
	                                                   mipmapped:NO];
	[descriptor setUsage:MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget];
	[descriptor setStorageMode:MTLStorageModeShared];
	_desktopTexture = [_metalDevice newTextureWithDescriptor:descriptor];
}

- (void)prepareForBitmapContextChange
{
	[_displayLink setPaused:YES];
	_hasPendingPicture = NO;
	_hasPendingDirtyRect = NO;
	_pendingDirtyRect = CGRectNull;
	[_desktopTexture release];
	_desktopTexture = nil;
}

- (void)setNeedsDisplayInRemoteRect:(CGRect)rect
{
	if (!_desktopTexture || CGRectIsNull(rect) || CGRectIsEmpty(rect))
		return;

	CGRect textureBounds = CGRectMake(0.0, 0.0, [_desktopTexture width], [_desktopTexture height]);
	rect = CGRectIntersection(CGRectIntegral(rect), textureBounds);
	if (CGRectIsNull(rect) || CGRectIsEmpty(rect))
		return;

	_pendingDirtyRect = _hasPendingDirtyRect ? CGRectUnion(_pendingDirtyRect, rect) : rect;
	_hasPendingDirtyRect = YES;
	[self scheduleRender];
}

- (void)setNeedsDisplayForPicture
{
	if (!_desktopTexture)
		return;

	_hasPendingPicture = YES;
	[self scheduleRender];
}

- (void)scheduleRender
{
	if ([self window] && _displayLink && (_hasPendingDirtyRect || _hasPendingPicture))
		[_displayLink setPaused:NO];
}

- (void)willMoveToWindow:(UIWindow *)newWindow
{
	if (newWindow == nil)
		[self releaseKeys];
	[super willMoveToWindow:newWindow];
}

- (void)didMoveToWindow
{
	[super didMoveToWindow];
	[self scheduleRender];
}

- (void)layoutSubviews
{
	[super layoutSubviews];
	CAMetalLayer *metalLayer = (CAMetalLayer *)[self layer];
	CGSize size = [self bounds].size;
	CGSize drawableSize = CGSizeMake(MAX(1.0, size.width), MAX(1.0, size.height));
	if (CGSizeEqualToSize(drawableSize, _drawableSize))
		return;

	_drawableSize = drawableSize;
	[metalLayer setDrawableSize:drawableSize];

	if (_desktopTexture)
		[self setNeedsDisplayInRemoteRect:CGRectMake(0, 0, [_desktopTexture width],
		                                             [_desktopTexture height])];
}

// Draw parts of a decoded picture to the desktop texture, straight from the decoder's memory.
- (BOOL)encodePicture:(const RDPSessionPicture *)picture
        commandBuffer:(id<MTLCommandBuffer>)commandBuffer
{
	const MTLPixelFormat formats[2] = { MTLPixelFormatR8Unorm, MTLPixelFormatRG8Unorm };
	CVMetalTextureRef planes[2] = WINPR_C_ARRAY_INIT;
	id<MTLTexture> textures[2] = { nil, nil };
	for (size_t i = 0; i < ARRAYSIZE(planes); i++)
	{
		const CVReturn status = CVMetalTextureCacheCreateTextureFromImage(
		    kCFAllocatorDefault, _pictureTextureCache, picture->buffer, nullptr, formats[i],
		    CVPixelBufferGetWidthOfPlane(picture->buffer, i),
		    CVPixelBufferGetHeightOfPlane(picture->buffer, i), i, &planes[i]);
		if ((status == kCVReturnSuccess) && planes[i])
			textures[i] = CVMetalTextureGetTexture(planes[i]);
	}

	id<MTLBuffer> rects =
	    [[_metalDevice newBufferWithBytes:picture->rects
	                               length:picture->count * sizeof(RECTANGLE_16)
	                              options:MTLResourceStorageModeShared] autorelease];
	id<MTLRenderCommandEncoder> encoder = nil;
	if (textures[0] && textures[1] && rects)
	{
		MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
		[[pass colorAttachments][0] setTexture:_desktopTexture];
		[[pass colorAttachments][0] setLoadAction:MTLLoadActionLoad];
		[[pass colorAttachments][0] setStoreAction:MTLStoreActionStore];
		encoder = [commandBuffer renderCommandEncoderWithDescriptor:pass];
	}

	if (encoder)
	{
		const float target[4] = { (float)picture->origin.x, (float)picture->origin.y,
		                          (float)[_desktopTexture width], (float)[_desktopTexture height] };
		[encoder setRenderPipelineState:_picturePipelineState];
		[encoder setVertexBuffer:rects offset:0 atIndex:0];
		[encoder setVertexBytes:target length:sizeof(target) atIndex:1];
		[encoder setFragmentBytes:target length:sizeof(target) atIndex:1];
		[encoder setFragmentTexture:textures[0] atIndex:0];
		[encoder setFragmentTexture:textures[1] atIndex:1];
		[encoder drawPrimitives:MTLPrimitiveTypeTriangleStrip
		            vertexStart:0
		            vertexCount:4
		          instanceCount:picture->count];
		[encoder endEncoding];
	}

	// The decoder must not reuse the memory before the GPU has read it.
	CVMetalTextureRef luma = planes[0];
	CVMetalTextureRef chroma = planes[1];
	CVPixelBufferRef buffer = CVPixelBufferRetain(picture->buffer);
	[commandBuffer addCompletedHandler:^(id<MTLCommandBuffer> completed) {
		(void)completed;
		if (luma)
			CFRelease(luma);
		if (chroma)
			CFRelease(chroma);
		CVPixelBufferRelease(buffer);
	}];
	CVMetalTextureCacheFlush(_pictureTextureCache, 0);
	return encoder != nil;
}

- (void)renderDisplayLink:(CADisplayLink *)displayLink
{
	(void)displayLink;
	if ((!_hasPendingDirtyRect && !_hasPendingPicture) || !_desktopTexture || !_pipelineState)
	{
		[_displayLink setPaused:YES];
		return;
	}

	// The upload below must not change the desktop texture while the GPU reads it: where a picture
	// is shown, the bitmap context is out of date. Try again with the next refresh.
	if (_lastCommandBuffer && ([_lastCommandBuffer status] < MTLCommandBufferStatusCompleted))
		return;

	CGContextRef bitmapContext = (_session != nil) ? [_session bitmapContext] : nil;
	BYTE *source = bitmapContext ? CGBitmapContextGetData(bitmapContext) : nullptr;
	if (!source)
	{
		[_displayLink setPaused:YES];
		return;
	}

	id<CAMetalDrawable> drawable = [(CAMetalLayer *)[self layer] nextDrawable];
	id<MTLCommandBuffer> commandBuffer = drawable ? [_commandQueue commandBuffer] : nil;
	if (!commandBuffer)
	{
		[_displayLink setPaused:YES];
		return;
	}

	const BOOL hasDirtyRect = _hasPendingDirtyRect;
	CGRect dirtyRect = _pendingDirtyRect;
	_pendingDirtyRect = CGRectNull;
	_hasPendingDirtyRect = NO;
	_hasPendingPicture = NO;

	// Get the picture first: if the session updates the bitmap context after this, it also
	// requests another redraw.
	RDPSessionPicture picture = [_session copyPictureInRect:dirtyRect undrawn:YES];
	if (hasDirtyRect)
	{
		NSUInteger x = (NSUInteger)CGRectGetMinX(dirtyRect);
		NSUInteger y = (NSUInteger)CGRectGetMinY(dirtyRect);
		NSUInteger width = (NSUInteger)CGRectGetWidth(dirtyRect);
		NSUInteger height = (NSUInteger)CGRectGetHeight(dirtyRect);
		NSUInteger bytesPerRow = CGBitmapContextGetBytesPerRow(bitmapContext);
		const NSUInteger bytesPerPixel = 4;
		MTLRegion region = MTLRegionMake2D(x, y, width, height);
		[_desktopTexture replaceRegion:region
		                   mipmapLevel:0
		                     withBytes:source + (y * bytesPerRow) + (x * bytesPerPixel)
		                   bytesPerRow:bytesPerRow];
	}
	if (picture.buffer && ![self encodePicture:&picture commandBuffer:commandBuffer])
	{
		NSLog(@"Failed to draw a decoded picture with Metal");
		// from the next picture on they go to the bitmap context
		[_session setViewDrawsPictures:NO];
	}
	RDPSessionPictureRelease(&picture);

	MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
	[[pass colorAttachments][0] setTexture:[drawable texture]];
	[[pass colorAttachments][0] setLoadAction:MTLLoadActionClear];
	[[pass colorAttachments][0] setStoreAction:MTLStoreActionStore];
	[[pass colorAttachments][0] setClearColor:MTLClearColorMake(0.0, 0.0, 0.0, 1.0)];

	id<MTLRenderCommandEncoder> encoder = [commandBuffer renderCommandEncoderWithDescriptor:pass];
	[encoder setRenderPipelineState:_pipelineState];
	[encoder setFragmentTexture:_desktopTexture atIndex:0];
	[encoder drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
	[encoder endEncoding];
	[commandBuffer presentDrawable:drawable];
	[commandBuffer commit];
	[_lastCommandBuffer release];
	_lastCommandBuffer = [commandBuffer retain];

	[_displayLink setPaused:YES];
}

static int VKFromHIDUsage(UIKeyboardHIDUsage usage)
{
	if (usage >= UIKeyboardHIDUsageKeyboardA && usage <= UIKeyboardHIDUsageKeyboardZ)
		return VK_KEY_A + WINPR_ASSERTING_INT_CAST(int, usage - UIKeyboardHIDUsageKeyboardA);
	if (usage >= UIKeyboardHIDUsageKeyboard1 && usage <= UIKeyboardHIDUsageKeyboard9)
		return VK_KEY_1 + WINPR_ASSERTING_INT_CAST(int, usage - UIKeyboardHIDUsageKeyboard1);
	if (usage >= UIKeyboardHIDUsageKeyboardF1 && usage <= UIKeyboardHIDUsageKeyboardF12)
		return VK_F1 + WINPR_ASSERTING_INT_CAST(int, usage - UIKeyboardHIDUsageKeyboardF1);

	switch (usage)
	{
		case UIKeyboardHIDUsageKeyboard0:
			return VK_KEY_0;
		case UIKeyboardHIDUsageKeyboardReturnOrEnter:
			return VK_RETURN;
		case UIKeyboardHIDUsageKeyboardEscape:
			return VK_ESCAPE;
		case UIKeyboardHIDUsageKeyboardDeleteOrBackspace:
			return VK_BACK;
		case UIKeyboardHIDUsageKeyboardTab:
			return VK_TAB;
		case UIKeyboardHIDUsageKeyboardSpacebar:
			return VK_SPACE;
		case UIKeyboardHIDUsageKeyboardHyphen:
			return VK_OEM_MINUS;
		case UIKeyboardHIDUsageKeyboardEqualSign:
			return VK_OEM_PLUS;
		case UIKeyboardHIDUsageKeyboardOpenBracket:
			return VK_OEM_4;
		case UIKeyboardHIDUsageKeyboardCloseBracket:
			return VK_OEM_6;
		case UIKeyboardHIDUsageKeyboardBackslash:
			return VK_OEM_5;
		case UIKeyboardHIDUsageKeyboardSemicolon:
			return VK_OEM_1;
		case UIKeyboardHIDUsageKeyboardQuote:
			return VK_OEM_7;
		case UIKeyboardHIDUsageKeyboardGraveAccentAndTilde:
			return VK_OEM_3;
		case UIKeyboardHIDUsageKeyboardComma:
			return VK_OEM_COMMA;
		case UIKeyboardHIDUsageKeyboardPeriod:
			return VK_OEM_PERIOD;
		case UIKeyboardHIDUsageKeyboardSlash:
			return VK_OEM_2;
		case UIKeyboardHIDUsageKeyboardCapsLock:
			return VK_CAPITAL;
		case UIKeyboardHIDUsageKeyboardRightArrow:
			return VK_RIGHT | KBDEXT;
		case UIKeyboardHIDUsageKeyboardLeftArrow:
			return VK_LEFT | KBDEXT;
		case UIKeyboardHIDUsageKeyboardDownArrow:
			return VK_DOWN | KBDEXT;
		case UIKeyboardHIDUsageKeyboardUpArrow:
			return VK_UP | KBDEXT;
		case UIKeyboardHIDUsageKeyboardInsert:
			return VK_INSERT | KBDEXT;
		case UIKeyboardHIDUsageKeyboardHome:
			return VK_HOME | KBDEXT;
		case UIKeyboardHIDUsageKeyboardPageUp:
			return VK_PRIOR | KBDEXT;
		case UIKeyboardHIDUsageKeyboardDeleteForward:
			return VK_DELETE | KBDEXT;
		case UIKeyboardHIDUsageKeyboardEnd:
			return VK_END | KBDEXT;
		case UIKeyboardHIDUsageKeyboardPageDown:
			return VK_NEXT | KBDEXT;
		case UIKeyboardHIDUsageKeyboardLeftControl:
			return VK_LCONTROL;
		case UIKeyboardHIDUsageKeyboardLeftShift:
			return VK_LSHIFT;
		case UIKeyboardHIDUsageKeyboardLeftAlt:
			return VK_LMENU;
		case UIKeyboardHIDUsageKeyboardLeftGUI:
			return VK_LWIN | KBDEXT;
		case UIKeyboardHIDUsageKeyboardRightControl:
			return VK_RCONTROL | KBDEXT;
		case UIKeyboardHIDUsageKeyboardRightShift:
			return VK_RSHIFT;
		case UIKeyboardHIDUsageKeyboardRightAlt:
			return VK_RMENU | KBDEXT;
		case UIKeyboardHIDUsageKeyboardRightGUI:
			return VK_RWIN | KBDEXT;
		default:
			return 0;
	}
}

static BOOL IsModifierHIDUsage(UIKeyboardHIDUsage usage)
{
	return (usage >= UIKeyboardHIDUsageKeyboardLeftControl &&
	        usage <= UIKeyboardHIDUsageKeyboardRightGUI) ||
	       usage == UIKeyboardHIDUsageKeyboardCapsLock;
}

- (BOOL)canBecomeFirstResponder
{
	return _hardwareKeyboardActive;
}

- (BOOL)resignFirstResponder
{
	[self releaseKeys];
	return [super resignFirstResponder];
}

- (void)setHardwareKeyboardActive:(BOOL)active
{
	_hardwareKeyboardActive = active;
	if (!active)
		[self releaseKeys];
}

// iOS does not repeat a held key, so repeat the last
// pressed non modifier key like a local keyboard does
- (void)stopRepeat
{
	[_repeatTimer invalidate];
	[_repeatTimer release];
	_repeatTimer = nil;
	_repeatVK = 0;
}

- (void)repeatTimerFired:(NSTimer *)timer
{
	(void)timer;
	[[RDPKeyboard getSharedRDPKeyboard] sendVirtualKey:_repeatVK up:NO repeat:YES];
}

- (void)startRepeatForVK:(int)vk
{
	[self stopRepeat];
	_repeatVK = vk;
	_repeatTimer = [[NSTimer timerWithTimeInterval:RDPKeyRepeatInterval
	                                        target:self
	                                      selector:@selector(repeatTimerFired:)
	                                      userInfo:nil
	                                       repeats:YES] retain];
	[_repeatTimer setFireDate:[NSDate dateWithTimeIntervalSinceNow:RDPKeyRepeatDelay]];
	[[NSRunLoop currentRunLoop] addTimer:_repeatTimer forMode:NSRunLoopCommonModes];
}

// release every key still down on the remote (focus lost, presses cancelled, ...)
- (void)releaseKeys
{
	[self stopRepeat];
	for (NSNumber *vk in _downKeys)
		[[RDPKeyboard getSharedRDPKeyboard] sendVirtualKey:[vk intValue] up:YES];
	[_downKeys removeAllObjects];
}

- (void)handlePresses:(NSSet<UIPress *> *)presses up:(BOOL)up
{
	RDPKeyboard *keyboard = [RDPKeyboard getSharedRDPKeyboard];
	for (UIPress *press in presses)
	{
		UIKey *key = press.key;
		int vk = (key != nil) ? VKFromHIDUsage(key.keyCode) : 0;
		if (vk == 0)
			continue;

		if (up)
		{
			if (vk == _repeatVK)
				[self stopRepeat];
			[_downKeys removeObject:@(vk)];
		}
		else
		{
			[_downKeys addObject:@(vk)];
			if (!IsModifierHIDUsage(key.keyCode))
				[self startRepeatForVK:vk];
		}
		[keyboard sendVirtualKey:vk up:up];
	}
}

- (void)pressesBegan:(NSSet<UIPress *> *)presses withEvent:(UIPressesEvent *)event
{
	if (_hardwareKeyboardActive)
		[self handlePresses:presses up:NO];
	else
		[super pressesBegan:presses withEvent:event];
}

- (void)pressesEnded:(NSSet<UIPress *> *)presses withEvent:(UIPressesEvent *)event
{
	if (_hardwareKeyboardActive)
		[self handlePresses:presses up:YES];
	else
		[super pressesEnded:presses withEvent:event];
}

- (void)pressesCancelled:(NSSet<UIPress *> *)presses withEvent:(UIPressesEvent *)event
{
	if (_hardwareKeyboardActive)
		[self handlePresses:presses up:YES];
	else
		[super pressesCancelled:presses withEvent:event];
}

- (void)dealloc
{
	[self stopRepeat];
	[_downKeys release];
	[_displayLinkTarget clearView];
	[_displayLink invalidate];
	[_displayLink release];
	[_displayLinkTarget release];
	[_desktopTexture release];
	[_lastCommandBuffer release];
	[_picturePipelineState release];
	if (_pictureTextureCache)
		CFRelease(_pictureTextureCache);
	[_pipelineState release];
	[_commandQueue release];
	[_metalDevice release];
	[_cursorImageView release];
	[super dealloc];
}

@end
