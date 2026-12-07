/**
 * FreeRDP: A Remote Desktop Protocol Implementation
 * Server side virtual channel unit test
 *
 * Copyright 2026 Sayed Kaif <metsw24@gmail.com>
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
#include <string.h>
#include <inttypes.h>

#include <winpr/crt.h>
#include <winpr/wtsapi.h>

#include <freerdp/peer.h>
#include <freerdp/constants.h>
#include <freerdp/channels/channels.h>
#include <freerdp/channels/wtsvc.h>

#include "../mcs.h"
#include "../rdp.h"

#define TEST_SVC_CHANNEL_ID 1004

static BOOL recv_pdu(freerdp_peer* client, const BYTE* data, size_t size)
{
	return client->ReceiveChannelData(client, TEST_SVC_CHANNEL_ID, data, size,
	                                  CHANNEL_FLAG_FIRST | CHANNEL_FLAG_LAST, size);
}

/* A DYNVC PDU that ends before its ChannelId field must be rejected, see
 * [MS-RDPEDYC] 2.2.2. */
static BOOL test_truncated_dynvc_pdu(void)
{
	BOOL rc = FALSE;
	HANDLE vcm = INVALID_HANDLE_VALUE;

	freerdp_peer* client = calloc(1, sizeof(freerdp_peer));
	if (!client)
		return FALSE;

	client->ContextSize = sizeof(rdpContext);
	if (!freerdp_peer_context_new(client))
		goto fail;

	rdpMcs* mcs = client->context->rdp->mcs;
	mcs->channelCount = 1;
	(void)strncpy(mcs->channels[0].Name, DRDYNVC_SVC_CHANNEL_NAME, CHANNEL_NAME_LEN);
	mcs->channels[0].ChannelId = TEST_SVC_CHANNEL_ID;
	mcs->channels[0].joined = TRUE;

	vcm = WTSOpenServerA((LPSTR)client->context);
	if (!vcm || (vcm == INVALID_HANDLE_VALUE))
		goto fail;

	if (!WTSVirtualChannelManagerOpen(vcm))
		goto fail;

	/* DYNVC_CAPS_RSP, moves the drdynvc channel to DRDYNVC_STATE_READY */
	const BYTE capsRsp[] = { 0x50, 0x00, 0x01, 0x00 };
	if (!recv_pdu(client, capsRsp, sizeof(capsRsp)))
		goto fail;

	HANDLE dvc = WTSVirtualChannelOpenEx(1, "testdvc", WTS_CHANNEL_OPTION_DYNAMIC);
	if (!dvc)
		goto fail;

	/* DYNVC_CREATE_RSP for ChannelId 1, HRESULT 0 */
	const BYTE createRsp[] = { 0x10, 0x01, 0x00, 0x00, 0x00, 0x00 };
	if (!recv_pdu(client, createRsp, sizeof(createRsp)))
		goto fail;

	/* Same PDU truncated to its header byte: the ChannelId is no longer part of
	 * the received data. */
	const BYTE truncated[] = { 0x10 };
	if (recv_pdu(client, truncated, sizeof(truncated)))
	{
		(void)fprintf(stderr, "truncated DYNVC PDU accepted\n");
		goto fail;
	}

	rc = TRUE;
fail:
	if (vcm != INVALID_HANDLE_VALUE)
		WTSCloseServer(vcm);
	freerdp_peer_context_free(client);
	free(client);
	return rc;
}

/* A server that fails to set up a peer frees a context that never got a channel
 * manager, closing that handle must be a no-op. */
static BOOL test_close_unopened_handle(void)
{
	WTSCloseServer(nullptr);
	WTSCloseServer(INVALID_HANDLE_VALUE);
	return TRUE;
}

typedef struct
{
	freerdp_peer* client;
	HANDLE vcm;
	HANDLE dvc;
} test_dvc_fixture;

static void test_dvc_fixture_free(test_dvc_fixture* fixture)
{
	if (!fixture)
		return;
	if (fixture->vcm && (fixture->vcm != INVALID_HANDLE_VALUE))
		WTSCloseServer(fixture->vcm);
	if (fixture->client)
	{
		freerdp_peer_context_free(fixture->client);
		free(fixture->client);
	}
	fixture->client = nullptr;
	fixture->vcm = INVALID_HANDLE_VALUE;
	fixture->dvc = nullptr;
}

/* Set up a peer with a ready drdynvc channel and one successfully created dynamic
 * channel (ChannelId 1). */
static BOOL test_dvc_fixture_new(test_dvc_fixture* fixture)
{
	if (!fixture)
		return FALSE;
	fixture->client = nullptr;
	fixture->vcm = INVALID_HANDLE_VALUE;
	fixture->dvc = nullptr;

	freerdp_peer* client = calloc(1, sizeof(freerdp_peer));
	if (!client)
		return FALSE;
	fixture->client = client;

	client->ContextSize = sizeof(rdpContext);
	if (!freerdp_peer_context_new(client))
		goto fail;

	rdpMcs* mcs = client->context->rdp->mcs;
	mcs->channelCount = 1;
	(void)strncpy(mcs->channels[0].Name, DRDYNVC_SVC_CHANNEL_NAME, CHANNEL_NAME_LEN);
	mcs->channels[0].ChannelId = TEST_SVC_CHANNEL_ID;
	mcs->channels[0].joined = TRUE;

	fixture->vcm = WTSOpenServerA((LPSTR)client->context);
	if (!fixture->vcm || (fixture->vcm == INVALID_HANDLE_VALUE))
		goto fail;

	if (!WTSVirtualChannelManagerOpen(fixture->vcm))
		goto fail;

	/* DYNVC_CAPS_RSP, moves the drdynvc channel to DRDYNVC_STATE_READY */
	const BYTE capsRsp[] = { 0x50, 0x00, 0x01, 0x00 };
	if (!recv_pdu(client, capsRsp, sizeof(capsRsp)))
		goto fail;

	/* The session id counts up with every server opened in this process. */
	LPSTR sessionBuffer = nullptr;
	DWORD sessionBytes = 0;
	if (!WTSQuerySessionInformationA(fixture->vcm, 0, WTSSessionId, &sessionBuffer, &sessionBytes))
		goto fail;
	DWORD sessionId = 0;
	if (sessionBytes == sizeof(DWORD))
		sessionId = *(const DWORD*)sessionBuffer;
	WTSFreeMemory(sessionBuffer);
	if (sessionId == 0)
		goto fail;

	fixture->dvc = WTSVirtualChannelOpenEx(sessionId, "testdvc", WTS_CHANNEL_OPTION_DYNAMIC);
	if (!fixture->dvc)
		goto fail;

	/* DYNVC_CREATE_RSP for ChannelId 1, HRESULT 0 */
	const BYTE createRsp[] = { 0x10, 0x01, 0x00, 0x00, 0x00, 0x00 };
	if (!recv_pdu(client, createRsp, sizeof(createRsp)))
		goto fail;

	return TRUE;
fail:
	test_dvc_fixture_free(fixture);
	return FALSE;
}

/* Read exactly what the application would see, requiring the full message in one go. */
static BOOL read_full_message(HANDLE dvc, const BYTE* expected, size_t length)
{
	BYTE buffer[256] = WINPR_C_ARRAY_INIT;
	ULONG bytesRead = 0;
	if (!WTSVirtualChannelRead(dvc, 0, (PCHAR)buffer, sizeof(buffer), &bytesRead))
	{
		(void)fprintf(stderr, "WTSVirtualChannelRead failed, no data to read\n");
		return FALSE;
	}
	if (bytesRead != length)
	{
		(void)fprintf(stderr, "read %lu bytes, expected %" PRIuz "\n", (unsigned long)bytesRead,
		              length);
		return FALSE;
	}
	if (memcmp(buffer, expected, length) != 0)
	{
		(void)fprintf(stderr, "message content mismatch\n");
		return FALSE;
	}
	return TRUE;
}

/* A fragmented message must be reassembled: DYNVC_DATA_FIRST carries the first
 * fragment, consecutive DYNVC_DATA PDUs the rest ([MS-RDPEDYC] 3.1.5.2). */
static BOOL test_fragmented_message(void)
{
	test_dvc_fixture fixture = WINPR_C_ARRAY_INIT;
	if (!test_dvc_fixture_new(&fixture))
		return FALSE;

	BOOL rc = FALSE;
	/* DYNVC_DATA_FIRST, ChannelId 1, total length 10, first fragment "ABCD" */
	const BYTE dataFirst[] = { 0x20, 0x01, 0x0A, 'A', 'B', 'C', 'D' };
	if (!recv_pdu(fixture.client, dataFirst, sizeof(dataFirst)))
		goto fail;
	/* DYNVC_DATA, ChannelId 1, fragments "EFGH" and "IJ" */
	const BYTE data1[] = { 0x30, 0x01, 'E', 'F', 'G', 'H' };
	if (!recv_pdu(fixture.client, data1, sizeof(data1)))
		goto fail;
	const BYTE data2[] = { 0x30, 0x01, 'I', 'J' };
	if (!recv_pdu(fixture.client, data2, sizeof(data2)))
		goto fail;

	rc = read_full_message(fixture.dvc, (const BYTE*)"ABCDEFGHIJ", 10);
fail:
	test_dvc_fixture_free(&fixture);
	return rc;
}

/* [MS-RDPEDYC] 3.1.5.2: the sequence of DYNVC_DATA PDUs after a DYNVC_DATA_FIRST is
 * optional, so the first fragment may already complete the message. The message must
 * be delivered in that case as well, and the channel must stay consistent for the
 * next message. */
static BOOL test_data_first_complete_message(void)
{
	test_dvc_fixture fixture = WINPR_C_ARRAY_INIT;
	if (!test_dvc_fixture_new(&fixture))
		return FALSE;

	BOOL rc = FALSE;
	/* DYNVC_DATA_FIRST, ChannelId 1, total length 4, the whole message "ABCD" */
	const BYTE dataFirst[] = { 0x20, 0x01, 0x04, 'A', 'B', 'C', 'D' };
	if (!recv_pdu(fixture.client, dataFirst, sizeof(dataFirst)))
		goto fail;

	if (!read_full_message(fixture.dvc, (const BYTE*)"ABCD", 4))
		goto fail;

	/* The next unfragmented message must not be mistaken for a fragment of the
	 * previous one. */
	const BYTE data[] = { 0x30, 0x01, 'W', 'X', 'Y', 'Z' };
	if (!recv_pdu(fixture.client, data, sizeof(data)))
	{
		(void)fprintf(stderr, "unfragmented message after complete DATA_FIRST rejected\n");
		goto fail;
	}

	rc = read_full_message(fixture.dvc, (const BYTE*)"WXYZ", 4);
fail:
	test_dvc_fixture_free(&fixture);
	return rc;
}

int TestServerChannels(WINPR_ATTR_UNUSED int argc, WINPR_ATTR_UNUSED char* argv[])
{
	if (!WTSRegisterWtsApiFunctionTable(FreeRDP_InitWtsApi()))
		return -1;

	/* Must run first: no handle was opened yet. */
	if (!test_close_unopened_handle())
		return -1;

	if (!test_truncated_dynvc_pdu())
		return -1;

	if (!test_fragmented_message())
		return -1;

	if (!test_data_first_complete_message())
		return -1;

	return 0;
}
