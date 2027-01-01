/**
 * FreeRDP: A Remote Desktop Protocol Implementation
 * GDI Graphics Pipeline
 *
 * Copyright 2014 Marc-Andre Moreau <marcandre.moreau@gmail.com>
 * Copyright 2016 Armin Novak <armin.novak@thincast.com>
 * Copyright 2016 Thincast Technologies GmbH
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

#include <freerdp/config.h>

#include "../core/update.h"

#include <winpr/assert.h>
#include <winpr/cast.h>
#include <winpr/sysinfo.h>

#include <freerdp/api.h>
#include <freerdp/log.h>
#include <freerdp/gdi/gfx.h>
#include <freerdp/gdi/region.h>
#include <freerdp/utils/gfx.h>
#include <math.h>

#define TAG FREERDP_TAG("gdi")

/* Maximum number of rectangles kept in gdiGfxSurface::invalidRegion before it is replaced by its
 * bounding box. */
#define GDI_GFX_MAX_INVALID_RECTS 256

#if defined(WITH_GFX_AV1) || defined(WITH_GFX_H264)
/* A decoder's verdict for the channel's statistics, the time includes the colour conversion */
static void gdi_report_decode(RdpgfxClientContext* context, UINT32 codecId, UINT64 startNS,
                              const gdiGfxSurface* surface)
{
	const UINT64 decodeNS = winpr_GetTickCount64NS() - startNS;
	FREERDP_DECODE_RESULT result = WINPR_C_ARRAY_INIT;
	BOOL valid = FALSE;
#if defined(WITH_GFX_AV1)
	if (codecId == RDPGFX_CODECID_AV1)
		valid = freerdp_av1_context_get_last_decode(surface->av1, &result);
#endif
#if defined(WITH_GFX_H264)
	if ((codecId == RDPGFX_CODECID_AVC420) || (codecId == RDPGFX_CODECID_AVC444) ||
	    (codecId == RDPGFX_CODECID_AVC444v2))
		valid = h264_context_get_last_decode(surface->h264, &result);
#endif
	if (valid)
		IFCALL(context->DecodeResult, context, WINPR_ASSERTING_INT_CAST(UINT16, codecId), &result,
		       decodeNS);
}
#endif

WINPR_ATTR_NODISCARD
static BOOL is_rect_valid(const RECTANGLE_16* rect, size_t width, size_t height)
{
	if (!rect)
		return FALSE;
	if ((rect->left > rect->right) || (rect->right > width))
		return FALSE;
	if ((rect->top > rect->bottom) || (rect->bottom > height))
		return FALSE;
	return TRUE;
}

WINPR_ATTR_NODISCARD
static BOOL is_within_surface(const gdiGfxSurface* surface, const RDPGFX_SURFACE_COMMAND* cmd)
{
	RECTANGLE_16 rect;
	if (!surface || !cmd)
		return FALSE;
	rect.left = (UINT16)MIN(UINT16_MAX, cmd->left);
	rect.top = (UINT16)MIN(UINT16_MAX, cmd->top);
	rect.right = (UINT16)MIN(UINT16_MAX, cmd->right);
	rect.bottom = (UINT16)MIN(UINT16_MAX, cmd->bottom);
	if (!is_rect_valid(&rect, surface->width, surface->height))
	{
		WLog_ERR(TAG,
		         "Command rect %" PRIu32 "x%" PRIu32 "-%" PRIu32 "x%" PRIu32
		         " not within bounds of %" PRIu32 "x%" PRIu32,
		         rect.left, rect.top, cmd->width, cmd->height, surface->width, surface->height);
		return FALSE;
	}
	if (rect.left > surface->width)
		return FALSE;
	if (rect.right > surface->width)
		return FALSE;
	if (rect.top > surface->height)
		return FALSE;
	if (rect.bottom > surface->height)
		return FALSE;

	return TRUE;
}

/**
 * Add a rectangle to the invalid region of a surface.
 *
 * region16_union_rect rebuilds the whole region on every call, so its cost grows with the number
 * of rectangles the region already holds. Both that number and the number of calls are under
 * control of the server, so bound the former: the invalid region only tells which parts of the
 * surface still have to be copied to the output, replacing a too fragmented one by its extents
 * is always safe.
 *
 * @return TRUE on success, FALSE otherwise
 */
WINPR_ATTR_NODISCARD
static BOOL gdi_surface_invalidate_rect(gdiGfxSurface* surface, const RECTANGLE_16* rect)
{
	WINPR_ASSERT(surface);

	REGION16* region = &surface->invalidRegion;
	if (!region16_union_rect(region, region, rect))
		return FALSE;

	if (region16_n_rects(region) <= GDI_GFX_MAX_INVALID_RECTS)
		return TRUE;

	const RECTANGLE_16 extents = *region16_extents(region);
	region16_clear(region);
	return region16_union_rect(region, region, &extents);
}

WINPR_ATTR_NODISCARD
static BOOL gdi_surface_invalidate_rects(gdiGfxSurface* surface, const RECTANGLE_16* rects,
                                         UINT32 count)
{
	for (UINT32 x = 0; x < count; x++)
	{
		if (!gdi_surface_invalidate_rect(surface, &rects[x]))
			return FALSE;
	}
	return TRUE;
}

WINPR_ATTR_NODISCARD
static DWORD gfx_align_scanline(DWORD widthInBytes, DWORD alignment)
{
	const UINT32 align = alignment;
	const UINT32 pad = align - (widthInBytes % alignment);
	UINT32 scanline = widthInBytes;

	if (align != pad)
		scanline += pad;

	return scanline;
}

/**
 * Function description
 *
 * @return 0 on success, otherwise a Win32 error code
 */
WINPR_ATTR_NODISCARD
static UINT gdi_ResetGraphics(RdpgfxClientContext* context,
                              const RDPGFX_RESET_GRAPHICS_PDU* resetGraphics)
{
	UINT rc = ERROR_INTERNAL_ERROR;
	UINT16 count = 0;
	UINT16* pSurfaceIds = nullptr;

	WINPR_ASSERT(context);
	WINPR_ASSERT(resetGraphics);

	rdpGdi* gdi = (rdpGdi*)context->custom;
	WINPR_ASSERT(gdi);

	rdpUpdate* update = gdi->context->update;
	WINPR_ASSERT(update);

	rdpSettings* settings = gdi->context->settings;
	WINPR_ASSERT(settings);
	EnterCriticalSection(&context->mux);
	const UINT32 DesktopWidth = resetGraphics->width;
	const UINT32 DesktopHeight = resetGraphics->height;

	WLog_DBG(TAG, "new size: %" PRIu32 "x%" PRIu32, DesktopWidth, DesktopHeight);

	if (context->VideoPicture)
		(void)context->VideoPicture(context, nullptr, 0, 0, nullptr, 0);

	if (!freerdp_settings_set_uint32(settings, FreeRDP_DesktopWidth, DesktopWidth))
		goto fail;
	if (!freerdp_settings_set_uint32(settings, FreeRDP_DesktopHeight, DesktopHeight))
		goto fail;

	if (update)
	{
		WINPR_ASSERT(update->DesktopResize);

		/* Keep the lock order of BeginPaint/EndPaint: update lock first, client locks second */
		rdp_update_lock(update);
		const BOOL resized = update->DesktopResize(gdi->context);
		rdp_update_unlock(update);
		if (!resized)
			goto fail;
	}

	WINPR_ASSERT(context->GetSurfaceIds);
	const UINT res = context->GetSurfaceIds(context, &pSurfaceIds, &count);
	if (res != CHANNEL_RC_OK)
	{
		rc = res;
		goto fail;
	}

	for (UINT32 index = 0; index < count; index++)
	{
		WINPR_ASSERT(context->GetSurfaceData);
		gdiGfxSurface* surface =
		    (gdiGfxSurface*)context->GetSurfaceData(context, pSurfaceIds[index]);

		if (!surface)
			continue;

		memset(surface->data, 0xFF, (size_t)surface->scanline * surface->height);
		region16_clear(&surface->invalidRegion);
		region16_clear(&surface->pictureRegion);
	}

	free(pSurfaceIds);

	if (!freerdp_settings_get_bool(gdi->context->settings, FreeRDP_DeactivateClientDecoding))
	{
		const UINT32 width = (UINT32)MAX(0, gdi->width);
		const UINT32 height = (UINT32)MAX(0, gdi->height);

		if (!context->codecs)
		{
			WLog_ERR(TAG, "global GDI codecs aren't set");
			goto fail;
		}

		if (!freerdp_client_codecs_reset(
		        context->codecs, freerdp_settings_get_codecs_flags(settings), width, height))
		{
			goto fail;
		}
	}

	rc = CHANNEL_RC_OK;
fail:
	LeaveCriticalSection(&context->mux);
	return rc;
}

WINPR_ATTR_NODISCARD
static UINT gdi_OutputUpdate(rdpGdi* gdi, gdiGfxSurface* surface)
{
	UINT rc = ERROR_INTERNAL_ERROR;
	UINT32 surfaceX = 0;
	UINT32 surfaceY = 0;
	RECTANGLE_16 surfaceRect;
	const RECTANGLE_16* rects = nullptr;
	UINT32 nbRects = 0;
	rdpUpdate* update = nullptr;

	WINPR_ASSERT(gdi);
	WINPR_ASSERT(gdi->context);
	WINPR_ASSERT(surface);

	update = gdi->context->update;
	WINPR_ASSERT(update);

	if (gdi->suppressOutput)
		return CHANNEL_RC_OK;

	surfaceX = surface->outputOriginX;
	surfaceY = surface->outputOriginY;
	surfaceRect.left = 0;
	surfaceRect.top = 0;
	surfaceRect.right = (UINT16)MIN(UINT16_MAX, surface->mappedWidth);
	surfaceRect.bottom = (UINT16)MIN(UINT16_MAX, surface->mappedHeight);
	if (!region16_intersect_rect(&(surface->invalidRegion), &(surface->invalidRegion),
	                             &surfaceRect))
		goto fail;

	const double sx = surface->outputTargetWidth / (double)surface->mappedWidth;
	const double sy = surface->outputTargetHeight / (double)surface->mappedHeight;

	rects = region16_rects(&surface->invalidRegion, &nbRects);
	if (!rects || (nbRects == 0))
	{
		rc = CHANNEL_RC_OK;
		goto fail;
	}

	if (!update_begin_paint(update))
		goto fail;

	for (UINT32 i = 0; i < nbRects; i++)
	{
		const UINT32 nXSrc = rects[i].left;
		const UINT32 nYSrc = rects[i].top;
		const double xDst = surfaceX + nXSrc * sx;
		const double yDst = surfaceY + nYSrc * sy;

		/* A surface can be larger than the output for a while, e.g. right after the desktop
		 * shrank and before the server sent surfaces of the new size: a part outside the
		 * output has nothing to show. */
		const UINT32 outWidth = (UINT32)MAX(0, gdi->width);
		const UINT32 outHeight = (UINT32)MAX(0, gdi->height);
		if ((xDst >= outWidth) || (yDst >= outHeight))
			continue;

		const UINT32 nXDst = (UINT32)xDst;
		const UINT32 nYDst = (UINT32)yDst;
		UINT32 swidth = rects[i].right - rects[i].left;
		UINT32 sheight = rects[i].bottom - rects[i].top;
		UINT32 dwidth = (UINT32)(swidth * sx);
		UINT32 dheight = (UINT32)(sheight * sy);

		/* Clip at the output's edge by cropping the source as well: shrinking only the
		 * destination would turn the clip into a scale, which squeezes the picture and fails
		 * outright in a build without a scaler (no swscale, no cairo), and that failure ends
		 * the graphics channel. */
		if (dwidth > outWidth - nXDst)
		{
			dwidth = outWidth - nXDst;
			swidth = MAX(1, MIN(swidth, (UINT32)(dwidth / sx)));
		}
		if (dheight > outHeight - nYDst)
		{
			dheight = outHeight - nYDst;
			sheight = MAX(1, MIN(sheight, (UINT32)(dheight / sy)));
		}

		if (!freerdp_image_scale(gdi->primary_buffer, gdi->dstFormat, gdi->stride, nXDst, nYDst,
		                         dwidth, dheight, surface->data, surface->format, surface->scanline,
		                         nXSrc, nYSrc, swidth, sheight))
		{
			rc = CHANNEL_RC_NULL_DATA;
			goto clear;
		}

		if (!gdi_InvalidateRegion(gdi->primary->hdc, (INT32)nXDst, (INT32)nYDst, (INT32)dwidth,
		                          (INT32)dheight))
			goto clear;
	}

	rc = CHANNEL_RC_OK;
clear:

	if (!update_end_paint(update))
		rc = ERROR_INTERNAL_ERROR;

fail:
	region16_clear(&(surface->invalidRegion));
	return rc;
}

#if defined(WITH_GFX_AV1) || defined(WITH_GFX_H264)
/* The picture the last command left in the decoder instead of converting it, if any */
WINPR_ATTR_NODISCARD
static void* gdi_surface_get_picture(const gdiGfxSurface* surface)
{
	WINPR_ASSERT(surface);
#if defined(WITH_GFX_AV1)
	if (surface->pictureCodec == RDPGFX_CODECID_AV1)
		return freerdp_av1_context_get_picture(surface->av1);
#endif
#if defined(WITH_GFX_H264)
	if (surface->pictureCodec == RDPGFX_CODECID_AVC420)
		return h264_context_get_picture(surface->h264);
#endif
	return nullptr;
}

WINPR_ATTR_NODISCARD
static BOOL gdi_surface_convert_picture(gdiGfxSurface* surface, const RECTANGLE_16* rects,
                                        UINT32 count)
{
	WINPR_ASSERT(surface);

	BOOL rc = FALSE;
#if defined(WITH_GFX_AV1)
	if (surface->pictureCodec == RDPGFX_CODECID_AV1)
		rc = freerdp_av1_context_convert_picture(surface->av1, surface->data, surface->format,
		                                         surface->scanline, rects, count);
#endif
#if defined(WITH_GFX_H264)
	if (surface->pictureCodec == RDPGFX_CODECID_AVC420)
		rc = h264_context_convert_picture(surface->h264, surface->data, surface->format,
		                                  surface->scanline, rects, count);
#endif
	return rc && gdi_surface_invalidate_rects(surface, rects, count);
}
#endif

/* Bring the data of a surface up to date where the client draws its last picture
 * (pcRdpgfxVideoPicture), before anything else uses the data. The last picture contains all of
 * pictureRegion: only pictures of one decoder were drawn since the region was empty, and each one
 * builds on the one before. */
static void gdi_surface_settle(RdpgfxClientContext* context, gdiGfxSurface* surface)
{
	WINPR_ASSERT(context);
	WINPR_ASSERT(surface);

#if defined(WITH_GFX_AV1) || defined(WITH_GFX_H264)
	UINT32 count = 0;
	const RECTANGLE_16* rects = region16_rects(&surface->pictureRegion, &count);
	if (count == 0)
		return;

	if (!gdi_surface_convert_picture(surface, rects, count))
		WLog_WARN(TAG, "failed to convert the last picture of surface %" PRIu16,
		          surface->surfaceId);
	region16_clear(&surface->pictureRegion);
	if (context->VideoPicture)
		(void)context->VideoPicture(context, nullptr, 0, 0, nullptr, 0);
#endif
}

/* Settle a surface before its place on the output changes, and update the output. */
WINPR_ATTR_NODISCARD
static UINT gdi_surface_release_output(RdpgfxClientContext* context, gdiGfxSurface* surface)
{
	WINPR_ASSERT(context);
	WINPR_ASSERT(surface);

	if (region16_is_empty(&surface->pictureRegion))
		return CHANNEL_RC_OK;

	gdi_surface_settle(context, surface);
	if (!surface->outputMapped)
		return CHANNEL_RC_OK;
	return gdi_OutputUpdate((rdpGdi*)context->custom, surface);
}

WINPR_ATTR_NODISCARD
static UINT gdi_release_output(RdpgfxClientContext* context, const gdiGfxSurface* except)
{
	UINT16 count = 0;
	UINT16* pSurfaceIds = nullptr;

	WINPR_ASSERT(context);
	WINPR_ASSERT(context->GetSurfaceIds);
	UINT status = context->GetSurfaceIds(context, &pSurfaceIds, &count);

	for (UINT32 index = 0; (status == CHANNEL_RC_OK) && (index < count); index++)
	{
		WINPR_ASSERT(context->GetSurfaceData);
		gdiGfxSurface* surface =
		    (gdiGfxSurface*)context->GetSurfaceData(context, pSurfaceIds[index]);
		if (surface && (surface != except))
			status = gdi_surface_release_output(context, surface);
	}
	free(pSurfaceIds);
	return status;
}

#if defined(WITH_GFX_AV1) || defined(WITH_GFX_H264)
/* Let the client draw the picture just decoded. Only one surface at a time, and only where the
 * surface is shown as it is. */
WINPR_ATTR_NODISCARD
static BOOL gdi_surface_show_picture(RdpgfxClientContext* context, gdiGfxSurface* surface,
                                     void* picture, const RDPGFX_H264_METABLOCK* meta)
{
	WINPR_ASSERT(context);
	WINPR_ASSERT(surface);
	WINPR_ASSERT(meta);

	if (!context->VideoPicture || !surface->outputMapped ||
	    (surface->outputTargetWidth != surface->mappedWidth) ||
	    (surface->outputTargetHeight != surface->mappedHeight))
		return FALSE;

	if (gdi_release_output(context, surface) != CHANNEL_RC_OK)
		return FALSE;

	for (UINT32 x = 0; x < meta->numRegionRects; x++)
	{
		if (!region16_union_rect(&surface->pictureRegion, &surface->pictureRegion,
		                         &meta->regionRects[x]) ||
		    (region16_n_rects(&surface->pictureRegion) > GDI_GFX_MAX_INVALID_RECTS))
			return FALSE;
	}
	return context->VideoPicture(context, picture, surface->outputOriginX, surface->outputOriginY,
	                             meta->regionRects, meta->numRegionRects);
}

/* A command was decoded: update the output, or have the client draw the picture if the decoder did
 * not convert it to the data of the surface. */
WINPR_ATTR_NODISCARD
static BOOL gdi_surface_picture_update(RdpgfxClientContext* context, gdiGfxSurface* surface,
                                       const FREERDP_DECODE_RESULT* result,
                                       const RDPGFX_H264_METABLOCK* meta)
{
	WINPR_ASSERT(result);
	WINPR_ASSERT(meta);

	if (result->status != FREERDP_DECODE_PICTURE)
		return TRUE;

	void* picture = gdi_surface_get_picture(surface);
	const BOOL pending = !region16_is_empty(&surface->pictureRegion);
	if (!picture)
	{
		if (pending)
		{
			/* A software decoder took over from VideoToolbox. It converts whole pictures, so the
			 * data is up to date again. */
			UINT32 count = 0;
			const RECTANGLE_16* rects = region16_rects(&surface->pictureRegion, &count);
			if (!gdi_surface_invalidate_rects(surface, rects, count))
				return FALSE;
			region16_clear(&surface->pictureRegion);
			if (context->VideoPicture)
				(void)context->VideoPicture(context, nullptr, 0, 0, nullptr, 0);
		}
		return gdi_surface_invalidate_rects(surface, meta->regionRects, meta->numRegionRects);
	}

	if (gdi_surface_show_picture(context, surface, picture, meta))
		return TRUE;

	if (!pending) /* nothing but this picture, do not convert it twice */
		region16_clear(&surface->pictureRegion);
	gdi_surface_settle(context, surface);
	if (!gdi_surface_convert_picture(surface, meta->regionRects, meta->numRegionRects))
		WLog_WARN(TAG, "failed to convert the picture, ignoring update.");
	return TRUE;
}
#endif

WINPR_ATTR_NODISCARD
static UINT gdi_WindowUpdate(RdpgfxClientContext* context, gdiGfxSurface* surface)
{
	WINPR_ASSERT(context);
	WINPR_ASSERT(surface);
	return IFCALLRESULT(CHANNEL_RC_OK, context->UpdateWindowFromSurface, context, surface);
}

WINPR_ATTR_NODISCARD
static UINT gdi_UpdateSurfaces(RdpgfxClientContext* context)
{
	UINT16 count = 0;
	UINT16* pSurfaceIds = nullptr;

	WINPR_ASSERT(context);

	rdpGdi* gdi = (rdpGdi*)context->custom;
	WINPR_ASSERT(gdi);

	EnterCriticalSection(&context->mux);

	WINPR_ASSERT(context->GetSurfaceIds);
	UINT status = context->GetSurfaceIds(context, &pSurfaceIds, &count);
	if (status != CHANNEL_RC_OK)
		goto fail;

	for (UINT32 index = 0; index < count; index++)
	{
		WINPR_ASSERT(context->GetSurfaceData);
		gdiGfxSurface* surface =
		    (gdiGfxSurface*)context->GetSurfaceData(context, pSurfaceIds[index]);

		if (!surface)
			continue;

		/* Already handled in UpdateSurfaceArea callbacks */
		if (context->UpdateSurfaceArea)
		{
			if (surface->handleInUpdateSurfaceArea)
				continue;
		}

		if (surface->outputMapped)
			status = gdi_OutputUpdate(gdi, surface);
		else if (surface->windowMapped)
			status = gdi_WindowUpdate(context, surface);

		if (status != CHANNEL_RC_OK)
			break;
	}

fail:
	free(pSurfaceIds);
	LeaveCriticalSection(&context->mux);
	return status;
}

/**
 * Function description
 *
 * @return 0 on success, otherwise a Win32 error code
 */
WINPR_ATTR_NODISCARD
static UINT gdi_StartFrame(RdpgfxClientContext* context, const RDPGFX_START_FRAME_PDU* startFrame)
{
	rdpGdi* gdi = nullptr;

	WINPR_ASSERT(context);
	WINPR_ASSERT(startFrame);

	gdi = (rdpGdi*)context->custom;
	WINPR_ASSERT(gdi);
	gdi->inGfxFrame = TRUE;
	gdi->frameId = startFrame->frameId;
	return CHANNEL_RC_OK;
}

WINPR_ATTR_NODISCARD
static UINT gdi_call_update_surfaces(RdpgfxClientContext* context)
{
	WINPR_ASSERT(context);
	return IFCALLRESULT(CHANNEL_RC_OK, context->UpdateSurfaces, context);
}

/**
 * Function description
 *
 * @return 0 on success, otherwise a Win32 error code
 */
WINPR_ATTR_NODISCARD
static UINT gdi_EndFrame(RdpgfxClientContext* context,
                         WINPR_ATTR_UNUSED const RDPGFX_END_FRAME_PDU* endFrame)
{
	WINPR_ASSERT(context);
	WINPR_ASSERT(endFrame);

	rdpGdi* gdi = (rdpGdi*)context->custom;
	WINPR_ASSERT(gdi);
	const UINT status = gdi_call_update_surfaces(context);
	gdi->inGfxFrame = FALSE;
	return status;
}

WINPR_ATTR_NODISCARD
static UINT gdi_interFrameUpdate(rdpGdi* gdi, RdpgfxClientContext* context)
{
	WINPR_ASSERT(gdi);
	UINT status = CHANNEL_RC_OK;
	if (!gdi->inGfxFrame)
		status = gdi_call_update_surfaces(context);
	return status;
}

/**
 * Function description
 *
 * @return 0 on success, otherwise a Win32 error code
 */
WINPR_ATTR_NODISCARD
static UINT gdi_SurfaceCommand_Uncompressed(rdpGdi* gdi, RdpgfxClientContext* context,
                                            const RDPGFX_SURFACE_COMMAND* cmd)
{
	UINT status = ERROR_INTERNAL_ERROR;
	gdiGfxSurface* surface = nullptr;
	RECTANGLE_16 invalidRect;
	DWORD bpp = 0;
	size_t size = 0;
	WINPR_ASSERT(gdi);
	WINPR_ASSERT(context);
	WINPR_ASSERT(cmd);

	WINPR_ASSERT(context->GetSurfaceData);
	surface =
	    (gdiGfxSurface*)context->GetSurfaceData(context, (UINT16)MIN(UINT16_MAX, cmd->surfaceId));

	if (!surface)
	{
		WLog_ERR(TAG, "unable to retrieve surfaceData for surfaceId=%" PRIu32 "", cmd->surfaceId);
		return ERROR_NOT_FOUND;
	}

	if (!is_within_surface(surface, cmd))
		return ERROR_INVALID_DATA;

	bpp = FreeRDPGetBytesPerPixel(cmd->format);
	size = 1ull * bpp * cmd->width * cmd->height;
	if (cmd->length < size)
	{
		WLog_ERR(TAG, "Not enough data, got %" PRIu32 ", expected %" PRIuz, cmd->length, size);
		return ERROR_INVALID_DATA;
	}

	if (!freerdp_image_copy_no_overlap(surface->data, surface->format, surface->scanline, cmd->left,
	                                   cmd->top, cmd->width, cmd->height, cmd->data, cmd->format, 0,
	                                   0, 0, nullptr, FREERDP_FLIP_NONE))
		return ERROR_INTERNAL_ERROR;

	invalidRect.left = (UINT16)MIN(UINT16_MAX, cmd->left);
	invalidRect.top = (UINT16)MIN(UINT16_MAX, cmd->top);
	invalidRect.right = (UINT16)MIN(UINT16_MAX, cmd->right);
	invalidRect.bottom = (UINT16)MIN(UINT16_MAX, cmd->bottom);
	if (!gdi_surface_invalidate_rect(surface, &invalidRect))
		goto fail;
	status = IFCALLRESULT(CHANNEL_RC_OK, context->UpdateSurfaceArea, context, surface->surfaceId, 1,
	                      &invalidRect);

	if (status != CHANNEL_RC_OK)
		goto fail;

	status = gdi_interFrameUpdate(gdi, context);

fail:
	return status;
}

#if defined(WITH_GFX_AV1)
WINPR_ATTR_NODISCARD
static UINT gdi_SurfaceCommand_AV1(rdpGdi* gdi, RdpgfxClientContext* context,
                                   const RDPGFX_SURFACE_COMMAND* cmd)
{
	INT32 rc = 0;
	UINT status = ERROR_INTERNAL_ERROR;
	gdiGfxSurface* surface = nullptr;
	RDPGFX_H264_METABLOCK* meta = nullptr;
	RDPGFX_AVC420_BITMAP_STREAM* bs = nullptr;
	WINPR_ASSERT(gdi);
	WINPR_ASSERT(context);
	WINPR_ASSERT(cmd);

	WINPR_ASSERT(context->GetSurfaceData);
	surface =
	    (gdiGfxSurface*)context->GetSurfaceData(context, (UINT16)MIN(UINT16_MAX, cmd->surfaceId));

	if (!surface)
	{
		WLog_ERR(TAG, "unable to retrieve surfaceData for surfaceId=%" PRIu32 "", cmd->surfaceId);
		return ERROR_NOT_FOUND;
	}

	if (!surface->av1)
	{
		surface->av1 = freerdp_av1_context_new(FALSE);

		if (!surface->av1)
		{
			WLog_ERR(TAG, "unable to create av1 context");
			return ERROR_NOT_ENOUGH_MEMORY;
		}

		if (!freerdp_av1_context_set_option(surface->av1, FREERDP_AV1_CONTEXT_OPTION_HW_PICTURE,
		                                    context->VideoPicture ? 1 : 0))
			return ERROR_INTERNAL_ERROR;

		if (!freerdp_av1_context_reset(surface->av1, surface->width, surface->height))
			return ERROR_INTERNAL_ERROR;
	}

	if (!surface->av1)
		return ERROR_NOT_SUPPORTED;

	if (!is_within_surface(surface, cmd))
		return ERROR_INVALID_DATA;

	bs = (RDPGFX_AVC420_BITMAP_STREAM*)cmd->extra;

	if (!bs)
		return ERROR_INTERNAL_ERROR;

	meta = &(bs->meta);
	surface->pictureCodec = cmd->codecId;
	const UINT64 startNS = winpr_GetTickCount64NS();
	rc = freerdp_av1_decompress(surface->av1, bs->data, bs->length, surface->data, surface->format,
	                            surface->scanline, surface->width, surface->height,
	                            meta->regionRects, meta->numRegionRects);

	gdi_report_decode(context, cmd->codecId, startNS, surface);

	if (rc < 0)
	{
		WLog_WARN(TAG, "freerdp_av1_decompress failure: %" PRId32 ", ignoring update.", rc);
		return CHANNEL_RC_OK;
	}

	FREERDP_DECODE_RESULT result = WINPR_C_ARRAY_INIT;
	if (!freerdp_av1_context_get_last_decode(surface->av1, &result) ||
	    !gdi_surface_picture_update(context, surface, &result, meta))
		goto fail;

	status = IFCALLRESULT(CHANNEL_RC_OK, context->UpdateSurfaceArea, context, surface->surfaceId,
	                      meta->numRegionRects, meta->regionRects);

	if (status != CHANNEL_RC_OK)
		goto fail;

	status = gdi_interFrameUpdate(gdi, context);

fail:
	return status;
}
#endif

#if defined(WITH_GFX_AV2)
WINPR_ATTR_NODISCARD
static UINT gdi_SurfaceCommand_AV2(rdpGdi* gdi, RdpgfxClientContext* context,
                                   const RDPGFX_SURFACE_COMMAND* cmd)
{
	INT32 rc = 0;
	UINT status = ERROR_INTERNAL_ERROR;
	gdiGfxSurface* surface = nullptr;
	RDPGFX_H264_METABLOCK* meta = nullptr;
	RDPGFX_AVC420_BITMAP_STREAM* bs = nullptr;
	WINPR_ASSERT(gdi);
	WINPR_ASSERT(context);
	WINPR_ASSERT(cmd);

	WINPR_ASSERT(context->GetSurfaceData);
	surface =
	    (gdiGfxSurface*)context->GetSurfaceData(context, (UINT16)MIN(UINT16_MAX, cmd->surfaceId));

	if (!surface)
	{
		WLog_ERR(TAG, "unable to retrieve surfaceData for surfaceId=%" PRIu32 "", cmd->surfaceId);
		return ERROR_NOT_FOUND;
	}

	if (!surface->av2)
	{
		surface->av2 = freerdp_av2_context_new(FALSE);

		if (!surface->av2)
		{
			WLog_ERR(TAG, "unable to create av2 context");
			return ERROR_NOT_ENOUGH_MEMORY;
		}

		if (!freerdp_av2_context_reset(surface->av2, surface->width, surface->height))
			return ERROR_INTERNAL_ERROR;
	}

	if (!surface->av2)
		return ERROR_NOT_SUPPORTED;

	if (!is_within_surface(surface, cmd))
		return ERROR_INVALID_DATA;

	bs = (RDPGFX_AVC420_BITMAP_STREAM*)cmd->extra;

	if (!bs)
		return ERROR_INTERNAL_ERROR;

	meta = &(bs->meta);
	rc = freerdp_av2_decompress(surface->av2, bs->data, bs->length, surface->data, surface->format,
	                            surface->scanline, surface->width, surface->height,
	                            meta->regionRects, meta->numRegionRects);

	if (rc < 0)
	{
		WLog_WARN(TAG, "freerdp_av2_decompress failure: %" PRId32 ", ignoring update.", rc);
		return CHANNEL_RC_OK;
	}

	for (UINT32 i = 0; i < meta->numRegionRects; i++)
	{
		if (!gdi_surface_invalidate_rect(surface, &(meta->regionRects[i])))
			goto fail;
	}

	status = IFCALLRESULT(CHANNEL_RC_OK, context->UpdateSurfaceArea, context, surface->surfaceId,
	                      meta->numRegionRects, meta->regionRects);

	if (status != CHANNEL_RC_OK)
		goto fail;

	status = gdi_interFrameUpdate(gdi, context);

fail:
	return status;
}
#endif

/**
 * Function description
 *
 * @return 0 on success, otherwise a Win32 error code
 */
WINPR_ATTR_NODISCARD
static UINT gdi_SurfaceCommand_RemoteFX(rdpGdi* gdi, RdpgfxClientContext* context,
                                        const RDPGFX_SURFACE_COMMAND* cmd)
{
	UINT status = ERROR_INTERNAL_ERROR;
	gdiGfxSurface* surface = nullptr;
	REGION16 invalidRegion;
	const RECTANGLE_16* rects = nullptr;
	UINT32 nrRects = 0;
	WINPR_ASSERT(gdi);
	WINPR_ASSERT(context);
	WINPR_ASSERT(cmd);

	WINPR_ASSERT(context->GetSurfaceData);
	surface =
	    (gdiGfxSurface*)context->GetSurfaceData(context, (UINT16)MIN(UINT16_MAX, cmd->surfaceId));

	if (!surface)
	{
		WLog_ERR(TAG, "unable to retrieve surfaceData for surfaceId=%" PRIu32 "", cmd->surfaceId);
		return ERROR_NOT_FOUND;
	}

	if (!is_within_surface(surface, cmd))
		return ERROR_INVALID_DATA;

	WINPR_ASSERT(surface->codecs);
	rfx_context_set_pixel_format(surface->codecs->rfx, cmd->format);
	region16_init(&invalidRegion);

	if (!rfx_process_message(surface->codecs->rfx, cmd->data, cmd->length, cmd->left, cmd->top,
	                         surface->data, surface->format, surface->scanline, surface->height,
	                         &invalidRegion))
	{
		WLog_ERR(TAG, "Failed to process RemoteFX message");
		goto fail;
	}

	rects = region16_rects(&invalidRegion, &nrRects);
	status = IFCALLRESULT(CHANNEL_RC_OK, context->UpdateSurfaceArea, context, surface->surfaceId,
	                      nrRects, rects);

	if (status != CHANNEL_RC_OK)
		goto fail;
	status = ERROR_INTERNAL_ERROR;

	for (UINT32 x = 0; x < nrRects; x++)
	{
		if (!gdi_surface_invalidate_rect(surface, &rects[x]))
			goto fail;
	}

	status = gdi_interFrameUpdate(gdi, context);

fail:
	region16_uninit(&invalidRegion);
	return status;
}

/**
 * Function description
 *
 * @return 0 on success, otherwise a Win32 error code
 */
WINPR_ATTR_NODISCARD
static UINT gdi_SurfaceCommand_ClearCodec(rdpGdi* gdi, RdpgfxClientContext* context,
                                          const RDPGFX_SURFACE_COMMAND* cmd)
{
	INT32 rc = 0;
	UINT status = ERROR_INTERNAL_ERROR;
	gdiGfxSurface* surface = nullptr;
	RECTANGLE_16 invalidRect;
	WINPR_ASSERT(gdi);
	WINPR_ASSERT(context);
	WINPR_ASSERT(cmd);

	WINPR_ASSERT(context->GetSurfaceData);
	surface =
	    (gdiGfxSurface*)context->GetSurfaceData(context, (UINT16)MIN(UINT16_MAX, cmd->surfaceId));

	if (!surface)
	{
		WLog_ERR(TAG, "unable to retrieve surfaceData for surfaceId=%" PRIu32 "", cmd->surfaceId);
		return ERROR_NOT_FOUND;
	}

	if (!is_within_surface(surface, cmd))
		return ERROR_INVALID_DATA;

	WINPR_ASSERT(surface->codecs);
	rc = clear_decompress(surface->codecs->clear, cmd->data, cmd->length, cmd->width, cmd->height,
	                      surface->data, surface->format, surface->scanline, cmd->left, cmd->top,
	                      surface->width, surface->height, &gdi->palette);

	if (rc < 0)
	{
		WLog_ERR(TAG, "clear_decompress failure: %" PRId32 "", rc);
		return ERROR_INTERNAL_ERROR;
	}

	invalidRect.left = (UINT16)MIN(UINT16_MAX, cmd->left);
	invalidRect.top = (UINT16)MIN(UINT16_MAX, cmd->top);
	invalidRect.right = (UINT16)MIN(UINT16_MAX, cmd->right);
	invalidRect.bottom = (UINT16)MIN(UINT16_MAX, cmd->bottom);
	if (!gdi_surface_invalidate_rect(surface, &invalidRect))
		goto fail;
	status = IFCALLRESULT(CHANNEL_RC_OK, context->UpdateSurfaceArea, context, surface->surfaceId, 1,
	                      &invalidRect);

	if (status != CHANNEL_RC_OK)
		goto fail;

	status = gdi_interFrameUpdate(gdi, context);

fail:
	return status;
}

/**
 * Function description
 *
 * @return 0 on success, otherwise a Win32 error code
 */
WINPR_ATTR_NODISCARD
static UINT gdi_SurfaceCommand_Planar(rdpGdi* gdi, RdpgfxClientContext* context,
                                      const RDPGFX_SURFACE_COMMAND* cmd)
{
	UINT status = ERROR_INTERNAL_ERROR;
	BYTE* DstData = nullptr;
	gdiGfxSurface* surface = nullptr;
	RECTANGLE_16 invalidRect;
	WINPR_ASSERT(gdi);
	WINPR_ASSERT(context);
	WINPR_ASSERT(cmd);

	WINPR_ASSERT(context->GetSurfaceData);
	surface =
	    (gdiGfxSurface*)context->GetSurfaceData(context, (UINT16)MIN(UINT16_MAX, cmd->surfaceId));

	if (!surface)
	{
		WLog_ERR(TAG, "unable to retrieve surfaceData for surfaceId=%" PRIu32 "", cmd->surfaceId);
		return ERROR_NOT_FOUND;
	}

	DstData = surface->data;

	if (!is_within_surface(surface, cmd))
		return ERROR_INVALID_DATA;

	if (!freerdp_bitmap_decompress_planar(surface->codecs->planar, cmd->data, cmd->length,
	                                      cmd->width, cmd->height, DstData, surface->format,
	                                      surface->scanline, cmd->left, cmd->top, surface->width,
	                                      surface->height, FALSE))
		return ERROR_INTERNAL_ERROR;

	invalidRect.left = (UINT16)MIN(UINT16_MAX, cmd->left);
	invalidRect.top = (UINT16)MIN(UINT16_MAX, cmd->top);
	invalidRect.right = (UINT16)MIN(UINT16_MAX, cmd->right);
	invalidRect.bottom = (UINT16)MIN(UINT16_MAX, cmd->bottom);
	if (!gdi_surface_invalidate_rect(surface, &invalidRect))
		goto fail;
	status = IFCALLRESULT(CHANNEL_RC_OK, context->UpdateSurfaceArea, context, surface->surfaceId, 1,
	                      &invalidRect);

	if (status != CHANNEL_RC_OK)
		goto fail;

	status = gdi_interFrameUpdate(gdi, context);

fail:
	return status;
}

/**
 * Function description
 *
 * @return 0 on success, otherwise a Win32 error code
 */
WINPR_ATTR_NODISCARD
static UINT gdi_SurfaceCommand_AVC420(rdpGdi* gdi, RdpgfxClientContext* context,
                                      const RDPGFX_SURFACE_COMMAND* cmd)
{
#ifdef WITH_GFX_H264
	INT32 rc = 0;
	UINT status = ERROR_INTERNAL_ERROR;
	gdiGfxSurface* surface = nullptr;
	RDPGFX_H264_METABLOCK* meta = nullptr;
	RDPGFX_AVC420_BITMAP_STREAM* bs = nullptr;
	WINPR_ASSERT(gdi);
	WINPR_ASSERT(context);
	WINPR_ASSERT(cmd);

	WINPR_ASSERT(context->GetSurfaceData);
	surface =
	    (gdiGfxSurface*)context->GetSurfaceData(context, (UINT16)MIN(UINT16_MAX, cmd->surfaceId));

	if (!surface)
	{
		WLog_ERR(TAG, "unable to retrieve surfaceData for surfaceId=%" PRIu32 "", cmd->surfaceId);
		return ERROR_NOT_FOUND;
	}

	if (!surface->h264)
	{
		surface->h264 = h264_context_new(FALSE);

		if (!surface->h264)
		{
			WLog_ERR(TAG, "unable to create h264 context");
			return ERROR_NOT_ENOUGH_MEMORY;
		}

		if (!h264_context_set_option(
		        surface->h264, H264_CONTEXT_OPTION_HW_ACCEL,
		        freerdp_settings_get_bool(gdi->context->settings, FreeRDP_SoftwareGdi) ? 0 : 1))
			return ERROR_INTERNAL_ERROR;

		if (!h264_context_set_option(surface->h264, H264_CONTEXT_OPTION_HW_PICTURE,
		                             context->VideoPicture ? 1 : 0))
			return ERROR_INTERNAL_ERROR;

		if (!h264_context_reset(surface->h264, surface->width, surface->height))
			return ERROR_INTERNAL_ERROR;
	}

	if (!surface->h264)
		return ERROR_NOT_SUPPORTED;

	if (!is_within_surface(surface, cmd))
		return ERROR_INVALID_DATA;

	bs = (RDPGFX_AVC420_BITMAP_STREAM*)cmd->extra;

	if (!bs)
		return ERROR_INTERNAL_ERROR;

	meta = &(bs->meta);
	surface->pictureCodec = cmd->codecId;
	const UINT64 startNS = winpr_GetTickCount64NS();
	rc = avc420_decompress(surface->h264, bs->data, bs->length, surface->data, surface->format,
	                       surface->scanline, surface->width, surface->height, meta->regionRects,
	                       meta->numRegionRects);

	gdi_report_decode(context, cmd->codecId, startNS, surface);

	if (rc < 0)
	{
		WLog_WARN(TAG, "avc420_decompress failure: %" PRId32 ", ignoring update.", rc);
		return CHANNEL_RC_OK;
	}

	FREERDP_DECODE_RESULT result = WINPR_C_ARRAY_INIT;
	if (!h264_context_get_last_decode(surface->h264, &result) ||
	    !gdi_surface_picture_update(context, surface, &result, meta))
		goto fail;

	status = IFCALLRESULT(CHANNEL_RC_OK, context->UpdateSurfaceArea, context, surface->surfaceId,
	                      meta->numRegionRects, meta->regionRects);

	if (status != CHANNEL_RC_OK)
		goto fail;

	status = gdi_interFrameUpdate(gdi, context);

fail:
	return status;
#else
	return ERROR_NOT_SUPPORTED;
#endif
}

#if defined(WITH_GFX_AZURE)
/* AVC420 and HEVC420 share the bitstream layout (metablock + Annex B), only the codec differs */
WINPR_ATTR_NODISCARD
static UINT gdi_SurfaceCommand_HEVC(rdpGdi* gdi, RdpgfxClientContext* context,
                                    const RDPGFX_SURFACE_COMMAND* cmd)
{
	UINT status = ERROR_INTERNAL_ERROR;

	WINPR_ASSERT(gdi);
	WINPR_ASSERT(context);
	WINPR_ASSERT(cmd);

	WINPR_ASSERT(context->GetSurfaceData);
	gdiGfxSurface* surface =
	    (gdiGfxSurface*)context->GetSurfaceData(context, (UINT16)MIN(UINT16_MAX, cmd->surfaceId));

	if (!surface)
	{
		WLog_ERR(TAG, "unable to retrieve surfaceData for surfaceId=%" PRIu32 "", cmd->surfaceId);
		return ERROR_NOT_FOUND;
	}

	if (!surface->hevc)
	{
		surface->hevc = freerdp_hevc_context_new(FALSE);

		if (!surface->hevc)
		{
			WLog_ERR(TAG, "unable to create hevc context");
			return ERROR_NOT_ENOUGH_MEMORY;
		}

		if (!freerdp_hevc_context_set_option(
		        surface->hevc, FREERDP_HEVC_CONTEXT_OPTION_HW_ACCEL,
		        freerdp_settings_get_bool(gdi->context->settings, FreeRDP_SoftwareGdi) ? 0 : 1))
			return ERROR_INTERNAL_ERROR;

		if (!freerdp_hevc_context_reset(surface->hevc, surface->width, surface->height))
			return ERROR_INTERNAL_ERROR;
	}

	if (!surface->hevc)
		return ERROR_NOT_SUPPORTED;

	/* HEVC 4:2:0 and 4:4:4 may need different decoders (the hardware ones and Media Foundation
	 * often lack 4:4:4), follow the codec of each command. A switch starts with a key frame. */
	const UINT32 profile = (cmd->codecId == RDPGFX_CODECID_HEVC444) ? 1 : 0;
	if (freerdp_hevc_context_get_option(surface->hevc, FREERDP_HEVC_CONTEXT_OPTION_PROFILE) !=
	    profile)
	{
		if (!freerdp_hevc_context_set_option(surface->hevc, FREERDP_HEVC_CONTEXT_OPTION_PROFILE,
		                                     profile))
		{
			WLog_ERR(TAG, "no HEVC %s decoder available", profile ? "4:4:4" : "4:2:0");
			return ERROR_NOT_SUPPORTED;
		}
		if (!freerdp_hevc_context_reset(surface->hevc, surface->width, surface->height))
			return ERROR_INTERNAL_ERROR;
	}

	if (!is_within_surface(surface, cmd))
		return ERROR_INVALID_DATA;

	const RDPGFX_HEVC_BITMAP_STREAM* bs = (const RDPGFX_HEVC_BITMAP_STREAM*)cmd->extra;

	if (!bs)
		return ERROR_INTERNAL_ERROR;

	const RDPGFX_H264_METABLOCK* meta = &(bs->meta);
	const INT32 rc = freerdp_hevc_decompress(
	    surface->hevc, bs->data, bs->length, surface->data, surface->format, surface->scanline,
	    surface->width, surface->height, meta->regionRects, meta->numRegionRects);

	if (rc < 0)
	{
		WLog_WARN(TAG, "freerdp_hevc_decompress failure: %" PRId32 ", ignoring update.", rc);
		return CHANNEL_RC_OK;
	}

	for (UINT32 i = 0; i < meta->numRegionRects; i++)
	{
		if (!gdi_surface_invalidate_rect(surface, &(meta->regionRects[i])))
			goto fail;
	}

	status = IFCALLRESULT(CHANNEL_RC_OK, context->UpdateSurfaceArea, context, surface->surfaceId,
	                      meta->numRegionRects, meta->regionRects);

	if (status != CHANNEL_RC_OK)
		goto fail;

	status = gdi_interFrameUpdate(gdi, context);

fail:
	return status;
}
#endif

/**
 * Function description
 *
 * @return 0 on success, otherwise a Win32 error code
 */
WINPR_ATTR_NODISCARD
static UINT gdi_SurfaceCommand_AVC444(rdpGdi* gdi, RdpgfxClientContext* context,
                                      const RDPGFX_SURFACE_COMMAND* cmd)
{
#ifdef WITH_GFX_H264
	INT32 rc = 0;
	UINT status = ERROR_INTERNAL_ERROR;
	gdiGfxSurface* surface = nullptr;
	RDPGFX_AVC444_BITMAP_STREAM* bs = nullptr;
	RDPGFX_AVC420_BITMAP_STREAM* avc1 = nullptr;
	RDPGFX_H264_METABLOCK* meta1 = nullptr;
	RDPGFX_AVC420_BITMAP_STREAM* avc2 = nullptr;
	RDPGFX_H264_METABLOCK* meta2 = nullptr;
	WINPR_ASSERT(gdi);
	WINPR_ASSERT(context);
	WINPR_ASSERT(cmd);

	WINPR_ASSERT(context->GetSurfaceData);
	surface =
	    (gdiGfxSurface*)context->GetSurfaceData(context, (UINT16)MIN(UINT16_MAX, cmd->surfaceId));

	if (!surface)
	{
		WLog_ERR(TAG, "unable to retrieve surfaceData for surfaceId=%" PRIu32 "", cmd->surfaceId);
		return ERROR_NOT_FOUND;
	}

	if (!surface->h264)
	{
		surface->h264 = h264_context_new(FALSE);

		if (!surface->h264)
		{
			WLog_ERR(TAG, "unable to create h264 context");
			return ERROR_NOT_ENOUGH_MEMORY;
		}

		if (!h264_context_set_option(
		        surface->h264, H264_CONTEXT_OPTION_HW_ACCEL,
		        freerdp_settings_get_bool(gdi->context->settings, FreeRDP_SoftwareGdi) ? 0 : 1))
			return ERROR_INTERNAL_ERROR;
		if (!h264_context_reset(surface->h264, surface->width, surface->height))
			return ERROR_INTERNAL_ERROR;
	}

	if (!surface->h264)
		return ERROR_NOT_SUPPORTED;

	if (!is_within_surface(surface, cmd))
		return ERROR_INVALID_DATA;

	bs = (RDPGFX_AVC444_BITMAP_STREAM*)cmd->extra;

	if (!bs)
		return ERROR_INTERNAL_ERROR;

	avc1 = &bs->bitstream[0];
	avc2 = &bs->bitstream[1];
	meta1 = &avc1->meta;
	meta2 = &avc2->meta;
	const UINT64 startNS = winpr_GetTickCount64NS();
	rc = avc444_decompress(surface->h264, bs->LC, meta1->regionRects, meta1->numRegionRects,
	                       avc1->data, avc1->length, meta2->regionRects, meta2->numRegionRects,
	                       avc2->data, avc2->length, surface->data, surface->format,
	                       surface->scanline, surface->width, surface->height, cmd->codecId);

	gdi_report_decode(context, cmd->codecId, startNS, surface);

	if (rc < 0)
	{
		WLog_WARN(TAG, "avc444_decompress failure: %" PRId32 ", ignoring update.", rc);
		return CHANNEL_RC_OK;
	}

	for (UINT32 i = 0; i < meta1->numRegionRects; i++)
	{
		if (!gdi_surface_invalidate_rect(surface, &(meta1->regionRects[i])))
			goto fail;
	}

	status = IFCALLRESULT(CHANNEL_RC_OK, context->UpdateSurfaceArea, context, surface->surfaceId,
	                      meta1->numRegionRects, meta1->regionRects);

	if (status != CHANNEL_RC_OK)
		goto fail;
	status = ERROR_INTERNAL_ERROR;

	for (UINT32 i = 0; i < meta2->numRegionRects; i++)
	{
		if (!gdi_surface_invalidate_rect(surface, &(meta2->regionRects[i])))
			goto fail;
	}

	status = IFCALLRESULT(CHANNEL_RC_OK, context->UpdateSurfaceArea, context, surface->surfaceId,
	                      meta2->numRegionRects, meta2->regionRects);

	if (status != CHANNEL_RC_OK)
		goto fail;

	status = gdi_interFrameUpdate(gdi, context);

fail:
	return status;
#else
	return ERROR_NOT_SUPPORTED;
#endif
}

WINPR_ATTR_NODISCARD
static BOOL gdi_apply_alpha(BYTE* data, UINT32 format, UINT32 stride, RECTANGLE_16* rect,
                            UINT32 startOffsetX, UINT32 count, BYTE a)
{
	UINT32 written = 0;
	BOOL first = TRUE;
	const UINT32 bpp = FreeRDPGetBytesPerPixel(format);
	WINPR_ASSERT(rect);

	for (size_t y = rect->top; y < rect->bottom; y++)
	{
		BYTE* line = &data[y * stride];

		for (size_t x = first ? rect->left + startOffsetX : rect->left; x < rect->right; x++)
		{
			BYTE r = 0;
			BYTE g = 0;
			BYTE b = 0;

			if (written == count)
				return TRUE;

			BYTE* src = &line[x * bpp];
			UINT32 color = FreeRDPReadColor(src, format);
			FreeRDPSplitColor(color, format, &r, &g, &b, nullptr, nullptr);
			color = FreeRDPGetColor(format, r, g, b, a);
			FreeRDPWriteColor(src, format, color);
			written++;
		}

		first = FALSE;
	}

	return TRUE;
}
/**
 * Function description
 *
 * @return 0 on success, otherwise a Win32 error code
 */
WINPR_ATTR_NODISCARD
static UINT gdi_SurfaceCommand_Alpha(rdpGdi* gdi, RdpgfxClientContext* context,
                                     const RDPGFX_SURFACE_COMMAND* cmd)
{
	UINT status = ERROR_INTERNAL_ERROR;
	UINT16 alphaSig = 0;
	UINT16 compressed = 0;
	RECTANGLE_16 invalidRect;
	wStream buffer = WINPR_C_ARRAY_INIT;
	WINPR_ASSERT(gdi);
	WINPR_ASSERT(context);
	WINPR_ASSERT(cmd);

	wStream* s = Stream_StaticConstInit(&buffer, cmd->data, cmd->length);

	if (!Stream_CheckAndLogRequiredLength(TAG, s, 4))
		return ERROR_INVALID_DATA;

	WINPR_ASSERT(context->GetSurfaceData);
	gdiGfxSurface* surface =
	    (gdiGfxSurface*)context->GetSurfaceData(context, (UINT16)MIN(UINT16_MAX, cmd->surfaceId));

	if (!surface)
	{
		WLog_ERR(TAG, "unable to retrieve surfaceData for surfaceId=%" PRIu32 "", cmd->surfaceId);
		return ERROR_NOT_FOUND;
	}

	if (!is_within_surface(surface, cmd))
		return ERROR_INVALID_DATA;

	Stream_Read_UINT16(s, alphaSig);
	Stream_Read_UINT16(s, compressed);

	if (alphaSig != 0x414C)
		return ERROR_INVALID_DATA;

	if (compressed == 0)
	{
		if (!Stream_CheckAndLogRequiredLengthOfSize(TAG, s, cmd->height, cmd->width))
			return ERROR_INVALID_DATA;

		for (size_t y = cmd->top; y < cmd->top + cmd->height; y++)
		{
			BYTE* line = &surface->data[y * surface->scanline];

			for (size_t x = cmd->left; x < cmd->left + cmd->width; x++)
			{
				UINT32 color = 0;
				BYTE r = 0;
				BYTE g = 0;
				BYTE b = 0;
				BYTE a = 0;
				BYTE* src = &line[x * FreeRDPGetBytesPerPixel(surface->format)];
				Stream_Read_UINT8(s, a);
				color = FreeRDPReadColor(src, surface->format);
				FreeRDPSplitColor(color, surface->format, &r, &g, &b, nullptr, nullptr);
				color = FreeRDPGetColor(surface->format, r, g, b, a);
				FreeRDPWriteColor(src, surface->format, color);
			}
		}
	}
	else
	{
		UINT32 startOffsetX = 0;
		RECTANGLE_16 rect = { .left = (UINT16)MIN(UINT16_MAX, cmd->left),
			                  .top = (UINT16)MIN(UINT16_MAX, cmd->top),
			                  .right = (UINT16)MIN(UINT16_MAX, cmd->left + cmd->width),
			                  .bottom = (UINT16)MIN(UINT16_MAX, cmd->top + cmd->height) };
		UINT64 remaining = 1ull * cmd->width * cmd->height;

		while (rect.top < rect.bottom)
		{
			UINT32 count = 0;
			BYTE a = 0;

			if (!Stream_CheckAndLogRequiredLength(TAG, s, 2))
				return ERROR_INVALID_DATA;

			Stream_Read_UINT8(s, a);
			Stream_Read_UINT8(s, count);

			if (count >= 0xFF)
			{
				if (!Stream_CheckAndLogRequiredLength(TAG, s, 2))
					return ERROR_INVALID_DATA;

				Stream_Read_UINT16(s, count);

				if (count >= 0xFFFF)
				{
					if (!Stream_CheckAndLogRequiredLength(TAG, s, 4))
						return ERROR_INVALID_DATA;

					Stream_Read_UINT32(s, count);
				}
			}

			if (count > remaining)
			{
				WLog_ERR(TAG,
				         "alpha codec run length %" PRIu32 " exceeds the remaining %" PRIu64
				         " pixels of the %" PRIu32 "x%" PRIu32 " destination rectangle",
				         count, remaining, cmd->width, cmd->height);
				return ERROR_INVALID_DATA;
			}
			remaining -= count;
			if (!gdi_apply_alpha(surface->data, surface->format, surface->scanline, &rect,
			                     startOffsetX, count, a))
				return ERROR_INTERNAL_ERROR;

			startOffsetX += count;

			while (startOffsetX >= cmd->width)
			{
				startOffsetX -= cmd->width;
				rect.top++;
			}
		}
	}

	invalidRect.left = (UINT16)MIN(UINT16_MAX, cmd->left);
	invalidRect.top = (UINT16)MIN(UINT16_MAX, cmd->top);
	invalidRect.right = (UINT16)MIN(UINT16_MAX, cmd->right);
	invalidRect.bottom = (UINT16)MIN(UINT16_MAX, cmd->bottom);
	if (!gdi_surface_invalidate_rect(surface, &invalidRect))
		goto fail;
	status = IFCALLRESULT(CHANNEL_RC_OK, context->UpdateSurfaceArea, context, surface->surfaceId, 1,
	                      &invalidRect);

	if (status != CHANNEL_RC_OK)
		goto fail;

	status = gdi_interFrameUpdate(gdi, context);

fail:
	return status;
}

#if defined(WITH_GFX_FRAME_DUMP)
static void dump_cmd(const RDPGFX_SURFACE_COMMAND* cmd, UINT32 frameId)
{
	static UINT64 xxx = 0;
	const char* path = "/tmp/dump/";
	WINPR_ASSERT(cmd);
	char fname[1024] = WINPR_C_ARRAY_INIT;

	if (_snprintf(fname, sizeof(fname), "%s/%08" PRIx64 ".raw", path, xxx++) < 0)
		return;

	FILE* fp = fopen(fname, "w");
	if (!fp)
		return;
	(void)fprintf(fp, "frameid: %" PRIu32 "\n", frameId);
	(void)fprintf(fp, "surfaceId: %" PRIu32 "\n", cmd->surfaceId);
	(void)fprintf(fp, "codecId: %" PRIu32 "\n", cmd->codecId);
	(void)fprintf(fp, "contextId: %" PRIu32 "\n", cmd->contextId);
	(void)fprintf(fp, "format: %" PRIu32 "\n", cmd->format);
	(void)fprintf(fp, "left: %" PRIu32 "\n", cmd->left);
	(void)fprintf(fp, "top: %" PRIu32 "\n", cmd->top);
	(void)fprintf(fp, "right: %" PRIu32 "\n", cmd->right);
	(void)fprintf(fp, "bottom: %" PRIu32 "\n", cmd->bottom);
	(void)fprintf(fp, "width: %" PRIu32 "\n", cmd->width);
	(void)fprintf(fp, "height: %" PRIu32 "\n", cmd->height);
	(void)fprintf(fp, "length: %" PRIu32 "\n", cmd->length);

	char* bdata = crypto_base64_encode_ex(cmd->data, cmd->length, FALSE);
	(void)fprintf(fp, "data: %s\n", bdata);
	free(bdata);
	fclose(fp);
}
#endif

/**
 * Function description
 *
 * @return 0 on success, otherwise a Win32 error code
 */
WINPR_ATTR_NODISCARD
static UINT gdi_SurfaceCommand_Progressive(rdpGdi* gdi, RdpgfxClientContext* context,
                                           const RDPGFX_SURFACE_COMMAND* cmd)
{
	INT32 rc = 0;
	UINT status = ERROR_INTERNAL_ERROR;
	gdiGfxSurface* surface = nullptr;
	REGION16 invalidRegion;
	const RECTANGLE_16* rects = nullptr;
	UINT32 nrRects = 0;
	/**
	 * Note: Since this comes via a Wire-To-Surface-2 PDU the
	 * cmd's top/left/right/bottom/width/height members are always zero!
	 * The update region is determined during decompression.
	 */
	WINPR_ASSERT(gdi);
	WINPR_ASSERT(context);
	WINPR_ASSERT(cmd);
	const UINT16 surfaceId = (UINT16)MIN(UINT16_MAX, cmd->surfaceId);

	WINPR_ASSERT(context->GetSurfaceData);
	surface = (gdiGfxSurface*)context->GetSurfaceData(context, surfaceId);

	if (!surface)
	{
		WLog_ERR(TAG, "unable to retrieve surfaceData for surfaceId=%" PRIu32 "", cmd->surfaceId);
		return ERROR_NOT_FOUND;
	}

	if (!is_within_surface(surface, cmd))
		return ERROR_INVALID_DATA;

	WINPR_ASSERT(surface->codecs);
	rc = progressive_create_surface_context(surface->codecs->progressive, surfaceId, surface->width,
	                                        surface->height);

	if (rc < 0)
	{
		WLog_ERR(TAG, "progressive_create_surface_context failure: %" PRId32 "", rc);
		return ERROR_INTERNAL_ERROR;
	}

	region16_init(&invalidRegion);

	rc = progressive_decompress(surface->codecs->progressive, cmd->data, cmd->length, surface->data,
	                            surface->format, surface->scanline, cmd->left, cmd->top,
	                            &invalidRegion, surfaceId, gdi->frameId);

	if (rc < 0)
	{
		WLog_ERR(TAG, "progressive_decompress failure: %" PRId32 "", rc);
		goto fail;
	}

	rects = region16_rects(&invalidRegion, &nrRects);
	status = IFCALLRESULT(CHANNEL_RC_OK, context->UpdateSurfaceArea, context, surface->surfaceId,
	                      nrRects, rects);

	if (status != CHANNEL_RC_OK)
		goto fail;

	status = ERROR_INTERNAL_ERROR;
	for (UINT32 x = 0; x < nrRects; x++)
	{
		if (!gdi_surface_invalidate_rect(surface, &rects[x]))
			goto fail;
	}

	status = gdi_interFrameUpdate(gdi, context);

fail:

	region16_uninit(&invalidRegion);
	return status;
}

/**
 * Function description
 *
 * @return 0 on success, otherwise a Win32 error code
 */
WINPR_ATTR_NODISCARD
static UINT gdi_SurfaceCommand(RdpgfxClientContext* context, const RDPGFX_SURFACE_COMMAND* cmd)
{
	UINT status = CHANNEL_RC_OK;
	rdpGdi* gdi = nullptr;

	if (!context || !cmd)
		return ERROR_INVALID_PARAMETER;

	gdi = (rdpGdi*)context->custom;

	EnterCriticalSection(&context->mux);
	const UINT16 codecId = WINPR_ASSERTING_INT_CAST(UINT16, cmd->codecId);
	WLog_Print(gdi->log, WLOG_TRACE,
	           "surfaceId=%" PRIu32 ", codec=%s [%" PRIu32 "], contextId=%" PRIu32 ", format=%s, "
	           "left=%" PRIu32 ", top=%" PRIu32 ", right=%" PRIu32 ", bottom=%" PRIu32
	           ", width=%" PRIu32 ", height=%" PRIu32 " "
	           "length=%" PRIu32 ", data=%p, extra=%p",
	           cmd->surfaceId, rdpgfx_get_codec_id_string(codecId), cmd->codecId, cmd->contextId,
	           FreeRDPGetColorFormatName(cmd->format), cmd->left, cmd->top, cmd->right, cmd->bottom,
	           cmd->width, cmd->height, cmd->length, (void*)cmd->data, (void*)cmd->extra);
#if defined(WITH_GFX_FRAME_DUMP)
	dump_cmd(cmd, gdi->frameId);
#endif

	WINPR_ASSERT(context->GetSurfaceData);
	gdiGfxSurface* surface =
	    (gdiGfxSurface*)context->GetSurfaceData(context, (UINT16)MIN(UINT16_MAX, cmd->surfaceId));
	if (surface && (surface->pictureCodec != cmd->codecId))
		gdi_surface_settle(context, surface);

	switch (codecId)
	{
		case RDPGFX_CODECID_UNCOMPRESSED:
			status = gdi_SurfaceCommand_Uncompressed(gdi, context, cmd);
			break;

#if defined(WITH_GFX_AV1) || defined(WITH_GFX_AV2)
		case RDPGFX_CODECID_AV1:
			/* the codec ID is shared, the confirmed caps version tells AV1 from AV2 */
			switch (context->ConfirmedCaps.version)
			{
#if defined(WITH_GFX_AV1)
				case RDPGFX_CAPVERSION_FRDP_1:
					status = gdi_SurfaceCommand_AV1(gdi, context, cmd);
					break;
#endif
#if defined(WITH_GFX_AV2)
				case RDPGFX_CAPVERSION_FRDP_2:
					status = gdi_SurfaceCommand_AV2(gdi, context, cmd);
					break;
#endif
				default:
					WLog_ERR(TAG,
					         "SurfaceCommand %s [0x%08" PRIX16 "] not valid with caps 0x%08" PRIX32,
					         rdpgfx_get_codec_id_string(codecId), codecId,
					         context->ConfirmedCaps.version);
					status = ERROR_INVALID_DATA;
					break;
			}
			break;
#endif

		case RDPGFX_CODECID_CAVIDEO:
			status = gdi_SurfaceCommand_RemoteFX(gdi, context, cmd);
			break;

		case RDPGFX_CODECID_CLEARCODEC:
			status = gdi_SurfaceCommand_ClearCodec(gdi, context, cmd);
			break;

		case RDPGFX_CODECID_PLANAR:
			status = gdi_SurfaceCommand_Planar(gdi, context, cmd);
			break;

		case RDPGFX_CODECID_AVC420:
			status = gdi_SurfaceCommand_AVC420(gdi, context, cmd);
			break;

		case RDPGFX_CODECID_AVC444v2:
		case RDPGFX_CODECID_AVC444:
			status = gdi_SurfaceCommand_AVC444(gdi, context, cmd);
			break;

#if defined(WITH_GFX_AZURE)
		case RDPGFX_CODECID_HEVC444:
		case RDPGFX_CODECID_HEVC420:
			status = gdi_SurfaceCommand_HEVC(gdi, context, cmd);
			break;
#endif

		case RDPGFX_CODECID_ALPHA:
			status = gdi_SurfaceCommand_Alpha(gdi, context, cmd);
			break;

		case RDPGFX_CODECID_CAPROGRESSIVE:
			status = gdi_SurfaceCommand_Progressive(gdi, context, cmd);
			break;

		case RDPGFX_CODECID_CAPROGRESSIVE_V2:
			WLog_WARN(TAG, "SurfaceCommand %s [0x%08" PRIX16 "] not implemented",
			          rdpgfx_get_codec_id_string(codecId), codecId);
			break;

		default:
			WLog_WARN(TAG, "Invalid SurfaceCommand %s [0x%08" PRIX16 "]",
			          rdpgfx_get_codec_id_string(codecId), codecId);
			break;
	}

	LeaveCriticalSection(&context->mux);
	return status;
}

/**
 * Function description
 *
 * @return 0 on success, otherwise a Win32 error code
 */
WINPR_ATTR_NODISCARD
static UINT
gdi_DeleteEncodingContext(RdpgfxClientContext* context,
                          const RDPGFX_DELETE_ENCODING_CONTEXT_PDU* deleteEncodingContext)
{
	WINPR_ASSERT(context);
	WINPR_ASSERT(deleteEncodingContext);
	WINPR_UNUSED(context);
	WINPR_UNUSED(deleteEncodingContext);
	return CHANNEL_RC_OK;
}

/**
 * Function description
 *
 * @return 0 on success, otherwise a Win32 error code
 */
WINPR_ATTR_NODISCARD
static UINT gdi_CreateSurface(RdpgfxClientContext* context,
                              const RDPGFX_CREATE_SURFACE_PDU* createSurface)
{
	UINT rc = ERROR_INTERNAL_ERROR;
	gdiGfxSurface* surface = nullptr;
	rdpGdi* gdi = nullptr;
	WINPR_ASSERT(context);
	WINPR_ASSERT(createSurface);
	gdi = (rdpGdi*)context->custom;
	WINPR_ASSERT(gdi);
	WINPR_ASSERT(gdi->context);
	EnterCriticalSection(&context->mux);
	surface = (gdiGfxSurface*)calloc(1, sizeof(gdiGfxSurface));

	if (!surface)
		goto fail;

	if (!freerdp_settings_get_bool(gdi->context->settings, FreeRDP_DeactivateClientDecoding))
	{
		/* nullptr if gdi_graphics_pipeline_init_ex failed to set up the codecs */
		surface->codecs = context->codecs;

		if (!surface->codecs)
		{
			WLog_ERR(TAG, "global GDI codecs aren't set");
			free(surface);
			goto fail;
		}
	}

	surface->surfaceId = createSurface->surfaceId;
	surface->width = gfx_align_scanline(createSurface->width, 16);
	surface->height = gfx_align_scanline(createSurface->height, 16);
	surface->mappedWidth = createSurface->width;
	surface->mappedHeight = createSurface->height;
	surface->outputTargetWidth = createSurface->width;
	surface->outputTargetHeight = createSurface->height;

	const BOOL rails =
	    freerdp_settings_get_bool(gdi->context->settings, FreeRDP_RemoteApplicationMode);
	switch (createSurface->pixelFormat)
	{
		case GFX_PIXEL_FORMAT_ARGB_8888:
			surface->format = PIXEL_FORMAT_BGRA32;
			break;

		case GFX_PIXEL_FORMAT_XRGB_8888:
			surface->format = rails ? PIXEL_FORMAT_BGRA32 : PIXEL_FORMAT_BGRX32;
			break;

		default:
			free(surface);
			goto fail;
	}

	if ((surface->width > UINT32_MAX / 4 - 64) || (surface->height > UINT32_MAX - 64))
	{
		free(surface);
		goto fail;
	}

	/* Align to multiples of 16, but also add additional 64 bytes so SIMD implementations do not
	 * accidentally read out of bound.
	 * Also add 4 extra lines for the same reason */
	surface->scanline = gfx_align_scanline(surface->width * 4UL, 16) + 64ul;
	surface->data = (BYTE*)winpr_aligned_calloc(surface->scanline, surface->height + 4ull, 16);

	if (!surface->data)
	{
		free(surface);
		goto fail;
	}

	for (UINT64 y = 0; y < surface->height; y++)
		memset(&surface->data[surface->scanline * y], 0xFF, surface->scanline);
	region16_init(&surface->invalidRegion);
	region16_init(&surface->pictureRegion);

	WINPR_ASSERT(context->SetSurfaceData);
	rc = context->SetSurfaceData(context, surface->surfaceId, (void*)surface);
fail:
	LeaveCriticalSection(&context->mux);
	return rc;
}

/**
 * Function description
 *
 * @return 0 on success, otherwise a Win32 error code
 */
WINPR_ATTR_NODISCARD
static UINT gdi_DeleteSurface(RdpgfxClientContext* context,
                              const RDPGFX_DELETE_SURFACE_PDU* deleteSurface)
{
	UINT rc = CHANNEL_RC_OK;
	UINT res = ERROR_INTERNAL_ERROR;
	rdpCodecs* codecs = nullptr;
	gdiGfxSurface* surface = nullptr;
	EnterCriticalSection(&context->mux);

	WINPR_ASSERT(context->GetSurfaceData);
	surface = (gdiGfxSurface*)context->GetSurfaceData(context, deleteSurface->surfaceId);

	if (surface)
	{
		if (surface->windowMapped)
			rc = IFCALLRESULT(CHANNEL_RC_OK, context->UnmapWindowForSurface, context,
			                  surface->windowId);

		res = gdi_surface_release_output(context, surface);
		if (res)
			rc = res;

#ifdef WITH_GFX_H264
		h264_context_free(surface->h264);
#if defined(WITH_GFX_AZURE)
		freerdp_hevc_context_free(surface->hevc);
#endif
#endif
#if defined(WITH_GFX_AV1)
		freerdp_av1_context_free(surface->av1);
#endif
#if defined(WITH_GFX_AV2)
		freerdp_av2_context_free(surface->av2);
#endif
		region16_uninit(&surface->invalidRegion);
		region16_uninit(&surface->pictureRegion);
		codecs = surface->codecs;
		winpr_aligned_free(surface->data);
		free(surface);
	}

	WINPR_ASSERT(context->SetSurfaceData);
	res = context->SetSurfaceData(context, deleteSurface->surfaceId, nullptr);
	if (res)
		rc = res;

	if (codecs && codecs->progressive)
		progressive_delete_surface_context(codecs->progressive, deleteSurface->surfaceId);

	LeaveCriticalSection(&context->mux);
	return rc;
}

WINPR_ATTR_NODISCARD
static BOOL intersect_rect(const RECTANGLE_16* rect, const gdiGfxSurface* surface,
                           RECTANGLE_16* prect)
{
	WINPR_ASSERT(rect);
	WINPR_ASSERT(surface);
	WINPR_ASSERT(prect);

	if (rect->left > rect->right)
		return FALSE;
	if (rect->left > surface->width)
		return FALSE;
	if (rect->top > rect->bottom)
		return FALSE;
	if (rect->top > surface->height)
		return FALSE;
	prect->left = rect->left;
	prect->top = rect->top;

	prect->right = MIN(rect->right, WINPR_ASSERTING_INT_CAST(UINT16, surface->width));
	prect->bottom = MIN(rect->bottom, WINPR_ASSERTING_INT_CAST(UINT16, surface->height));
	return TRUE;
}

/**
 * Function description
 *
 * @return 0 on success, otherwise a Win32 error code
 */
WINPR_ATTR_NODISCARD
static UINT gdi_SolidFill(RdpgfxClientContext* context, const RDPGFX_SOLID_FILL_PDU* solidFill)
{
	UINT status = ERROR_INTERNAL_ERROR;
	BYTE a = 0xff;
	RECTANGLE_16 invalidRect = WINPR_C_ARRAY_INIT;
	rdpGdi* gdi = (rdpGdi*)context->custom;

	EnterCriticalSection(&context->mux);

	WINPR_ASSERT(context->GetSurfaceData);
	gdiGfxSurface* surface = (gdiGfxSurface*)context->GetSurfaceData(context, solidFill->surfaceId);

	if (!surface)
		goto fail;

	gdi_surface_settle(context, surface);

	{
		const BYTE b = solidFill->fillPixel.B;
		const BYTE g = solidFill->fillPixel.G;
		const BYTE r = solidFill->fillPixel.R;

		/* [MS-RDPEGFX] 3.3.5.4 Processing an RDPGFX_SOLIDFILL_PDU message
		 * https://learn.microsoft.com/en-us/windows/win32/gdi/binary-raster-operations
		 *
		 * this sounds like the alpha value is always ignored.
		 */
		const UINT32 color = FreeRDPGetColor(surface->format, r, g, b, a);
		for (UINT16 index = 0; index < solidFill->fillRectCount; index++)
		{
			const RECTANGLE_16* rect = &(solidFill->fillRects[index]);

			if (!intersect_rect(rect, surface, &invalidRect))
				goto fail;

			const UINT32 nWidth = invalidRect.right - invalidRect.left;
			const UINT32 nHeight = invalidRect.bottom - invalidRect.top;

			if (!freerdp_image_fill(surface->data, surface->format, surface->scanline,
			                        invalidRect.left, invalidRect.top, nWidth, nHeight, color))
				goto fail;

			if (!gdi_surface_invalidate_rect(surface, &invalidRect))
				goto fail;
		}
	}

	status = IFCALLRESULT(CHANNEL_RC_OK, context->UpdateSurfaceArea, context, surface->surfaceId,
	                      solidFill->fillRectCount, solidFill->fillRects);

	if (status != CHANNEL_RC_OK)
		goto fail;

	LeaveCriticalSection(&context->mux);

	return gdi_interFrameUpdate(gdi, context);
fail:
	LeaveCriticalSection(&context->mux);
	return status;
}

/**
 * Function description
 *
 * @return 0 on success, otherwise a Win32 error code
 */
WINPR_ATTR_NODISCARD
static UINT gdi_SurfaceToSurface(RdpgfxClientContext* context,
                                 const RDPGFX_SURFACE_TO_SURFACE_PDU* surfaceToSurface)
{
	UINT status = ERROR_INTERNAL_ERROR;
	BOOL sameSurface = 0;
	const RECTANGLE_16* rectSrc = nullptr;
	RECTANGLE_16 invalidRect;
	gdiGfxSurface* surfaceSrc = nullptr;
	gdiGfxSurface* surfaceDst = nullptr;
	rdpGdi* gdi = (rdpGdi*)context->custom;
	EnterCriticalSection(&context->mux);
	rectSrc = &(surfaceToSurface->rectSrc);

	WINPR_ASSERT(context->GetSurfaceData);
	surfaceSrc = (gdiGfxSurface*)context->GetSurfaceData(context, surfaceToSurface->surfaceIdSrc);
	sameSurface = (surfaceToSurface->surfaceIdSrc == surfaceToSurface->surfaceIdDest);

	if (!sameSurface)
		surfaceDst =
		    (gdiGfxSurface*)context->GetSurfaceData(context, surfaceToSurface->surfaceIdDest);
	else
		surfaceDst = surfaceSrc;

	if (!surfaceSrc || !surfaceDst)
		goto fail;

	gdi_surface_settle(context, surfaceSrc);
	gdi_surface_settle(context, surfaceDst);

	if (!is_rect_valid(rectSrc, surfaceSrc->width, surfaceSrc->height))
		goto fail;

	{
		const UINT32 nWidth = rectSrc->right - rectSrc->left;
		const UINT32 nHeight = rectSrc->bottom - rectSrc->top;

		for (UINT16 index = 0; index < surfaceToSurface->destPtsCount; index++)
		{
			const RDPGFX_POINT16* destPt = &surfaceToSurface->destPts[index];
			const RECTANGLE_16 rect = { destPt->x, destPt->y,
				                        (UINT16)MIN(UINT16_MAX, destPt->x + nWidth),
				                        (UINT16)MIN(UINT16_MAX, destPt->y + nHeight) };
			if (!is_rect_valid(&rect, surfaceDst->width, surfaceDst->height))
				goto fail;

			const UINT32 rwidth = rect.right - rect.left;
			const UINT32 rheight = rect.bottom - rect.top;
			if (!freerdp_image_copy(surfaceDst->data, surfaceDst->format, surfaceDst->scanline,
			                        destPt->x, destPt->y, rwidth, rheight, surfaceSrc->data,
			                        surfaceSrc->format, surfaceSrc->scanline, rectSrc->left,
			                        rectSrc->top, nullptr, FREERDP_FLIP_NONE))
				goto fail;

			invalidRect = rect;
			if (!gdi_surface_invalidate_rect(surfaceDst, &invalidRect))
				goto fail;
			status = IFCALLRESULT(CHANNEL_RC_OK, context->UpdateSurfaceArea, context,
			                      surfaceDst->surfaceId, 1, &invalidRect);

			if (status != CHANNEL_RC_OK)
				goto fail;
			status = ERROR_INTERNAL_ERROR;
		}
	}

	LeaveCriticalSection(&context->mux);

	return gdi_interFrameUpdate(gdi, context);
fail:
	LeaveCriticalSection(&context->mux);
	return status;
}

static void gdi_GfxCacheEntryFree(gdiGfxCacheEntry* entry)
{
	if (!entry)
		return;
	free(entry->data);
	free(entry);
}

WINPR_ATTR_MALLOC(gdi_GfxCacheEntryFree, 1)
static gdiGfxCacheEntry* gdi_GfxCacheEntryNew(UINT64 cacheKey, UINT32 width, UINT32 height,
                                              UINT32 format)
{
	gdiGfxCacheEntry* cacheEntry = (gdiGfxCacheEntry*)calloc(1, sizeof(gdiGfxCacheEntry));
	if (!cacheEntry)
		goto fail;

	cacheEntry->cacheKey = cacheKey;
	cacheEntry->width = width;
	cacheEntry->height = height;
	cacheEntry->format = format;

	const UINT32 bpp = MAX(4, FreeRDPGetBytesPerPixel(format));
	cacheEntry->scanline = gfx_align_scanline(cacheEntry->width * bpp, 16);

	if ((cacheEntry->width > 0) && (cacheEntry->height > 0))
	{
		cacheEntry->data = (BYTE*)calloc(cacheEntry->height, cacheEntry->scanline);

		if (!cacheEntry->data)
			goto fail;
	}
	return cacheEntry;
fail:
	gdi_GfxCacheEntryFree(cacheEntry);
	return nullptr;
}

/**
 * Function description
 *
 * @return 0 on success, otherwise a Win32 error code
 */
WINPR_ATTR_NODISCARD
static UINT gdi_SurfaceToCache(RdpgfxClientContext* context,
                               const RDPGFX_SURFACE_TO_CACHE_PDU* surfaceToCache)
{
	gdiGfxCacheEntry* cacheEntry = nullptr;
	UINT rc = ERROR_INTERNAL_ERROR;
	EnterCriticalSection(&context->mux);
	const RECTANGLE_16* rect = &(surfaceToCache->rectSrc);

	WINPR_ASSERT(context->GetSurfaceData);
	gdiGfxSurface* surface =
	    (gdiGfxSurface*)context->GetSurfaceData(context, surfaceToCache->surfaceId);

	if (!surface)
		goto fail;

	gdi_surface_settle(context, surface);

	if (!is_rect_valid(rect, surface->width, surface->height))
		goto fail;

	cacheEntry = gdi_GfxCacheEntryNew(surfaceToCache->cacheKey, (UINT32)(rect->right - rect->left),
	                                  (UINT32)(rect->bottom - rect->top), surface->format);

	if (!cacheEntry)
		goto fail;

	if (!cacheEntry->data)
		goto fail;

	if (!freerdp_image_copy_no_overlap(cacheEntry->data, cacheEntry->format, cacheEntry->scanline,
	                                   0, 0, cacheEntry->width, cacheEntry->height, surface->data,
	                                   surface->format, surface->scanline, rect->left, rect->top,
	                                   nullptr, FREERDP_FLIP_NONE))
		goto fail;

	{
		RDPGFX_EVICT_CACHE_ENTRY_PDU evict = { surfaceToCache->cacheSlot };
		WINPR_ASSERT(context->EvictCacheEntry);
		rc = context->EvictCacheEntry(context, &evict);
		if (rc != CHANNEL_RC_OK)
			goto fail;
	}

	WINPR_ASSERT(context->SetCacheSlotData);
	rc = context->SetCacheSlotData(context, surfaceToCache->cacheSlot, (void*)cacheEntry);
fail:
	if (rc != CHANNEL_RC_OK)
		gdi_GfxCacheEntryFree(cacheEntry);
	LeaveCriticalSection(&context->mux);
	if (rc != CHANNEL_RC_OK)
		return rc;

	/* the output takes over what the client drew from a picture */
	return gdi_interFrameUpdate((rdpGdi*)context->custom, context);
}

/**
 * Function description
 *
 * @return 0 on success, otherwise a Win32 error code
 */
WINPR_ATTR_NODISCARD
static UINT gdi_CacheToSurface(RdpgfxClientContext* context,
                               const RDPGFX_CACHE_TO_SURFACE_PDU* cacheToSurface)
{
	UINT status = ERROR_INTERNAL_ERROR;
	gdiGfxSurface* surface = nullptr;
	gdiGfxCacheEntry* cacheEntry = nullptr;
	RECTANGLE_16 invalidRect;
	rdpGdi* gdi = (rdpGdi*)context->custom;

	EnterCriticalSection(&context->mux);

	WINPR_ASSERT(context->GetSurfaceData);
	surface = (gdiGfxSurface*)context->GetSurfaceData(context, cacheToSurface->surfaceId);

	WINPR_ASSERT(context->GetCacheSlotData);
	cacheEntry = (gdiGfxCacheEntry*)context->GetCacheSlotData(context, cacheToSurface->cacheSlot);

	if (!surface || !cacheEntry)
		goto fail;

	gdi_surface_settle(context, surface);

	for (UINT16 index = 0; index < cacheToSurface->destPtsCount; index++)
	{
		const RDPGFX_POINT16* destPt = &cacheToSurface->destPts[index];
		const RECTANGLE_16 rect = { destPt->x, destPt->y,
			                        (UINT16)MIN(UINT16_MAX, destPt->x + cacheEntry->width),
			                        (UINT16)MIN(UINT16_MAX, destPt->y + cacheEntry->height) };

		if (rectangle_is_empty(&rect))
			continue;

		if (!is_rect_valid(&rect, surface->width, surface->height))
			goto fail;

		const UINT32 w = rect.right - rect.left;
		const UINT32 h = rect.bottom - rect.top;
		if (!freerdp_image_copy_no_overlap(surface->data, surface->format, surface->scanline,
		                                   destPt->x, destPt->y, w, h, cacheEntry->data,
		                                   cacheEntry->format, cacheEntry->scanline, 0, 0, nullptr,
		                                   FREERDP_FLIP_NONE))
			goto fail;

		invalidRect = rect;
		if (!gdi_surface_invalidate_rect(surface, &invalidRect))
			goto fail;
		status = IFCALLRESULT(CHANNEL_RC_OK, context->UpdateSurfaceArea, context,
		                      surface->surfaceId, 1, &invalidRect);

		if (status != CHANNEL_RC_OK)
			goto fail;
		status = ERROR_INTERNAL_ERROR;
	}

	LeaveCriticalSection(&context->mux);

	return gdi_interFrameUpdate(gdi, context);

fail:
	LeaveCriticalSection(&context->mux);
	return status;
}

/**
 * Function description
 *
 * @return 0 on success, otherwise a Win32 error code
 */
WINPR_ATTR_NODISCARD
static UINT gdi_CacheImportReply(RdpgfxClientContext* context,
                                 const RDPGFX_CACHE_IMPORT_REPLY_PDU* cacheImportReply)
{
	UINT16 count = 0;
	const UINT16* slots = nullptr;
	UINT error = CHANNEL_RC_OK;

	slots = cacheImportReply->cacheSlots;
	count = cacheImportReply->importedEntriesCount;

	for (UINT16 index = 0; index < count; index++)
	{
		UINT16 cacheSlot = slots[index];

		if (cacheSlot == 0)
			continue;

		WINPR_ASSERT(context->GetCacheSlotData);
		gdiGfxCacheEntry* cacheEntry =
		    (gdiGfxCacheEntry*)context->GetCacheSlotData(context, cacheSlot);

		if (cacheEntry)
			continue;

		cacheEntry = gdi_GfxCacheEntryNew(cacheSlot, 0, 0, PIXEL_FORMAT_BGRX32);

		if (!cacheEntry)
			return ERROR_INTERNAL_ERROR;

		WINPR_ASSERT(context->SetCacheSlotData);
		error = context->SetCacheSlotData(context, cacheSlot, (void*)cacheEntry);

		if (error)
		{
			WLog_ERR(TAG, "CacheImportReply: SetCacheSlotData failed with error %" PRIu32 "",
			         error);
			gdi_GfxCacheEntryFree(cacheEntry);
			break;
		}
	}

	return error;
}

WINPR_ATTR_NODISCARD
static UINT gdi_ImportCacheEntry(RdpgfxClientContext* context, UINT16 cacheSlot,
                                 const PERSISTENT_CACHE_ENTRY* importCacheEntry)
{
	UINT error = ERROR_INTERNAL_ERROR;
	gdiGfxCacheEntry* cacheEntry = nullptr;

	if (cacheSlot == 0)
		return CHANNEL_RC_OK;

	cacheEntry = gdi_GfxCacheEntryNew(importCacheEntry->key64, importCacheEntry->width,
	                                  importCacheEntry->height, PIXEL_FORMAT_BGRX32);

	if (!cacheEntry)
		goto fail;

	if (!freerdp_image_copy_no_overlap(cacheEntry->data, cacheEntry->format, cacheEntry->scanline,
	                                   0, 0, cacheEntry->width, cacheEntry->height,
	                                   importCacheEntry->data, PIXEL_FORMAT_BGRX32, 0, 0, 0,
	                                   nullptr, FREERDP_FLIP_NONE))
		goto fail;

	{
		RDPGFX_EVICT_CACHE_ENTRY_PDU evict = { cacheSlot };
		WINPR_ASSERT(context->EvictCacheEntry);
		error = context->EvictCacheEntry(context, &evict);
	}
	if (error != CHANNEL_RC_OK)
		goto fail;

	WINPR_ASSERT(context->SetCacheSlotData);
	error = context->SetCacheSlotData(context, cacheSlot, (void*)cacheEntry);

fail:
	if (error)
	{
		gdi_GfxCacheEntryFree(cacheEntry);
		WLog_ERR(TAG, "ImportCacheEntry: SetCacheSlotData failed with error %" PRIu32 "", error);
	}

	return error;
}

WINPR_ATTR_NODISCARD
static UINT gdi_ExportCacheEntry(RdpgfxClientContext* context, UINT16 cacheSlot,
                                 PERSISTENT_CACHE_ENTRY* exportCacheEntry)
{
	WINPR_ASSERT(context->GetCacheSlotData);
	gdiGfxCacheEntry* cacheEntry = (gdiGfxCacheEntry*)context->GetCacheSlotData(context, cacheSlot);

	if (cacheEntry)
	{
		exportCacheEntry->key64 = cacheEntry->cacheKey;
		exportCacheEntry->width = (UINT16)MIN(UINT16_MAX, cacheEntry->width);
		exportCacheEntry->height = (UINT16)MIN(UINT16_MAX, cacheEntry->height);
		const UINT64 size = 4ull * cacheEntry->width * cacheEntry->height;
		if (size > UINT32_MAX)
			return ERROR_NOT_FOUND;

		exportCacheEntry->size = WINPR_ASSERTING_INT_CAST(UINT32, size);
		exportCacheEntry->flags = 0;
		exportCacheEntry->data = cacheEntry->data;
		return CHANNEL_RC_OK;
	}

	return ERROR_NOT_FOUND;
}

/**
 * Function description
 *
 * @return 0 on success, otherwise a Win32 error code
 */
WINPR_ATTR_NODISCARD
static UINT gdi_EvictCacheEntry(RdpgfxClientContext* context,
                                const RDPGFX_EVICT_CACHE_ENTRY_PDU* evictCacheEntry)
{
	gdiGfxCacheEntry* cacheEntry = nullptr;
	UINT rc = ERROR_NOT_FOUND;

	WINPR_ASSERT(context);
	WINPR_ASSERT(evictCacheEntry);

	EnterCriticalSection(&context->mux);

	WINPR_ASSERT(context->GetCacheSlotData);
	cacheEntry = (gdiGfxCacheEntry*)context->GetCacheSlotData(context, evictCacheEntry->cacheSlot);

	gdi_GfxCacheEntryFree(cacheEntry);

	WINPR_ASSERT(context->SetCacheSlotData);
	rc = context->SetCacheSlotData(context, evictCacheEntry->cacheSlot, nullptr);
	LeaveCriticalSection(&context->mux);
	return rc;
}

/**
 * Function description
 *
 * @return 0 on success, otherwise a Win32 error code
 */
WINPR_ATTR_NODISCARD
static UINT gdi_MapSurfaceToOutput(RdpgfxClientContext* context,
                                   const RDPGFX_MAP_SURFACE_TO_OUTPUT_PDU* surfaceToOutput)
{
	UINT rc = ERROR_INTERNAL_ERROR;
	gdiGfxSurface* surface = nullptr;
	EnterCriticalSection(&context->mux);

	WINPR_ASSERT(context->GetSurfaceData);
	surface = (gdiGfxSurface*)context->GetSurfaceData(context, surfaceToOutput->surfaceId);

	if (!surface)
		goto fail;

	if (surface->windowMapped)
	{
		WLog_WARN(TAG, "surface already windowMapped when trying to set outputMapped");
		goto fail;
	}

	rc = gdi_release_output(context, nullptr);
	if (rc != CHANNEL_RC_OK)
		goto fail;

	surface->outputMapped = TRUE;
	surface->outputOriginX = surfaceToOutput->outputOriginX;
	surface->outputOriginY = surfaceToOutput->outputOriginY;
	surface->outputTargetWidth = surface->mappedWidth;
	surface->outputTargetHeight = surface->mappedHeight;
	region16_clear(&surface->invalidRegion);
	rc = CHANNEL_RC_OK;
fail:
	LeaveCriticalSection(&context->mux);
	return rc;
}

WINPR_ATTR_NODISCARD
static UINT
gdi_MapSurfaceToScaledOutput(RdpgfxClientContext* context,
                             const RDPGFX_MAP_SURFACE_TO_SCALED_OUTPUT_PDU* surfaceToOutput)
{
	UINT rc = ERROR_INTERNAL_ERROR;
	gdiGfxSurface* surface = nullptr;
	EnterCriticalSection(&context->mux);

	WINPR_ASSERT(context->GetSurfaceData);
	surface = (gdiGfxSurface*)context->GetSurfaceData(context, surfaceToOutput->surfaceId);

	if (!surface)
		goto fail;

	if (surface->windowMapped)
	{
		WLog_WARN(TAG, "surface already windowMapped when trying to set outputMapped");
		goto fail;
	}

	rc = gdi_release_output(context, nullptr);
	if (rc != CHANNEL_RC_OK)
		goto fail;

	surface->outputMapped = TRUE;
	surface->outputOriginX = surfaceToOutput->outputOriginX;
	surface->outputOriginY = surfaceToOutput->outputOriginY;
	surface->outputTargetWidth = surfaceToOutput->targetWidth;
	surface->outputTargetHeight = surfaceToOutput->targetHeight;
	region16_clear(&surface->invalidRegion);
	rc = CHANNEL_RC_OK;
fail:
	LeaveCriticalSection(&context->mux);
	return rc;
}

/**
 * Function description
 *
 * @return 0 on success, otherwise a Win32 error code
 */
WINPR_ATTR_NODISCARD
static UINT gdi_MapSurfaceToWindow(RdpgfxClientContext* context,
                                   const RDPGFX_MAP_SURFACE_TO_WINDOW_PDU* surfaceToWindow)
{
	UINT rc = ERROR_INTERNAL_ERROR;
	gdiGfxSurface* surface = nullptr;
	EnterCriticalSection(&context->mux);

	WINPR_ASSERT(context->GetSurfaceData);
	surface = (gdiGfxSurface*)context->GetSurfaceData(context, surfaceToWindow->surfaceId);

	if (!surface)
		goto fail;

	if (surface->outputMapped)
	{
		WLog_WARN(TAG, "surface already outputMapped when trying to set windowMapped");
		goto fail;
	}

	if (surface->windowMapped)
	{
		if (surface->windowId != surfaceToWindow->windowId)
		{
			WLog_WARN(TAG, "surface windowId mismatch, has %" PRIu64 ", expected %" PRIu64,
			          surface->windowId, surfaceToWindow->windowId);
			goto fail;
		}
	}
	surface->windowMapped = TRUE;

	surface->windowId = surfaceToWindow->windowId;
	surface->mappedWidth = surfaceToWindow->mappedWidth;
	if (surface->mappedWidth > surface->width)
	{
		WLog_WARN(TAG, "surface mappedWidth[%" PRIu32 "] > width[%" PRIu32 "]",
		          surface->mappedWidth, surface->width);
		goto fail;
	}
	surface->mappedHeight = surfaceToWindow->mappedHeight;
	if (surface->mappedHeight > surface->height)
	{
		WLog_WARN(TAG, "surface mappedHeight[%" PRIu32 "] > height[%" PRIu32 "]",
		          surface->mappedHeight, surface->height);
		goto fail;
	}
	surface->outputTargetWidth = surfaceToWindow->mappedWidth;
	surface->outputTargetHeight = surfaceToWindow->mappedHeight;
	rc = IFCALLRESULT(CHANNEL_RC_OK, context->MapWindowForSurface, context,
	                  surfaceToWindow->surfaceId, surfaceToWindow->windowId);
fail:
	LeaveCriticalSection(&context->mux);
	return rc;
}

WINPR_ATTR_NODISCARD
static UINT
gdi_MapSurfaceToScaledWindow(RdpgfxClientContext* context,
                             const RDPGFX_MAP_SURFACE_TO_SCALED_WINDOW_PDU* surfaceToWindow)
{
	UINT rc = ERROR_INTERNAL_ERROR;
	gdiGfxSurface* surface = nullptr;
	EnterCriticalSection(&context->mux);

	WINPR_ASSERT(context->GetSurfaceData);
	surface = (gdiGfxSurface*)context->GetSurfaceData(context, surfaceToWindow->surfaceId);

	if (!surface)
		goto fail;

	if (surface->outputMapped)
	{
		WLog_WARN(TAG, "surface already outputMapped when trying to set windowMapped");
		goto fail;
	}

	if (surface->windowMapped)
	{
		if (surface->windowId != surfaceToWindow->windowId)
		{
			WLog_WARN(TAG, "surface windowId mismatch, has %" PRIu64 ", expected %" PRIu64,
			          surface->windowId, surfaceToWindow->windowId);
			goto fail;
		}
	}
	surface->windowMapped = TRUE;

	surface->windowId = surfaceToWindow->windowId;
	surface->mappedWidth = surfaceToWindow->mappedWidth;
	if (surface->mappedWidth > surface->width)
	{
		WLog_WARN(TAG, "surface mappedWidth[%" PRIu32 "] > width[%" PRIu32 "]",
		          surface->mappedWidth, surface->width);
		goto fail;
	}

	surface->mappedHeight = surfaceToWindow->mappedHeight;
	if (surface->mappedHeight > surface->height)
	{
		WLog_WARN(TAG, "surface mappedHeight[%" PRIu32 "] > height[%" PRIu32 "]",
		          surface->mappedHeight, surface->height);
		goto fail;
	}
	surface->outputTargetWidth = surfaceToWindow->targetWidth;
	surface->outputTargetHeight = surfaceToWindow->targetHeight;
	rc = IFCALLRESULT(CHANNEL_RC_OK, context->MapWindowForSurface, context,
	                  surfaceToWindow->surfaceId, surfaceToWindow->windowId);
fail:
	LeaveCriticalSection(&context->mux);
	return rc;
}

BOOL gdi_graphics_pipeline_init(rdpGdi* gdi, RdpgfxClientContext* gfx)
{
	return gdi_graphics_pipeline_init_ex(gdi, gfx, nullptr, nullptr, nullptr);
}

BOOL gdi_graphics_pipeline_init_ex(rdpGdi* gdi, RdpgfxClientContext* gfx,
                                   pcRdpgfxMapWindowForSurface map,
                                   pcRdpgfxUnmapWindowForSurface unmap,
                                   pcRdpgfxUpdateSurfaceArea update)
{
	if (!gdi || !gfx || !gdi->context || !gdi->context->settings)
		return FALSE;

	rdpContext* context = gdi->context;
	rdpSettings* settings = context->settings;

	gdi->gfx = gfx;
	gfx->custom = (void*)gdi;
	gfx->ResetGraphics = gdi_ResetGraphics;
	gfx->StartFrame = gdi_StartFrame;
	gfx->EndFrame = gdi_EndFrame;
	gfx->SurfaceCommand = gdi_SurfaceCommand;
	gfx->DeleteEncodingContext = gdi_DeleteEncodingContext;
	gfx->CreateSurface = gdi_CreateSurface;
	gfx->DeleteSurface = gdi_DeleteSurface;
	gfx->SolidFill = gdi_SolidFill;
	gfx->SurfaceToSurface = gdi_SurfaceToSurface;
	gfx->SurfaceToCache = gdi_SurfaceToCache;
	gfx->CacheToSurface = gdi_CacheToSurface;
	gfx->CacheImportReply = gdi_CacheImportReply;
	gfx->ImportCacheEntry = gdi_ImportCacheEntry;
	gfx->ExportCacheEntry = gdi_ExportCacheEntry;
	gfx->EvictCacheEntry = gdi_EvictCacheEntry;
	gfx->MapSurfaceToOutput = gdi_MapSurfaceToOutput;
	gfx->MapSurfaceToWindow = gdi_MapSurfaceToWindow;
	gfx->MapSurfaceToScaledOutput = gdi_MapSurfaceToScaledOutput;
	gfx->MapSurfaceToScaledWindow = gdi_MapSurfaceToScaledWindow;
	gfx->UpdateSurfaces = gdi_UpdateSurfaces;
	gfx->MapWindowForSurface = map;
	gfx->UnmapWindowForSurface = unmap;
	gfx->UpdateSurfaceArea = update;

	/* The callbacks installed above lock gfx->mux and stay registered if the codec setup below
	 * fails, so the lock must be initialized before anything can fail. */
	InitializeCriticalSection(&gfx->mux);
	PROFILER_CREATE(gfx->SurfaceProfiler, "GFX-PROFILER")

	if (!freerdp_settings_get_bool(settings, FreeRDP_DeactivateClientDecoding))
	{
		const UINT32 w = freerdp_settings_get_uint32(settings, FreeRDP_DesktopWidth);
		const UINT32 h = freerdp_settings_get_uint32(settings, FreeRDP_DesktopHeight);
		const UINT32 flags = freerdp_settings_get_uint32(settings, FreeRDP_ThreadingFlags);

		gfx->codecs = freerdp_client_codecs_new(flags);
		if (!gfx->codecs)
			return FALSE;
		if (!freerdp_client_codecs_prepare(gfx->codecs, FREERDP_CODEC_ALL, w, h))
		{
			/* Do not leave half initialized codecs behind, the callbacks reject nullptr */
			freerdp_client_codecs_free(gfx->codecs);
			gfx->codecs = nullptr;
			return FALSE;
		}
	}

	/**
	 * gdi->graphicsReset will be removed in FreeRDP v3 from public headers,
	 * since the EGFX Reset Graphics PDU seems to be optional.
	 * There are still some clients that expect and check it and therefore
	 * we simply initialize it with TRUE here for now.
	 */
	gdi->graphicsReset = TRUE;
	if (freerdp_settings_get_bool(settings, FreeRDP_DeactivateClientDecoding))
	{
		gfx->UpdateSurfaceArea = nullptr;
		gfx->UpdateSurfaces = nullptr;
		gfx->SurfaceCommand = nullptr;
	}

	return TRUE;
}

void gdi_graphics_pipeline_uninit(rdpGdi* gdi, RdpgfxClientContext* gfx)
{
	if (gdi)
		gdi->gfx = nullptr;

	if (!gfx)
		return;

	gfx->custom = nullptr;
	freerdp_client_codecs_free(gfx->codecs);
	gfx->codecs = nullptr;
	DeleteCriticalSection(&gfx->mux);
	PROFILER_PRINT_HEADER
	PROFILER_PRINT(gfx->SurfaceProfiler)
	PROFILER_PRINT_FOOTER
	PROFILER_FREE(gfx->SurfaceProfiler)
}
