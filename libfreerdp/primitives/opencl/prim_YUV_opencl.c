/**
 * FreeRDP: A Remote Desktop Protocol Implementation
 * Optimized YUV/RGB conversion operations using openCL
 *
 * Copyright 2019 David Fort <contact@hardening-consulting.com>
 * Copyright 2019 Rangee Gmbh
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

#include <freerdp/types.h>
#include <freerdp/primitives.h>
#include "prim_internal.h"

#if defined(WITH_OPENCL)
#ifdef __APPLE__
#include "OpenCL/opencl.h"
#else
#include <CL/cl.h>
#endif
#include "primitives-opencl-program.h"

#include <freerdp/log.h>
#define TAG FREERDP_TAG("primitives")

typedef struct
{
	BOOL support;
	cl_platform_id platformId;
	cl_device_id deviceId;
	cl_context context;
	cl_command_queue commandQueue;
	cl_program program;
} primitives_opencl_context;

typedef struct
{
	primitives_opencl_context* cl;
	cl_kernel kernel;
	cl_mem srcObjs[3];
	cl_uint nSrcObjs; /* 3 for YUV420/YUV444, 2 for NV12 */
	cl_mem dstObj;
	prim_size_t roi;
	size_t dstStep;
	cl_uint deviceDstStep;
	BOOL dstWriteQueued;
} primitives_cl_kernel;

static primitives_opencl_context* primitives_get_opencl_context(void);

static void cl_kernel_free(primitives_cl_kernel* kernel)
{
	if (!kernel)
		return;

	if (kernel->dstObj)
		clReleaseMemObject(kernel->dstObj);

	for (size_t i = 0; i < ARRAYSIZE(kernel->srcObjs); i++)
	{
		cl_mem obj = kernel->srcObjs[i];
		kernel->srcObjs[i] = nullptr;
		if (obj)
			clReleaseMemObject(obj);
	}

	if (kernel->kernel)
		clReleaseKernel(kernel->kernel);

	free(kernel);
}

static primitives_cl_kernel* cl_kernel_new(const char* kernelName, const prim_size_t* roi)
{
	WINPR_ASSERT(kernelName);
	WINPR_ASSERT(roi);

	primitives_cl_kernel* kernel = calloc(1, sizeof(primitives_cl_kernel));
	if (!kernel)
		goto fail;

	kernel->roi = *roi;
	kernel->cl = primitives_get_opencl_context();
	if (!kernel->cl)
		goto fail;

	cl_int ret = CL_INVALID_VALUE;
	kernel->kernel = clCreateKernel(kernel->cl->program, kernelName, &ret);
	if (ret != CL_SUCCESS)
	{
		WLog_ERR(TAG, "openCL: unable to create kernel %s, error=%d", kernelName, ret);
		goto fail;
	}

	return kernel;
fail:
	cl_kernel_free(kernel);
	return nullptr;
}

static size_t cl_plane_size(size_t step, size_t width, size_t height)
{
	if ((width == 0) || (height == 0))
		return 0;

	return 1ull * step * (height - 1ull) + width;
}

/* nPlanes source planes become kernel arguments (buffer, stride) pairs 0 .. 2*nPlanes-1; the
 * kernel reads width[i] bytes of each of the height[i] rows of plane i. */
static BOOL cl_kernel_set_sources(primitives_cl_kernel* ctx, cl_uint nPlanes,
                                  const BYTE* WINPR_RESTRICT pSrc[], const UINT32 srcStep[],
                                  const UINT32 width[], const UINT32 height[],
                                  const char* const sourceNames[])
{
	WINPR_ASSERT(ctx);
	WINPR_ASSERT(pSrc);
	WINPR_ASSERT(srcStep);
	WINPR_ASSERT(width);
	WINPR_ASSERT(height);
	WINPR_ASSERT(sourceNames);
	WINPR_ASSERT(nPlanes <= ARRAYSIZE(ctx->srcObjs));

	ctx->nSrcObjs = nPlanes;
	for (cl_uint i = 0; i < nPlanes; i++)
	{
		cl_int ret = CL_INVALID_VALUE;
		const BYTE* csrc = pSrc[i];
		void* WINPR_RESTRICT src = WINPR_CAST_CONST_PTR_AWAY(csrc, void* WINPR_RESTRICT);
		const size_t size = cl_plane_size(srcStep[i], width[i], height[i]);
		ctx->srcObjs[i] = clCreateBuffer(ctx->cl->context, CL_MEM_READ_ONLY | CL_MEM_USE_HOST_PTR,
		                                 size, src, &ret);
		if (ret != CL_SUCCESS)
		{
			WLog_ERR(TAG, "unable to create %sobj, error=%d", sourceNames[i], ret);
			return FALSE;
		}

		ret = clSetKernelArg(ctx->kernel, i * 2, sizeof(cl_mem), (const void*)&ctx->srcObjs[i]);
		if (ret != CL_SUCCESS)
		{
			WLog_ERR(TAG, "unable to set arg for %sobj, error=%d", sourceNames[i], ret);
			return FALSE;
		}

		ret = clSetKernelArg(ctx->kernel, i * 2 + 1, sizeof(cl_uint), &srcStep[i]);
		if (ret != CL_SUCCESS)
		{
			WLog_ERR(TAG, "unable to set arg stride for %sobj, error=%d", sourceNames[i], ret);
			return FALSE;
		}
	}

	return TRUE;
}

static BOOL cl_kernel_set_destination(primitives_cl_kernel* ctx, BYTE* WINPR_RESTRICT pDst,
                                      UINT32 dstStep)
{
	WINPR_ASSERT(ctx);
	WINPR_ASSERT(pDst);

	if ((ctx->roi.width > UINT32_MAX / 4u) || (ctx->roi.height == 0))
		return FALSE;

	ctx->dstStep = dstStep;
	ctx->deviceDstStep = 4u * ctx->roi.width;
	if ((size_t)ctx->deviceDstStep > SIZE_MAX / ctx->roi.height)
		return FALSE;

	/* Keep the device destination packed even when the host destination is strided: a
	 * rectangular transfer may be validated against the whole pitched device volume. */
	const size_t size = 1ull * ctx->deviceDstStep * ctx->roi.height;
	cl_int ret = CL_INVALID_VALUE;
	ctx->dstObj = clCreateBuffer(ctx->cl->context, CL_MEM_READ_WRITE, size, nullptr, &ret);
	if (ret != CL_SUCCESS)
	{
		WLog_ERR(TAG, "unable to create dest obj, error=%d", ret);
		return FALSE;
	}

	/* the destination follows the (buffer, stride) pair of every source plane */
	const cl_uint dstArg = ctx->nSrcObjs * 2;
	ret = clSetKernelArg(ctx->kernel, dstArg, sizeof(cl_mem), (const void*)&ctx->dstObj);
	if (ret != CL_SUCCESS)
	{
		WLog_ERR(TAG, "unable to set arg destObj, error=%d", ret);
		return FALSE;
	}

	ret = clSetKernelArg(ctx->kernel, dstArg + 1, sizeof(cl_uint), &ctx->deviceDstStep);
	if (ret != CL_SUCCESS)
	{
		WLog_ERR(TAG, "unable to set arg dstStep, error=%d", ret);
		return FALSE;
	}

	/* Copy the visible host rows to the packed device rows. The kernels write only the
	 * R, G and B bytes, so this also preserves the fourth byte of every visible pixel. */
	const size_t origin[3] = { 0, 0, 0 };
	const size_t region[3] = { ctx->deviceDstStep, ctx->roi.height, 1 };
	ret = clEnqueueWriteBufferRect(ctx->cl->commandQueue, ctx->dstObj, CL_FALSE, origin, origin,
	                               region, ctx->deviceDstStep, 0, ctx->dstStep, 0, pDst, 0, nullptr,
	                               nullptr);
	if (ret != CL_SUCCESS)
	{
		WLog_ERR(TAG, "unable to initialize dest obj, error=%d", ret);
		return FALSE;
	}

	ctx->dstWriteQueued = TRUE;
	return TRUE;
}

static BOOL cl_kernel_process(primitives_cl_kernel* ctx, BYTE* pDst)
{
	WINPR_ASSERT(ctx);
	WINPR_ASSERT(pDst);

	size_t indexes[2] = WINPR_C_ARRAY_INIT;
	indexes[0] = ctx->roi.width;
	indexes[1] = ctx->roi.height;

	cl_int ret = clEnqueueNDRangeKernel(ctx->cl->commandQueue, ctx->kernel, 2, nullptr, indexes,
	                                    nullptr, 0, nullptr, nullptr);
	if (ret != CL_SUCCESS)
	{
		WLog_ERR(TAG, "unable to enqueue call kernel, error=%d", ret);
		return FALSE;
	}

	/* Transfer the region's rows to the host and nothing between them: other threads may
	 * have written the bytes between the host rows for the regions beside it since (yuv.c
	 * converts tiles side by side at once). */
	const size_t origin[3] = { 0, 0, 0 };
	const size_t region[3] = { ctx->deviceDstStep, ctx->roi.height, 1 };
	ret =
	    clEnqueueReadBufferRect(ctx->cl->commandQueue, ctx->dstObj, CL_TRUE, origin, origin, region,
	                            ctx->deviceDstStep, 0, ctx->dstStep, 0, pDst, 0, nullptr, nullptr);
	if (ret != CL_SUCCESS)
	{
		WLog_ERR(TAG, "unable to read back buffer, error=%d", ret);
		return FALSE;
	}

	return TRUE;
}

static pstatus_t opencl_run(const char* kernelName, cl_uint nPlanes,
                            const BYTE* WINPR_RESTRICT pSrc[], const UINT32 srcStep[],
                            const UINT32 width[], const UINT32 height[],
                            const char* const sourceNames[], BYTE* WINPR_RESTRICT pDst,
                            UINT32 dstStep, const prim_size_t* WINPR_RESTRICT roi)
{
	pstatus_t res = -1;

	if ((roi->width == 0) || (roi->height == 0))
		return PRIMITIVES_SUCCESS;

	primitives_cl_kernel* ctx = cl_kernel_new(kernelName, roi);
	if (!ctx)
		goto fail;

	if (!cl_kernel_set_sources(ctx, nPlanes, pSrc, srcStep, width, height, sourceNames))
		goto fail;

	if (!cl_kernel_set_destination(ctx, pDst, dstStep))
		goto fail;

	if (!cl_kernel_process(ctx, pDst))
		goto fail;

	res = PRIMITIVES_SUCCESS;

fail:
	if ((res != PRIMITIVES_SUCCESS) && ctx && ctx->dstWriteQueued)
	{
		/* Do not return while queued commands can still read the caller's host rows. */
		(void)clFinish(ctx->cl->commandQueue);
	}
	cl_kernel_free(ctx);
	return res;
}

static pstatus_t opencl_YUVToRGB(const char* kernelName, const BYTE* WINPR_RESTRICT pSrc[3],
                                 const UINT32 srcStep[3], BYTE* WINPR_RESTRICT pDst, UINT32 dstStep,
                                 const prim_size_t* WINPR_RESTRICT roi, BOOL use420)
{
	static const char* const names[] = { "Y", "U", "V" };
	const UINT32 chromaWidth = use420 ? (roi->width + 1) / 2 : roi->width;
	const UINT32 chromaHeight = use420 ? (roi->height + 1) / 2 : roi->height;
	const UINT32 width[] = { roi->width, chromaWidth, chromaWidth };
	const UINT32 height[] = { roi->height, chromaHeight, chromaHeight };
	return opencl_run(kernelName, 3, pSrc, srcStep, width, height, names, pDst, dstStep, roi);
}

static pstatus_t opencl_NV12ToRGB(const char* kernelName, const BYTE* WINPR_RESTRICT pSrc[2],
                                  const UINT32 srcStep[2], BYTE* WINPR_RESTRICT pDst,
                                  UINT32 dstStep, const prim_size_t* WINPR_RESTRICT roi)
{
	static const char* const names[] = { "Y", "UV" };
	/* the interleaved plane has a U/V pair per two columns and a row per two rows, each
	 * rounded up for an odd size */
	const UINT32 width[] = { roi->width, 2 * ((roi->width + 1) / 2) };
	const UINT32 height[] = { roi->height, (roi->height + 1) / 2 };
	return opencl_run(kernelName, 2, pSrc, srcStep, width, height, names, pDst, dstStep, roi);
}

static primitives_opencl_context openclContext = WINPR_C_ARRAY_INIT;

static primitives_opencl_context* primitives_get_opencl_context(void)
{
	return &openclContext;
}

static void cl_context_free(primitives_opencl_context* ctx)
{
	if (!ctx)
		return;
	clReleaseProgram(ctx->program);
	clReleaseCommandQueue(ctx->commandQueue);
	clReleaseContext(ctx->context);
	clReleaseDevice(ctx->deviceId);
	ctx->support = FALSE;
}

static pstatus_t primitives_uninit_opencl(void)
{
	if (!openclContext.support)
		return PRIMITIVES_SUCCESS;

	cl_context_free(&openclContext);
	return PRIMITIVES_SUCCESS;
}

static BOOL primitives_init_opencl_context(primitives_opencl_context* WINPR_RESTRICT prims)
{
	cl_uint ndevices = 0;
	cl_uint nplatforms = 0;
	cl_kernel kernel = nullptr;

	BOOL gotGPU = FALSE;
	size_t programLen = 0;

	cl_int ret = clGetPlatformIDs(0, nullptr, &nplatforms);
	if (ret != CL_SUCCESS || nplatforms < 1)
		return FALSE;

	cl_platform_id* platform_ids = (cl_platform_id*)calloc(nplatforms, sizeof(cl_platform_id));
	if (!platform_ids)
		return FALSE;

	ret = clGetPlatformIDs(nplatforms, platform_ids, &nplatforms);
	if (ret != CL_SUCCESS)
	{
		free((void*)platform_ids);
		return FALSE;
	}

	for (cl_uint i = 0; (i < nplatforms) && !gotGPU; i++)
	{
		cl_device_id device_id = nullptr;
		cl_context context = nullptr;
		char platformName[1000] = WINPR_C_ARRAY_INIT;
		char deviceName[1000] = WINPR_C_ARRAY_INIT;

		ret = clGetPlatformInfo(platform_ids[i], CL_PLATFORM_NAME, sizeof(platformName),
		                        platformName, nullptr);
		if (ret != CL_SUCCESS)
			continue;

		ret = clGetDeviceIDs(platform_ids[i], CL_DEVICE_TYPE_GPU, 1, &device_id, &ndevices);
		if (ret != CL_SUCCESS)
			continue;

		ret = clGetDeviceInfo(device_id, CL_DEVICE_NAME, sizeof(deviceName), deviceName, nullptr);
		if (ret != CL_SUCCESS)
		{
			WLog_ERR(TAG, "openCL: unable get device name for platform %s", platformName);
			clReleaseDevice(device_id);
			continue;
		}

		context = clCreateContext(nullptr, 1, &device_id, nullptr, nullptr, &ret);
		if (ret != CL_SUCCESS)
		{
			WLog_ERR(TAG, "openCL: unable to create context for platform %s, device %s",
			         platformName, deviceName);
			clReleaseDevice(device_id);
			continue;
		}

#if defined(CL_VERSION_2_0)
		prims->commandQueue = clCreateCommandQueueWithProperties(context, device_id, nullptr, &ret);
#else
		prims->commandQueue = clCreateCommandQueue(context, device_id, 0, &ret);
#endif
		if (ret != CL_SUCCESS)
		{
			WLog_ERR(TAG, "openCL: unable to create command queue");
			clReleaseContext(context);
			clReleaseDevice(device_id);
			continue;
		}

		WLog_INFO(TAG, "openCL: using platform=%s device=%s", platformName, deviceName);

		prims->platformId = platform_ids[i];
		prims->deviceId = device_id;
		prims->context = context;
		gotGPU = TRUE;
	}

	free((void*)platform_ids);

	if (!gotGPU)
	{
		WLog_ERR(TAG, "openCL: no GPU found");
		return FALSE;
	}

	programLen = strnlen(openclProgram, sizeof(openclProgram));
	const char* ptr = openclProgram;
	prims->program = clCreateProgramWithSource(prims->context, 1, &ptr, &programLen, &ret);
	if (ret != CL_SUCCESS)
	{
		WLog_ERR(TAG, "openCL: unable to create program");
		goto fail;
	}

	ret = clBuildProgram(prims->program, 1, &prims->deviceId, nullptr, nullptr, nullptr);
	if (ret != CL_SUCCESS)
	{
		size_t length = 0;
		char buffer[2048];
		ret = clGetProgramBuildInfo(prims->program, prims->deviceId, CL_PROGRAM_BUILD_LOG,
		                            sizeof(buffer), buffer, &length);
		if (ret != CL_SUCCESS)
		{
			WLog_ERR(TAG,
			         "openCL: building program failed but unable to retrieve buildLog, error=%d",
			         ret);
		}
		else
		{
			WLog_ERR(TAG, "openCL: unable to build program, errorLog=%s", buffer);
		}
		goto fail;
	}

	kernel = clCreateKernel(prims->program, "yuv420_to_bgra_1b", &ret);
	if (ret != CL_SUCCESS)
	{
		WLog_ERR(TAG, "openCL: unable to create yuv420_to_bgra_1b kernel");
		goto fail;
	}
	clReleaseKernel(kernel);

	prims->support = TRUE;
	return TRUE;

fail:
	cl_context_free(prims);
	return FALSE;
}

static pstatus_t opencl_YUV420ToRGB_8u_P3AC4R(const BYTE* WINPR_RESTRICT pSrc[3],
                                              const UINT32 srcStep[3], BYTE* WINPR_RESTRICT pDst,
                                              UINT32 dstStep, UINT32 DstFormat,
                                              const prim_size_t* WINPR_RESTRICT roi)
{
	const char* kernel_name = nullptr;

	switch (DstFormat)
	{
		case PIXEL_FORMAT_XBGR32:
		case PIXEL_FORMAT_ABGR32:
			kernel_name = "yuv420_to_abgr_1b";
			break;
		case PIXEL_FORMAT_RGBX32:
		case PIXEL_FORMAT_RGBA32:
			kernel_name = "yuv420_to_rgba_1b";
			break;
		case PIXEL_FORMAT_BGRX32:
		case PIXEL_FORMAT_BGRA32:
			kernel_name = "yuv420_to_bgra_1b";
			break;
		case PIXEL_FORMAT_XRGB32:
		case PIXEL_FORMAT_ARGB32:
			kernel_name = "yuv420_to_argb_1b";
			break;
		default:
		{
			primitives_t* p = primitives_get_by_type(PRIMITIVES_ONLY_CPU);
			if (!p)
				return -1;
			return p->YUV420ToRGB_8u_P3AC4R(pSrc, srcStep, pDst, dstStep, DstFormat, roi);
		}
	}

	return opencl_YUVToRGB(kernel_name, pSrc, srcStep, pDst, dstStep, roi, TRUE);
}

/* The kernel per format mirrors opencl_YUV420ToRGB_8u_P3AC4R entry for entry, so
 * an NV12 frame converts to exactly what its YUV420 twin converts to. */
static pstatus_t opencl_NV12ToRGB_8u_P2AC4R(const BYTE* WINPR_RESTRICT pSrc[2],
                                            const UINT32 srcStep[2], BYTE* WINPR_RESTRICT pDst,
                                            UINT32 dstStep, UINT32 DstFormat,
                                            const prim_size_t* WINPR_RESTRICT roi)
{
	const char* kernel_name = nullptr;

	switch (DstFormat)
	{
		case PIXEL_FORMAT_XBGR32:
		case PIXEL_FORMAT_ABGR32:
			kernel_name = "nv12_to_abgr_1b";
			break;
		case PIXEL_FORMAT_RGBX32:
		case PIXEL_FORMAT_RGBA32:
			kernel_name = "nv12_to_rgba_1b";
			break;
		case PIXEL_FORMAT_BGRX32:
		case PIXEL_FORMAT_BGRA32:
			kernel_name = "nv12_to_bgra_1b";
			break;
		case PIXEL_FORMAT_XRGB32:
		case PIXEL_FORMAT_ARGB32:
			kernel_name = "nv12_to_argb_1b";
			break;
		default:
		{
			primitives_t* p = primitives_get_by_type(PRIMITIVES_ONLY_CPU);
			if (!p)
				return -1;
			return p->NV12ToRGB_8u_P2AC4R(pSrc, srcStep, pDst, dstStep, DstFormat, roi);
		}
	}

	return opencl_NV12ToRGB(kernel_name, pSrc, srcStep, pDst, dstStep, roi);
}

static pstatus_t opencl_YUV444ToRGB_8u_P3AC4R(const BYTE* WINPR_RESTRICT pSrc[3],
                                              const UINT32 srcStep[3], BYTE* WINPR_RESTRICT pDst,
                                              UINT32 dstStep, UINT32 DstFormat,
                                              const prim_size_t* WINPR_RESTRICT roi)
{
	const char* kernel_name = nullptr;

	switch (DstFormat)
	{
		case PIXEL_FORMAT_XBGR32:
		case PIXEL_FORMAT_ABGR32:
			kernel_name = "yuv444_to_abgr_1b";
			break;
		case PIXEL_FORMAT_RGBX32:
		case PIXEL_FORMAT_RGBA32:
			kernel_name = "yuv444_to_rgba_1b";
			break;
		case PIXEL_FORMAT_BGRX32:
		case PIXEL_FORMAT_BGRA32:
			kernel_name = "yuv444_to_bgra_1b";
			break;
		case PIXEL_FORMAT_XRGB32:
		case PIXEL_FORMAT_ARGB32:
			kernel_name = "yuv444_to_argb_1b";
			break;
		default:
		{
			primitives_t* p = primitives_get_by_type(PRIMITIVES_ONLY_CPU);
			if (!p)
				return -1;
			return p->YUV444ToRGB_8u_P3AC4R(pSrc, srcStep, pDst, dstStep, DstFormat, roi);
		}
	}

	return opencl_YUVToRGB(kernel_name, pSrc, srcStep, pDst, dstStep, roi, FALSE);
}

BOOL primitives_init_opencl(primitives_t* prims)
{
	primitives_t* p = primitives_get_by_type(PRIMITIVES_ONLY_CPU);
	if (!prims || !p)
		return FALSE;
	*prims = *p;

	if (!primitives_init_opencl_context(&openclContext))
		return TRUE;

	prims->YUV420ToRGB_8u_P3AC4R = opencl_YUV420ToRGB_8u_P3AC4R;
	prims->YUV444ToRGB_8u_P3AC4R = opencl_YUV444ToRGB_8u_P3AC4R;
	prims->NV12ToRGB_8u_P2AC4R = opencl_NV12ToRGB_8u_P2AC4R;
	prims->flags |= PRIM_FLAGS_HAVE_EXTGPU;
	prims->uninit = primitives_uninit_opencl;
	return TRUE;
}
#endif
