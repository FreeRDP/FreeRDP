/*
 RDP run-loop

 Copyright 2013 Thincast Technologies GmbH, Authors: Martin Fleisz, Dorian Johnson

 This Source Code Form is subject to the terms of the Mozilla Public License, v. 2.0.
 If a copy of the MPL was not distributed with this file, You can obtain one at
 http://mozilla.org/MPL/2.0/.
 */

#include <winpr/assert.h>
#import <winpr/clipboard.h>

#import <freerdp/gdi/gdi.h>
#import <freerdp/codec/color.h>
#import <freerdp/channels/channels.h>
#import <freerdp/client/channels.h>
#import <freerdp/client/cmdline.h>
#import <freerdp/freerdp.h>
#import <freerdp/gdi/gfx.h>
#import <freerdp/client/cliprdr.h>

#import "ios_freerdp.h"
#import "ios_freerdp_ui.h"
#import "ios_freerdp_events.h"
#import "ios_cliprdr.h"
#import "ios_disp.h"

#import "RDPSession.h"
#import "RDPCursor.h"
#import "Utils.h"

#include <errno.h>

#define TAG FREERDP_TAG("iOS")

typedef struct
{
	rdpPointer pointer;
	RDPCursor *cursor;
} iosPointer;

#pragma mark Connection helpers

/* Hand decoded pictures to the view, see pcRdpgfxVideoPicture */
static BOOL ios_video_picture(RdpgfxClientContext *gfx, void *picture, UINT32 originX,
                              UINT32 originY, const RECTANGLE_16 *rects, UINT32 numRects)
{
	WINPR_ASSERT(gfx);

	rdpGdi *gdi = (rdpGdi *)gfx->custom;
	WINPR_ASSERT(gdi);

	mfInfo *mfi = MFI_FROM_INSTANCE(gdi->context->instance);
	WINPR_ASSERT(mfi);

	if (!picture)
	{
		[mfi->session clearPicture];
		return TRUE;
	}
	return [mfi->session showPicture:(CVPixelBufferRef)picture
	                          origin:CGPointMake(originX, originY)
	                           rects:rects
	                           count:numRects];
}

static void ios_OnChannelConnectedEventHandler(void *context, const ChannelConnectedEventArgs *e)
{
	WLog_INFO(TAG, "ios_OnChannelConnectedEventHandler, channel %s", e->name);
	rdpSettings *settings;
	mfContext *afc;

	if (!context || !e)
	{
		WLog_FATAL(TAG, "(context=%p, EventArgs=%p", context, (void *)e);
		return;
	}

	afc = (mfContext *)context;
	settings = afc->_p.settings;

	if (strcmp(e->name, RDPGFX_DVC_CHANNEL_NAME) == 0)
	{
		if (freerdp_settings_get_bool(settings, FreeRDP_SoftwareGdi))
		{
			RdpgfxClientContext *gfx = (RdpgfxClientContext *)e->pInterface;
			if (gdi_graphics_pipeline_init(afc->_p.gdi, gfx))
				gfx->VideoPicture = ios_video_picture;
			else
				WLog_ERR(TAG, "gdi_graphics_pipeline_init failed");
		}
		else
		{
			WLog_WARN(TAG, "GFX without software GDI requested. "
			               " This is not supported, add /gdi:sw");
		}
	}
	else if (strcmp(e->name, CLIPRDR_SVC_CHANNEL_NAME) == 0)
	{
		ios_cliprdr_init(afc, (CliprdrClientContext *)e->pInterface);
	}
	else if (strcmp(e->name, DISP_DVC_CHANNEL_NAME) == 0)
	{
		ios_disp_init(afc, (DispClientContext *)e->pInterface);
	}
}

static void ios_OnChannelDisconnectedEventHandler(void *context,
                                                  const ChannelDisconnectedEventArgs *e)
{
	WLog_INFO(TAG, "ios_OnChannelConnectedEventHandler, channel %s", e->name);
	rdpSettings *settings;
	mfContext *afc;

	if (!context || !e)
	{
		WLog_FATAL(TAG, "(context=%p, EventArgs=%p", context, (void *)e);
		return;
	}

	afc = (mfContext *)context;
	settings = afc->_p.settings;

	if (strcmp(e->name, RDPGFX_DVC_CHANNEL_NAME) == 0)
	{
		if (freerdp_settings_get_bool(settings, FreeRDP_SoftwareGdi))
		{
			RdpgfxClientContext *gfx = (RdpgfxClientContext *)e->pInterface;
			gfx->VideoPicture = nullptr;
			gdi_graphics_pipeline_uninit(afc->_p.gdi, gfx);
		}
		else
		{
			WLog_WARN(TAG, "GFX without software GDI requested. "
			               " This is not supported, add /gdi:sw");
		}
	}
	else if (strcmp(e->name, CLIPRDR_SVC_CHANNEL_NAME) == 0)
	{
		ios_cliprdr_uninit(afc, (CliprdrClientContext *)e->pInterface);
	}
	else if (strcmp(e->name, DISP_DVC_CHANNEL_NAME) == 0)
	{
		ios_disp_uninit(afc, (DispClientContext *)e->pInterface);
	}
}

static BOOL ios_pre_connect(freerdp *instance)
{
	int rc;
	rdpSettings *settings;

	if (!instance || !instance->context)
		return FALSE;

	settings = instance->context->settings;
	WINPR_ASSERT(settings);

	const char *Password = freerdp_settings_get_string(settings, FreeRDP_Password);
	if (!freerdp_settings_set_bool(settings, FreeRDP_AutoLogonEnabled,
	                               Password && (Password && (strlen(Password) > 0))))
		return FALSE;

	if (!freerdp_settings_set_bool(settings, FreeRDP_GrabMouse, TRUE))
		return FALSE;

	// Verify screen width/height are sane
	if ((freerdp_settings_get_uint32(settings, FreeRDP_DesktopWidth) < 64) ||
	    (freerdp_settings_get_uint32(settings, FreeRDP_DesktopHeight) < 64) ||
	    (freerdp_settings_get_uint32(settings, FreeRDP_DesktopWidth) > 4096) ||
	    (freerdp_settings_get_uint32(settings, FreeRDP_DesktopHeight) > 4096))
	{
		NSLog(@"%s: invalid dimensions %d %d", __func__,
		      freerdp_settings_get_uint32(settings, FreeRDP_DesktopWidth),
		      freerdp_settings_get_uint32(settings, FreeRDP_DesktopHeight));
		return FALSE;
	}

	rc = PubSub_SubscribeChannelConnected(instance->context->pubSub,
	                                      ios_OnChannelConnectedEventHandler);

	if (rc != CHANNEL_RC_OK)
	{
		WLog_ERR(TAG, "Could not subscribe to connect event handler [0x%08X]", (unsigned)rc);
		return FALSE;
	}

	rc = PubSub_SubscribeChannelDisconnected(instance->context->pubSub,
	                                         ios_OnChannelDisconnectedEventHandler);

	if (rc != CHANNEL_RC_OK)
	{
		WLog_ERR(TAG, "Could not subscribe to disconnect event handler [0x%08X]", (unsigned)rc);
		return FALSE;
	}

	if (!freerdp_client_load_addins(instance->context->channels, settings))
	{
		WLog_ERR(TAG, "Failed to load addins [0x%08X]", (unsigned)GetLastError());
		return FALSE;
	}

	return TRUE;
}

static BOOL ios_Pointer_New(rdpContext *context, rdpPointer *pointer)
{
	if (!context || !pointer || !context->gdi)
		return FALSE;

	// codes from android client code.
	iosPointer *ptr = (iosPointer *)pointer;
	const size_t size = 4 * pointer->width * pointer->height; // BGRA32
	BYTE *data = winpr_aligned_malloc(size, 16);
	if (!data)
		return FALSE;

	// get RDP server cursor
	if (!freerdp_image_copy_from_pointer_data(
	        data, PIXEL_FORMAT_RGBA32, 0, 0, 0, pointer->width, pointer->height,
	        pointer->xorMaskData, pointer->lengthXorMask, pointer->andMaskData,
	        pointer->lengthAndMask, pointer->xorBpp, &context->gdi->palette))
	{
		winpr_aligned_free(data);
		return FALSE;
	}

	ptr->cursor = [[RDPCursor alloc] initWithRGBABytes:data
	                                             width:pointer->width
	                                            height:pointer->height
	                                           hotspot:CGPointMake(pointer->xPos, pointer->yPos)];
	winpr_aligned_free(data);
	if (!ptr->cursor)
		return FALSE;

	return TRUE;
}

static void ios_Pointer_Free(rdpContext *context, rdpPointer *pointer)
{
	if (!context || !pointer)
		return;

	iosPointer *ptr = (iosPointer *)pointer;
	[ptr->cursor release];
	ptr->cursor = nil;
}

static BOOL ios_Pointer_Set(rdpContext *context, rdpPointer *pointer)
{
	if (!context || !context->instance || !pointer)
		return FALSE;

	mfInfo *mfi = MFI_FROM_INSTANCE(context->instance);
	iosPointer *ptr = (iosPointer *)pointer;
	if (!mfi || !mfi->session || !ptr->cursor)
		return FALSE;

	[mfi->session performSelectorOnMainThread:@selector(setRemoteCursor:)
	                               withObject:ptr->cursor
	                            waitUntilDone:YES];

	return TRUE;
}

static BOOL ios_Pointer_SetPosition(rdpContext *context, UINT32 x, UINT32 y)
{
	if (!context || !context->instance)
		return FALSE;

	if (!freerdp_settings_get_bool(context->settings, FreeRDP_GrabMouse))
		return TRUE;

	mfInfo *mfi = MFI_FROM_INSTANCE(context->instance);
	if (!mfi || !mfi->session)
		return FALSE;

	NSValue *position = [NSValue valueWithCGPoint:CGPointMake(x, y)];
	[mfi->session performSelectorOnMainThread:@selector(setRemoteCursorPositionValue:)
	                               withObject:position
	                            waitUntilDone:NO];

	return TRUE;
}

static BOOL ios_Pointer_SetNull(rdpContext *context)
{
	if (!context || !context->instance)
		return FALSE;

	mfInfo *mfi = MFI_FROM_INSTANCE(context->instance);
	if (!mfi || !mfi->session)
		return FALSE;

	[mfi->session performSelectorOnMainThread:@selector(hideRemoteCursor)
	                               withObject:nil
	                            waitUntilDone:NO];

	return TRUE;
}

static BOOL ios_Pointer_SetDefault(rdpContext *context)
{
	if (!context || !context->instance)
		return FALSE;

	mfInfo *mfi = MFI_FROM_INSTANCE(context->instance);
	if (!mfi || !mfi->session)
		return FALSE;

	[mfi->session performSelectorOnMainThread:@selector(setDefaultRemoteCursor)
	                               withObject:nil
	                            waitUntilDone:NO];

	return TRUE;
}

static BOOL ios_register_pointer(rdpGraphics *graphics)
{
	rdpPointer pointer = WINPR_C_ARRAY_INIT;

	if (!graphics)
		return FALSE;

	pointer.size = sizeof(iosPointer);
	pointer.New = ios_Pointer_New;
	pointer.Free = ios_Pointer_Free;
	pointer.Set = ios_Pointer_Set;
	pointer.SetNull = ios_Pointer_SetNull;
	pointer.SetDefault = ios_Pointer_SetDefault;
	pointer.SetPosition = ios_Pointer_SetPosition;
	graphics_register_pointer(graphics, &pointer);
	return TRUE;
}

static BOOL ios_post_connect(freerdp *instance)
{
	mfInfo *mfi;

	if (!instance)
		return FALSE;

	mfi = MFI_FROM_INSTANCE(instance);

	if (!mfi)
		return FALSE;

	if (!gdi_init(instance, PIXEL_FORMAT_BGRA32))
		return FALSE;

	if (!ios_register_pointer(instance->context->graphics))
		return FALSE;

	ios_allocate_display_buffer(mfi);
	instance->context->update->BeginPaint = ios_ui_begin_paint;
	instance->context->update->EndPaint = ios_ui_end_paint;
	instance->context->update->DesktopResize = ios_ui_resize_window;
	[mfi->session performSelectorOnMainThread:@selector(sessionDidConnect)
	                               withObject:nil
	                            waitUntilDone:YES];
	return TRUE;
}

static void ios_post_disconnect(freerdp *instance)
{
	gdi_free(instance);
}

#pragma mark -
#pragma mark Running the connection

static BOOL ios_reconnect(freerdp *instance)
{
	mfInfo *mfi = MFI_FROM_INSTANCE(instance);

	// keeps input from being queued for the dropped connection and lets cancel abort the attempts
	mfi->connection_state = TSXConnectionConnecting;
	if (!client_auto_reconnect_ex(instance, nullptr))
		return FALSE;

	mfi->connection_state = TSXConnectionConnected;
	[mfi->session performSelectorOnMainThread:@selector(sessionDidReconnect)
	                               withObject:nil
	                            waitUntilDone:NO];
	return TRUE;
}

int ios_run_freerdp(freerdp *instance)
{
	mfContext *context = (mfContext *)instance->context;
	mfInfo *mfi = context->mfi;
	rdpChannels *channels = instance->context->channels;
	mfi->connection_state = TSXConnectionConnecting;

	if (!freerdp_connect(instance))
	{
		NSLog(@"%s: inst->rdp_connect failed", __func__);
		return mfi->unwanted ? MF_EXIT_CONN_CANCELED : MF_EXIT_CONN_FAILED;
	}

	if (mfi->unwanted)
		return MF_EXIT_CONN_CANCELED;

	mfi->connection_state = TSXConnectionConnected;
	// Connection main loop
	NSAutoreleasePool *pool;

	while (!freerdp_shall_disconnect_context(instance->context))
	{
		DWORD status;
		DWORD nCount = 0;
		HANDLE handles[MAXIMUM_WAIT_OBJECTS] = WINPR_C_ARRAY_INIT;
		pool = [[NSAutoreleasePool alloc] init];

		nCount = freerdp_get_event_handles(instance->context, handles, ARRAYSIZE(handles));
		if (nCount == 0)
		{
			NSLog(@"%s: freerdp_get_event_handles failed", __func__);
			break;
		}

		handles[nCount++] = ios_events_get_handle(mfi);

		status = WaitForMultipleObjects(nCount, handles, FALSE, INFINITE);

		if (WAIT_FAILED == status)
		{
			NSLog(@"%s: WaitForMultipleObjects failed!", __func__);
			break;
		}

		// Check the libfreerdp fds
		if (!freerdp_check_event_handles(instance->context) && !ios_reconnect(instance))
		{
			NSLog(@"%s: freerdp_check_event_handles failed.", __func__);
			break;
		}

		// Check input event fds
		if (ios_events_check_handle(mfi) != TRUE)
		{
			// This event will fail when the app asks for a disconnect.
			// NSLog(@"%s: ios_events_check_fds failed: terminating connection.", __func__);
			break;
		}

		[pool release];
		pool = nil;
	}

	CGContextRelease(mfi->bitmap_context);
	mfi->bitmap_context = nullptr;
	mfi->connection_state = TSXConnectionDisconnected;
	// Cleanup
	freerdp_disconnect(instance);
	gdi_free(instance);
	[pool release];
	pool = nil;
	return MF_EXIT_SUCCESS;
}

#pragma mark -
#pragma mark Context callbacks

static BOOL ios_client_new(freerdp *instance, rdpContext *context)
{
	mfContext *ctx = (mfContext *)context;

	if (!instance || !context)
		return FALSE;

	if ((ctx->mfi = calloc(1, sizeof(mfInfo))) == nullptr)
		return FALSE;

	ctx->mfi->context = (mfContext *)context;
	ctx->mfi->_context = context;
	ctx->mfi->instance = instance;

	if (!ios_events_create_pipe(ctx->mfi))
		return FALSE;

	instance->PreConnect = ios_pre_connect;
	instance->PostConnect = ios_post_connect;
	instance->PostDisconnect = ios_post_disconnect;
	instance->AuthenticateEx = ios_ui_authenticate_ex;
	instance->VerifyCertificateEx = ios_ui_verify_certificate_ex;
	instance->VerifyChangedCertificateEx = ios_ui_verify_changed_certificate_ex;
	instance->RetryDialog = ios_ui_retry_dialog;
	instance->LogonErrorInfo = nullptr;
	return TRUE;
}

static void ios_client_free(freerdp *instance, rdpContext *context)
{
	mfInfo *mfi;

	if (!context)
		return;

	mfi = ((mfContext *)context)->mfi;
	ios_events_free_pipe(mfi);
	free(mfi);
}

static int RdpClientEntry(RDP_CLIENT_ENTRY_POINTS *pEntryPoints)
{
	WINPR_ASSERT(pEntryPoints);

	ZeroMemory(pEntryPoints, sizeof(RDP_CLIENT_ENTRY_POINTS));
	pEntryPoints->Version = RDP_CLIENT_INTERFACE_VERSION;
	pEntryPoints->Size = sizeof(RDP_CLIENT_ENTRY_POINTS_V1);
	pEntryPoints->GlobalInit = nullptr;
	pEntryPoints->GlobalUninit = nullptr;
	pEntryPoints->ContextSize = sizeof(mfContext);
	pEntryPoints->ClientNew = ios_client_new;
	pEntryPoints->ClientFree = ios_client_free;
	pEntryPoints->ClientStart = nullptr;
	pEntryPoints->ClientStop = nullptr;
	return 0;
}

#pragma mark -
#pragma mark Initialization and cleanup

freerdp *ios_freerdp_new()
{
	rdpContext *context;
	RDP_CLIENT_ENTRY_POINTS clientEntryPoints;
	RdpClientEntry(&clientEntryPoints);
	context = freerdp_client_context_new(&clientEntryPoints);

	if (!context)
		return nullptr;

	return context->instance;
}

void ios_freerdp_free(freerdp *instance)
{
	if (!instance || !instance->context)
		return;

	freerdp_client_context_free(instance->context);
}

void ios_init_freerdp()
{
	signal(SIGPIPE, SIG_IGN);
}

void ios_uninit_freerdp()
{
}

/* compatibility functions */
size_t fwrite$UNIX2003(const void *ptr, size_t size, size_t nmemb, FILE *stream)
{
	return fwrite(ptr, size, nmemb, stream);
}
