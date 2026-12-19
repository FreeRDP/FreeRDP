/**
 * FreeRDP: A Remote Desktop Protocol Implementation
 * The client's channel queue: a burst on one channel must not delay the others by a wake each
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 */

#include <winpr/crt.h>
#include <winpr/collections.h>
#include <winpr/sysinfo.h>

#include <freerdp/client.h>
#include <freerdp/channels/channels.h>

#include "../client.h"
#include "../connection.h"
#include "../mcs.h"
#include "../rdp.h"

#define CHANNEL_A 1004
#define CHANNEL_B 1005
#define BURST 100000

typedef struct
{
	rdpChannels* channels;
	CHANNEL_OPEN_DATA* a;
	size_t sentA;
	size_t sentB;
	BOOL bAfterBurst;
	BOOL queueLate; /* the first send queues one more on A, as a busy producer would */
	size_t completes;
} TEST_STATE;

static TEST_STATE g_state;

static void test_message_free(wMessage* message)
{
	if (message && (message->id == 0))
		free(message->wParam);
}

static BOOL test_queue(CHANNEL_OPEN_DATA* openData)
{
	static BYTE data[8];
	CHANNEL_OPEN_EVENT* event = calloc(1, sizeof(CHANNEL_OPEN_EVENT));
	if (!event)
		return FALSE;
	event->Data = data;
	event->DataLength = sizeof(data);
	event->pChannelOpenData = openData;
	const wMessage message = { .context = g_state.channels,
		                       .id = 0,
		                       .wParam = event,
		                       .lParam = nullptr,
		                       .Free = test_message_free };
	if (!MessageQueue_Dispatch(g_state.channels->queue, &message))
	{
		free(event);
		return FALSE;
	}
	return TRUE;
}

static BOOL test_send(WINPR_ATTR_UNUSED freerdp* instance, UINT16 channelId,
                      WINPR_ATTR_UNUSED const BYTE* data, WINPR_ATTR_UNUSED size_t size)
{
	if (channelId == CHANNEL_A)
	{
		g_state.sentA++;
		if (g_state.queueLate)
		{
			g_state.queueLate = FALSE;
			if (!test_queue(g_state.a))
				return FALSE;
		}
	}
	else if (channelId == CHANNEL_B)
	{
		g_state.sentB++;
		g_state.bAfterBurst = (g_state.sentA == BURST);
	}
	return TRUE;
}

static void VCAPITYPE test_open_event(WINPR_ATTR_UNUSED LPVOID userParam,
                                      WINPR_ATTR_UNUSED DWORD openHandle, UINT event,
                                      WINPR_ATTR_UNUSED LPVOID data,
                                      WINPR_ATTR_UNUSED UINT32 dataLength,
                                      WINPR_ATTR_UNUSED UINT32 totalLength,
                                      WINPR_ATTR_UNUSED UINT32 flags)
{
	if (event == CHANNEL_EVENT_WRITE_COMPLETE)
		g_state.completes++;
}

static void test_channel(rdpChannels* channels, rdpMcs* mcs, size_t x, const char* name, UINT16 id)
{
	CHANNEL_OPEN_DATA* openData = &channels->openDataList[x];
	openData->channels = channels;
	openData->flags = 2; /* open */
	openData->pChannelOpenEventProcEx = test_open_event;
	openData->stats.channelId = (UINT32)(7 + x);
	(void)strncpy(openData->stats.channelName, name, CHANNEL_NAME_LEN);
	mcs->channels[x].ChannelId = id;
	mcs->channels[x].joined = TRUE;
	(void)strncpy(mcs->channels[x].Name, name, CHANNEL_NAME_LEN);
}

int TestClientChannelQueue(WINPR_ATTR_UNUSED int argc, WINPR_ATTR_UNUSED char* argv[])
{
	int rc = -1;
	RDP_CLIENT_ENTRY_POINTS entry = WINPR_C_ARRAY_INIT;
	entry.Version = RDP_CLIENT_INTERFACE_VERSION;
	entry.Size = sizeof(RDP_CLIENT_ENTRY_POINTS_V1);
	entry.ContextSize = sizeof(rdpClientContext);

	rdpContext* context = freerdp_client_context_new(&entry);
	if (!context || !context->channels || !context->rdp || !context->rdp->mcs)
		goto out;

	rdpChannels* channels = context->channels;
	rdpMcs* mcs = context->rdp->mcs;
	g_state.channels = channels;
	g_state.a = &channels->openDataList[0];
	channels->openDataCount = 2;
	mcs->channelCount = 2;
	test_channel(channels, mcs, 0, "aaa", CHANNEL_A);
	test_channel(channels, mcs, 1, "bbb", CHANNEL_B);
	context->instance->SendChannelData = test_send;
	/* without a connection the messages are completed, not sent */
	if (!rdp_client_transition_to_state(context->rdp, CONNECTION_STATE_ACTIVE))
		goto out;

	/* a burst on A (a microphone faster than real time), then one message on B (USB) */
	for (size_t x = 0; x < BURST; x++)
	{
		if (!test_queue(&channels->openDataList[0]))
			goto out;
	}
	if (!test_queue(&channels->openDataList[1]))
		goto out;
	g_state.queueLate = TRUE;

	/* one wake of the main loop sends everything queued when it woke, B too */
	const UINT64 start = GetTickCount64();
	if (freerdp_channels_process_pending_messages(context->instance) != 1)
		goto out;
	printf("one wake: %" PRIuz " on A and %" PRIuz " on B sent in %" PRIu64 " ms\n", g_state.sentA,
	       g_state.sentB, GetTickCount64() - start);
	if ((g_state.sentA != BURST) || (g_state.sentB != 1) || !g_state.bAfterBurst ||
	    (g_state.completes != BURST + 1))
	{
		(void)fprintf(stderr, "first wake: A %" PRIuz ", B %" PRIuz ", completes %" PRIuz "\n",
		              g_state.sentA, g_state.sentB, g_state.completes);
		goto out;
	}
	/* what came while it sent waits for the next wake: a producer faster than the link cannot
	 * keep the main loop here */
	if (MessageQueue_Size(channels->queue) != 1)
		goto out;
	if ((freerdp_channels_process_pending_messages(context->instance) != 1) ||
	    (g_state.sentA != BURST + 1) || (MessageQueue_Size(channels->queue) != 0))
		goto out;

	rc = 0;
out:
	if (rc != 0)
		(void)fprintf(stderr, "TestClientChannelQueue failed: A %" PRIuz ", B %" PRIuz "\n",
		              g_state.sentA, g_state.sentB);
	freerdp_client_context_free(context);
	return rc;
}
