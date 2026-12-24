/**
 * FreeRDP: A Remote Desktop Protocol Implementation
 * Geometry tracking Virtual Channel Extension
 *
 * Copyright 2017 David Fort <contact@hardening-consulting.com>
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

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <winpr/crt.h>
#include <winpr/synch.h>
#include <winpr/print.h>
#include <winpr/stream.h>
#include <winpr/cmdline.h>
#include <winpr/collections.h>

#include <freerdp/addin.h>
#include <freerdp/client/channels.h>
#include <freerdp/client/geometry.h>
#include <freerdp/channels/log.h>

#define TAG CHANNELS_TAG("geometry.client")

#include "geometry_main.h"

/* Upper limits for what the server can make the client keep: a mapping and its region stay
 * allocated until the server clears the mapping or the plugin is terminated. One mapping tracks
 * one video window, so both values are far above what a real server uses. */
#define GEOMETRY_MAX_MAPPINGS 1024
#define GEOMETRY_MAX_RECTS 4096

typedef struct
{
	GENERIC_DYNVC_PLUGIN base;
	GeometryClientContext* context;
} GEOMETRY_PLUGIN;

static UINT32 mappedGeometryHash(const void* v)
{
	const UINT64* g = (const UINT64*)v;
	return (UINT32)((*g >> 32) + (*g & 0xffffffff));
}

static BOOL mappedGeometryKeyCompare(const void* v1, const void* v2)
{
	const UINT64* g1 = (const UINT64*)v1;
	const UINT64* g2 = (const UINT64*)v2;
	return *g1 == *g2;
}

static void freerdp_rgndata_reset(FREERDP_RGNDATA* data)
{
	data->nRectCount = 0;
}

static UINT32 geometry_read_RGNDATA(wLog* logger, wStream* s, UINT32 len, FREERDP_RGNDATA* rgndata)
{
	WINPR_ASSERT(rgndata);

	if (len < 32)
	{
		WLog_Print(logger, WLOG_ERROR, "invalid RGNDATA");
		return ERROR_INVALID_DATA;
	}

	const UINT32 dwSize = Stream_Get_UINT32(s);

	if (dwSize != 32)
	{
		WLog_Print(logger, WLOG_ERROR, "invalid RGNDATA dwSize");
		return ERROR_INVALID_DATA;
	}

	const UINT32 iType = Stream_Get_UINT32(s);

	if (iType != RDH_RECTANGLE)
	{
		WLog_Print(logger, WLOG_ERROR, "iType %" PRIu32 " for RGNDATA is not supported", iType);
		return ERROR_UNSUPPORTED_TYPE;
	}

	const UINT32 nRectCount = Stream_Get_UINT32(s);
	Stream_Seek_UINT32(s); /* nRgnSize IGNORED */
	{
		const INT32 x = Stream_Get_INT32(s);
		const INT32 y = Stream_Get_INT32(s);
		const INT32 right = Stream_Get_INT32(s);
		const INT32 bottom = Stream_Get_INT32(s);
		if ((x < INT16_MIN) || (x > INT16_MAX) || (y < INT16_MIN) ||
		    (y > INT16_MAX))
		{
			WLog_Print(logger, WLOG_ERROR, "x=%" PRId32 " or y=%" PRId32 " does not fit into INT16",
			           x, y);
			return ERROR_INVALID_DATA;
		}
		const INT64 w64 = (INT64)right - x;
		const INT64 h64 = (INT64)bottom - y;
		if ((w64 > INT16_MAX) || (h64 > INT16_MAX))
		{
			WLog_Print(logger, WLOG_ERROR, "w=%" PRId64 " or h=%" PRId64 " does not fit into INT16",
			           w64, h64);
			return ERROR_INVALID_DATA;
		}
		if ((x > right) || (y > bottom))
		{
			WLog_Print(logger, WLOG_ERROR,
			           "One of x=%" PRId32 " > right=%" PRId32 " or y=%" PRId32
			           " > bottom=%" PRId32,
			           x, right, y, bottom);
			return ERROR_INVALID_DATA;
		}
		rgndata->boundingRect.x = (INT16)x;
		rgndata->boundingRect.y = (INT16)y;
		rgndata->boundingRect.width = (INT16)w64;
		rgndata->boundingRect.height = (INT16)h64;
	}
	len -= 32;

	if (len / (4 * 4) < nRectCount)
	{
		WLog_Print(logger, WLOG_ERROR, "not enough data for region rectangles");
		return ERROR_INVALID_DATA;
	}

	if (nRectCount > GEOMETRY_MAX_RECTS)
	{
		WLog_Print(logger, WLOG_ERROR, "too many region rectangles: %" PRIu32 " > %d", nRectCount,
		           GEOMETRY_MAX_RECTS);
		return ERROR_INVALID_DATA;
	}

	/* nRectCount must never exceed the size of rects, also not after a failed parse */
	rgndata->nRectCount = 0;
	if (nRectCount)
	{
		RDP_RECT* tmp = realloc(rgndata->rects, nRectCount * sizeof(RDP_RECT));

		if (!tmp)
		{
			WLog_Print(logger, WLOG_ERROR, "unable to allocate memory for %" PRIu32 " RECTs",
			           nRectCount);
			return CHANNEL_RC_NO_MEMORY;
		}
		rgndata->rects = tmp;

		for (UINT32 i = 0; i < nRectCount; i++)
		{
			RDP_RECT* rect = &rgndata->rects[i];

			if (!Stream_CheckAndLogRequiredLengthWLog(logger, s, 16))
				return CHANNEL_RC_NULL_DATA;

			const INT32 x = Stream_Get_INT32(s);
			const INT32 y = Stream_Get_INT32(s);
			const INT32 right = Stream_Get_INT32(s);
			const INT32 bottom = Stream_Get_INT32(s);
			if ((x < INT16_MIN) || (x > INT16_MAX) || (y < INT16_MIN) ||
			    (y > INT16_MAX))
			{
				WLog_Print(logger, WLOG_ERROR, "x=%" PRId32 " or y=%" PRId32 " does not fit INT16",
				           x, y);
				return ERROR_INVALID_DATA;
			}
			const INT64 w64 = (INT64)right - x;
			const INT64 h64 = (INT64)bottom - y;
			if ((w64 > INT16_MAX) || (h64 > INT16_MAX))
				return ERROR_INVALID_DATA;

			if ((x > right) || (y > bottom))
			{
				WLog_Print(logger, WLOG_ERROR,
				           "One of x=%" PRId32 " > right=%" PRId32 ", y=%" PRId32
				           " > bottom=%" PRId32,
				           x, right, y, bottom);
				return ERROR_INVALID_DATA;
			}
			rect->x = (INT16)x;
			rect->y = (INT16)y;
			rect->width = (INT16)w64;
			rect->height = (INT16)h64;
		}
	}

	rgndata->nRectCount = nRectCount;
	return CHANNEL_RC_OK;
}

/**
 * Function description
 *
 * @return 0 on success, otherwise a Win32 error code
 */
static UINT geometry_recv_update(wLog* logger, GeometryClientContext* context, UINT64 id,
                                 UINT32 updateType, wStream* s)
{
	UINT ret = CHANNEL_RC_OK;

	MAPPED_GEOMETRY* mappedGeometry = HashTable_GetItemValue(context->geometries, &id);

	if (updateType == GEOMETRY_CLEAR)
	{
		if (!mappedGeometry)
		{
			WLog_Print(logger, WLOG_ERROR,
			           "geometry 0x%" PRIx64 " not found here, ignoring clear command", id);
			return CHANNEL_RC_OK;
		}

		WLog_Print(logger, WLOG_DEBUG, "clearing geometry 0x%" PRIx64 "", id);

		if (mappedGeometry->MappedGeometryClear &&
		    !mappedGeometry->MappedGeometryClear(mappedGeometry))
			return ERROR_INTERNAL_ERROR;

		if (!HashTable_Remove(context->geometries, &id))
			WLog_Print(logger, WLOG_ERROR, "geometry not removed from geometries");
	}
	else if (updateType == GEOMETRY_UPDATE)
	{
		BOOL newOne = FALSE;

		if (!mappedGeometry)
		{
			if (HashTable_Count(context->geometries) >= GEOMETRY_MAX_MAPPINGS)
			{
				WLog_Print(logger, WLOG_ERROR,
				           "already tracking %d geometries, rejecting geometry 0x%" PRIx64,
				           GEOMETRY_MAX_MAPPINGS, id);
				return ERROR_INVALID_DATA;
			}

			newOne = TRUE;
			WLog_Print(logger, WLOG_DEBUG, "creating geometry 0x%" PRIx64 "", id);
			mappedGeometry = calloc(1, sizeof(MAPPED_GEOMETRY));
			if (!mappedGeometry)
				return CHANNEL_RC_NO_MEMORY;

			mappedGeometry->refCounter = 1;
			mappedGeometry->mappingId = id;

			if (!HashTable_Insert(context->geometries, &(mappedGeometry->mappingId),
			                      mappedGeometry))
			{
				WLog_Print(logger, WLOG_ERROR,
				           "unable to register geometry 0x%" PRIx64 " in the table", id);
				free(mappedGeometry);
				return CHANNEL_RC_NO_MEMORY;
			}
		}
		else
		{
			WLog_Print(logger, WLOG_DEBUG, "updating geometry 0x%" PRIx64 "", id);
		}

		if (!Stream_CheckAndLogRequiredLengthWLog(logger, s, 48))
		{
			// NOLINTNEXTLINE(clang-analyzer-unix.Malloc): HashTable_Insert ownership mappedGeometry
			return ERROR_INVALID_DATA;
		}

		mappedGeometry->topLevelId = Stream_Get_UINT64(s);

		mappedGeometry->left = Stream_Get_INT32(s);
		mappedGeometry->top = Stream_Get_INT32(s);
		mappedGeometry->right = Stream_Get_INT32(s);
		mappedGeometry->bottom = Stream_Get_INT32(s);

		if (mappedGeometry->left > mappedGeometry->right)
		{
			WLog_Print(logger, WLOG_ERROR, "invalid left=%" PRId32 " > right=%" PRId32,
			           mappedGeometry->left, mappedGeometry->right);
			return ERROR_INVALID_DATA;
		}
		if (mappedGeometry->top > mappedGeometry->bottom)
		{
			WLog_Print(logger, WLOG_ERROR, "invalid top=%" PRId32 " > bottom=%" PRId32,
			           mappedGeometry->top, mappedGeometry->bottom);
			return ERROR_INVALID_DATA;
		}

		mappedGeometry->topLevelLeft = Stream_Get_INT32(s);
		mappedGeometry->topLevelTop = Stream_Get_INT32(s);
		mappedGeometry->topLevelRight = Stream_Get_INT32(s);
		mappedGeometry->topLevelBottom = Stream_Get_INT32(s);

		if (mappedGeometry->topLevelLeft > mappedGeometry->topLevelRight)
		{
			WLog_Print(logger, WLOG_ERROR,
			           "invalid topLevelLeft=%" PRId32 " > topLevelRight=%" PRId32,
			           mappedGeometry->topLevelLeft, mappedGeometry->topLevelRight);
			return ERROR_INVALID_DATA;
		}
		if (mappedGeometry->topLevelTop > mappedGeometry->topLevelBottom)
		{
			WLog_Print(logger, WLOG_ERROR,
			           "invalid topLevelTop=%" PRId32 " > topLevelBottom=%" PRId32,
			           mappedGeometry->topLevelTop, mappedGeometry->topLevelBottom);
			return ERROR_INVALID_DATA;
		}

		const UINT32 geometryType = Stream_Get_UINT32(s);
		if (geometryType != 0x02)
		{
			WLog_Print(logger, WLOG_DEBUG, "geometryType should be set to 0x02 and is 0x%" PRIx32,
			           geometryType);
			return ERROR_INVALID_DATA;
		}

		const UINT32 cbGeometryBuffer = Stream_Get_UINT32(s);
		if (!Stream_CheckAndLogRequiredLengthWLog(logger, s, cbGeometryBuffer))
		{
			// NOLINTNEXTLINE(clang-analyzer-unix.Malloc): HashTable_Insert ownership mappedGeometry
			return ERROR_INVALID_DATA;
		}

		if (cbGeometryBuffer > 0)
		{
			ret = geometry_read_RGNDATA(logger, s, cbGeometryBuffer, &mappedGeometry->geometry);
			if (ret != CHANNEL_RC_OK)
				return ret;
		}
		else
		{
			freerdp_rgndata_reset(&mappedGeometry->geometry);
		}

		if (newOne)
		{
			if (context->MappedGeometryAdded &&
			    !context->MappedGeometryAdded(context, mappedGeometry))
			{
				WLog_Print(logger, WLOG_ERROR, "geometry added callback failed");
				ret = ERROR_INTERNAL_ERROR;
			}
		}
		else
		{
			if (mappedGeometry->MappedGeometryUpdate &&
			    !mappedGeometry->MappedGeometryUpdate(mappedGeometry))
			{
				WLog_Print(logger, WLOG_ERROR, "geometry update callback failed");
				ret = ERROR_INTERNAL_ERROR;
			}
		}
	}
	else
	{
		WLog_Print(logger, WLOG_ERROR, "unknown updateType=%" PRIu32 "", updateType);
		ret = CHANNEL_RC_OK;
	}

	return ret;
}

/**
 * Function description
 *
 * @return 0 on success, otherwise a Win32 error code
 */
static UINT geometry_recv_pdu(GENERIC_CHANNEL_CALLBACK* callback, wStream* s)
{
	WINPR_ASSERT(callback);
	GEOMETRY_PLUGIN* geometry = (GEOMETRY_PLUGIN*)callback->plugin;
	WINPR_ASSERT(geometry);

	wLog* logger = geometry->base.log;
	GeometryClientContext* context = (GeometryClientContext*)geometry->base.iface.pInterface;
	WINPR_ASSERT(context);

	if (!Stream_CheckAndLogRequiredLengthWLog(logger, s, 4))
		return ERROR_INVALID_DATA;

	const UINT32 length = Stream_Get_UINT32(s); /* Length (4 bytes) */

	if (!Stream_CheckAndLogRequiredLengthWLog(logger, s, (length - 4)))
	{
		WLog_Print(logger, WLOG_ERROR, "invalid packet length");
		return ERROR_INVALID_DATA;
	}

	if (!Stream_CheckAndLogRequiredLengthWLog(logger, s, 20))
		return ERROR_INVALID_DATA;

	context->remoteVersion = Stream_Get_UINT32(s);
	const UINT64 id = Stream_Get_UINT64(s);
	const UINT32 updateType = Stream_Get_UINT32(s);
	Stream_Seek_UINT32(s); /* flags */

	/* The mapped geometries are read by other threads (e.g. the SDL client renderers) with the
	 * table lock held, so hold it from the lookup until the entry is fully updated or removed. */
	HashTable_Lock(context->geometries);
	const UINT ret = geometry_recv_update(logger, context, id, updateType, s);
	HashTable_Unlock(context->geometries);
	return ret;
}

/**
 * Function description
 *
 * @return 0 on success, otherwise a Win32 error code
 */
static UINT geometry_on_data_received(IWTSVirtualChannelCallback* pChannelCallback, wStream* data)
{
	GENERIC_CHANNEL_CALLBACK* callback = (GENERIC_CHANNEL_CALLBACK*)pChannelCallback;
	return geometry_recv_pdu(callback, data);
}

/**
 * Function description
 *
 * @return 0 on success, otherwise a Win32 error code
 */
static UINT geometry_on_close(IWTSVirtualChannelCallback* pChannelCallback)
{
	free(pChannelCallback);
	return CHANNEL_RC_OK;
}

static void mappedGeometryUnref_void(void* arg)
{
	MAPPED_GEOMETRY* g = (MAPPED_GEOMETRY*)arg;
	mappedGeometryUnref(g);
}

/**
 * Channel Client Interface
 */

static const IWTSVirtualChannelCallback geometry_callbacks = { geometry_on_data_received,
	                                                           nullptr, /* Open */
	                                                           geometry_on_close, nullptr };

static void geometry_plugin_free(GeometryClientContext* context)
{
	if (!context)
		return;
	HashTable_Free(context->geometries);
	free(context);
}
static void terminate_plugin_cb(GENERIC_DYNVC_PLUGIN* base)
{
	GEOMETRY_PLUGIN* geometry = (GEOMETRY_PLUGIN*)base;

	if (!geometry)
		return;

	geometry_plugin_free(geometry->context);
}

static UINT init_plugin_cb(GENERIC_DYNVC_PLUGIN* base, WINPR_ATTR_UNUSED rdpContext* rcontext,
                           rdpSettings* settings)
{
	GEOMETRY_PLUGIN* geometry = (GEOMETRY_PLUGIN*)base;

	WINPR_ASSERT(base);
	WINPR_UNUSED(settings);

	GeometryClientContext* context =
	    (GeometryClientContext*)calloc(1, sizeof(GeometryClientContext));
	if (!context)
		goto fail;

	context->geometries = HashTable_New(TRUE);
	if (!context->geometries)
		goto fail;

	if (!HashTable_SetHashFunction(context->geometries, mappedGeometryHash))
		goto fail;

	{
		wObject* obj = HashTable_KeyObject(context->geometries);
		obj->fnObjectEquals = mappedGeometryKeyCompare;
	}
	{
		wObject* obj = HashTable_ValueObject(context->geometries);
		obj->fnObjectFree = mappedGeometryUnref_void;
	}
	context->handle = (void*)geometry;

	geometry->context = context;
	geometry->base.iface.pInterface = (void*)context;

	return CHANNEL_RC_OK;

fail:
	geometry_plugin_free(context);
	return CHANNEL_RC_NO_MEMORY;
}

/**
 * Function description
 *
 * @return 0 on success, otherwise a Win32 error code
 */
FREERDP_ENTRY_POINT(UINT VCAPITYPE geometry_DVCPluginEntry(IDRDYNVC_ENTRY_POINTS* pEntryPoints))
{
	return freerdp_generic_DVCPluginEntryWithOptions(
	    pEntryPoints, TAG, GEOMETRY_DVC_CHANNEL_NAME, sizeof(GEOMETRY_PLUGIN),
	    sizeof(GENERIC_CHANNEL_CALLBACK), &geometry_callbacks, init_plugin_cb, terminate_plugin_cb,
	    GENERIC_CHANNEL_ENTRY_OPTION_MULTI_INSTANCE);
}
