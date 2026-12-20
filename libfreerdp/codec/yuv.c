#include <winpr/sysinfo.h>
#include <winpr/assert.h>
#include <winpr/cast.h>
#include <winpr/pool.h>

#include <freerdp/settings.h>
#include <freerdp/codec/region.h>
#include <freerdp/primitives.h>
#include <freerdp/log.h>
#include <freerdp/codec/yuv.h>

#define TAG FREERDP_TAG("codec")

#if !defined(YUV_TILE_SIZE)
#error "YUV_TILE_SIZE must be defined to the size of a single YUV decoder block"
#endif

typedef struct
{
	YUV_CONTEXT* context;
	const BYTE* pYUVData[3];
	UINT32 iStride[3];
	DWORD DstFormat;
	BYTE* dest;
	UINT32 nDstStep;
	UINT32 yuvHeight;
	/* the rectangles to convert, each clamped to yuvHeight: a run of them, or the tile of one */
	const RECTANGLE_16* rects;
	UINT32 numRects;
	RECTANGLE_16 tile;
} YUV_PROCESS_WORK_PARAM;

typedef struct
{
	YUV_CONTEXT* context;
	const BYTE* pYUVData[3];
	UINT32 iStride[3];
	BYTE* pYUVDstData[3];
	UINT32 iDstStride[3];
	/* the rectangles to combine, a run of them */
	const RECTANGLE_16* rects;
	UINT32 numRects;
	avc444_frame_type type;
	BOOL nv12; /* pYUVData/iStride hold NV12: [0] Y, [1] interleaved UV, [2] unused */
} YUV_COMBINE_WORK_PARAM;

typedef struct
{
	YUV_CONTEXT* context;
	const BYTE* pSrcData;

	DWORD SrcFormat;
	UINT32 nSrcStep;
	RECTANGLE_16 rect;
	BYTE version;

	BYTE* pYUVLumaData[3];
	BYTE* pYUVChromaData[3];
	UINT32 iStride[3];
} YUV_ENCODE_WORK_PARAM;

struct S_YUV_CONTEXT
{
	UINT32 width, height;
	BOOL useThreads;
	BOOL encoder;
	UINT32 heightStep;

	UINT32 work_object_count;
	PTP_WORK* work_objects;
	YUV_ENCODE_WORK_PARAM* work_enc_params;
	YUV_PROCESS_WORK_PARAM* work_dec_params;
	YUV_COMBINE_WORK_PARAM* work_combined_params;
};

WINPR_ATTR_NODISCARD
static inline BOOL avc420_yuv_to_rgb(const BYTE* WINPR_RESTRICT pYUVData[3],
                                     const UINT32 iStride[3],
                                     const RECTANGLE_16* WINPR_RESTRICT rect, UINT32 nDstStep,
                                     BYTE* WINPR_RESTRICT pDstData, DWORD DstFormat)
{
	primitives_t* prims = primitives_get();
	prim_size_t roi;
	const BYTE* pYUVPoint[3];

	WINPR_ASSERT(pYUVData);
	WINPR_ASSERT(iStride);
	WINPR_ASSERT(rect);
	WINPR_ASSERT(pDstData);

	const INT32 width = rect->right - rect->left;
	const INT32 height = rect->bottom - rect->top;
	BYTE* pDstPoint = pDstData + 1ULL * rect->top * nDstStep +
	                  1ULL * rect->left * FreeRDPGetBytesPerPixel(DstFormat);

	pYUVPoint[0] = pYUVData[0] + 1ULL * rect->top * iStride[0] + rect->left;
	pYUVPoint[1] = pYUVData[1] + 1ULL * rect->top / 2 * iStride[1] + rect->left / 2;
	pYUVPoint[2] = pYUVData[2] + 1ULL * rect->top / 2 * iStride[2] + rect->left / 2;

	roi.width = WINPR_ASSERTING_INT_CAST(uint32_t, width);
	roi.height = WINPR_ASSERTING_INT_CAST(uint32_t, height);

	return (prims->YUV420ToRGB_8u_P3AC4R(pYUVPoint, iStride, pDstPoint, nDstStep, DstFormat,
	                                     &roi) == PRIMITIVES_SUCCESS);
}

WINPR_ATTR_NODISCARD
static inline BOOL avc444_yuv_to_rgb(const BYTE* WINPR_RESTRICT pYUVData[3],
                                     const UINT32 iStride[3],
                                     const RECTANGLE_16* WINPR_RESTRICT rect, UINT32 nDstStep,
                                     BYTE* WINPR_RESTRICT pDstData, DWORD DstFormat)
{
	primitives_t* prims = primitives_get();
	prim_size_t roi;
	const BYTE* pYUVPoint[3];

	WINPR_ASSERT(pYUVData);
	WINPR_ASSERT(iStride);
	WINPR_ASSERT(rect);
	WINPR_ASSERT(pDstData);

	const INT32 width = rect->right - rect->left;
	const INT32 height = rect->bottom - rect->top;
	BYTE* pDstPoint = pDstData + 1ULL * rect->top * nDstStep +
	                  1ULL * rect->left * FreeRDPGetBytesPerPixel(DstFormat);

	pYUVPoint[0] = pYUVData[0] + 1ULL * rect->top * iStride[0] + rect->left;
	pYUVPoint[1] = pYUVData[1] + 1ULL * rect->top * iStride[1] + rect->left;
	pYUVPoint[2] = pYUVData[2] + 1ULL * rect->top * iStride[2] + rect->left;

	roi.width = WINPR_ASSERTING_INT_CAST(uint32_t, width);
	roi.height = WINPR_ASSERTING_INT_CAST(uint32_t, height);

	return (prims->YUV444ToRGB_8u_P3AC4R(pYUVPoint, iStride, pDstPoint, nDstStep, DstFormat,
	                                     &roi) == PRIMITIVES_SUCCESS);
}

/* NV12: pYUVData[0] is Y, pYUVData[1] the interleaved U/V plane; [2] is unused. */
WINPR_ATTR_NODISCARD
static inline BOOL nv12_yuv_to_rgb(const BYTE* WINPR_RESTRICT pYUVData[3], const UINT32 iStride[3],
                                   const RECTANGLE_16* WINPR_RESTRICT rect, UINT32 nDstStep,
                                   BYTE* WINPR_RESTRICT pDstData, DWORD DstFormat)
{
	primitives_t* prims = primitives_get();
	prim_size_t roi;
	const BYTE* pPoint[2];

	WINPR_ASSERT(pYUVData);
	WINPR_ASSERT(iStride);
	WINPR_ASSERT(rect);
	WINPR_ASSERT(pDstData);

	const INT32 width = rect->right - rect->left;
	const INT32 height = rect->bottom - rect->top;
	BYTE* pDstPoint = pDstData + 1ULL * rect->top * nDstStep +
	                  1ULL * rect->left * FreeRDPGetBytesPerPixel(DstFormat);

	/* chroma sample left / 2 starts at byte 2 * (left / 2) of an interleaved row */
	pPoint[0] = pYUVData[0] + 1ULL * rect->top * iStride[0] + rect->left;
	pPoint[1] = pYUVData[1] + 1ULL * rect->top / 2 * iStride[1] + 2ULL * (rect->left / 2);
	const UINT32 steps[2] = { iStride[0], iStride[1] };

	roi.width = WINPR_ASSERTING_INT_CAST(uint32_t, width);
	roi.height = WINPR_ASSERTING_INT_CAST(uint32_t, height);

	return (prims->NV12ToRGB_8u_P2AC4R(pPoint, steps, pDstPoint, nDstStep, DstFormat, &roi) ==
	        PRIMITIVES_SUCCESS);
}

WINPR_ATTR_NODISCARD
static RECTANGLE_16 clamp(YUV_CONTEXT* WINPR_RESTRICT context,
                          const RECTANGLE_16* WINPR_RESTRICT rect, UINT32 srcHeight)
{
	WINPR_ASSERT(context);
	WINPR_ASSERT(rect);

	RECTANGLE_16 c = *rect;
	const UINT32 height = MIN(context->height, srcHeight);
	if (c.top > height)
		c.top = WINPR_ASSERTING_INT_CAST(UINT16, height);
	if (c.bottom > height)
		c.bottom = WINPR_ASSERTING_INT_CAST(UINT16, height);
	return c;
}

static void CALLBACK yuv420_process_work_callback(PTP_CALLBACK_INSTANCE instance, void* context,
                                                  PTP_WORK work)
{
	YUV_PROCESS_WORK_PARAM* param = (YUV_PROCESS_WORK_PARAM*)context;
	WINPR_UNUSED(instance);
	WINPR_UNUSED(work);
	WINPR_ASSERT(param);

	for (UINT32 x = 0; x < param->numRects; x++)
	{
		const RECTANGLE_16 rect = clamp(param->context, &param->rects[x], param->yuvHeight);
		if (!avc420_yuv_to_rgb(param->pYUVData, param->iStride, &rect, param->nDstStep, param->dest,
		                       param->DstFormat))
			WLog_WARN(TAG, "avc420_yuv_to_rgb failed");
	}
}

static void CALLBACK yuv444_process_work_callback(PTP_CALLBACK_INSTANCE instance, void* context,
                                                  PTP_WORK work)
{
	YUV_PROCESS_WORK_PARAM* param = (YUV_PROCESS_WORK_PARAM*)context;
	WINPR_UNUSED(instance);
	WINPR_UNUSED(work);
	WINPR_ASSERT(param);

	for (UINT32 x = 0; x < param->numRects; x++)
	{
		const RECTANGLE_16 rect = clamp(param->context, &param->rects[x], param->yuvHeight);
		if (!avc444_yuv_to_rgb(param->pYUVData, param->iStride, &rect, param->nDstStep, param->dest,
		                       param->DstFormat))
			WLog_WARN(TAG, "avc444_yuv_to_rgb failed");
	}
}

static void CALLBACK nv12_process_work_callback(PTP_CALLBACK_INSTANCE instance, void* context,
                                                PTP_WORK work)
{
	YUV_PROCESS_WORK_PARAM* param = (YUV_PROCESS_WORK_PARAM*)context;
	WINPR_UNUSED(instance);
	WINPR_UNUSED(work);
	WINPR_ASSERT(param);

	for (UINT32 x = 0; x < param->numRects; x++)
	{
		const RECTANGLE_16 rect = clamp(param->context, &param->rects[x], param->yuvHeight);
		if (!nv12_yuv_to_rgb(param->pYUVData, param->iStride, &rect, param->nDstStep, param->dest,
		                     param->DstFormat))
			WLog_WARN(TAG, "nv12_yuv_to_rgb failed");
	}
}

BOOL yuv_context_reset(YUV_CONTEXT* WINPR_RESTRICT context, UINT32 width, UINT32 height)
{
	BOOL rc = FALSE;
	WINPR_ASSERT(context);

	if (width > UINT16_MAX)
	{
		WLog_ERR(TAG, "YUV::width %" PRIu32 " > %d", width, UINT16_MAX);
		return FALSE;
	}

	if (height > UINT16_MAX)
	{
		WLog_ERR(TAG, "YUV::height %" PRIu32 " > %d", height, UINT16_MAX);
		return FALSE;
	}

	context->width = width;
	context->height = height;

	context->heightStep = height;

	if (context->useThreads)
	{
		context->heightStep = 16;
		/* Preallocate workers for 16x16 tiles.
		 * this is overallocation for most cases.
		 *
		 * ~2MB total for a 4k resolution, so negligible.
		 */
		const size_t pw = (1ull * width + YUV_TILE_SIZE - width % YUV_TILE_SIZE) / 16;
		const size_t ph = (1ull * height + YUV_TILE_SIZE - height % YUV_TILE_SIZE) / 16;

		const size_t count = pw * ph;

		context->work_object_count = 0;
		if (context->encoder)
		{
			void* tmp = winpr_aligned_recalloc(context->work_enc_params, count,
			                                   sizeof(YUV_ENCODE_WORK_PARAM), 32);
			if (!tmp)
				goto fail;
			memset(tmp, 0, count * sizeof(YUV_ENCODE_WORK_PARAM));

			context->work_enc_params = tmp;
		}
		else
		{
			void* tmp = winpr_aligned_recalloc(context->work_dec_params, count,
			                                   sizeof(YUV_PROCESS_WORK_PARAM), 32);
			if (!tmp)
				goto fail;
			memset(tmp, 0, count * sizeof(YUV_PROCESS_WORK_PARAM));

			context->work_dec_params = tmp;

			void* ctmp = winpr_aligned_recalloc(context->work_combined_params, count,
			                                    sizeof(YUV_COMBINE_WORK_PARAM), 32);
			if (!ctmp)
				goto fail;
			memset(ctmp, 0, count * sizeof(YUV_COMBINE_WORK_PARAM));

			context->work_combined_params = ctmp;
		}

		void* wtmp =
		    winpr_aligned_recalloc((void*)context->work_objects, count, sizeof(PTP_WORK), 32);
		if (!wtmp)
			goto fail;
		memset(wtmp, 0, count * sizeof(PTP_WORK));

		context->work_objects = (PTP_WORK*)wtmp;
		context->work_object_count = WINPR_ASSERTING_INT_CAST(uint32_t, count);
	}
	rc = TRUE;
fail:
	return rc;
}

YUV_CONTEXT* yuv_context_new(BOOL encoder, UINT32 ThreadingFlags)
{
	SYSTEM_INFO sysInfos = WINPR_C_ARRAY_INIT;
	/** do it here to avoid a race condition between threads */
	if (!primitives_get())
		return nullptr;

	YUV_CONTEXT* ret = winpr_aligned_calloc(1, sizeof(*ret), 32);
	if (!ret)
		return nullptr;

	ret->encoder = encoder;
	if (!(ThreadingFlags & THREADING_FLAGS_DISABLE_THREADS))
	{
		GetNativeSystemInfo(&sysInfos);
		ret->useThreads = (sysInfos.dwNumberOfProcessors > 1);
	}

	return ret;
}

void yuv_context_free(YUV_CONTEXT* context)
{
	if (!context)
		return;
	if (context->useThreads)
	{
		winpr_aligned_free((void*)context->work_objects);
		winpr_aligned_free(context->work_combined_params);
		winpr_aligned_free(context->work_enc_params);
		winpr_aligned_free(context->work_dec_params);
	}
	winpr_aligned_free(context);
}

WINPR_ATTR_NODISCARD
static inline YUV_PROCESS_WORK_PARAM pool_decode_param(const RECTANGLE_16* WINPR_RESTRICT rects,
                                                       UINT32 numRects, UINT32 yuvHeight,
                                                       YUV_CONTEXT* WINPR_RESTRICT context,
                                                       const BYTE* WINPR_RESTRICT pYUVData[3],
                                                       const UINT32 iStride[3], UINT32 DstFormat,
                                                       BYTE* WINPR_RESTRICT dest, UINT32 nDstStep)
{
	YUV_PROCESS_WORK_PARAM current = WINPR_C_ARRAY_INIT;

	WINPR_ASSERT(rects || (numRects == 0));
	WINPR_ASSERT(context);
	WINPR_ASSERT(pYUVData);
	WINPR_ASSERT(iStride);
	WINPR_ASSERT(dest);

	current.context = context;
	current.DstFormat = DstFormat;
	current.pYUVData[0] = pYUVData[0];
	current.pYUVData[1] = pYUVData[1];
	current.pYUVData[2] = pYUVData[2];
	current.iStride[0] = iStride[0];
	current.iStride[1] = iStride[1];
	current.iStride[2] = iStride[2];
	current.nDstStep = nDstStep;
	current.dest = dest;
	current.yuvHeight = yuvHeight;
	current.rects = rects;
	current.numRects = numRects;
	return current;
}

WINPR_ATTR_NODISCARD
static BOOL submit_object(PTP_WORK* WINPR_RESTRICT work_object, PTP_WORK_CALLBACK cb,
                          const void* WINPR_RESTRICT param, YUV_CONTEXT* WINPR_RESTRICT context)
{
	union
	{
		const void* cpv;
		void* pv;
	} cnv;

	cnv.cpv = param;

	if (!work_object)
		return FALSE;

	*work_object = nullptr;

	if (!param || !context)
		return FALSE;

	*work_object = CreateThreadpoolWork(cb, cnv.pv, nullptr);
	if (!*work_object)
		return FALSE;

	SubmitThreadpoolWork(*work_object);
	return TRUE;
}

static void free_objects(PTP_WORK* work_objects, UINT32 waitCount)
{
	WINPR_ASSERT(work_objects || (waitCount == 0));

	for (UINT32 i = 0; i < waitCount; i++)
	{
		PTP_WORK cur = work_objects[i];
		work_objects[i] = nullptr;

		if (!cur)
			continue;

		WaitForThreadpoolWorkCallbacks(cur, FALSE);
		CloseThreadpoolWork(cur);
	}
}

/* The work object to use next: when none is left, the first one, once all of them are done */
WINPR_ATTR_NODISCARD
static UINT32 next_work_object(YUV_CONTEXT* WINPR_RESTRICT context, UINT32 waitCount)
{
	WINPR_ASSERT(context);

	if (context->work_object_count > waitCount)
		return waitCount;
	free_objects(context->work_objects, context->work_object_count);
	return 0;
}

/**
 * The pixels of a run: the worker threads convert or combine rectangles no larger than a tile in
 * runs of consecutive ones that cover at least this many, a work item each, and a larger rectangle
 * as before. Creating, submitting and waiting for a work item costs more than converting a 16x16
 * rectangle, and a server may send one per macroblock. 64 macroblocks give the threads enough
 * work items for a 1080-macroblock update, and the 32400 of a 4K frame in about 500.
 */
#define YUV_RUN_AREA (128ull * 128ull)

WINPR_ATTR_NODISCARD
static BOOL fits_tile(const RECTANGLE_16* WINPR_RESTRICT rect)
{
	WINPR_ASSERT(rect);

	return (rect->right - rect->left <= YUV_TILE_SIZE) &&
	       (rect->bottom - rect->top <= YUV_TILE_SIZE);
}

WINPR_ATTR_NODISCARD
static size_t rect_area(const RECTANGLE_16* WINPR_RESTRICT rect)
{
	WINPR_ASSERT(rect);

	if (rectangle_is_empty(rect))
		return 0;
	return 1ull * (rect->right - rect->left) * (rect->bottom - rect->top);
}

/* Convert the rectangles of param in a work item, or only tile when it is set */
WINPR_ATTR_NODISCARD
static BOOL submit_decode(YUV_CONTEXT* WINPR_RESTRICT context, PTP_WORK_CALLBACK cb,
                          UINT32* WINPR_RESTRICT waitCount,
                          const YUV_PROCESS_WORK_PARAM* WINPR_RESTRICT param,
                          const RECTANGLE_16* WINPR_RESTRICT tile)
{
	WINPR_ASSERT(context);
	WINPR_ASSERT(waitCount);
	WINPR_ASSERT(param);

	const UINT32 x = next_work_object(context, *waitCount);
	YUV_PROCESS_WORK_PARAM* cur = &context->work_dec_params[x];
	*cur = *param;
	if (tile)
	{
		cur->tile = *tile;
		cur->rects = &cur->tile;
		cur->numRects = 1;
	}
	*waitCount = x + 1;
	return submit_object(&context->work_objects[x], cb, cur, context);
}

/**
 * The most rectangles of an update the worker threads convert to RGB.
 *
 * Before handing a rectangle to them, the decoder compares it with every later one (intersects),
 * which costs the square of their number. MS-RDPEGFX does not limit that number, and a server may
 * send a rectangle per 16x16 macroblock: 32400 for a 4K frame. Beyond this many, convert them one
 * after the other, in order, which costs their pixels only. Up to it, the most rectangles 3.34.0
 * to 3.34.2 accept in a frame, nothing changes.
 */
#define YUV_MAX_PARALLEL_RECTS 1080

WINPR_ATTR_NODISCARD
static BOOL intersects(UINT32 pos, const RECTANGLE_16* WINPR_RESTRICT regionRects,
                       UINT32 numRegionRects)
{
	WINPR_ASSERT(regionRects || (numRegionRects == 0));

	for (UINT32 x = pos + 1; x < numRegionRects; x++)
	{
		const RECTANGLE_16* what = &regionRects[pos];
		const RECTANGLE_16* rect = &regionRects[x];

		if (rectangles_intersects(what, rect))
		{
			WLog_WARN(TAG, "YUV decoder: intersecting rectangles, aborting");
			return TRUE;
		}
	}

	return FALSE;
}

WINPR_ATTR_NODISCARD
static BOOL pool_decode(YUV_CONTEXT* WINPR_RESTRICT context, PTP_WORK_CALLBACK cb,
                        const BYTE* WINPR_RESTRICT pYUVData[3], const UINT32 iStride[3],
                        UINT32 yuvHeight, UINT32 DstFormat, BYTE* WINPR_RESTRICT dest,
                        UINT32 nDstStep, const RECTANGLE_16* WINPR_RESTRICT regionRects,
                        UINT32 numRegionRects)
{
	BOOL rc = FALSE;
	UINT32 waitCount = 0;
	primitives_t* prims = primitives_get();

	WINPR_ASSERT(context);
	WINPR_ASSERT(cb);
	WINPR_ASSERT(pYUVData);
	WINPR_ASSERT(iStride);
	WINPR_ASSERT(dest);
	WINPR_ASSERT(regionRects || (numRegionRects == 0));

	if (context->encoder)
	{
		WLog_ERR(TAG, "YUV context set up for encoding, can not decode with it, aborting");
		return FALSE;
	}

	YUV_PROCESS_WORK_PARAM run = pool_decode_param(regionRects, numRegionRects, yuvHeight, context,
	                                               pYUVData, iStride, DstFormat, dest, nDstStep);
	if (!context->useThreads || (primitives_flags(prims) & PRIM_FLAGS_HAVE_EXTGPU) ||
	    (numRegionRects > YUV_MAX_PARALLEL_RECTS))
	{
		cb(nullptr, &run, nullptr);
		return TRUE;
	}

	/* case where we use threads: a work item per run of rectangles no larger than a tile, and per
	 * tile of a larger one (YUV_RUN_AREA) */
	size_t area = 0;
	run.numRects = 0;
	for (UINT32 x = 0; x < numRegionRects; x++)
	{
		RECTANGLE_16 r = clamp(context, &regionRects[x], yuvHeight);
		const BOOL skip = intersects(x, regionRects, numRegionRects) || rectangle_is_empty(&r);
		const BOOL fits = !skip && fits_tile(&r);

		if (fits)
		{
			if (run.numRects == 0)
				run.rects = &regionRects[x];
			run.numRects++;
			area += rect_area(&r);
		}

		/* a run is consecutive rectangles: one that is skipped or tiled ends it */
		if ((run.numRects > 0) && (!fits || (area >= YUV_RUN_AREA)))
		{
			if (!submit_decode(context, cb, &waitCount, &run, nullptr))
				goto fail;
			run.numRects = 0;
			area = 0;
		}

		if (skip || fits)
			continue;

		while (r.left < r.right)
		{
			RECTANGLE_16 y = r;
			y.right = MIN(r.right, r.left + YUV_TILE_SIZE);

			while (y.top < y.bottom)
			{
				RECTANGLE_16 z = y;
				z.bottom = MIN(z.bottom, z.top + YUV_TILE_SIZE);
				if (!submit_decode(context, cb, &waitCount, &run, &z))
					goto fail;
				y.top += YUV_TILE_SIZE;
			}

			r.left += YUV_TILE_SIZE;
		}
	}
	if ((run.numRects > 0) && !submit_decode(context, cb, &waitCount, &run, nullptr))
		goto fail;
	rc = TRUE;
fail:
	free_objects(context->work_objects, context->work_object_count);
	return rc;
}

WINPR_ATTR_NODISCARD
static inline BOOL check_rect(const YUV_CONTEXT* WINPR_RESTRICT yuv,
                              const RECTANGLE_16* WINPR_RESTRICT rect, UINT32 nDstWidth,
                              UINT32 nDstHeight)
{
	WINPR_ASSERT(yuv);
	WINPR_ASSERT(rect);

	/* Check, if the output rectangle is valid in decoded h264 frame. */
	if ((rect->right > yuv->width) || (rect->left > yuv->width))
		return FALSE;

	if ((rect->top > yuv->height) || (rect->bottom > yuv->height))
		return FALSE;

	/* Check, if the output rectangle is valid in destination buffer. */
	if ((rect->right > nDstWidth) || (rect->left > nDstWidth))
		return FALSE;

	if ((rect->bottom > nDstHeight) || (rect->top > nDstHeight))
		return FALSE;

	return TRUE;
}

static void CALLBACK yuv444_combine_work_callback(PTP_CALLBACK_INSTANCE instance, void* context,
                                                  PTP_WORK work)
{
	YUV_COMBINE_WORK_PARAM* param = (YUV_COMBINE_WORK_PARAM*)context;
	primitives_t* prims = primitives_get();

	WINPR_ASSERT(param);
	YUV_CONTEXT* yuv = param->context;
	WINPR_ASSERT(yuv);

	/* For AVC444v2 the combine reads the V (and second half U) samples from the
	 * decoded auxiliary plane at a fixed nTotalWidth offset. A server may send a
	 * frame smaller than the surface, so cap the aligned width at the Y plane
	 * stride to keep that offset inside the decoded plane. */
	const UINT32 alignedWidth =
	    MIN(yuv->width + ((yuv->width % 32 != 0) ? 32 - yuv->width % 32 : 0), param->iStride[0]);
	const UINT32 alignedHeight =
	    yuv->height + ((yuv->height % 16 != 0) ? 16 - yuv->height % 16 : 0);

	WINPR_UNUSED(instance);
	WINPR_UNUSED(work);

	for (UINT32 x = 0; x < param->numRects; x++)
	{
		const RECTANGLE_16* rect = &param->rects[x];
		if (!check_rect(param->context, rect, yuv->width, yuv->height))
			continue;

		if (param->nv12)
		{
			const BYTE* pNV12[2] = { param->pYUVData[0], param->pYUVData[1] };
			const UINT32 nv12Stride[2] = { param->iStride[0], param->iStride[1] };
			if (prims->NV12CombineToYUV444(param->type, pNV12, nv12Stride, alignedWidth,
			                               alignedHeight, param->pYUVDstData, param->iDstStride,
			                               rect) != PRIMITIVES_SUCCESS)
				WLog_WARN(TAG, "NV12CombineToYUV444 failed");
			continue;
		}

		if (prims->YUV420CombineToYUV444(param->type, param->pYUVData, param->iStride, alignedWidth,
		                                 alignedHeight, param->pYUVDstData, param->iDstStride,
		                                 rect) != PRIMITIVES_SUCCESS)
			WLog_WARN(TAG, "YUV420CombineToYUV444 failed");
	}
}

WINPR_ATTR_NODISCARD
static inline YUV_COMBINE_WORK_PARAM
pool_decode_rect_param(const RECTANGLE_16* WINPR_RESTRICT rects, UINT32 numRects,
                       YUV_CONTEXT* WINPR_RESTRICT context, BYTE type,
                       const BYTE* WINPR_RESTRICT pYUVData[3], const UINT32 iStride[3],
                       BYTE* WINPR_RESTRICT pYUVDstData[3], const UINT32 iDstStride[3], BOOL nv12)
{
	YUV_COMBINE_WORK_PARAM current = WINPR_C_ARRAY_INIT;

	WINPR_ASSERT(rects || (numRects == 0));
	WINPR_ASSERT(context);
	WINPR_ASSERT(pYUVData);
	WINPR_ASSERT(iStride);
	WINPR_ASSERT(pYUVDstData);
	WINPR_ASSERT(iDstStride);

	current.context = context;
	current.pYUVData[0] = pYUVData[0];
	current.pYUVData[1] = pYUVData[1];
	current.pYUVData[2] = pYUVData[2];
	current.pYUVDstData[0] = pYUVDstData[0];
	current.pYUVDstData[1] = pYUVDstData[1];
	current.pYUVDstData[2] = pYUVDstData[2];
	current.iStride[0] = iStride[0];
	current.iStride[1] = iStride[1];
	current.iStride[2] = iStride[2];
	current.iDstStride[0] = iDstStride[0];
	current.iDstStride[1] = iDstStride[1];
	current.iDstStride[2] = iDstStride[2];
	current.type = WINPR_ASSERTING_INT_CAST(avc444_frame_type, type);
	current.nv12 = nv12;
	current.rects = rects;
	current.numRects = numRects;
	return current;
}

/* Combine the rectangles of param in a work item, or only rect when it is set */
WINPR_ATTR_NODISCARD
static BOOL submit_combine(YUV_CONTEXT* WINPR_RESTRICT context, UINT32* WINPR_RESTRICT waitCount,
                           const YUV_COMBINE_WORK_PARAM* WINPR_RESTRICT param,
                           const RECTANGLE_16* WINPR_RESTRICT rect)
{
	WINPR_ASSERT(context);
	WINPR_ASSERT(waitCount);
	WINPR_ASSERT(param);

	const UINT32 x = next_work_object(context, *waitCount);
	YUV_COMBINE_WORK_PARAM* cur = &context->work_combined_params[x];
	*cur = *param;
	if (rect)
	{
		cur->rects = rect;
		cur->numRects = 1;
	}
	*waitCount = x + 1;
	return submit_object(&context->work_objects[x], yuv444_combine_work_callback, cur, context);
}

WINPR_ATTR_NODISCARD
static BOOL pool_decode_rect(YUV_CONTEXT* WINPR_RESTRICT context, BYTE type,
                             const BYTE* WINPR_RESTRICT pYUVData[3], const UINT32 iStride[3],
                             BYTE* WINPR_RESTRICT pYUVDstData[3], const UINT32 iDstStride[3],
                             const RECTANGLE_16* WINPR_RESTRICT regionRects, UINT32 numRegionRects,
                             BOOL nv12)
{
	BOOL rc = FALSE;
	UINT32 waitCount = 0;
	primitives_t* prims = primitives_get();

	WINPR_ASSERT(context);
	WINPR_ASSERT(pYUVData);
	WINPR_ASSERT(iStride);
	WINPR_ASSERT(pYUVDstData);
	WINPR_ASSERT(iDstStride);
	WINPR_ASSERT(regionRects || (numRegionRects == 0));

	YUV_COMBINE_WORK_PARAM run =
	    pool_decode_rect_param(regionRects, numRegionRects, context, type, pYUVData, iStride,
	                           pYUVDstData, iDstStride, nv12);
	if (!context->useThreads || (primitives_flags(prims) & PRIM_FLAGS_HAVE_EXTGPU))
	{
		yuv444_combine_work_callback(nullptr, &run, nullptr);
		return TRUE;
	}

	/* case where we use threads: a work item per run of rectangles no larger than a tile, and per
	 * larger one (YUV_RUN_AREA) */
	size_t area = 0;
	run.numRects = 0;
	for (UINT32 x = 0; x < numRegionRects; x++)
	{
		const RECTANGLE_16* r = &regionRects[x];
		const BOOL fits = fits_tile(r);

		if (fits)
		{
			if (run.numRects == 0)
				run.rects = r;
			run.numRects++;
			area += rect_area(r);
		}

		/* a run is consecutive rectangles: a larger one ends it */
		if ((run.numRects > 0) && (!fits || (area >= YUV_RUN_AREA)))
		{
			if (!submit_combine(context, &waitCount, &run, nullptr))
				goto fail;
			run.numRects = 0;
			area = 0;
		}

		if (!fits && !submit_combine(context, &waitCount, &run, r))
			goto fail;
	}
	if ((run.numRects > 0) && !submit_combine(context, &waitCount, &run, nullptr))
		goto fail;
	rc = TRUE;
fail:
	free_objects(context->work_objects, context->work_object_count);
	return rc;
}

WINPR_ATTR_NODISCARD
static BOOL yuv444_decode(YUV_CONTEXT* WINPR_RESTRICT context, BYTE type,
                          const BYTE* WINPR_RESTRICT pYUVData[3], const UINT32 iStride[3],
                          UINT32 srcYuvHeight, BYTE* WINPR_RESTRICT pYUVDstData[3],
                          const UINT32 iDstStride[3], DWORD DstFormat, BYTE* WINPR_RESTRICT dest,
                          UINT32 nDstStep, const RECTANGLE_16* WINPR_RESTRICT regionRects,
                          UINT32 numRegionRects, BOOL nv12)
{
	WINPR_ASSERT(context);
	WINPR_ASSERT(pYUVData);
	WINPR_ASSERT(iStride);
	WINPR_ASSERT(pYUVDstData);
	WINPR_ASSERT(iDstStride);
	WINPR_ASSERT(dest);
	WINPR_ASSERT(regionRects || (numRegionRects == 0));

	if (context->encoder)
	{
		WLog_ERR(TAG, "YUV context set up for encoding, can not decode with it, aborting");
		return FALSE;
	}
	if (!pool_decode_rect(context, type, pYUVData, iStride, pYUVDstData, iDstStride, regionRects,
	                      numRegionRects, nv12))
		return FALSE;

	const BYTE* pYUVCDstData[3] = { pYUVDstData[0], pYUVDstData[1], pYUVDstData[2] };

	return pool_decode(context, yuv444_process_work_callback, pYUVCDstData, iDstStride,
	                   srcYuvHeight, DstFormat, dest, nDstStep, regionRects, numRegionRects);
}

BOOL yuv444_context_decode(YUV_CONTEXT* WINPR_RESTRICT context, BYTE type,
                           const BYTE* WINPR_RESTRICT pYUVData[3], const UINT32 iStride[3],
                           UINT32 srcYuvHeight, BYTE* WINPR_RESTRICT pYUVDstData[3],
                           const UINT32 iDstStride[3], DWORD DstFormat, BYTE* WINPR_RESTRICT dest,
                           UINT32 nDstStep, const RECTANGLE_16* WINPR_RESTRICT regionRects,
                           UINT32 numRegionRects)
{
	return yuv444_decode(context, type, pYUVData, iStride, srcYuvHeight, pYUVDstData, iDstStride,
	                     DstFormat, dest, nDstStep, regionRects, numRegionRects, FALSE);
}

BOOL yuv444_context_decode_nv12(YUV_CONTEXT* WINPR_RESTRICT context, BYTE type,
                                const BYTE* WINPR_RESTRICT pYUVData[2], const UINT32 iStride[2],
                                UINT32 srcYuvHeight, BYTE* WINPR_RESTRICT pYUVDstData[3],
                                const UINT32 iDstStride[3], DWORD DstFormat,
                                BYTE* WINPR_RESTRICT dest, UINT32 nDstStep,
                                const RECTANGLE_16* WINPR_RESTRICT regionRects,
                                UINT32 numRegionRects)
{
	WINPR_ASSERT(pYUVData);
	WINPR_ASSERT(iStride);
	const BYTE* planes[3] = { pYUVData[0], pYUVData[1], nullptr };
	const UINT32 strides[3] = { iStride[0], iStride[1], 0 };
	return yuv444_decode(context, type, planes, strides, srcYuvHeight, pYUVDstData, iDstStride,
	                     DstFormat, dest, nDstStep, regionRects, numRegionRects, TRUE);
}

BOOL yuv420_context_decode(YUV_CONTEXT* WINPR_RESTRICT context,
                           const BYTE* WINPR_RESTRICT pYUVData[3], const UINT32 iStride[3],
                           UINT32 yuvHeight, DWORD DstFormat, BYTE* WINPR_RESTRICT dest,
                           UINT32 nDstStep, const RECTANGLE_16* WINPR_RESTRICT regionRects,
                           UINT32 numRegionRects)
{
	return pool_decode(context, yuv420_process_work_callback, pYUVData, iStride, yuvHeight,
	                   DstFormat, dest, nDstStep, regionRects, numRegionRects);
}

BOOL yuv420_context_decode_nv12(YUV_CONTEXT* WINPR_RESTRICT context,
                                const BYTE* WINPR_RESTRICT pYUVData[2], const UINT32 iStride[2],
                                UINT32 yuvHeight, DWORD DstFormat, BYTE* WINPR_RESTRICT dest,
                                UINT32 nDstStep, const RECTANGLE_16* WINPR_RESTRICT regionRects,
                                UINT32 numRegionRects)
{
	WINPR_ASSERT(pYUVData);
	WINPR_ASSERT(iStride);
	const BYTE* planes[3] = { pYUVData[0], pYUVData[1], nullptr };
	const UINT32 strides[3] = { iStride[0], iStride[1], 0 };
	return pool_decode(context, nv12_process_work_callback, planes, strides, yuvHeight, DstFormat,
	                   dest, nDstStep, regionRects, numRegionRects);
}

static void CALLBACK yuv420_encode_work_callback(PTP_CALLBACK_INSTANCE instance, void* context,
                                                 PTP_WORK work)
{
	prim_size_t roi;
	YUV_ENCODE_WORK_PARAM* param = (YUV_ENCODE_WORK_PARAM*)context;
	primitives_t* prims = primitives_get();
	BYTE* pYUVData[3];
	const BYTE* src = nullptr;

	WINPR_UNUSED(instance);
	WINPR_UNUSED(work);
	WINPR_ASSERT(param);

	roi.width = param->rect.right - param->rect.left;
	roi.height = param->rect.bottom - param->rect.top;
	src = param->pSrcData + 1ULL * param->nSrcStep * param->rect.top +
	      1ULL * param->rect.left * FreeRDPGetBytesPerPixel(param->SrcFormat);
	pYUVData[0] =
	    param->pYUVLumaData[0] + 1ULL * param->rect.top * param->iStride[0] + param->rect.left;
	pYUVData[1] = param->pYUVLumaData[1] + 1ULL * param->rect.top / 2 * param->iStride[1] +
	              param->rect.left / 2;
	pYUVData[2] = param->pYUVLumaData[2] + 1ULL * param->rect.top / 2 * param->iStride[2] +
	              param->rect.left / 2;

	if (prims->RGBToYUV420_8u_P3AC4R(src, param->SrcFormat, param->nSrcStep, pYUVData,
	                                 param->iStride, &roi) != PRIMITIVES_SUCCESS)
	{
		WLog_ERR(TAG, "error when decoding lines");
	}
}

static void CALLBACK yuv444v1_encode_work_callback(PTP_CALLBACK_INSTANCE instance, void* context,
                                                   PTP_WORK work)
{
	prim_size_t roi;
	YUV_ENCODE_WORK_PARAM* param = (YUV_ENCODE_WORK_PARAM*)context;
	primitives_t* prims = primitives_get();
	BYTE* pYUVLumaData[3] = WINPR_C_ARRAY_INIT;
	BYTE* pYUVChromaData[3] = WINPR_C_ARRAY_INIT;
	const BYTE* src = nullptr;

	WINPR_UNUSED(instance);
	WINPR_UNUSED(work);
	WINPR_ASSERT(param);

	roi.width = param->rect.right - param->rect.left;
	roi.height = param->rect.bottom - param->rect.top;
	{
		const size_t offset = 1ULL * param->nSrcStep * param->rect.top +
		                      1ULL * param->rect.left * FreeRDPGetBytesPerPixel(param->SrcFormat);
		src = &param->pSrcData[offset];
	}
	{
		const size_t offset = 1ULL * param->rect.top * param->iStride[0] + param->rect.left;
		pYUVLumaData[0] = &param->pYUVLumaData[0][offset];
	}
	{
		const size_t offset = 1ULL * param->rect.top / 2 * param->iStride[1] + param->rect.left / 2;
		pYUVLumaData[1] = &param->pYUVLumaData[1][offset];
	}
	{
		const size_t offset = 1ULL * param->rect.top / 2 * param->iStride[2] + param->rect.left / 2;
		pYUVLumaData[2] = &param->pYUVLumaData[2][offset];
	}
	{
		const size_t offset = 1ULL * param->rect.top * param->iStride[0] + param->rect.left;
		pYUVChromaData[0] = &param->pYUVChromaData[0][offset];
	}
	{
		const size_t offset = 1ULL * param->rect.top / 2 * param->iStride[1] + param->rect.left / 2;
		pYUVChromaData[1] = &param->pYUVChromaData[1][offset];
	}
	{
		const size_t offset = 1ULL * param->rect.top / 2 * param->iStride[2] + param->rect.left / 2;
		pYUVChromaData[2] = &param->pYUVChromaData[2][offset];
	}
	if (prims->RGBToAVC444YUV(src, param->SrcFormat, param->nSrcStep, pYUVLumaData, param->iStride,
	                          pYUVChromaData, param->iStride, &roi) != PRIMITIVES_SUCCESS)
	{
		WLog_ERR(TAG, "error when decoding lines");
	}
}

/* Convert whole rows of roi->width pixels to AVC444v2. RGBToAVC444YUVv2 puts the V half of the
 * auxiliary view at roi->width / 2, and clients read it at half the 32 aligned width
 * (MS-RDPEGFX 3.3.8.3.3), so a frame whose width is not a multiple of 32 is converted at the
 * aligned width: a few rows at a time from a copy that repeats the last pixel of each row. The
 * planes must hold the aligned width. */
WINPR_ATTR_NODISCARD
static BOOL yuv444v2_encode_rows(primitives_t* prims, const BYTE* WINPR_RESTRICT pSrc,
                                 DWORD SrcFormat, UINT32 nSrcStep, BYTE* pYUVLumaData[3],
                                 BYTE* pYUVChromaData[3], const UINT32 iStride[3],
                                 const prim_size_t* roi)
{
	const size_t rowsPerCopy = 16;
	const size_t bpp = FreeRDPGetBytesPerPixel(SrcFormat);
	const UINT32 alignedWidth = (roi->width + 31u) & ~31u;

	if (alignedWidth == roi->width)
		return prims->RGBToAVC444YUVv2(pSrc, SrcFormat, nSrcStep, pYUVLumaData, iStride,
		                               pYUVChromaData, iStride, roi) == PRIMITIVES_SUCCESS;
	if (bpp == 0)
		return FALSE;

	const size_t copyStep = bpp * alignedWidth;
	BYTE* copy = winpr_aligned_malloc(copyStep * rowsPerCopy, 32);
	if (!copy)
		return FALSE;

	BOOL rc = TRUE;
	for (size_t y = 0; rc && (y < roi->height); y += rowsPerCopy)
	{
		const size_t rows = MIN(rowsPerCopy, roi->height - y);
		for (size_t r = 0; r < rows; r++)
		{
			const BYTE* src = &pSrc[(y + r) * nSrcStep];
			BYTE* dst = &copy[r * copyStep];
			const BYTE* last = &src[bpp * (roi->width - 1)];
			memcpy(dst, src, bpp * roi->width);
			for (size_t x = roi->width; x < alignedWidth; x++)
				memcpy(&dst[bpp * x], last, bpp);
		}

		/* y is even, so the chroma rows start at y / 2 */
		BYTE* luma[3] = { &pYUVLumaData[0][y * iStride[0]], &pYUVLumaData[1][y / 2 * iStride[1]],
			              &pYUVLumaData[2][y / 2 * iStride[2]] };
		BYTE* chroma[3] = { &pYUVChromaData[0][y * iStride[0]],
			                &pYUVChromaData[1][y / 2 * iStride[1]],
			                &pYUVChromaData[2][y / 2 * iStride[2]] };
		const prim_size_t part = { .width = alignedWidth, .height = (UINT32)rows };
		rc = prims->RGBToAVC444YUVv2(copy, SrcFormat, (UINT32)copyStep, luma, iStride, chroma,
		                             iStride, &part) == PRIMITIVES_SUCCESS;
	}
	winpr_aligned_free(copy);
	return rc;
}

static void CALLBACK yuv444v2_encode_work_callback(PTP_CALLBACK_INSTANCE instance, void* context,
                                                   PTP_WORK work)
{
	prim_size_t roi;
	YUV_ENCODE_WORK_PARAM* param = (YUV_ENCODE_WORK_PARAM*)context;
	primitives_t* prims = primitives_get();
	BYTE* pYUVLumaData[3];
	BYTE* pYUVChromaData[3];
	const BYTE* src = nullptr;

	WINPR_UNUSED(instance);
	WINPR_UNUSED(work);
	WINPR_ASSERT(param);

	roi.width = param->rect.right - param->rect.left;
	roi.height = param->rect.bottom - param->rect.top;
	{
		const size_t offset = 1ULL * param->nSrcStep * param->rect.top +
		                      1ULL * param->rect.left * FreeRDPGetBytesPerPixel(param->SrcFormat);
		src = &param->pSrcData[offset];
	}
	{
		const size_t offset = 1ULL * param->rect.top * param->iStride[0] + param->rect.left;
		pYUVLumaData[0] = &param->pYUVLumaData[0][offset];
	}
	{
		const size_t offset = 1ULL * param->rect.top / 2 * param->iStride[1] + param->rect.left / 2;
		pYUVLumaData[1] = &param->pYUVLumaData[1][offset];
	}
	{
		const size_t offset = 1ULL * param->rect.top / 2 * param->iStride[2] + param->rect.left / 2;
		pYUVLumaData[2] = &param->pYUVLumaData[2][offset];
	}
	{
		const size_t offset = 1ULL * param->rect.top * param->iStride[0] + param->rect.left;
		pYUVChromaData[0] = &param->pYUVChromaData[0][offset];
	}
	{
		const size_t offset = 1ULL * param->rect.top / 2 * param->iStride[1] + param->rect.left / 2;
		pYUVChromaData[1] = &param->pYUVChromaData[1][offset];
	}
	{
		const size_t offset = 1ULL * param->rect.top / 2 * param->iStride[2] + param->rect.left / 2;
		pYUVChromaData[2] = &param->pYUVChromaData[2][offset];
	}
	if (!yuv444v2_encode_rows(prims, src, param->SrcFormat, param->nSrcStep, pYUVLumaData,
	                          pYUVChromaData, param->iStride, &roi))
	{
		WLog_ERR(TAG, "error when decoding lines");
	}
}

WINPR_ATTR_NODISCARD
static inline YUV_ENCODE_WORK_PARAM
pool_encode_fill(const RECTANGLE_16* WINPR_RESTRICT rect, YUV_CONTEXT* WINPR_RESTRICT context,
                 const BYTE* WINPR_RESTRICT pSrcData, UINT32 nSrcStep, UINT32 SrcFormat,
                 const UINT32 iStride[], BYTE* WINPR_RESTRICT pYUVLumaData[],
                 BYTE* WINPR_RESTRICT pYUVChromaData[])
{
	YUV_ENCODE_WORK_PARAM current = WINPR_C_ARRAY_INIT;

	WINPR_ASSERT(rect);
	WINPR_ASSERT(context);
	WINPR_ASSERT(pSrcData);
	WINPR_ASSERT(iStride);
	WINPR_ASSERT(pYUVLumaData);

	current.context = context;
	current.pSrcData = pSrcData;
	current.SrcFormat = SrcFormat;
	current.nSrcStep = nSrcStep;
	current.pYUVLumaData[0] = pYUVLumaData[0];
	current.pYUVLumaData[1] = pYUVLumaData[1];
	current.pYUVLumaData[2] = pYUVLumaData[2];
	if (pYUVChromaData)
	{
		current.pYUVChromaData[0] = pYUVChromaData[0];
		current.pYUVChromaData[1] = pYUVChromaData[1];
		current.pYUVChromaData[2] = pYUVChromaData[2];
	}
	current.iStride[0] = iStride[0];
	current.iStride[1] = iStride[1];
	current.iStride[2] = iStride[2];

	current.rect = *rect;

	return current;
}

WINPR_ATTR_NODISCARD
static uint32_t getSteps(uint32_t height, uint32_t step)
{
	const uint32_t steps = (height + step / 2 + 1) / step;
	if (steps < 1)
		return 1;
	return steps;
}

WINPR_ATTR_NODISCARD
static BOOL pool_encode(YUV_CONTEXT* WINPR_RESTRICT context, PTP_WORK_CALLBACK cb,
                        const BYTE* WINPR_RESTRICT pSrcData, UINT32 nSrcStep, UINT32 SrcFormat,
                        const UINT32 iStride[], BYTE* WINPR_RESTRICT pYUVLumaData[],
                        BYTE* WINPR_RESTRICT pYUVChromaData[],
                        const RECTANGLE_16* WINPR_RESTRICT regionRects, UINT32 numRegionRects)
{
	BOOL rc = FALSE;
	primitives_t* prims = primitives_get();
	UINT32 waitCount = 0;

	WINPR_ASSERT(context);
	WINPR_ASSERT(cb);
	WINPR_ASSERT(pSrcData);
	WINPR_ASSERT(iStride);
	WINPR_ASSERT(regionRects || (numRegionRects == 0));

	if (!context->encoder)
	{

		WLog_ERR(TAG, "YUV context set up for decoding, can not encode with it, aborting");
		return FALSE;
	}

	if (!context->useThreads || (primitives_flags(prims) & PRIM_FLAGS_HAVE_EXTGPU))
	{
		for (UINT32 x = 0; x < numRegionRects; x++)
		{
			YUV_ENCODE_WORK_PARAM current =
			    pool_encode_fill(&regionRects[x], context, pSrcData, nSrcStep, SrcFormat, iStride,
			                     pYUVLumaData, pYUVChromaData);
			cb(nullptr, &current, nullptr);
		}
		return TRUE;
	}

	/* case where we use threads */
	for (UINT32 x = 0; x < numRegionRects; x++)
	{
		const RECTANGLE_16* rect = &regionRects[x];
		const UINT32 height = rect->bottom - rect->top;
		const UINT32 steps = getSteps(height, context->heightStep);

		for (UINT32 y = 0; y < steps; y++)
		{
			RECTANGLE_16 r = *rect;
			YUV_ENCODE_WORK_PARAM* current = nullptr;

			if (context->work_object_count <= waitCount)
			{
				free_objects(context->work_objects, context->work_object_count);
				waitCount = 0;
			}

			current = &context->work_enc_params[waitCount];
			r.top = WINPR_ASSERTING_INT_CAST(UINT16, r.top + y * context->heightStep);
			/* Limit the slice to its own rows. Without this every slice converts everything from
			 * its first row down to the bottom of the region, so the same rows are converted over
			 * and over (about 34 times for a 1080p frame and 16 row slices). getSteps rounds to the
			 * nearest slice count, so the last slice has to reach the bottom of the region whatever
			 * its height is. */
			if ((y + 1) < steps)
				r.bottom = (UINT16)MIN((UINT32)rect->bottom, (UINT32)r.top + context->heightStep);
			*current = pool_encode_fill(&r, context, pSrcData, nSrcStep, SrcFormat, iStride,
			                            pYUVLumaData, pYUVChromaData);
			if (!submit_object(&context->work_objects[waitCount], cb, current, context))
				goto fail;
			waitCount++;
		}
	}

	rc = TRUE;
fail:
	free_objects(context->work_objects, context->work_object_count);
	return rc;
}

BOOL yuv420_context_encode(YUV_CONTEXT* WINPR_RESTRICT context, const BYTE* WINPR_RESTRICT pSrcData,
                           UINT32 nSrcStep, UINT32 SrcFormat, const UINT32 iStride[3],
                           BYTE* WINPR_RESTRICT pYUVData[3],
                           const RECTANGLE_16* WINPR_RESTRICT regionRects, UINT32 numRegionRects)
{
	if (!context || !pSrcData || !iStride || !pYUVData || !regionRects)
		return FALSE;

	return pool_encode(context, yuv420_encode_work_callback, pSrcData, nSrcStep, SrcFormat, iStride,
	                   pYUVData, nullptr, regionRects, numRegionRects);
}

BOOL yuv444_context_encode(YUV_CONTEXT* WINPR_RESTRICT context, BYTE version,
                           const BYTE* WINPR_RESTRICT pSrcData, UINT32 nSrcStep, UINT32 SrcFormat,
                           const UINT32 iStride[3], BYTE* WINPR_RESTRICT pYUVLumaData[3],
                           BYTE* WINPR_RESTRICT pYUVChromaData[3],
                           const RECTANGLE_16* WINPR_RESTRICT regionRects, UINT32 numRegionRects)
{
	switch (version)
	{
		case 1:
			return pool_encode(context, yuv444v1_encode_work_callback, pSrcData, nSrcStep,
			                   SrcFormat, iStride, pYUVLumaData, pYUVChromaData, regionRects,
			                   numRegionRects);
		case 2:
			break;
		default:
			return FALSE;
	}

	if (!context || !regionRects || !iStride)
		return FALSE;

	/* AVC444v2 puts the chroma detail of a row into the two halves of the auxiliary view
	 * (MS-RDPEGFX 3.3.8.3.3): U into the left half at x / 2, V into the right half at
	 * width / 2 + x / 2, the width rounded up to a multiple of 32 (yuv444v2_encode_rows), so
	 * the planes must hold that many columns. RGBToAVC444YUVv2 places the right half at
	 * roi->width / 2 from the left one, which is only width / 2 when the region spans the whole
	 * width; for a narrower region (the shadow server encodes what changed) it wrote the chroma
	 * detail into the wrong columns, and the client showed smeared, blocky colours. Convert
	 * whole rows: which parts of the frame are sent is still decided by the change detection
	 * afterwards. */
	RECTANGLE_16 stackRects[8] = WINPR_C_ARRAY_INIT;
	RECTANGLE_16* rows = stackRects;
	if (numRegionRects > ARRAYSIZE(stackRects))
	{
		rows = calloc(numRegionRects, sizeof(RECTANGLE_16));
		if (!rows)
			return FALSE;
	}

	BOOL rc = TRUE;
	for (UINT32 x = 0; x < numRegionRects; x++)
	{
		rows[x] = regionRects[x];
		rows[x].left = 0;
		rows[x].right = (UINT16)MIN(UINT16_MAX, MAX(context->width, regionRects[x].right));

		const UINT32 alignedWidth = (rows[x].right + 31u) & ~31u;
		if ((iStride[0] < alignedWidth) || (iStride[1] < alignedWidth / 2) ||
		    (iStride[2] < alignedWidth / 2))
		{
			WLog_ERR(TAG,
			         "AVC444v2 needs planes of %" PRIu32 " columns for a width of %" PRIu16
			         ", got strides %" PRIu32 ", %" PRIu32 ", %" PRIu32,
			         alignedWidth, rows[x].right, iStride[0], iStride[1], iStride[2]);
			rc = FALSE;
			break;
		}
	}

	if (rc)
		rc = pool_encode(context, yuv444v2_encode_work_callback, pSrcData, nSrcStep, SrcFormat,
		                 iStride, pYUVLumaData, pYUVChromaData, rows, numRegionRects);
	if (rows != stackRects)
		free(rows);
	return rc;
}
