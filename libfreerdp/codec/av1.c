/**
 * FreeRDP: A Remote Desktop Protocol Implementation
 * AV1 Bitmap Compression
 *
 * Copyright 2026 Armin Novak <anovak@thincast.com>
 * Copyright 2026 Thincast Technologies GmbH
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

#include <winpr/sysinfo.h>

#include <freerdp/codec/av1.h>
#include <freerdp/primitives.h>
#include <freerdp/log.h>
#include <freerdp/codec/region.h>

#define TAG FREERDP_TAG("codec.av1")

#if defined(WITH_LIBAOM)
#include <aom/aom.h>

#include <aom/aom_decoder.h>
#include <aom/aom_encoder.h>

#include <aom/aom_image.h>
#include <aom/aomcx.h>
#include <aom/aomdx.h>
#endif

#include "h264.h"

#if defined(WITH_DAV1D)
#include <dav1d/dav1d.h>
#endif

#if defined(WITH_AV1_WEBCODECS)
#include "av1_webcodecs.h"
#endif

#if defined(WITH_AV1_VIDEOTOOLBOX)
#include "av1_videotoolbox.h"
#endif

#if defined(WITH_LIBAOM) || defined(WITH_DAV1D)

#if defined(WITH_LIBYUV)
#include <libyuv.h>
#endif

struct S_FREERDP_AV1_CONTEXT
{
	wLog* log;
	bool encoder;
	bool initialized;
#if defined(WITH_LIBAOM)
	aom_codec_ctx_t ctx;
	aom_codec_enc_cfg_t ecfg;
	aom_codec_pts_t pts; /* the next frame's time in ms (AV1_AOM_TIMEBASE) */
	UINT64 lastFrameNS;  /* when the last frame came, 0: none yet */
	aom_enc_frame_flags_t eflags;
	aom_codec_flags_t flags;
	aom_codec_iface_t* iface;
	/* the next frame converts the whole surface to YUV (after a reset or a failure) */
	bool fullFrameNext;
	UINT32 cqLevel; /* FREERDP_AV1_CONTEXT_OPTION_CQ_LEVEL, 0: libaom's */
	UINT32 speed;   /* FREERDP_AV1_CONTEXT_OPTION_SPEED */
	/* encoder statistics, see av1_encoder_stats() */
	struct
	{
		UINT64 startNS;
		UINT64 encodeNS;
		UINT64 maxEncodeNS;
		UINT64 bytes;
		UINT32 frames;
	} stats;
#endif
#if defined(WITH_LIBAOM) && !defined(WITH_DAV1D)
	aom_codec_dec_cfg_t dcfg;
#endif
#if defined(WITH_DAV1D)
	Dav1dContext* dav1d;
#endif
#if defined(WITH_AV1_WEBCODECS)
	int webcodecs; /* VideoDecoder handle, 0 if unused */
#endif
#if defined(WITH_AV1_VIDEOTOOLBOX)
	AV1_VT* vt;       /* nullptr without a hardware AV1 decoder */
	bool vtStream;    /* the current stream is VideoToolbox's (else the software decoder's) */
	bool hwPicture;   /* FREERDP_AV1_CONTEXT_OPTION_HW_PICTURE */
	bool unconverted; /* the last picture is VideoToolbox's and was not converted */
#endif
	BYTE* yuvdata[3];
	UINT32 yuvWidth;
	UINT32 yuvStride[3];
	UINT32 yuvHeight;
	FREERDP_DECODE_RESULT lastDecode;
};

#if defined(WITH_DAV1D)
#define AV1_SOFTWARE_DECODER "dav1d"
#elif defined(WITH_LIBAOM)
#define AV1_SOFTWARE_DECODER "libaom"
#else
#define AV1_SOFTWARE_DECODER nullptr
#endif

#if defined(WITH_LIBAOM)
static void av1_aom_destroy(FREERDP_AV1_CONTEXT* av1)
{
	const aom_codec_err_t rc = aom_codec_destroy(&av1->ctx);
	if (rc != AOM_CODEC_OK)
		WLog_Print(av1->log, WLOG_WARN, "aom_codec_destroy: %s", aom_codec_err_to_string(rc));
}

/* Speed preset for AOM_USAGE_REALTIME, 0 (slowest) to 12 (fastest). libaom defaults to 0 and
 * raises it to 7 only for frames of 1080 lines or more, so smaller desktops got the slowest
 * search. */
#define AV1_AOM_RT_SPEED 10

/* Rate control gives a frame about target bit rate x the frame's duration, and takes the frame
 * rate from the durations. Frames come on damage, not at a fixed rate, so each frame gets the real
 * time since the last one, in ms, kept between 1/200 s and 1/10 s: a frame after a pause gets at
 * most 100 ms of bits, so it is not one big frame that holds up the next ones. The first frame
 * gets 1/30 s, libaom's own guess. */
#define AV1_AOM_TIMEBASE 1000
#define AV1_AOM_FIRST_FRAME_MS 33
#define AV1_AOM_MIN_FRAME_MS 5
#define AV1_AOM_MAX_FRAME_MS 100

static unsigned long av1_aom_frame_duration(FREERDP_AV1_CONTEXT* av1)
{
	const UINT64 now = winpr_GetTickCount64NS();
	UINT64 ms = AV1_AOM_FIRST_FRAME_MS;
	if (av1->lastFrameNS != 0)
		ms = (now - av1->lastFrameNS) / 1000000ull;
	av1->lastFrameNS = now;
	if (ms < AV1_AOM_MIN_FRAME_MS)
		return AV1_AOM_MIN_FRAME_MS;
	if (ms > AV1_AOM_MAX_FRAME_MS)
		return AV1_AOM_MAX_FRAME_MS;
	return (unsigned long)ms;
}

/* libaom encodes on one thread by default; more than 4 did not make 1080p faster. */
#define AV1_AOM_MAX_THREADS 4

static unsigned int av1_aom_threads(void)
{
	SYSTEM_INFO sysInfo = WINPR_C_ARRAY_INIT;
	GetNativeSystemInfo(&sysInfo);
	if (sysInfo.dwNumberOfProcessors < 1)
		return 1;
	if (sysInfo.dwNumberOfProcessors > AV1_AOM_MAX_THREADS)
		return AV1_AOM_MAX_THREADS;
	return sysInfo.dwNumberOfProcessors;
}

/* aom_codec_enc_init() starts from the defaults again, so apply these after every init. */
WINPR_ATTR_NODISCARD
static BOOL av1_aom_apply_controls(FREERDP_AV1_CONTEXT* av1)
{
	const struct
	{
		int id;
		int value;
		const char* name;
	} controls[] = {
		{ AOME_SET_CPUUSED, (int)av1->speed, "AOME_SET_CPUUSED" },
		/* screen content tools (palette, intra block copy): sharp text at a lower bit rate */
		{ AV1E_SET_TUNE_CONTENT, AOM_CONTENT_SCREEN, "AV1E_SET_TUNE_CONTENT" },
		{ AV1E_SET_ROW_MT, 1, "AV1E_SET_ROW_MT" },
		/* the quality the two quality modes keep; the other modes ignore it */
		{ AOME_SET_CQ_LEVEL, (int)av1->cqLevel, "AOME_SET_CQ_LEVEL" },
	};

	const bool quality = (av1->ecfg.rc_end_usage == AOM_Q) || (av1->ecfg.rc_end_usage == AOM_CQ);
	for (size_t x = 0; x < ARRAYSIZE(controls); x++)
	{
		if ((controls[x].id == AOME_SET_CQ_LEVEL) && (!quality || (av1->cqLevel == 0)))
			continue;
		const aom_codec_err_t rc = aom_codec_control(&av1->ctx, controls[x].id, controls[x].value);
		if (rc != AOM_CODEC_OK)
		{
			WLog_Print(av1->log, WLOG_WARN, "aom_codec_control(%s, %d): %s", controls[x].name,
			           controls[x].value, aom_codec_err_to_string(rc));
			return FALSE;
		}
	}
	return TRUE;
}

/* Clip the damaged rectangle to the frame and round it out to even coordinates, so the
 * I420 chroma samples it touches are whole. FALSE: encode the whole frame. */
WINPR_ATTR_NODISCARD
static BOOL av1_aom_damage(const FREERDP_AV1_CONTEXT* av1, const RECTANGLE_16* regionRect,
                           UINT32 width, UINT32 height, RECTANGLE_16* damage)
{
	if (av1->fullFrameNext || !regionRect)
		return FALSE;

	const UINT32 left = regionRect->left & ~1u;
	const UINT32 top = regionRect->top & ~1u;
	const UINT32 right = MIN(width, (regionRect->right + 1u) & ~1u);
	const UINT32 bottom = MIN(height, (regionRect->bottom + 1u) & ~1u);
	if ((left >= right) || (top >= bottom))
		return FALSE;
	if ((left == 0) && (top == 0) && (right == width) && (bottom == height))
		return FALSE;

	damage->left = (UINT16)left;
	damage->top = (UINT16)top;
	damage->right = (UINT16)right;
	damage->bottom = (UINT16)bottom;
	return TRUE;
}

#endif

BOOL freerdp_av1_context_set_option(FREERDP_AV1_CONTEXT* av1, FREERDP_AV1_CONTEXT_OPTION option,
                                    UINT32 value)
{
	if (option == FREERDP_AV1_CONTEXT_OPTION_HW_PICTURE)
	{
#if defined(WITH_AV1_VIDEOTOOLBOX)
		av1->hwPicture = value != 0;
#endif
		/* only a request, the other decoders have no such pictures */
		return !av1->encoder;
	}
#if defined(WITH_LIBAOM)
	switch (option)
	{
		case FREERDP_AV1_CONTEXT_OPTION_PROFILE:
			if (!av1->encoder)
				return FALSE;

			av1->ecfg.g_profile = value;
			break;

		case FREERDP_AV1_CONTEXT_OPTION_RATECONTROL:
			if (!av1->encoder)
				return FALSE;
			switch (value)
			{
				case FREERDP_AV1_VBR:
				case FREERDP_AV1_CBR:
				case FREERDP_AV1_CQ:
				case FREERDP_AV1_Q:
					break;
				default:
					WLog_Print(av1->log, WLOG_WARN,
					           "Unknown FREERDP_AV1_CONTEXT_OPTION_RATECONTROL value [0x%08" PRIx32
					           "]",
					           value);
					return FALSE;
			}
			av1->ecfg.rc_end_usage = WINPR_ASSERTING_INT_CAST(enum aom_rc_mode, value);
			break;
		case FREERDP_AV1_CONTEXT_OPTION_BITRATE:
			if (!av1->encoder)
				return FALSE;
			av1->ecfg.rc_target_bitrate = value;
			break;
		case FREERDP_AV1_CONTEXT_OPTION_USAGETYPE:
			if (!av1->encoder)
				return FALSE;
			av1->ecfg.g_usage = value;
			break;
		case FREERDP_AV1_CONTEXT_OPTION_CQ_LEVEL:
			if (!av1->encoder || (value > 63))
				return FALSE;
			av1->cqLevel = value;
			break;
		case FREERDP_AV1_CONTEXT_OPTION_THREADS:
			if (!av1->encoder || (value > 64))
				return FALSE;
			av1->ecfg.g_threads = (value > 0) ? value : av1_aom_threads();
			break;
		case FREERDP_AV1_CONTEXT_OPTION_SPEED:
			if (!av1->encoder || (value > 12))
				return FALSE;
			av1->speed = value;
			break;
		default:
			WLog_Print(av1->log, WLOG_ERROR, "Unknown FREERDP_AV1_CONTEXT_OPTION[0x%08" PRIx32 "]",
			           option);
			return TRUE;
	}
	/* before the first reset only kept: the encoder starts once, with all of them */
	if (!av1->initialized)
		return TRUE;
	return freerdp_av1_context_reset(av1, av1->ecfg.g_w, av1->ecfg.g_h);
#else
	WLog_Print(av1->log, WLOG_WARN, "AV1 encoder requires libaom, recompile with '-DWITH_AOM=ON'");
	WINPR_UNUSED(option);
	WINPR_UNUSED(value);
	return FALSE;
#endif
}

UINT32 freerdp_av1_context_get_option(FREERDP_AV1_CONTEXT* av1, FREERDP_AV1_CONTEXT_OPTION option)
{
#if defined(WITH_AV1_VIDEOTOOLBOX)
	if (option == FREERDP_AV1_CONTEXT_OPTION_HW_PICTURE)
		return av1->hwPicture ? 1 : 0;
#endif
#if defined(WITH_LIBAOM)
	switch (option)
	{
		case FREERDP_AV1_CONTEXT_OPTION_PROFILE:
			if (!av1->encoder)
				return 0;
			return av1->ecfg.g_profile;
		case FREERDP_AV1_CONTEXT_OPTION_RATECONTROL:
			if (!av1->encoder)
				return 0;
			return av1->ecfg.rc_end_usage;
		case FREERDP_AV1_CONTEXT_OPTION_BITRATE:
			if (!av1->encoder)
				return 0;
			return av1->ecfg.rc_target_bitrate;
		case FREERDP_AV1_CONTEXT_OPTION_USAGETYPE:
			if (!av1->encoder)
				return 0;
			return av1->ecfg.g_usage;
		case FREERDP_AV1_CONTEXT_OPTION_CQ_LEVEL:
			if (!av1->encoder)
				return 0;
			return av1->cqLevel;
		case FREERDP_AV1_CONTEXT_OPTION_THREADS:
			if (!av1->encoder)
				return 0;
			return av1->ecfg.g_threads;
		case FREERDP_AV1_CONTEXT_OPTION_SPEED:
			if (!av1->encoder)
				return 0;
			return av1->speed;
		default:
			WLog_Print(av1->log, WLOG_ERROR, "Unknown FREERDP_AV1_CONTEXT_OPTION[0x%08" PRIx32 "]",
			           option);
			return 0;
	}
#else
	WINPR_UNUSED(option);
	return 0;
#endif
}

#if defined(WITH_LIBAOM)
/* Encoder statistics, logged every few seconds at debug level to com.freerdp.codec.av1
 * (e.g. with WLOG_LEVEL=DEBUG) */
#define AV1_STATS_INTERVAL_NS (5ull * 1000ull * 1000ull * 1000ull)

static void av1_encoder_stats(FREERDP_AV1_CONTEXT* av1, UINT64 startNS, size_t bytes)
{
	WINPR_ASSERT(av1);

	if (!WLog_IsLevelActive(av1->log, WLOG_DEBUG))
		return;

	const UINT64 endNS = winpr_GetTickCount64NS();
	const UINT64 encodeNS = endNS - startNS;
	if (av1->stats.frames == 0)
		av1->stats.startNS = startNS;
	av1->stats.frames++;
	av1->stats.encodeNS += encodeNS;
	av1->stats.bytes += bytes;
	if (encodeNS > av1->stats.maxEncodeNS)
		av1->stats.maxEncodeNS = encodeNS;

	const UINT64 elapsedNS = endNS - av1->stats.startNS;
	if (elapsedNS < AV1_STATS_INTERVAL_NS)
		return;

	const double seconds = (double)elapsedNS / 1e9;
	WLog_Print(av1->log, WLOG_DEBUG,
	           "AV1 %" PRIu32 "x%" PRIu32 " %s: %" PRIu32 " frames in %.1f s (%.1f fps), "
	           "encode avg %.1f ms max %.1f ms, %.0f kbit/s",
	           av1->yuvWidth, av1->yuvHeight, (av1->ecfg.g_profile == 1) ? "I444" : "I420",
	           av1->stats.frames, seconds, av1->stats.frames / seconds,
	           (double)av1->stats.encodeNS / av1->stats.frames / 1e6,
	           (double)av1->stats.maxEncodeNS / 1e6,
	           (double)av1->stats.bytes * 8.0 / 1000.0 / seconds);

	av1->stats.frames = 0;
	av1->stats.encodeNS = 0;
	av1->stats.maxEncodeNS = 0;
	av1->stats.bytes = 0;
}
#endif

INT32 freerdp_av1_compress(FREERDP_AV1_CONTEXT* av1, const BYTE* pSrcData, DWORD SrcFormat,
                           UINT32 nSrcStep, UINT32 nSrcWidth, UINT32 nSrcHeight,
                           const RECTANGLE_16* regionRect, BYTE** ppDstData, UINT32* pDstSize,
                           RDPGFX_H264_METABLOCK* meta)
{
	*ppDstData = nullptr;
	*pDstSize = 0;

	if (!av1->encoder)
	{
		WLog_Print(av1->log, WLOG_ERROR, "av1->encoder: %d", av1->encoder);
		return -1;
	}

	if ((nSrcWidth == 0) || (nSrcWidth > UINT16_MAX) || (nSrcHeight == 0) ||
	    (nSrcHeight > UINT16_MAX))
	{
		WLog_Print(av1->log, WLOG_ERROR, "%" PRIu32 "x%" PRIu32 " out of range, maximum %dx%d",
		           nSrcWidth, nSrcHeight, UINT16_MAX, UINT16_MAX);
		return -1;
	}

#if defined(WITH_LIBAOM)
	const UINT64 startNS = winpr_GetTickCount64NS();
	primitives_t* primitives = primitives_get();
	if (!primitives)
	{
		WLog_Print(av1->log, WLOG_ERROR, "primitives_get(): nullptr");
		return -1;
	}

	if (av1->yuvWidth != nSrcWidth)
	{
		WLog_Print(av1->log, WLOG_ERROR, "av1->yuvWidth[%" PRIu32 "] != nSrcWidth[%" PRIu32 "]",
		           av1->yuvWidth, nSrcWidth);
		return -1;
	}

	if (av1->yuvHeight != nSrcHeight)
	{
		WLog_Print(av1->log, WLOG_ERROR, "av1->yuvHeight[%" PRIu32 "] != nSrcHeight[%" PRIu32 "]",
		           av1->yuvHeight, nSrcHeight);
		return -1;
	}

	/* Only the damaged part is converted: the YUV planes still hold the previous frame. */
	RECTANGLE_16 damage = WINPR_C_ARRAY_INIT;
	const BOOL partial = av1_aom_damage(av1, regionRect, nSrcWidth, nSrcHeight, &damage);
	if (!partial)
	{
		damage.left = 0;
		damage.top = 0;
		damage.right = WINPR_ASSERTING_INT_CAST(UINT16, nSrcWidth);
		damage.bottom = WINPR_ASSERTING_INT_CAST(UINT16, nSrcHeight);
	}

	const UINT32 bpp = FreeRDPGetBytesPerPixel(SrcFormat);
	if (bpp == 0)
	{
		WLog_Print(av1->log, WLOG_ERROR, "Unsupported source format %s",
		           FreeRDPGetColorFormatName(SrcFormat));
		return -1;
	}

	const prim_size_t roi = { .width = damage.right - damage.left,
		                      .height = damage.bottom - damage.top };
	const UINT32 chromaShift = (av1->ecfg.g_profile == 0) ? 1 : 0;
	const size_t chromaX = damage.left >> chromaShift;
	const size_t chromaY = damage.top >> chromaShift;
	const BYTE* pSrc = &pSrcData[1ull * damage.top * nSrcStep + 1ull * damage.left * bpp];
	BYTE* pDst[3] = { &av1->yuvdata[0][1ull * damage.top * av1->yuvStride[0] + damage.left],
		              &av1->yuvdata[1][chromaY * av1->yuvStride[1] + chromaX],
		              &av1->yuvdata[2][chromaY * av1->yuvStride[2] + chromaX] };

	aom_image_t buffer = WINPR_C_ARRAY_INIT;

	aom_image_t* img = &buffer;
	pstatus_t rec = -1;
#if defined(WITH_LIBYUV)
	/* ARGBToI420()/ARGBToI444() always read pSrcData as packed BGRA8888 regardless of
	 * SrcFormat, so the fast path only applies for that layout; anything else must go
	 * through the format-aware primitives conversion below. */
	if ((SrcFormat == PIXEL_FORMAT_BGRA32) || (SrcFormat == PIXEL_FORMAT_BGRX32))
	{
		switch (av1->ecfg.g_profile)
		{
			case 0:
				img->fmt = AOM_IMG_FMT_I420;
				img->x_chroma_shift = 1;
				img->y_chroma_shift = 1;
				rec = ARGBToI420(pSrc, nSrcStep, pDst[0], av1->yuvStride[0], pDst[1],
				                 av1->yuvStride[1], pDst[2],
				                 WINPR_ASSERTING_INT_CAST(int, av1->yuvStride[2]),
				                 WINPR_ASSERTING_INT_CAST(int, roi.width),
				                 WINPR_ASSERTING_INT_CAST(int, roi.height));
				break;
			case 1:
				img->fmt = AOM_IMG_FMT_I444;
				rec = ARGBToI444(pSrc, nSrcStep, pDst[0], av1->yuvStride[0], pDst[1],
				                 av1->yuvStride[1], pDst[2],
				                 WINPR_ASSERTING_INT_CAST(int, av1->yuvStride[2]),
				                 WINPR_ASSERTING_INT_CAST(int, roi.width),
				                 WINPR_ASSERTING_INT_CAST(int, roi.height));
				break;
			default:
				WLog_Print(av1->log, WLOG_ERROR, "Unsupoorted AV1 profile %" PRIu32,
				           av1->ecfg.g_profile);
				return -1;
		}
	}
	else
#endif
	{
		switch (av1->ecfg.g_profile)
		{
			case 0:
				img->fmt = AOM_IMG_FMT_I420;
				img->x_chroma_shift = 1;
				img->y_chroma_shift = 1;
				rec = primitives->RGBToYUV420_8u_P3AC4R(pSrc, SrcFormat, nSrcStep, pDst,
				                                        av1->yuvStride, &roi);
				break;
			case 1:
				img->fmt = AOM_IMG_FMT_I444;
				rec =
				    primitives->RGBToI444_8u(pSrc, SrcFormat, nSrcStep, pDst, av1->yuvStride, &roi);
				break;
			default:
				WLog_Print(av1->log, WLOG_ERROR, "Unsupoorted AV1 profile %" PRIu32,
				           av1->ecfg.g_profile);
				return -1;
		}
	}
	if (rec != 0)
	{
		WLog_Print(av1->log, WLOG_ERROR, "RGB to YUV conversion failed: %d", rec);
		av1->fullFrameNext = true;
		return -1;
	}
	av1->fullFrameNext = false;
	img->bit_depth = 8;
	img->d_w = img->r_w = img->w = nSrcWidth;
	img->d_h = img->r_h = img->h = nSrcHeight;
	img->stride[0] = WINPR_ASSERTING_INT_CAST(int, av1->yuvStride[0]);
	img->stride[1] = WINPR_ASSERTING_INT_CAST(int, av1->yuvStride[1]);
	img->stride[2] = WINPR_ASSERTING_INT_CAST(int, av1->yuvStride[2]);
	img->planes[0] = av1->yuvdata[0];
	img->planes[1] = av1->yuvdata[1];
	img->planes[2] = av1->yuvdata[2];

	const unsigned long duration = av1_aom_frame_duration(av1);
	const aom_codec_err_t rc = aom_codec_encode(&av1->ctx, img, av1->pts, duration, av1->eflags);
	aom_img_free(img);
	av1->pts += WINPR_ASSERTING_INT_CAST(aom_codec_pts_t, duration);

	if (rc != AOM_CODEC_OK)
	{
		WLog_Print(av1->log, WLOG_WARN, "aom_codec_encode: %s", aom_codec_err_to_string(rc));
		return -1;
	}

	aom_codec_iter_t iter = nullptr;
	const aom_codec_cx_pkt_t* pkt = nullptr;
	while ((pkt = aom_codec_get_cx_data(&av1->ctx, &iter)) != nullptr)
	{
		if (pkt->kind != AOM_CODEC_CX_FRAME_PKT)
			continue;

		if (pkt->data.frame.sz > UINT32_MAX)
			return -1;
		*ppDstData = pkt->data.frame.buf;
		*pDstSize = WINPR_ASSERTING_INT_CAST(UINT32, pkt->data.frame.sz);
	}
	if (*pDstSize == 0)
		return 0;

	av1_encoder_stats(av1, startNS, *pDstSize);

	RECTANGLE_16* rect = calloc(1, sizeof(RECTANGLE_16));
	if (rect)
	{
		rect->right = WINPR_ASSERTING_INT_CAST(UINT16, nSrcWidth);
		rect->bottom = WINPR_ASSERTING_INT_CAST(UINT16, nSrcHeight);
	}
	return allocate_h264_metablock(10, rect, meta, 1);
#else
	WLog_Print(av1->log, WLOG_ERROR, "AV1 encoder requires libaom, recompile with '-DWITH_AOM=ON'");
	WINPR_UNUSED(pSrcData);
	WINPR_UNUSED(SrcFormat);
	WINPR_UNUSED(nSrcStep);
	WINPR_UNUSED(nSrcWidth);
	WINPR_UNUSED(nSrcHeight);
	WINPR_UNUSED(regionRect);
	WINPR_UNUSED(meta);
	return -1;
#endif
}

static BOOL isRectValid(UINT32 width, UINT32 height, const RECTANGLE_16* rect)
{
	WINPR_ASSERT(rect);
	if (rect->left > width)
		return FALSE;
	if (rect->right > width)
		return FALSE;
	if (rect->left >= rect->right)
		return FALSE;
	if (rect->top > height)
		return FALSE;
	if (rect->bottom > height)
		return FALSE;
	if (rect->top >= rect->bottom)
		return FALSE;
	return TRUE;
}

static BOOL areRectsValid(wLog* log, UINT32 width, UINT32 height, const RECTANGLE_16* rects,
                          UINT32 count)
{
	WINPR_ASSERT(rects || (count == 0));
	for (size_t x = 0; x < count; x++)
	{
		const RECTANGLE_16* rect = &rects[x];
		if (!isRectValid(width, height, rect))
		{
			char buffer[64] = WINPR_C_ARRAY_INIT;
			WLog_Print(log, WLOG_WARN,
			           "Rectangle %" PRIuz " %s outside of bounding frame %" PRIu32 "x%" PRIu32, x,
			           rectangle_to_string(rect, buffer, sizeof(buffer)), width, height);
			return FALSE;
		}
	}
	return TRUE;
}

#if defined(WITH_DAV1D) || defined(WITH_AV1_VIDEOTOOLBOX)
/* Convert a decoded 8 bit 4:2:0 or 4:4:4 picture to RGB, bounded to the destination surface */
static INT32 av1_convert_planar(FREERDP_AV1_CONTEXT* av1, BOOL i444, const BYTE* const planes[3],
                                const UINT32 strides[3], UINT32 dw, UINT32 dh, BYTE* pDstData,
                                DWORD DstFormat, UINT32 nDstStep, UINT32 nDstWidth,
                                UINT32 nDstHeight, const RECTANGLE_16* regionRects,
                                UINT32 numRegionRect)
{
	/* The decoded frame may be smaller than the destination surface, so
	 * bound the converted region to it. Otherwise the colour conversion
	 * reads past the decoded image planes. */
	const UINT32 nWidth = (dw < nDstWidth) ? dw : nDstWidth;
	const UINT32 nHeight = (dh < nDstHeight) ? dh : nDstHeight;
	const prim_size_t roi = { .width = nWidth, .height = nHeight };

	if (!areRectsValid(av1->log, roi.width, roi.height, regionRects, numRegionRect))
		return -2;

	pstatus_t rec = -1;
#if defined(WITH_LIBYUV)
	/* J420ToARGB()/J444ToARGB() always write pDstData as packed BGRA8888 regardless of
	 * DstFormat, so the fast path only applies for that layout; anything else must go
	 * through the format-aware primitives conversion below. */
	if ((DstFormat == PIXEL_FORMAT_BGRA32) || (DstFormat == PIXEL_FORMAT_BGRX32))
	{
		const int stride0 = WINPR_ASSERTING_INT_CAST(int, strides[0]);
		const int stride1 = WINPR_ASSERTING_INT_CAST(int, strides[1]);
		const int stride2 = WINPR_ASSERTING_INT_CAST(int, strides[2]);
		const int iWidth = WINPR_ASSERTING_INT_CAST(int, nWidth);
		const int iHeight = WINPR_ASSERTING_INT_CAST(int, nHeight);
		const int iDstStep = WINPR_ASSERTING_INT_CAST(int, nDstStep);

		if (i444)
			rec = J444ToARGB(planes[0], stride0, planes[1], stride1, planes[2], stride2, pDstData,
			                 iDstStep, iWidth, iHeight);
		else
			rec = J420ToARGB(planes[0], stride0, planes[1], stride1, planes[2], stride2, pDstData,
			                 iDstStep, iWidth, iHeight);
	}
	else
#endif
	{
		primitives_t* primitives = primitives_get();
		if (!primitives)
		{
			WLog_Print(av1->log, WLOG_ERROR, "primitives_get(): nullptr");
			return -1;
		}

		const BYTE* pSrc[] = { planes[0], planes[1], planes[2] };
		if (i444)
			rec = primitives->I444ToRGB_8u(pSrc, strides, pDstData, nDstStep, DstFormat, &roi);
		else
			rec = primitives->YUV420ToRGB_8u_P3AC4R(pSrc, strides, pDstData, nDstStep, DstFormat,
			                                        &roi);
	}
	if (rec != 0)
	{
		WLog_Print(av1->log, WLOG_ERROR, "YUV to RGB conversion failed: %d", rec);
		return -1;
	}
	return TRUE;
}
#endif

#if defined(WITH_DAV1D)
static INT32 av1_dav1d_convert(FREERDP_AV1_CONTEXT* av1, const Dav1dPicture* pic, BYTE* pDstData,
                               DWORD DstFormat, UINT32 nDstStep, UINT32 nDstWidth,
                               UINT32 nDstHeight, const RECTANGLE_16* regionRects,
                               UINT32 numRegionRect)
{
	if (pic->p.bpc != 8)
	{
		WLog_Print(av1->log, WLOG_ERROR, "dav1d picture bpc %d not supported", pic->p.bpc);
		return -1;
	}
	if ((pic->p.layout != DAV1D_PIXEL_LAYOUT_I420) && (pic->p.layout != DAV1D_PIXEL_LAYOUT_I444))
	{
		WLog_Print(av1->log, WLOG_ERROR, "dav1d picture layout %u not supported", pic->p.layout);
		return -1;
	}

	const BYTE* const planes[] = { pic->data[0], pic->data[1], pic->data[2] };
	const UINT32 strides[] = { WINPR_ASSERTING_INT_CAST(UINT32, pic->stride[0]),
		                       WINPR_ASSERTING_INT_CAST(UINT32, pic->stride[1]),
		                       WINPR_ASSERTING_INT_CAST(UINT32, pic->stride[1]) };
	return av1_convert_planar(av1, pic->p.layout == DAV1D_PIXEL_LAYOUT_I444, planes, strides,
	                          WINPR_ASSERTING_INT_CAST(UINT32, pic->p.w),
	                          WINPR_ASSERTING_INT_CAST(UINT32, pic->p.h), pDstData, DstFormat,
	                          nDstStep, nDstWidth, nDstHeight, regionRects, numRegionRect);
}

/* Return: TRUE if a picture was converted, FALSE if none was ready (EAGAIN), <0 on error. */
static INT32 av1_dav1d_drain_one(FREERDP_AV1_CONTEXT* av1, BYTE* pDstData, DWORD DstFormat,
                                 UINT32 nDstStep, UINT32 nDstWidth, UINT32 nDstHeight,
                                 const RECTANGLE_16* regionRects, UINT32 numRegionRect)
{
	Dav1dPicture pic = WINPR_C_ARRAY_INIT;
	const int prc = dav1d_get_picture(av1->dav1d, &pic);
	if (prc == DAV1D_ERR(EAGAIN))
		return FALSE;
	if (prc < 0)
	{
		WLog_Print(av1->log, WLOG_WARN, "dav1d_get_picture: %d", prc);
		return -1;
	}

	const INT32 rc = av1_dav1d_convert(av1, &pic, pDstData, DstFormat, nDstStep, nDstWidth,
	                                   nDstHeight, regionRects, numRegionRect);
	dav1d_picture_unref(&pic);
	return (rc == TRUE) ? TRUE : rc;
}
#endif

#if defined(WITH_AV1_VIDEOTOOLBOX)
static INT32 av1_convert_vt_picture(FREERDP_AV1_CONTEXT* av1, BYTE* pDstData, DWORD DstFormat,
                                    UINT32 nDstStep, UINT32 nDstWidth, UINT32 nDstHeight,
                                    const RECTANGLE_16* regionRects, UINT32 numRegionRect)
{
	AV1_VT_PICTURE pic = WINPR_C_ARRAY_INIT;
	if (!av1_vt_get_planes(av1->vt, &pic))
		return -1;
	return av1_convert_planar(av1, pic.i444, pic.planes, pic.strides, pic.width, pic.height,
	                          pDstData, DstFormat, nDstStep, nDstWidth, nDstHeight, regionRects,
	                          numRegionRect);
}
#endif

void* freerdp_av1_context_get_picture(WINPR_ATTR_UNUSED const FREERDP_AV1_CONTEXT* av1)
{
#if defined(WITH_AV1_VIDEOTOOLBOX)
	if (av1 && av1->unconverted)
		return av1_vt_get_image(av1->vt);
#endif
	return nullptr;
}

BOOL freerdp_av1_context_convert_picture(WINPR_ATTR_UNUSED FREERDP_AV1_CONTEXT* av1,
                                         WINPR_ATTR_UNUSED BYTE* pDstData,
                                         WINPR_ATTR_UNUSED DWORD DstFormat,
                                         WINPR_ATTR_UNUSED UINT32 nDstStep,
                                         WINPR_ATTR_UNUSED const RECTANGLE_16* regionRects,
                                         WINPR_ATTR_UNUSED UINT32 numRegionRects)
{
#if defined(WITH_AV1_VIDEOTOOLBOX)
	if (av1 && av1->unconverted && pDstData)
		return av1_convert_vt_picture(av1, pDstData, DstFormat, nDstStep, av1->yuvWidth,
		                              av1->yuvHeight, regionRects, numRegionRects) == TRUE;
#endif
	return FALSE;
}

#if defined(WITH_DAV1D) || defined(WITH_LIBAOM)
static void av1_software_decoded(FREERDP_AV1_CONTEXT* av1, BOOL picture)
{
	av1->lastDecode.status = picture ? FREERDP_DECODE_PICTURE : FREERDP_DECODE_NO_PICTURE;
#if defined(WITH_AV1_VIDEOTOOLBOX)
	/* until then the last one of VideoToolbox can still be converted */
	if (picture)
		av1->unconverted = false;
#endif
}
#endif

BOOL freerdp_av1_context_get_last_decode(const FREERDP_AV1_CONTEXT* av1,
                                         FREERDP_DECODE_RESULT* result)
{
	if (!av1 || !result)
		return FALSE;
	*result = av1->lastDecode;
	return TRUE;
}

INT32 freerdp_av1_decompress(FREERDP_AV1_CONTEXT* av1, const BYTE* pSrcData, UINT32 SrcSize,
                             BYTE* pDstData, DWORD DstFormat, UINT32 nDstStep, UINT32 nDstWidth,
                             UINT32 nDstHeight, const RECTANGLE_16* regionRects,
                             UINT32 numRegionRect)
{
	WINPR_ASSERT(av1);

	/* A failure is what remains unless the decode gets to its end */
	const FREERDP_DECODE_RESULT start = { .status = FREERDP_DECODE_FAILED,
		                                  .backend = AV1_SOFTWARE_DECODER };
	av1->lastDecode = start;

	if (av1->encoder)
	{
		WLog_Print(av1->log, WLOG_ERROR, "av1->encoder: %d", av1->encoder);
		return -1;
	}

	if (!areRectsValid(av1->log, nDstWidth, nDstHeight, regionRects, numRegionRect))
		return -2;

#if defined(WITH_AV1_VIDEOTOOLBOX)
	if (av1->vt && av1->vtStream)
	{
		av1->lastDecode.backend = "VideoToolbox";
		const INT32 vrc = av1_vt_decode(av1->vt, pSrcData, SrcSize);
		if (vrc == TRUE)
		{
			/* the caller converts what it needs, see freerdp_av1_context_get_picture */
			av1->unconverted = av1->hwPicture && (av1_vt_get_image(av1->vt) != nullptr);
			const INT32 crc =
			    av1->unconverted
			        ? TRUE
			        : av1_convert_vt_picture(av1, pDstData, DstFormat, nDstStep, nDstWidth,
			                                 nDstHeight, regionRects, numRegionRect);
			if (crc >= 0)
				av1->lastDecode.status = FREERDP_DECODE_PICTURE;
			return crc;
		}
		if (vrc == FALSE)
		{
			av1->lastDecode.status = FREERDP_DECODE_NO_PICTURE;
			return TRUE;
		}
		/* bad input: refused, the stream stays with VideoToolbox */
		if (vrc == AV1_VT_INVALID)
			return -1;

		/* The software decoder takes the rest of this stream (until the next reset). */
		av1->vtStream = false;
		if (vrc != AV1_VT_UNSUPPORTED)
		{
			/* In the middle of the stream: the software decoder has none of its references,
			 * it only picks up at a new sequence header. */
			WLog_Print(av1->log, WLOG_WARN,
			           "VideoToolbox AV1 decode failed (%" PRId32 "), software decoder from the "
			           "next sequence header",
			           vrc);
			return vrc;
		}
		/* This temporal unit starts the stream, the software decoder starts with it. */
		av1->lastDecode.backend = AV1_SOFTWARE_DECODER;
	}
#endif

#if defined(WITH_AV1_WEBCODECS)
	if (av1->webcodecs > 0)
	{
		const INT32 wrc = av1_wc_decode(av1->webcodecs, pSrcData, SrcSize, pDstData, DstFormat,
		                                nDstStep, nDstWidth, nDstHeight);
		if (wrc >= 0)
		{
			av1->lastDecode.backend = "WebCodecs";
			av1->lastDecode.status = (wrc > 0) ? FREERDP_DECODE_PICTURE : FREERDP_DECODE_NO_PICTURE;
			return TRUE;
		}
		/* fall back to the software decoder for the rest of the session */
		if (wrc == AV1_WC_UNSUPPORTED)
			WLog_Print(av1->log, WLOG_DEBUG, "surface format needs dav1d instead of WebCodecs");
		else
			WLog_Print(av1->log, WLOG_WARN,
			           "WebCodecs AV1 decode failed (%" PRId32 "), using dav1d", wrc);
		av1_wc_close(av1->webcodecs);
		av1->webcodecs = 0;
	}
#endif

#if defined(WITH_DAV1D)
	BOOL picture = FALSE;
	/* dav1d holds on to its input beyond this call (the OBUs behind a picture that was refused,
	 * the tile groups of a frame that is not complete yet), but pSrcData is owned by the caller
	 * and only valid until we return: the decoder gets its own, reference counted copy. */
	Dav1dData data = WINPR_C_ARRAY_INIT;
	uint8_t* copy = dav1d_data_create(&data, SrcSize);
	if (!copy)
	{
		WLog_Print(av1->log, WLOG_WARN, "dav1d_data_create: %" PRIu32 " bytes failed", SrcSize);
		return -1;
	}
	if (SrcSize > 0)
		memcpy(copy, pSrcData, SrcSize);

	while (data.sz > 0)
	{
		const int src = dav1d_send_data(av1->dav1d, &data);
		if ((src < 0) && (src != DAV1D_ERR(EAGAIN)))
		{
			WLog_Print(av1->log, WLOG_WARN, "dav1d_send_data: %d", src);
			dav1d_data_unref(&data);
			return -1;
		}

		const INT32 rc = av1_dav1d_drain_one(av1, pDstData, DstFormat, nDstStep, nDstWidth,
		                                     nDstHeight, regionRects, numRegionRect);
		if ((rc != TRUE) && (rc != FALSE))
		{
			dav1d_data_unref(&data);
			return rc;
		}
		if (rc == TRUE)
			picture = TRUE;
	}
	dav1d_data_unref(&data);

	/* Drain any picture the decoder buffered internally before it consumed the last input. */
	for (;;)
	{
		const INT32 rc = av1_dav1d_drain_one(av1, pDstData, DstFormat, nDstStep, nDstWidth,
		                                     nDstHeight, regionRects, numRegionRect);
		if (rc == FALSE)
			break;
		if (rc != TRUE)
			return rc;
		picture = TRUE;
	}

	av1_software_decoded(av1, picture);
	return TRUE;
#elif defined(WITH_LIBAOM)
	BOOL picture = FALSE;
	const aom_codec_err_t rc = aom_codec_decode(&av1->ctx, pSrcData, SrcSize, nullptr);
	if (rc != AOM_CODEC_OK)
	{
		WLog_Print(av1->log, WLOG_WARN, "aom_codec_decode: %s", aom_codec_err_to_string(rc));
		return -1;
	}

	aom_image_t* img = nullptr;
	aom_codec_iter_t iter = nullptr;
	while ((img = aom_codec_get_frame(&av1->ctx, &iter)) != nullptr)
	{
		/* The decoded frame may be smaller than the destination surface, so
		 * bound the converted region to it. Otherwise the colour conversion
		 * reads past the decoded image planes. */
		const UINT32 nWidth = (img->d_w < nDstWidth) ? img->d_w : nDstWidth;
		const UINT32 nHeight = (img->d_h < nDstHeight) ? img->d_h : nDstHeight;
		const prim_size_t roi = { .width = nWidth, .height = nHeight };

		if (!areRectsValid(av1->log, roi.width, roi.height, regionRects, numRegionRect))
			return -2;

		pstatus_t rec = -1;
#if defined(WITH_LIBYUV)
		/* J420ToARGB()/J444ToARGB() always write pDstData as packed BGRA8888 regardless of
		 * DstFormat, so the fast path only applies for that layout; anything else must go
		 * through the format-aware primitives conversion below. */
		if ((DstFormat == PIXEL_FORMAT_BGRA32) || (DstFormat == PIXEL_FORMAT_BGRX32))
		{
			switch (img->fmt)
			{
				case AOM_IMG_FMT_I420:
					rec = J420ToARGB(img->planes[0], img->stride[0], img->planes[1], img->stride[1],
					                 img->planes[2], img->stride[2], pDstData, nDstStep, nWidth,
					                 nHeight);
					break;
				case AOM_IMG_FMT_I444:
					rec = J444ToARGB(img->planes[0], img->stride[0], img->planes[1], img->stride[1],
					                 img->planes[2], img->stride[2], pDstData, nDstStep, nWidth,
					                 nHeight);
					break;
				default:
					WLog_Print(av1->log, WLOG_ERROR, "img->fmt %d not supported", img->fmt);
					return -1;
			}
		}
		else
#endif
		{
			const BYTE* pSrc[] = { img->planes[0], img->planes[1], img->planes[2] };
			const UINT32 strides[] = { WINPR_ASSERTING_INT_CAST(UINT32, img->stride[0]),
				                       WINPR_ASSERTING_INT_CAST(UINT32, img->stride[1]),
				                       WINPR_ASSERTING_INT_CAST(UINT32, img->stride[2]) };

			primitives_t* primitives = primitives_get();
			if (!primitives)
			{
				WLog_Print(av1->log, WLOG_ERROR, "primitives_get(): nullptr");
				return FALSE;
			}

			switch (img->fmt)
			{
				case AOM_IMG_FMT_I420:
					rec = primitives->YUV420ToRGB_8u_P3AC4R(pSrc, strides, pDstData, nDstStep,
					                                        DstFormat, &roi);
					break;
				case AOM_IMG_FMT_I444:
					rec = primitives->I444ToRGB_8u(pSrc, strides, pDstData, nDstStep, DstFormat,
					                               &roi);
					break;
				default:
					WLog_Print(av1->log, WLOG_ERROR, "img->fmt %u not supported", img->fmt);
					return -1;
			}
		}
		if (rec != 0)
		{
			WLog_Print(av1->log, WLOG_ERROR, "RGB to YUV conversion failed: %d", rec);
			return -1;
		}
		picture = TRUE;
	}

	av1_software_decoded(av1, picture);
	return TRUE;
#endif
}

BOOL freerdp_av1_context_reset(FREERDP_AV1_CONTEXT* av1, UINT32 width, UINT32 height)
{
	if (av1->encoder)
	{
#if defined(WITH_LIBAOM)
		av1->ecfg.g_w = width;
		av1->ecfg.g_h = height;

		if (av1->initialized)
		{
			const aom_codec_err_t rc = aom_codec_destroy(&av1->ctx);
			av1->initialized = false;
			if (rc != AOM_CODEC_OK)
			{
				WLog_Print(av1->log, WLOG_WARN, "aom_codec_destroy: %s",
				           aom_codec_err_to_string(rc));
				return FALSE;
			}
		}

		const aom_codec_err_t rc =
		    aom_codec_enc_init(&av1->ctx, av1->iface, &av1->ecfg, av1->flags);
		if (rc != AOM_CODEC_OK)
		{
			WLog_Print(av1->log, WLOG_WARN, "aom_codec_enc_init: %s", aom_codec_err_to_string(rc));
			return FALSE;
		}

		av1->pts = 0;
		av1->lastFrameNS = 0;
		av1->eflags = 0; // AOM_EFLAG_FORCE_KF;
		av1->initialized = true;
		av1->fullFrameNext = true;

		if (!av1_aom_apply_controls(av1))
			return FALSE;
#else
		WLog_Print(av1->log, WLOG_ERROR,
		           "AV1 encoder requires libaom, recompile with '-DWITH_AOM=ON'");
		return FALSE;
#endif
	}
	else
	{
#if defined(WITH_AV1_VIDEOTOOLBOX)
		if (!av1->vt)
		{
			av1->vt = av1_vt_new(av1->log);
			WLog_Print(av1->log, WLOG_INFO, "AV1 decoder: %s",
			           av1->vt ? "VideoToolbox (hardware), software as fallback"
			                   : "software (no VideoToolbox AV1 decoder)");
		}
		else
			av1_vt_reset(av1->vt);
		av1->unconverted = false;
		av1->vtStream = (av1->vt != nullptr);
#endif
#if defined(WITH_AV1_WEBCODECS)
		if (av1->webcodecs == 0)
		{
			av1->webcodecs = av1_wc_open();
			WLog_Print(av1->log, WLOG_INFO, "AV1 decoder: %s",
			           av1->webcodecs > 0 ? "WebCodecs (browser), dav1d as fallback" : "dav1d");
		}
#endif
#if defined(WITH_DAV1D)
		if (av1->initialized)
		{
			dav1d_close(&av1->dav1d);
			av1->initialized = false;
		}

		Dav1dSettings settings = WINPR_C_ARRAY_INIT;
		dav1d_default_settings(&settings);
		/* Single-threaded: freerdp_av1_decompress() needs its picture back synchronously,
		 * not held back by frame-parallel decoding. */
		settings.n_threads = 1;
		settings.max_frame_delay = 1;

		const int rc = dav1d_open(&av1->dav1d, &settings);
		if (rc < 0)
		{
			WLog_Print(av1->log, WLOG_WARN, "dav1d_open: %d", rc);
			return FALSE;
		}
		av1->initialized = true;
#elif defined(WITH_LIBAOM)
		av1->dcfg.w = width;
		av1->dcfg.h = height;
		av1->dcfg.allow_lowbitdepth = 1;
		const aom_codec_err_t rc =
		    aom_codec_dec_init(&av1->ctx, av1->iface, &av1->dcfg, av1->flags);
		if (rc != AOM_CODEC_OK)
		{
			WLog_Print(av1->log, WLOG_WARN, "aom_codec_dec_init: %s", aom_codec_err_to_string(rc));
			return FALSE;
		}
		av1->initialized = true;
#else
		WLog_Print(av1->log, WLOG_WARN,
		           "This build does not support AV1 decoding. Recompile with '-DWITH_DAV1D=ON' "
		           "or '-DWITH_AOM=ON'");
		return FALSE;
#endif
	}

	av1->yuvWidth = width;
	av1->yuvStride[0] = width;

	const size_t pad = av1->yuvStride[0] % 16;
	if (pad != 0)
		av1->yuvStride[0] += 16 - pad;
	av1->yuvStride[0] *= 3;
	av1->yuvStride[1] = width;
	av1->yuvStride[2] = width;

	av1->yuvHeight = height;
	winpr_aligned_free(av1->yuvdata[0]);
	winpr_aligned_free(av1->yuvdata[1]);
	winpr_aligned_free(av1->yuvdata[2]);
	av1->yuvdata[0] = winpr_aligned_malloc(1ull * av1->yuvStride[0] * av1->yuvHeight, 64);
	av1->yuvdata[1] = winpr_aligned_malloc(1ull * av1->yuvStride[1] * av1->yuvHeight, 64);
	av1->yuvdata[2] = winpr_aligned_malloc(1ull * av1->yuvStride[2] * av1->yuvHeight, 64);
	return av1->yuvdata[0] != nullptr;
}

void freerdp_av1_context_free(FREERDP_AV1_CONTEXT* av1)
{
	if (!av1)
		return;

	if (av1->initialized)
	{
		if (av1->encoder)
		{
#if defined(WITH_LIBAOM)
			av1_aom_destroy(av1);
#endif
		}
		else
		{
#if defined(WITH_DAV1D)
			dav1d_close(&av1->dav1d);
#elif defined(WITH_LIBAOM)
			av1_aom_destroy(av1);
#endif
		}
	}
#if defined(WITH_AV1_WEBCODECS)
	av1_wc_close(av1->webcodecs);
#endif
#if defined(WITH_AV1_VIDEOTOOLBOX)
	av1_vt_free(av1->vt);
#endif
	winpr_aligned_free(av1->yuvdata[0]);
	winpr_aligned_free(av1->yuvdata[1]);
	winpr_aligned_free(av1->yuvdata[2]);
	free(av1);
}

FREERDP_AV1_CONTEXT* freerdp_av1_context_new(BOOL Compressor)
{
	FREERDP_AV1_CONTEXT* ctx = calloc(1, sizeof(FREERDP_AV1_CONTEXT));
	if (!ctx)
		return nullptr;
	ctx->encoder = Compressor;
	ctx->log = WLog_Get(TAG);
	if (!ctx->log)
		goto fail;

	if (Compressor)
	{
#if defined(WITH_LIBAOM)
		ctx->iface = aom_codec_av1_cx();
		if (!ctx->iface)
		{
			WLog_Print(ctx->log, WLOG_ERROR, "aom_codec_av1_cx() nullptr");
			goto fail;
		}

		const aom_codec_err_t rc =
		    aom_codec_enc_config_default(ctx->iface, &ctx->ecfg, AOM_USAGE_REALTIME);
		if (rc != AOM_CODEC_OK)
		{
			WLog_Print(ctx->log, WLOG_ERROR, "aom_codec_enc_config_default() %s",
			           aom_codec_err_to_string(rc));
			goto fail;
		}
		ctx->ecfg.g_threads = av1_aom_threads();
		ctx->ecfg.g_timebase.num = 1;
		ctx->ecfg.g_timebase.den = AV1_AOM_TIMEBASE;
		ctx->speed = AV1_AOM_RT_SPEED;
#else
		WLog_Print(ctx->log, WLOG_ERROR,
		           "AV1 encoder requires libaom, recompile with '-DWITH_AOM=ON'");
		goto fail;
#endif
	}
#if defined(WITH_LIBAOM) && !defined(WITH_DAV1D)
	else
	{
		ctx->iface = aom_codec_av1_dx();
		if (!ctx->iface)
		{
			WLog_Print(ctx->log, WLOG_ERROR, "aom_codec_av1_dx() nullptr");
			goto fail;
		}
	}
#endif

	return ctx;

fail:
	freerdp_av1_context_free(ctx);
	return nullptr;
}
#else

struct S_FREERDP_AV1_CONTEXT
{
	BOOL Compressor;
	wLog* log;
};

BOOL freerdp_av1_context_set_option(WINPR_ATTR_UNUSED FREERDP_AV1_CONTEXT* av1,
                                    WINPR_ATTR_UNUSED FREERDP_AV1_CONTEXT_OPTION option,
                                    WINPR_ATTR_UNUSED UINT32 value)
{
	return FALSE;
}

UINT32 freerdp_av1_context_get_option(WINPR_ATTR_UNUSED FREERDP_AV1_CONTEXT* av1,
                                      WINPR_ATTR_UNUSED FREERDP_AV1_CONTEXT_OPTION option)
{
	return 0;
}

INT32 freerdp_av1_compress(WINPR_ATTR_UNUSED FREERDP_AV1_CONTEXT* av1,
                           WINPR_ATTR_UNUSED const BYTE* pSrcData,
                           WINPR_ATTR_UNUSED DWORD SrcFormat, WINPR_ATTR_UNUSED UINT32 nSrcStep,
                           WINPR_ATTR_UNUSED UINT32 nSrcWidth, WINPR_ATTR_UNUSED UINT32 nSrcHeight,
                           WINPR_ATTR_UNUSED const RECTANGLE_16* regionRect,
                           WINPR_ATTR_UNUSED BYTE** ppDstData, WINPR_ATTR_UNUSED UINT32* pDstSize,
                           WINPR_ATTR_UNUSED RDPGFX_H264_METABLOCK* meta)
{
	WINPR_ASSERT(av1);
	WLog_Print(av1->log, WLOG_ERROR,
	           "This build does not support AV1 codec. Recompile with '-DWITH_AOM=ON' or "
	           "'-DWITH_DAV1D=ON'");
	return -1;
}

INT32 freerdp_av1_decompress(WINPR_ATTR_UNUSED FREERDP_AV1_CONTEXT* av1,
                             WINPR_ATTR_UNUSED const BYTE* pSrcData,
                             WINPR_ATTR_UNUSED UINT32 SrcSize, WINPR_ATTR_UNUSED BYTE* pDstData,
                             WINPR_ATTR_UNUSED DWORD DstFormat, WINPR_ATTR_UNUSED UINT32 nDstStep,
                             WINPR_ATTR_UNUSED UINT32 nDstWidth,
                             WINPR_ATTR_UNUSED UINT32 nDstHeight,
                             WINPR_ATTR_UNUSED const RECTANGLE_16* regionRects,
                             WINPR_ATTR_UNUSED UINT32 numRegionRect)
{
	WINPR_ASSERT(av1);
	WLog_Print(av1->log, WLOG_ERROR,
	           "This build does not support AV1 codec. Recompile with '-DWITH_AOM=ON' or "
	           "'-DWITH_DAV1D=ON'");
	return -1;
}

BOOL freerdp_av1_context_reset(WINPR_ATTR_UNUSED FREERDP_AV1_CONTEXT* av1,
                               WINPR_ATTR_UNUSED UINT32 width, WINPR_ATTR_UNUSED UINT32 height)
{
	WINPR_ASSERT(av1);
	WLog_Print(av1->log, WLOG_WARN,
	           "This build does not support AV1 codec. Recompile with '-DWITH_AOM=ON' or "
	           "'-DWITH_DAV1D=ON'");
	return FALSE;
}

void freerdp_av1_context_free(WINPR_ATTR_UNUSED FREERDP_AV1_CONTEXT* av1)
{
	free(av1);
}

FREERDP_AV1_CONTEXT* freerdp_av1_context_new(BOOL Compressor)
{
	FREERDP_AV1_CONTEXT* ctx = calloc(1, sizeof(FREERDP_AV1_CONTEXT));
	if (!ctx)
		return nullptr;
	ctx->Compressor = Compressor;
	ctx->log = WLog_Get(TAG);
	return ctx;
}

void* freerdp_av1_context_get_picture(WINPR_ATTR_UNUSED const FREERDP_AV1_CONTEXT* av1)
{
	return nullptr;
}

BOOL freerdp_av1_context_convert_picture(WINPR_ATTR_UNUSED FREERDP_AV1_CONTEXT* av1,
                                         WINPR_ATTR_UNUSED BYTE* pDstData,
                                         WINPR_ATTR_UNUSED DWORD DstFormat,
                                         WINPR_ATTR_UNUSED UINT32 nDstStep,
                                         WINPR_ATTR_UNUSED const RECTANGLE_16* regionRects,
                                         WINPR_ATTR_UNUSED UINT32 numRegionRects)
{
	return FALSE;
}
#endif
