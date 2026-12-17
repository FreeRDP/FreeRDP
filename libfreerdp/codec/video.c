/**
 * FreeRDP: A Remote Desktop Protocol Implementation
 * Video Codec Wrappers
 *
 * Copyright 2026 Devolutions Inc.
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

#include <string.h>

#include <winpr/assert.h>
#include <winpr/wlog.h>
#include <winpr/stream.h>
#include <winpr/synch.h>
#include <freerdp/log.h>

#include <freerdp/codec/video.h>
#include <freerdp/codec/h264.h>

#define VTAG FREERDP_TAG("codec.video")

#if defined(WITH_SWSCALE) || defined(WITH_MEDIACODEC) || defined(WITH_APPLE_VIDEOTOOLBOX)
static UINT32 video_get_h264_bitrate(wLog* log, UINT32 height)
{
	static struct
	{
		UINT32 height;
		UINT32 bitrate;
	} bitrates[] = {
		{ 1080, 2700 }, { 720, 1250 }, { 480, 700 }, { 360, 400 },
		{ 240, 170 },   { 180, 140 },  { 0, 100 },
	};
	const size_t nBitrates = ARRAYSIZE(bitrates);

	for (size_t i = 0; i < nBitrates; i++)
	{
		if (height >= bitrates[i].height)
		{
			UINT32 bitrate = bitrates[i].bitrate;
			WLog_Print(log, WLOG_DEBUG, "Auto-calculated H.264 bitrate: %u kbps", bitrate);
			return bitrate * 1000;
		}
	}

	WINPR_ASSERT(FALSE);
	return 0;
}
#endif

#if defined(WITH_SWSCALE)

/* Forward declarations for static functions */
static BOOL freerdp_video_fill_plane_info(wLog* log, BYTE* data[4], int lineSize[4],
                                          FREERDP_VIDEO_FORMAT format, UINT32 width, UINT32 height,
                                          const BYTE* buffer);

#include "image_ffmpeg.h"

/* MJPEG decoder only available when NOT using runtime loading */
#if defined(WITH_VIDEO_FFMPEG) && !defined(WITH_SWSCALE_LOADING)
#define WITH_MJPEG_DECODER
#include <libavcodec/avcodec.h>
#endif

struct s_FREERDP_VIDEO_CONTEXT
{
	UINT32 width;
	UINT32 height;
	struct SwsContext* sws;
	/* what sws was made for: a frame of another size or format needs another context */
	UINT32 swsWidth;
	UINT32 swsHeight;
	enum AVPixelFormat swsSrcFormat;
	enum AVPixelFormat swsDstFormat;

#if defined(WITH_MJPEG_DECODER)
	AVCodecContext* mjpegDecoder;
	AVPacket* mjpegPacket;
	AVFrame* mjpegFrame;
#endif

	H264_CONTEXT* h264;
	BOOL h264Configured;
	UINT32 h264Framerate;
	UINT32 h264Bitrate;
	UINT32 h264UsageType;
	wLog* log;
};

/**
 * @brief Map FREERDP_VIDEO_FORMAT to AVPixelFormat
 */
static enum AVPixelFormat video_format_to_av(wLog* log, FREERDP_VIDEO_FORMAT format)
{
	switch (format)
	{
		/* Compressed formats - not pixel formats */
		case FREERDP_VIDEO_FORMAT_MJPEG:
		case FREERDP_VIDEO_FORMAT_H264:
			return AV_PIX_FMT_NONE;

		/* Planar YUV formats */
		case FREERDP_VIDEO_FORMAT_YUV420P:
			return AV_PIX_FMT_YUV420P;
		case FREERDP_VIDEO_FORMAT_NV12:
			return AV_PIX_FMT_NV12;

		/* Packed YUV formats */
		case FREERDP_VIDEO_FORMAT_YUYV422:
			return AV_PIX_FMT_YUYV422;

		/* RGB formats */
		case FREERDP_VIDEO_FORMAT_RGB24:
			return AV_PIX_FMT_RGB24;
		case FREERDP_VIDEO_FORMAT_RGB32:
			return AV_PIX_FMT_RGB32;

		case FREERDP_VIDEO_FORMAT_NONE:
		default:
			WLog_Print(log, WLOG_WARN, "Could not map FREERDP_VIDEO_FORMAT %s [0x%08" PRIx32 "]",
			           freerdp_video_format_string(format), format);
			return AV_PIX_FMT_NONE;
	}
}

/*
 * What the build was configured with is not what the process can do: an avcodec without the
 * MJPEG decoder, or with no H.264 encoder (an LGPL FFmpeg of decoders only), still defines
 * WITH_VIDEO_FFMPEG. Both are asked once, the way freerdp_codec_support_status probes the H.264
 * encoder (h264.c), so a conversion announced here also works in freerdp_video_sample_convert.
 */
static INIT_ONCE video_probe_once = INIT_ONCE_STATIC_INIT;
static BOOL video_mjpeg_decoder = FALSE;
static BOOL video_h264_encoder = FALSE;

static BOOL CALLBACK video_probe(PINIT_ONCE once, PVOID param, PVOID* context)
{
	WINPR_UNUSED(once);
	WINPR_UNUSED(param);
	WINPR_UNUSED(context);

#if defined(WITH_MJPEG_DECODER)
	video_mjpeg_decoder = avcodec_find_decoder(AV_CODEC_ID_MJPEG) != nullptr;
#endif

#if defined(WITH_OPENH264) || defined(WITH_VIDEO_FFMPEG) || defined(WITH_MEDIA_FOUNDATION) || \
    defined(WITH_MEDIACODEC) || defined(WITH_APPLE_VIDEOTOOLBOX)
	H264_CONTEXT* h264 = h264_context_new(TRUE);
	video_h264_encoder = h264 != nullptr;
	h264_context_free(h264);
#endif

	WLog_Print(WLog_Get(VTAG), WLOG_DEBUG, "MJPEG decoder: %s, H.264 encoder: %s",
	           video_mjpeg_decoder ? "yes" : "no", video_h264_encoder ? "yes" : "no");
	return TRUE;
}

BOOL freerdp_video_available(void)
{
	return freerdp_swscale_available() && freerdp_avutil_available();
}

/* FFmpeg takes sizes as int: checked where the context's size is set, so each later cast of
 * context->width and context->height to int is safe */
static BOOL video_size_fits_int(UINT32 width, UINT32 height)
{
	return (width <= INT32_MAX) && (height <= INT32_MAX);
}

FREERDP_VIDEO_CONTEXT* freerdp_video_context_new(UINT32 width, UINT32 height)
{
	FREERDP_VIDEO_CONTEXT* context = nullptr;

	wLog* log = WLog_Get(VTAG);
	if (!freerdp_video_available())
	{
		WLog_Print(log, WLOG_ERROR, "Video codecs not available - FFmpeg not loaded");
		return nullptr;
	}

	context = (FREERDP_VIDEO_CONTEXT*)calloc(1, sizeof(FREERDP_VIDEO_CONTEXT));
	if (!context)
		return nullptr;

	context->log = log;
	if (!video_size_fits_int(width, height))
	{
		WLog_Print(context->log, WLOG_ERROR, "Invalid dimensions: %ux%u", width, height);
		goto fail;
	}
	context->width = width;
	context->height = height;

#if defined(WITH_MJPEG_DECODER)
	/* Initialize MJPEG decoder */
	/* an avcodec without it still converts the raw formats: only MJPEG input is refused
	 * (freerdp_video_conversion_supported, freerdp_video_decode_mjpeg) */
	const AVCodec* codec = avcodec_find_decoder(AV_CODEC_ID_MJPEG);
	if (codec)
	{
		context->mjpegDecoder = avcodec_alloc_context3(codec);
		if (!context->mjpegDecoder)
		{
			WLog_Print(context->log, WLOG_ERROR, "avcodec_alloc_context3 failed");
			goto fail;
		}

		context->mjpegDecoder->width = (int)width;
		context->mjpegDecoder->height = (int)height;
		/* Abort on minor errors to skip corrupted frames */
		context->mjpegDecoder->err_recognition |= AV_EF_EXPLODE;

		if (avcodec_open2(context->mjpegDecoder, codec, nullptr) < 0)
		{
			WLog_Print(context->log, WLOG_ERROR, "avcodec_open2 failed");
			goto fail;
		}

		context->mjpegPacket = av_packet_alloc();
		if (!context->mjpegPacket)
		{
			WLog_Print(context->log, WLOG_ERROR, "av_packet_alloc failed");
			goto fail;
		}

		context->mjpegFrame = av_frame_alloc();
		if (!context->mjpegFrame)
		{
			WLog_Print(context->log, WLOG_ERROR, "av_frame_alloc failed");
			goto fail;
		}
	}
#endif

	return context;

fail:
	freerdp_video_context_free(context);
	return nullptr;
}

void freerdp_video_context_free(FREERDP_VIDEO_CONTEXT* context)
{
	if (!context)
		return;

	if (context->sws)
	{
		freerdp_sws_freeContext(context->sws);
		context->sws = nullptr;
	}

#if defined(WITH_MJPEG_DECODER)
	if (context->mjpegFrame)
		av_frame_free(&context->mjpegFrame);

	if (context->mjpegPacket)
	{
		context->mjpegPacket->data = nullptr;
		context->mjpegPacket->size = 0;
		av_packet_free(&context->mjpegPacket);
	}

	if (context->mjpegDecoder)
		avcodec_free_context(&context->mjpegDecoder);
#endif

	if (context->h264)
	{
		h264_context_free(context->h264);
		context->h264 = nullptr;
	}

	free(context);
}

BOOL freerdp_video_context_reconfigure(FREERDP_VIDEO_CONTEXT* context, UINT32 width, UINT32 height,
                                       UINT32 framerate, UINT32 bitrate, UINT32 usageType)
{
	WINPR_ASSERT(context);

	if ((width == 0) || (height == 0) || !video_size_fits_int(width, height))
	{
		WLog_Print(context->log, WLOG_ERROR, "Invalid dimensions: %ux%u", width, height);
		return FALSE;
	}

	if (bitrate == 0)
		bitrate = video_get_h264_bitrate(context->log, height);

	/* Raw output needs no encoder: without one, only the size is taken, and H.264 output
	 * stays refused (h264Configured) */
	if (!InitOnceExecuteOnce(&video_probe_once, video_probe, nullptr, nullptr))
		return FALSE;
	if (!video_h264_encoder)
	{
		context->width = width;
		context->height = height;
		return TRUE;
	}

	if (!context->h264)
	{
		context->h264 = h264_context_new(TRUE);
		if (!context->h264)
		{
			WLog_Print(context->log, WLOG_ERROR, "h264_context_new failed");
			return FALSE;
		}
	}

	if (!h264_context_set_option(context->h264, H264_CONTEXT_OPTION_USAGETYPE, usageType))
		goto fail;

	if (!h264_context_set_option(context->h264, H264_CONTEXT_OPTION_FRAMERATE, framerate))
		goto fail;

	if (!h264_context_set_option(context->h264, H264_CONTEXT_OPTION_BITRATE, bitrate))
		goto fail;

	if (!h264_context_set_option(context->h264, H264_CONTEXT_OPTION_RATECONTROL,
	                             H264_RATECONTROL_CQP))
		goto fail;

	if (!h264_context_set_option(context->h264, H264_CONTEXT_OPTION_QP, 26))
		goto fail;

	if (!h264_context_set_option(context->h264, H264_CONTEXT_OPTION_HW_ACCEL, FALSE))
		goto fail;

	if (!context->h264Configured || (context->width != width) || (context->height != height))
	{
		if (!h264_context_reset(context->h264, width, height))
		{
			WLog_Print(context->log, WLOG_ERROR, "h264_context_reset failed");
			goto fail;
		}
	}

	context->h264Framerate = framerate;
	context->h264Bitrate = bitrate;
	context->h264UsageType = usageType;
	context->h264Configured = TRUE;
	context->width = width;
	context->height = height;

	return TRUE;

fail:
	if (context->h264)
	{
		h264_context_free(context->h264);
		context->h264 = nullptr;
	}
	return FALSE;
}

static BOOL freerdp_video_decode_mjpeg(FREERDP_VIDEO_CONTEXT* context, const BYTE* srcData,
                                       size_t srcSize, BYTE* dstData[4], int dstLineSize[4],
                                       enum AVPixelFormat* dstFormat);

static BOOL freerdp_video_convert_to_yuv(FREERDP_VIDEO_CONTEXT* context, const BYTE* srcData[4],
                                         const int srcLineSize[4], enum AVPixelFormat srcFormat,
                                         BYTE* dstData[3], const int dstLineSize[3],
                                         FREERDP_VIDEO_FORMAT dstFormat, UINT32 width,
                                         UINT32 height);

BOOL freerdp_video_sample_convert(FREERDP_VIDEO_CONTEXT* context, FREERDP_VIDEO_FORMAT srcFormat,
                                  const void* srcSampleData, size_t srcSampleLength,
                                  FREERDP_VIDEO_FORMAT dstFormat, wStream* output)
{
	WINPR_ASSERT(context);
	WINPR_ASSERT(srcSampleData);
	WINPR_ASSERT(output);

	if (srcFormat == dstFormat)
	{
		if (!Stream_EnsureRemainingCapacity(output, srcSampleLength))
			return FALSE;
		Stream_Write(output, srcSampleData, srcSampleLength);
		return TRUE;
	}

	if (!freerdp_video_available())
	{
		WLog_Print(context->log, WLOG_ERROR, "Video codecs not available");
		return FALSE;
	}

	if (srcSampleLength == 0)
	{
		WLog_Print(context->log, WLOG_ERROR, "Invalid source sample length: 0");
		return FALSE;
	}

	if (!freerdp_video_conversion_supported(srcFormat, dstFormat))
	{
		WLog_Print(context->log, WLOG_ERROR, "Conversion from format %u to %u not supported",
		           srcFormat, dstFormat);
		return FALSE;
	}

	const BOOL srcCompressed =
	    (srcFormat == FREERDP_VIDEO_FORMAT_MJPEG || srcFormat == FREERDP_VIDEO_FORMAT_H264);
	const BOOL dstCompressed =
	    (dstFormat == FREERDP_VIDEO_FORMAT_MJPEG || dstFormat == FREERDP_VIDEO_FORMAT_H264);

	BYTE* intermediate_data[4] = WINPR_C_ARRAY_INIT;
	int intermediate_linesize[4] = WINPR_C_ARRAY_INIT;
	enum AVPixelFormat intermediate_format = AV_PIX_FMT_NONE;

	if (srcCompressed)
	{
		if (srcFormat == FREERDP_VIDEO_FORMAT_MJPEG)
		{
			if (!freerdp_video_decode_mjpeg(context, (const BYTE*)srcSampleData, srcSampleLength,
			                                intermediate_data, intermediate_linesize,
			                                &intermediate_format))
			{
				WLog_Print(context->log, WLOG_ERROR, "MJPEG decoding failed");
				return FALSE;
			}
		}
		else if (srcFormat == FREERDP_VIDEO_FORMAT_H264)
		{
			WLog_Print(context->log, WLOG_ERROR, "H264 decoding not supported");
			return FALSE;
		}
	}
	else
	{
		intermediate_format = video_format_to_av(context->log, srcFormat);

		/* a raw sample is read as a whole frame of the context's size: it may come from the
		 * remote side (a camera server), so it must hold that frame */
		int srcLineSize[4] = WINPR_C_ARRAY_INIT;
		BYTE* srcPlanes[4] = WINPR_C_ARRAY_INIT;
		const int srcSize =
		    (intermediate_format == AV_PIX_FMT_NONE) ||
		            (freerdp_av_image_fill_linesizes(srcLineSize, intermediate_format,
		                                             (int)context->width) < 0)
		        ? -1
		        : freerdp_av_image_fill_pointers(srcPlanes, intermediate_format,
		                                         (int)context->height, nullptr, srcLineSize);
		if ((srcSize <= 0) || (srcSampleLength < (size_t)srcSize))
		{
			WLog_Print(context->log, WLOG_ERROR,
			           "Sample of %" PRIuz " bytes, a %" PRIu32 "x%" PRIu32 " %s frame needs %d",
			           srcSampleLength, context->width, context->height,
			           freerdp_video_format_string(srcFormat), srcSize);
			return FALSE;
		}
	}

	if (dstFormat == FREERDP_VIDEO_FORMAT_H264)
	{
		if (!context->h264Configured)
		{
			WLog_Print(context->log, WLOG_ERROR, "H264 encoder not configured");
			return FALSE;
		}

		/* h264_get_yuv_buffer gives I420, the input every H.264 subsystem takes */
		const FREERDP_VIDEO_FORMAT yuvFormat = FREERDP_VIDEO_FORMAT_YUV420P;

		BYTE* yuvData[3] = WINPR_C_ARRAY_INIT;
		UINT32 yuvStrides[3] = WINPR_C_ARRAY_INIT;

		if (h264_get_yuv_buffer(context->h264, 0, context->width, context->height, yuvData,
		                        yuvStrides) < 0)
		{
			WLog_Print(context->log, WLOG_ERROR, "h264_get_yuv_buffer failed");
			return FALSE;
		}

		int yuvLineSizes[4] = { (int)yuvStrides[0], (int)yuvStrides[1], (int)yuvStrides[2], 0 };

		if (srcCompressed)
		{
			const BYTE* cIntermediateData[4] = { intermediate_data[0], intermediate_data[1],
				                                 intermediate_data[2], intermediate_data[3] };
			if (!freerdp_video_convert_to_yuv(context, cIntermediateData, intermediate_linesize,
			                                  intermediate_format, yuvData, yuvLineSizes, yuvFormat,
			                                  context->width, context->height))
			{
				WLog_Print(context->log, WLOG_ERROR, "YUV conversion failed");
				return FALSE;
			}
		}
		else
		{
			BYTE* srcPlanes[4] = WINPR_C_ARRAY_INIT;
			int srcStrides[4] = WINPR_C_ARRAY_INIT;

			if (!freerdp_video_fill_plane_info(context->log, srcPlanes, srcStrides, srcFormat,
			                                   context->width, context->height,
			                                   (const BYTE*)srcSampleData))
			{
				WLog_Print(context->log, WLOG_ERROR, "Failed to fill plane info");
				return FALSE;
			}

			const BYTE* cSrcPlanes[4] = { srcPlanes[0], srcPlanes[1], srcPlanes[2], srcPlanes[3] };
			if (!freerdp_video_convert_to_yuv(
			        context, cSrcPlanes, srcStrides, video_format_to_av(context->log, srcFormat),
			        yuvData, yuvLineSizes, yuvFormat, context->width, context->height))
			{
				WLog_Print(context->log, WLOG_ERROR, "YUV conversion failed");
				return FALSE;
			}
		}

		BYTE* h264Data = nullptr;
		UINT32 h264Size = 0;

		if (h264_compress(context->h264, &h264Data, &h264Size) < 0)
		{
			WLog_Print(context->log, WLOG_ERROR, "H264 compression failed");
			return FALSE;
		}

		if (!Stream_EnsureRemainingCapacity(output, h264Size))
		{
			WLog_Print(context->log, WLOG_ERROR, "Failed to ensure stream capacity");
			return FALSE;
		}

		Stream_Write(output, h264Data, h264Size);
		return TRUE;
	}
	else if (dstCompressed)
	{
		WLog_Print(context->log, WLOG_ERROR, "Only H264 encoding is supported");
		return FALSE;
	}

	/* A raw frame: its planes packed without padding (av_image_fill_linesizes), as the camera
	 * formats of [MS-RDPECAM] carry them, written at the stream's position */
	const enum AVPixelFormat dstPixFmt = video_format_to_av(context->log, dstFormat);
	int dstLineSize[4] = WINPR_C_ARRAY_INIT;
	BYTE* dstPlanes[4] = WINPR_C_ARRAY_INIT;
	if ((dstPixFmt == AV_PIX_FMT_NONE) ||
	    (freerdp_av_image_fill_linesizes(dstLineSize, dstPixFmt, (int)context->width) < 0))
	{
		WLog_Print(context->log, WLOG_ERROR, "Unsupported output format %u", dstFormat);
		return FALSE;
	}

	const int dstSize = freerdp_av_image_fill_pointers(dstPlanes, dstPixFmt, (int)context->height,
	                                                   nullptr, dstLineSize);
	if ((dstSize <= 0) || !Stream_EnsureRemainingCapacity(output, (size_t)dstSize) ||
	    (freerdp_av_image_fill_pointers(dstPlanes, dstPixFmt, (int)context->height,
	                                    Stream_Pointer(output), dstLineSize) != dstSize))
	{
		WLog_Print(context->log, WLOG_ERROR, "Failed to lay out a %" PRIu32 "x%" PRIu32 " frame",
		           context->width, context->height);
		return FALSE;
	}

	BYTE* srcPlanes[4] = { intermediate_data[0], intermediate_data[1], intermediate_data[2],
		                   intermediate_data[3] };
	int srcStrides[4] = { intermediate_linesize[0], intermediate_linesize[1],
		                  intermediate_linesize[2], intermediate_linesize[3] };
	if (!srcCompressed &&
	    !freerdp_video_fill_plane_info(context->log, srcPlanes, srcStrides, srcFormat,
	                                   context->width, context->height, (const BYTE*)srcSampleData))
	{
		WLog_Print(context->log, WLOG_ERROR, "Failed to fill plane info");
		return FALSE;
	}

	const BYTE* cSrcPlanes[4] = { srcPlanes[0], srcPlanes[1], srcPlanes[2], srcPlanes[3] };
	if (!freerdp_video_convert_to_yuv(context, cSrcPlanes, srcStrides, intermediate_format,
	                                  dstPlanes, dstLineSize, dstFormat, context->width,
	                                  context->height))
	{
		WLog_Print(context->log, WLOG_ERROR, "Conversion to %s failed",
		           freerdp_video_format_string(dstFormat));
		return FALSE;
	}

	Stream_Seek(output, (size_t)dstSize);
	return TRUE;
}

static BOOL freerdp_video_decode_mjpeg(FREERDP_VIDEO_CONTEXT* context, const BYTE* srcData,
                                       size_t srcSize, BYTE* dstData[4], int dstLineSize[4],
                                       enum AVPixelFormat* dstFormat)
{
#if defined(WITH_MJPEG_DECODER)
	WINPR_ASSERT(context);
	WINPR_ASSERT(srcData);
	WINPR_ASSERT(dstData);
	WINPR_ASSERT(dstLineSize);
	WINPR_ASSERT(dstFormat);

	if (!context->mjpegDecoder)
	{
		WLog_Print(context->log, WLOG_ERROR, "MJPEG decoder not initialized");
		return FALSE;
	}

	context->mjpegPacket->data = WINPR_CAST_CONST_PTR_AWAY(srcData, uint8_t*);
	WINPR_ASSERT(srcSize <= INT32_MAX);
	context->mjpegPacket->size = (int)srcSize;

	if (avcodec_send_packet(context->mjpegDecoder, context->mjpegPacket) < 0)
	{
		WLog_Print(context->log, WLOG_ERROR, "avcodec_send_packet failed");
		return FALSE;
	}

	if (avcodec_receive_frame(context->mjpegDecoder, context->mjpegFrame) < 0)
	{
		WLog_Print(context->log, WLOG_ERROR, "avcodec_receive_frame failed");
		return FALSE;
	}

	/* The JPEG says its own size: from a remote camera it may not be the negotiated one, and
	 * the frame is read with the context's size */
	if ((context->mjpegFrame->width != (int)context->width) ||
	    (context->mjpegFrame->height != (int)context->height))
	{
		WLog_Print(context->log, WLOG_ERROR,
		           "MJPEG frame of %dx%d, the stream is %" PRIu32 "x%" PRIu32,
		           context->mjpegFrame->width, context->mjpegFrame->height, context->width,
		           context->height);
		av_frame_unref(context->mjpegFrame);
		return FALSE;
	}

	/* Copy plane pointers and line sizes */
	for (size_t i = 0; i < 4; i++)
	{
		dstData[i] = context->mjpegFrame->data[i];
		dstLineSize[i] = context->mjpegFrame->linesize[i];
	}

	/* the frame's own format: a later JPEG may change it (4:2:0, then 4:2:2) */
	*dstFormat = (enum AVPixelFormat)context->mjpegFrame->format;

	return TRUE;
#else
	WINPR_UNUSED(context);
	WINPR_UNUSED(srcData);
	WINPR_UNUSED(srcSize);
	WINPR_UNUSED(dstData);
	WINPR_UNUSED(dstLineSize);
	WINPR_UNUSED(dstFormat);
	WLog_Print(context->log, WLOG_ERROR,
	           "MJPEG decoder not available (requires direct FFmpeg linking)");
	return FALSE;
#endif
}

static BOOL freerdp_video_convert_to_yuv(FREERDP_VIDEO_CONTEXT* context, const BYTE* srcData[4],
                                         const int srcLineSize[4], enum AVPixelFormat srcFormat,
                                         BYTE* dstData[3], const int dstLineSize[3],
                                         FREERDP_VIDEO_FORMAT dstFormat, UINT32 width,
                                         UINT32 height)
{
	WINPR_ASSERT(context);
	WINPR_ASSERT(srcData);
	WINPR_ASSERT(srcLineSize);
	WINPR_ASSERT(dstData);
	WINPR_ASSERT(dstLineSize);

	if (!freerdp_swscale_available())
	{
		WLog_Print(context->log, WLOG_ERROR,
		           "swscale not available - install FFmpeg to enable video processing");
		return FALSE;
	}

	enum AVPixelFormat srcPixFmt = srcFormat;
	enum AVPixelFormat dstPixFmt = video_format_to_av(context->log, dstFormat);

	if (srcPixFmt == AV_PIX_FMT_NONE || dstPixFmt == AV_PIX_FMT_NONE)
	{
		WLog_Print(context->log, WLOG_ERROR, "Unsupported pixel format");
		return FALSE;
	}

	/* Create or reuse swscale context */
	struct SwsContext* sws = nullptr;
	BOOL needFree = FALSE;

	if (context && context->sws &&
	    ((context->swsWidth != width) || (context->swsHeight != height) ||
	     (context->swsSrcFormat != srcPixFmt) || (context->swsDstFormat != dstPixFmt)))
	{
		freerdp_sws_freeContext(context->sws);
		context->sws = nullptr;
	}

	if (context && context->sws)
	{
		sws = context->sws;
	}
	else
	{
		sws = freerdp_sws_getContext((int)width, (int)height, srcPixFmt, (int)width, (int)height,
		                             dstPixFmt, 0, nullptr, nullptr, nullptr);
		if (!sws)
		{
			WLog_Print(context->log, WLOG_ERROR, "sws_getContext failed");
			return FALSE;
		}

		if (context)
		{
			context->sws = sws;
			context->swsWidth = width;
			context->swsHeight = height;
			context->swsSrcFormat = srcPixFmt;
			context->swsDstFormat = dstPixFmt;
		}
		else
			needFree = TRUE;
	}

	/* Perform conversion */
	const BYTE* cSrcData[4] = { srcData[0], srcData[1], srcData[2], srcData[3] };

	/* sws_scale expects 4-element arrays, but caller may provide 3-element arrays for YUV */
	uint8_t* localDstData[4] = { dstData[0], dstData[1], dstData[2], nullptr };
	int localDstLineSize[4] = { dstLineSize[0], dstLineSize[1], dstLineSize[2], 0 };

	const int result = freerdp_sws_scale(sws, cSrcData, srcLineSize, 0, (int)height, localDstData,
	                                     localDstLineSize);

	if (needFree)
	{
		freerdp_sws_freeContext(sws);
	}

	return (result > 0);
}

static BOOL freerdp_video_fill_plane_info(wLog* log, BYTE* data[4], int lineSize[4],
                                          FREERDP_VIDEO_FORMAT format, UINT32 width, UINT32 height,
                                          const BYTE* buffer)
{
	WINPR_ASSERT(data);
	WINPR_ASSERT(lineSize);

	enum AVPixelFormat pixFmt = video_format_to_av(log, format);
	if (pixFmt == AV_PIX_FMT_NONE)
	{
		WLog_Print(log, WLOG_ERROR, "Unsupported pixel format");
		return FALSE;
	}

	if (!freerdp_avutil_available())
	{
		WLog_Print(log, WLOG_ERROR, "avutil not available");
		return FALSE;
	}

	if (freerdp_av_image_fill_linesizes(lineSize, pixFmt, (int)width) < 0)
	{
		WLog_Print(log, WLOG_ERROR, "av_image_fill_linesizes failed");
		return FALSE;
	}

	if (freerdp_av_image_fill_pointers(data, pixFmt, (int)height,
	                                   WINPR_CAST_CONST_PTR_AWAY(buffer, BYTE*), lineSize) < 0)
	{
		WLog_Print(log, WLOG_ERROR, "av_image_fill_pointers failed");
		return FALSE;
	}

	return TRUE;
}

BOOL freerdp_video_conversion_supported(FREERDP_VIDEO_FORMAT srcFormat,
                                        FREERDP_VIDEO_FORMAT dstFormat)
{
	if (srcFormat == dstFormat)
		return TRUE;

	if (!freerdp_video_available())
		return FALSE;

	if ((srcFormat == FREERDP_VIDEO_FORMAT_H264) || (dstFormat == FREERDP_VIDEO_FORMAT_MJPEG))
		return FALSE;

	if (!InitOnceExecuteOnce(&video_probe_once, video_probe, nullptr, nullptr))
		return FALSE;

	if ((srcFormat == FREERDP_VIDEO_FORMAT_MJPEG) && !video_mjpeg_decoder)
		return FALSE;

	if ((dstFormat == FREERDP_VIDEO_FORMAT_H264) && !video_h264_encoder)
		return FALSE;

	return TRUE;
}

#elif defined(WITH_MEDIACODEC) || defined(WITH_APPLE_VIDEOTOOLBOX) /* !WITH_SWSCALE */

/*
 * Without swscale, the H.264 encoder of MediaCodec (h264_mediacodec.c) still encodes the frames of
 * the camera of Android (channels/rdpecam/client/android), which come as NV12: their planes are
 * split here into the three of I420, in the buffer of h264_get_yuv_buffer, and h264_compress hands
 * them to the encoder. Nothing else is converted.
 * The same applies to VideoToolbox (h264_videotoolbox.c) and the camera of AVFoundation
 * (channels/rdpecam/client/avfoundation).
 */

/* The longest side that the encoder of MediaCodec takes (MEDIACODEC_MAXIMUM_DIMENSION of
 * h264_mediacodec.c). */
#define VIDEO_NV12_MAX_DIMENSION 16384

struct s_FREERDP_VIDEO_CONTEXT
{
	UINT32 width;
	UINT32 height;
	H264_CONTEXT* h264;
	BOOL h264Configured;
	wLog* log;
};

BOOL freerdp_video_available(void)
{
	/* FFmpeg is not loaded: NV12 to H.264 is all there is (freerdp_video_conversion_supported) */
	return FALSE;
}

FREERDP_VIDEO_CONTEXT* freerdp_video_context_new(UINT32 width, UINT32 height)
{
	FREERDP_VIDEO_CONTEXT* context =
	    (FREERDP_VIDEO_CONTEXT*)calloc(1, sizeof(FREERDP_VIDEO_CONTEXT));
	if (!context)
		return nullptr;

	context->log = WLog_Get(VTAG);
	context->width = width;
	context->height = height;
	return context;
}

void freerdp_video_context_free(FREERDP_VIDEO_CONTEXT* context)
{
	if (!context)
		return;

	h264_context_free(context->h264);
	free(context);
}

BOOL freerdp_video_conversion_supported(FREERDP_VIDEO_FORMAT srcFormat,
                                        FREERDP_VIDEO_FORMAT dstFormat)
{
	if (srcFormat == dstFormat)
		return TRUE;

	return (srcFormat == FREERDP_VIDEO_FORMAT_NV12) && (dstFormat == FREERDP_VIDEO_FORMAT_H264);
}

BOOL freerdp_video_context_reconfigure(FREERDP_VIDEO_CONTEXT* context, UINT32 width, UINT32 height,
                                       UINT32 framerate, UINT32 bitrate, UINT32 usageType)
{
	if (!context)
		return FALSE;

	/* NV12 shares one pair of chroma samples between two lines and two columns */
	if ((width == 0) || (height == 0) || ((width % 2) != 0) || ((height % 2) != 0) ||
	    (width > VIDEO_NV12_MAX_DIMENSION) || (height > VIDEO_NV12_MAX_DIMENSION))
	{
		WLog_Print(context->log, WLOG_ERROR, "Invalid dimensions: %" PRIu32 "x%" PRIu32, width,
		           height);
		return FALSE;
	}

	if (bitrate == 0)
		bitrate = video_get_h264_bitrate(context->log, height);

	/*
	 * Each sample reconfigures (ecam_encoder_compress): the encoder starts again on a new size
	 * only, and then as a new codec. h264_context_reset alone sets the new size and keeps the
	 * planes of h264_get_yuv_buffer, which yuv_ensure_buffer then makes again for a new stride
	 * only: a frame of the same width and more lines would be written past their end.
	 */
	const BOOL newSize =
	    !context->h264Configured || (context->width != width) || (context->height != height);
	if (newSize)
	{
		h264_context_free(context->h264);
		context->h264 = nullptr;
		context->h264Configured = FALSE;
	}

	if (!context->h264)
	{
		context->h264 = h264_context_new(TRUE);
		if (!context->h264)
		{
			WLog_Print(context->log, WLOG_ERROR, "h264_context_new failed");
			return FALSE;
		}
	}

	/* HW_ACCEL off: the three planes of I420, which mediacodec_compress takes;
	 * videotoolbox_compress also takes these planes */
	if (!h264_context_set_option(context->h264, H264_CONTEXT_OPTION_USAGETYPE, usageType) ||
	    !h264_context_set_option(context->h264, H264_CONTEXT_OPTION_FRAMERATE, framerate) ||
	    !h264_context_set_option(context->h264, H264_CONTEXT_OPTION_BITRATE, bitrate) ||
	    !h264_context_set_option(context->h264, H264_CONTEXT_OPTION_RATECONTROL,
	                             H264_RATECONTROL_CQP) ||
	    !h264_context_set_option(context->h264, H264_CONTEXT_OPTION_QP, 26) ||
	    !h264_context_set_option(context->h264, H264_CONTEXT_OPTION_HW_ACCEL, FALSE))
		goto fail;

	if (newSize)
	{
		if (!h264_context_reset(context->h264, width, height))
		{
			WLog_Print(context->log, WLOG_ERROR, "h264_context_reset failed");
			goto fail;
		}

		WLog_Print(context->log, WLOG_INFO,
		           "camera frames encoded to H.264: %" PRIu32 "x%" PRIu32 ", %" PRIu32
		           " fps, %" PRIu32 " bps",
		           width, height, framerate, bitrate);
	}

	context->h264Configured = TRUE;
	context->width = width;
	context->height = height;
	return TRUE;

fail:
	h264_context_free(context->h264);
	context->h264 = nullptr;
	context->h264Configured = FALSE;
	return FALSE;
}

/* The Y plane, then the interleaved UV plane of NV12, into the three planes of I420 */
static void freerdp_video_nv12_to_i420(const BYTE* nv12, UINT32 width, UINT32 height, BYTE* yuv[3],
                                       const UINT32 strides[3])
{
	for (UINT32 y = 0; y < height; y++)
		memcpy(&yuv[0][(size_t)y * strides[0]], &nv12[(size_t)y * width], width);

	const BYTE* uv = &nv12[(size_t)width * height];
	for (UINT32 y = 0; y < height / 2; y++)
	{
		const BYTE* src = &uv[(size_t)y * width];
		BYTE* u = &yuv[1][(size_t)y * strides[1]];
		BYTE* v = &yuv[2][(size_t)y * strides[2]];
		for (UINT32 x = 0; x < width / 2; x++)
		{
			u[x] = src[2 * (size_t)x];
			v[x] = src[2 * (size_t)x + 1];
		}
	}
}

BOOL freerdp_video_sample_convert(FREERDP_VIDEO_CONTEXT* context, FREERDP_VIDEO_FORMAT srcFormat,
                                  const void* srcSampleData, size_t srcSampleLength,
                                  FREERDP_VIDEO_FORMAT dstFormat, wStream* output)
{
	if (!context || !srcSampleData || !output)
		return FALSE;

	if (srcFormat == dstFormat)
	{
		if (!Stream_EnsureRemainingCapacity(output, srcSampleLength))
			return FALSE;

		Stream_Write(output, srcSampleData, srcSampleLength);
		return TRUE;
	}

	if (!freerdp_video_conversion_supported(srcFormat, dstFormat))
	{
		WLog_Print(context->log, WLOG_ERROR, "Conversion from %s to %s not supported",
		           freerdp_video_format_string(srcFormat), freerdp_video_format_string(dstFormat));
		return FALSE;
	}

	if (!context->h264Configured || !context->h264)
	{
		WLog_Print(context->log, WLOG_ERROR, "H264 encoder not configured");
		return FALSE;
	}

	/* The sides are even and bounded (freerdp_video_context_reconfigure): no overflow */
	const size_t frameSize = (size_t)context->width * context->height * 3 / 2;
	if (srcSampleLength < frameSize)
	{
		WLog_Print(context->log, WLOG_ERROR,
		           "NV12 sample of %" PRIuz " bytes, %" PRIuz " expected for %" PRIu32 "x%" PRIu32,
		           srcSampleLength, frameSize, context->width, context->height);
		return FALSE;
	}

	/* A stride keeps the width as it is: with 0, yuv_ensure_buffer (h264.c) rounds it up to 16 */
	BYTE* yuvData[3] = WINPR_C_ARRAY_INIT;
	UINT32 yuvStrides[3] = WINPR_C_ARRAY_INIT;
	if ((h264_get_yuv_buffer(context->h264, context->width, context->width, context->height,
	                         yuvData, yuvStrides) < 0) ||
	    !yuvData[0] || !yuvData[1] || !yuvData[2] || (yuvStrides[0] < context->width) ||
	    (yuvStrides[1] < context->width / 2) || (yuvStrides[2] < context->width / 2))
	{
		WLog_Print(context->log, WLOG_ERROR, "h264_get_yuv_buffer failed");
		return FALSE;
	}

	freerdp_video_nv12_to_i420((const BYTE*)srcSampleData, context->width, context->height, yuvData,
	                           yuvStrides);

	BYTE* h264Data = nullptr;
	UINT32 h264Size = 0;
	if ((h264_compress(context->h264, &h264Data, &h264Size) < 0) || !h264Data || (h264Size == 0))
	{
		/* MediaCodec gives no frame while its pipeline fills, nor for a frame it drops */
		WLog_Print(context->log, WLOG_DEBUG, "No H.264 frame out of this NV12 sample");
		return FALSE;
	}

	if (!Stream_EnsureRemainingCapacity(output, h264Size))
		return FALSE;

	Stream_Write(output, h264Data, h264Size);
	return TRUE;
}

#else /* !WITH_SWSCALE && !WITH_MEDIACODEC && !WITH_APPLE_VIDEOTOOLBOX */

/* Stubs when swscale is not available */

BOOL freerdp_video_available(void)
{
	return FALSE;
}

FREERDP_VIDEO_CONTEXT* freerdp_video_context_new(WINPR_ATTR_UNUSED UINT32 width,
                                                 WINPR_ATTR_UNUSED UINT32 height)
{
	WINPR_UNUSED(width);
	WINPR_UNUSED(height);
	return calloc(1, sizeof(char));
}

void freerdp_video_context_free(FREERDP_VIDEO_CONTEXT* context)
{
	free(context);
}

BOOL freerdp_video_conversion_supported(FREERDP_VIDEO_FORMAT srcFormat,
                                        FREERDP_VIDEO_FORMAT dstFormat)
{
	if (srcFormat == dstFormat)
		return TRUE;
	return FALSE;
}

BOOL freerdp_video_context_reconfigure(WINPR_ATTR_UNUSED FREERDP_VIDEO_CONTEXT* context,
                                       WINPR_ATTR_UNUSED UINT32 width,
                                       WINPR_ATTR_UNUSED UINT32 height,
                                       WINPR_ATTR_UNUSED UINT32 framerate,
                                       WINPR_ATTR_UNUSED UINT32 bitrate,
                                       WINPR_ATTR_UNUSED UINT32 usageType)
{
	return TRUE;
}

BOOL freerdp_video_sample_convert(WINPR_ATTR_UNUSED FREERDP_VIDEO_CONTEXT* context,
                                  FREERDP_VIDEO_FORMAT srcFormat, const void* srcSampleData,
                                  size_t srcSampleLength, FREERDP_VIDEO_FORMAT dstFormat,
                                  wStream* output)
{
	if (srcFormat == dstFormat)
	{
		if (!Stream_EnsureRemainingCapacity(output, srcSampleLength))
			return FALSE;

		Stream_Write(output, srcSampleData, srcSampleLength);
		return TRUE;
	}

	return FALSE;
}

#endif /* WITH_SWSCALE, WITH_MEDIACODEC */

const char* freerdp_video_format_string(UINT32 format)
{
#define EVCASE(x) \
	case x:       \
		return #x

	switch (format)
	{
		EVCASE(FREERDP_VIDEO_FORMAT_NONE);
		EVCASE(FREERDP_VIDEO_FORMAT_MJPEG);
		EVCASE(FREERDP_VIDEO_FORMAT_H264);
		EVCASE(FREERDP_VIDEO_FORMAT_YUV420P);
		EVCASE(FREERDP_VIDEO_FORMAT_NV12);
		EVCASE(FREERDP_VIDEO_FORMAT_YUYV422);
		EVCASE(FREERDP_VIDEO_FORMAT_RGB24);
		EVCASE(FREERDP_VIDEO_FORMAT_RGB32);
		default:
			return "FREERDP_VIDEO_FORMAT_UNKNOWN";
	}
#undef EVCASE
}
