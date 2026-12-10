/**
 * FreeRDP: A Remote Desktop Protocol Implementation
 * The pointer on the Mouse Cursor channel ([MS-RDPEMSC]) instead of the main channel
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 */

#include <winpr/crt.h>
#include <winpr/thread.h>

#include <freerdp/client.h>
#include <freerdp/pointer.h>
#include <freerdp/update.h>

#include "../rdp.h"

typedef struct
{
	DWORD mainThread;
	BOOL otherThread; /* a pointer callback ran on another thread than mainThread */

	size_t positions;
	UINT32 x;
	UINT32 y;
	size_t systems;
	UINT32 systemType;
	size_t news;
	UINT32 newWidth;
	UINT32 newHeight;
	UINT32 newHotX;
	UINT32 newHotY;
	UINT32 newBpp;
} TEST_STATE;

static TEST_STATE g_state;

static BOOL test_pointer_position(WINPR_ATTR_UNUSED rdpContext* context,
                                  const POINTER_POSITION_UPDATE* update)
{
	g_state.otherThread |= (GetCurrentThreadId() != g_state.mainThread);
	g_state.positions++;
	g_state.x = update->xPos;
	g_state.y = update->yPos;
	return TRUE;
}

static BOOL test_pointer_system(WINPR_ATTR_UNUSED rdpContext* context,
                                const POINTER_SYSTEM_UPDATE* update)
{
	g_state.otherThread |= (GetCurrentThreadId() != g_state.mainThread);
	g_state.systems++;
	g_state.systemType = update->type;
	return TRUE;
}

static BOOL test_pointer_new(WINPR_ATTR_UNUSED rdpContext* context,
                             const POINTER_NEW_UPDATE* update)
{
	g_state.otherThread |= (GetCurrentThreadId() != g_state.mainThread);
	g_state.news++;
	g_state.newBpp = update->xorBpp;
	g_state.newWidth = update->colorPtrAttr.width;
	g_state.newHeight = update->colorPtrAttr.height;
	g_state.newHotX = update->colorPtrAttr.hotSpotX;
	g_state.newHotY = update->colorPtrAttr.hotSpotY;
	return TRUE;
}

static DWORD WINAPI test_pointer_thread(LPVOID arg)
{
	rdpContext* context = arg;
	const BYTE position[] = { 0x78, 0x00, 0x64, 0x00 };
	ExitThread(freerdp_pointer_update_from_channel(context, 0x08, position, sizeof(position)) ? 0
	                                                                                          : 1);
	return 0;
}

/* [MS-RDPEMSC] 4.2.1 and 4.2.2, without their 4-byte headers. The updates come on a channel
 * thread and are handled on the connection's thread, in rdp_check_fds (rdp_run_deferred). */
static BOOL test_pointer(rdpContext* context)
{
	rdpPointerUpdate* pointer = context->update->pointer;
	pointer->PointerPosition = test_pointer_position;
	pointer->PointerSystem = test_pointer_system;
	pointer->PointerNew = test_pointer_new;
	g_state.mainThread = GetCurrentThreadId();

	HANDLE thread = CreateThread(nullptr, 0, test_pointer_thread, context, 0, nullptr);
	if (!thread)
		return FALSE;
	DWORD exitCode = 1;
	(void)WaitForSingleObject(thread, INFINITE);
	(void)GetExitCodeThread(thread, &exitCode);
	(void)CloseHandle(thread);
	if ((exitCode != 0) || (g_state.positions != 0) ||
	    (WaitForSingleObject(Queue_Event(context->rdp->deferred), 0) != WAIT_OBJECT_0))
	{
		(void)fprintf(stderr, "position update not handed over\n");
		return FALSE;
	}
	rdp_run_deferred(context->rdp);
	if ((g_state.positions != 1) || (g_state.x != 120) || (g_state.y != 100) || g_state.otherThread)
	{
		(void)fprintf(stderr, "position update not handled on the connection's thread\n");
		return FALSE;
	}

	if (!freerdp_pointer_update_from_channel(context, 0x05, nullptr, 0))
		return FALSE;
	rdp_run_deferred(context->rdp);
	if ((g_state.systems != 1) || (g_state.systemType != SYSPTR_NULL))
	{
		(void)fprintf(stderr, "hidden pointer not handled\n");
		return FALSE;
	}

	/* 48x48 at 24 bpp: 6912 bytes of XOR mask, 288 of AND mask */
	const size_t xorLength = 6912;
	const size_t andLength = 288;
	const BYTE head[] = { 0x18, 0x00, 0x00, 0x00, 0x0e, 0x00, 0x0f, 0x00,
		                  0x30, 0x00, 0x30, 0x00, 0x20, 0x01, 0x00, 0x1b };
	const size_t total = sizeof(head) + xorLength + andLength + 1;
	BYTE* shape = calloc(total, 1);
	if (!shape)
		return FALSE;
	memcpy(shape, head, sizeof(head));
	memset(&shape[sizeof(head) + xorLength], 0xFF, andLength);
	const BOOL rc = freerdp_pointer_update_from_channel(context, 0x0B, shape, total);
	free(shape);
	rdp_run_deferred(context->rdp);
	if (!rc || (g_state.news != 1) || (g_state.newBpp != 24) || (g_state.newWidth != 48) ||
	    (g_state.newHeight != 48) || (g_state.newHotX != 14) || (g_state.newHotY != 15))
	{
		(void)fprintf(stderr, "new pointer not handled\n");
		return FALSE;
	}

	/* not a pointer update: ignored, no callback */
	const size_t before = g_state.positions + g_state.systems + g_state.news;
	const BYTE position[] = { 0x78, 0x00, 0x64, 0x00 };
	const BOOL ignored =
	    freerdp_pointer_update_from_channel(context, 0x01, position, sizeof(position));
	rdp_run_deferred(context->rdp);
	if (!ignored || (g_state.positions + g_state.systems + g_state.news != before))
	{
		(void)fprintf(stderr, "a non-pointer update was not ignored\n");
		return FALSE;
	}

	freerdp_pointer_set_channel(context, TRUE);
	if (!freerdp_pointer_has_channel(context))
		return FALSE;
	freerdp_pointer_set_channel(context, FALSE);
	return !freerdp_pointer_has_channel(context);
}

int TestDvcPointer(WINPR_ATTR_UNUSED int argc, WINPR_ATTR_UNUSED char* argv[])
{
	int rc = -1;

	RDP_CLIENT_ENTRY_POINTS entry = WINPR_C_ARRAY_INIT;
	entry.Version = RDP_CLIENT_INTERFACE_VERSION;
	entry.Size = sizeof(RDP_CLIENT_ENTRY_POINTS_V1);
	entry.ContextSize = sizeof(rdpClientContext);

	rdpContext* context = freerdp_client_context_new(&entry);
	if (!context || !context->rdp || !context->update)
		goto out;

	if (!test_pointer(context))
		goto out;
	rc = 0;

out:
	freerdp_client_context_free(context);
	if (rc != 0)
		(void)fprintf(stderr, "TestDvcPointer failed\n");
	return rc;
}
