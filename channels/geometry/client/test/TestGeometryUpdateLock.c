/**
 * FreeRDP: A Remote Desktop Protocol Implementation
 * Geometry tracking channel: updates must be serialized with readers holding the table lock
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

#include <stdio.h>

#include <winpr/crt.h>
#include <winpr/synch.h>
#include <winpr/interlocked.h>
#include <winpr/thread.h>
#include <winpr/stream.h>
#include <winpr/wlog.h>

// NOLINTNEXTLINE(bugprone-suspicious-include)
#include "../geometry_main.c"

#define TEST_MAPPING_ID 0x1234

/* Write a GEOMETRY_UPDATE PDU with a region of nRectCount rectangles, of which only
 * nRectsPresent are actually present in the PDU. */
static wStream* make_update(UINT32 nRectCount, UINT32 nRectsPresent)
{
	const UINT32 cbGeometryBuffer = 32 + 16 * nRectsPresent;
	const size_t length = 4 + 4 + 8 + 4 + 4 + 8 + 32 + 4 + 4 + cbGeometryBuffer;
	wStream* s = Stream_New(nullptr, length);
	if (!s)
		return nullptr;

	Stream_Write_UINT32(s, (UINT32)length);
	Stream_Write_UINT32(s, 0x100);            /* version */
	Stream_Write_UINT64(s, TEST_MAPPING_ID);  /* MappingId */
	Stream_Write_UINT32(s, GEOMETRY_UPDATE);  /* UpdateType */
	Stream_Write_UINT32(s, 0);                /* Flags */
	Stream_Write_UINT64(s, 1);                /* TopLevelId */
	Stream_Write_INT32(s, 0);                 /* left */
	Stream_Write_INT32(s, 0);                 /* top */
	Stream_Write_INT32(s, 64);                /* right */
	Stream_Write_INT32(s, 64);                /* bottom */
	Stream_Write_INT32(s, 0);                 /* topLevelLeft */
	Stream_Write_INT32(s, 0);                 /* topLevelTop */
	Stream_Write_INT32(s, 64);                /* topLevelRight */
	Stream_Write_INT32(s, 64);                /* topLevelBottom */
	Stream_Write_UINT32(s, 0x02);             /* GeometryType */
	Stream_Write_UINT32(s, cbGeometryBuffer); /* cbGeometryBuffer */
	Stream_Write_UINT32(s, 32);               /* dwSize */
	Stream_Write_UINT32(s, RDH_RECTANGLE);    /* iType */
	Stream_Write_UINT32(s, nRectCount);       /* nCount */
	Stream_Write_UINT32(s, 0);                /* nRgnSize */
	Stream_Write_INT32(s, 0);                 /* bound left */
	Stream_Write_INT32(s, 0);                 /* bound top */
	Stream_Write_INT32(s, 64);                /* bound right */
	Stream_Write_INT32(s, 64);                /* bound bottom */
	for (UINT32 i = 0; i < nRectsPresent; i++)
	{
		Stream_Write_INT32(s, 0);
		Stream_Write_INT32(s, 0);
		Stream_Write_INT32(s, 8);
		Stream_Write_INT32(s, 8);
	}
	Stream_SealLength(s);
	Stream_SetPosition(s, 0);
	return s;
}

typedef struct
{
	GeometryClientContext* context;
	HANDLE started;
	HANDLE thread;
} lock_probe;

static lock_probe g_probe = WINPR_C_ARRAY_INIT;
static BOOL g_lockedDuringUpdate = FALSE;
static BOOL g_updateCalled = FALSE;

static DWORD WINAPI probe_thread(LPVOID arg)
{
	lock_probe* probe = arg;
	(void)SetEvent(probe->started);
	HashTable_Lock(probe->context->geometries);
	HashTable_Unlock(probe->context->geometries);
	return 0;
}

/* Called by the channel at the end of an update: another thread must not be able to take the
 * table lock at this point, otherwise a reader can see a half updated mapping.
 * The probe thread signals once it is running and then blocks on the table lock, so it can only
 * terminate while we are in here if the channel does not hold that lock. */
static BOOL test_update_cb(WINPR_ATTR_UNUSED MAPPED_GEOMETRY* geometry)
{
	g_updateCalled = TRUE;
	HANDLE thread = CreateThread(nullptr, 0, probe_thread, &g_probe, 0, nullptr);
	if (!thread)
		return FALSE;
	g_probe.thread = thread;
	if (WaitForSingleObject(g_probe.started, INFINITE) != WAIT_OBJECT_0)
		return FALSE;
	g_lockedDuringUpdate = (WaitForSingleObject(thread, 1000) == WAIT_TIMEOUT);
	return TRUE;
}

static UINT send_update(GENERIC_CHANNEL_CALLBACK* callback, UINT32 nRectCount, UINT32 nRectsPresent)
{
	wStream* s = make_update(nRectCount, nRectsPresent);
	if (!s)
		return CHANNEL_RC_NO_MEMORY;
	const UINT rc = geometry_recv_pdu(callback, s);
	Stream_Free(s, TRUE);
	return rc;
}

int TestGeometryUpdateLock(int argc, char* argv[])
{
	int rc = -1;
	BOOL failed = FALSE;
	GEOMETRY_PLUGIN plugin = WINPR_C_ARRAY_INIT;
	GENERIC_CHANNEL_CALLBACK callback = WINPR_C_ARRAY_INIT;
	const UINT64 id = TEST_MAPPING_ID;

	WINPR_UNUSED(argc);
	WINPR_UNUSED(argv);

	plugin.base.log = WLog_Get(TAG);
	callback.plugin = &plugin.base.iface;
	if (init_plugin_cb(&plugin.base, nullptr, nullptr) != CHANNEL_RC_OK)
		return -1;
	GeometryClientContext* context = plugin.context;
	g_probe.context = context;
	g_probe.started = CreateEventA(nullptr, TRUE, FALSE, nullptr);
	if (!g_probe.started)
		goto out;

	/* 1 rectangle */
	if (send_update(&callback, 1, 1) != CHANNEL_RC_OK)
	{
		(void)fprintf(stderr, "valid update rejected\n");
		goto out;
	}

	MAPPED_GEOMETRY* g = HashTable_GetItemValue(context->geometries, &id);
	if (!g || (g->geometry.nRectCount != 1))
	{
		(void)fprintf(stderr, "mapping not created\n");
		goto out;
	}

	/* a rejected region must not leave a count larger than the rectangle buffer */
	if (send_update(&callback, 4096, 1) == CHANNEL_RC_OK)
	{
		(void)fprintf(stderr, "truncated region accepted\n");
		goto out;
	}
	if (g->geometry.nRectCount > 1)
	{
		(void)fprintf(stderr, "nRectCount=%" PRIu32 " but only 1 rect allocated\n",
		              g->geometry.nRectCount);
		failed = TRUE;
	}

	/* the update must hold the table lock that readers use */
	g->MappedGeometryUpdate = test_update_cb;
	if (send_update(&callback, 4, 4) != CHANNEL_RC_OK)
	{
		(void)fprintf(stderr, "valid update rejected\n");
		goto out;
	}
	g->MappedGeometryUpdate = nullptr;
	if (g_probe.thread)
	{
		(void)WaitForSingleObject(g_probe.thread, INFINITE);
		(void)CloseHandle(g_probe.thread);
	}
	if (!g_updateCalled || !g_lockedDuringUpdate)
	{
		(void)fprintf(stderr, "geometry updated without holding the table lock\n");
		failed = TRUE;
	}
	if (g->geometry.nRectCount != 4)
	{
		(void)fprintf(stderr, "region not updated\n");
		goto out;
	}

	if (!failed)
		rc = 0;
out:
	if (g_probe.started)
		(void)CloseHandle(g_probe.started);
	terminate_plugin_cb(&plugin.base);
	return rc;
}
