/**
 * FreeRDP: A Remote Desktop Protocol Implementation
 * RDPDR server channel completion regression test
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

#include <winpr/assert.h>
#include <winpr/crt.h>
#include <winpr/synch.h>
#include <winpr/wtsapi.h>

#include <freerdp/peer.h>
#include <freerdp/constants.h>
#include <freerdp/channels/channels.h>
#include <freerdp/server/rdpdr.h>

#include "../../../../libfreerdp/core/mcs.h"
#include "../../../../libfreerdp/core/rdp.h"

#define TEST_RDPDR_CHANNEL_ID 1004
#define TEST_RDPDR_DEVICE_ID 7
#define TEST_RDPDR_OTHER_DEVICE_ID 8
#define TEST_RDPDR_UNANNOUNCED_DEVICE_ID 9
#define TEST_RDPDR_MAX_PACKETS 32
#define TEST_RDPDR_MAX_PACKET_SIZE 512

typedef struct
{
	BYTE packets[TEST_RDPDR_MAX_PACKETS][TEST_RDPDR_MAX_PACKET_SIZE];
	size_t packetLength[TEST_RDPDR_MAX_PACKETS];
	size_t packetCount;
	size_t packetCursor;
	CRITICAL_SECTION packetLock;
	HANDLE openEvent;
	UINT32 openCalls;
	UINT32 openDeviceId;
	UINT32 openFileId;
	UINT32 openStatus;
} TEST_RDPDR_STATE;

static UINT16 read_u16(const BYTE* p)
{
	return (UINT16)p[0] | ((UINT16)p[1] << 8);
}

static UINT32 read_u32(const BYTE* p)
{
	return (UINT32)p[0] | ((UINT32)p[1] << 8) | ((UINT32)p[2] << 16) | ((UINT32)p[3] << 24);
}

static void write_u16(BYTE* p, UINT16 value)
{
	p[0] = (BYTE)(value & 0xff);
	p[1] = (BYTE)((value >> 8) & 0xff);
}

static void write_u32(BYTE* p, UINT32 value)
{
	p[0] = (BYTE)(value & 0xff);
	p[1] = (BYTE)((value >> 8) & 0xff);
	p[2] = (BYTE)((value >> 16) & 0xff);
	p[3] = (BYTE)((value >> 24) & 0xff);
}

static size_t write_header(BYTE* p, UINT16 packetId)
{
	write_u16(p, RDPDR_CTYP_CORE);
	write_u16(p + 2, packetId);
	return 4;
}

static BOOL test_send_channel_data(freerdp_peer* client, WINPR_ATTR_UNUSED UINT16 channelId,
                                   const BYTE* data, size_t size)
{
	WINPR_ASSERT(client);
	WINPR_ASSERT(data);

	TEST_RDPDR_STATE* state = client->ContextExtra;
	WINPR_ASSERT(state);

	BOOL rc = FALSE;
	EnterCriticalSection(&state->packetLock);
	if ((state->packetCount < TEST_RDPDR_MAX_PACKETS) && (size <= TEST_RDPDR_MAX_PACKET_SIZE))
	{
		BYTE* packet = state->packets[state->packetCount];
		memcpy(packet, data, size);
		state->packetLength[state->packetCount] = size;
		state->packetCount++;
		rc = TRUE;
	}
	LeaveCriticalSection(&state->packetLock);
	return rc;
}

static BOOL find_packet(TEST_RDPDR_STATE* state, UINT16 packetId, BYTE* packet, size_t* length)
{
	WINPR_ASSERT(state);
	WINPR_ASSERT(packet);
	WINPR_ASSERT(length);

	BOOL rc = FALSE;
	EnterCriticalSection(&state->packetLock);
	for (size_t i = state->packetCursor; i < state->packetCount; i++)
	{
		if ((state->packetLength[i] >= 4) && (read_u16(state->packets[i]) == RDPDR_CTYP_CORE) &&
		    (read_u16(state->packets[i] + 2) == packetId))
		{
			memcpy(packet, state->packets[i], state->packetLength[i]);
			*length = state->packetLength[i];
			state->packetCursor = i + 1;
			rc = TRUE;
			break;
		}
	}
	LeaveCriticalSection(&state->packetLock);
	return rc;
}

static BOOL wait_for_packet(HANDLE vcm, TEST_RDPDR_STATE* state, UINT16 packetId, BYTE* packet,
                            size_t* length)
{
	WINPR_ASSERT(state);
	WINPR_ASSERT(packet);
	WINPR_ASSERT(length);

	for (int i = 0; i < 100; i++)
	{
		if (!WTSVirtualChannelManagerCheckFileDescriptor(vcm))
			return FALSE;
		if (find_packet(state, packetId, packet, length))
			return TRUE;
		Sleep(10);
	}
	return FALSE;
}

static BOOL recv_pdu(freerdp_peer* client, const BYTE* data, size_t size)
{
	WINPR_ASSERT(client);
	WINPR_ASSERT(client->ReceiveChannelData);
	return client->ReceiveChannelData(client, TEST_RDPDR_CHANNEL_ID, data, size,
	                                  CHANNEL_FLAG_FIRST | CHANNEL_FLAG_LAST, size);
}

static void test_open_file_complete(WINPR_ATTR_UNUSED RdpdrServerContext* context,
                                    void* callbackData, UINT32 ioStatus, UINT32 deviceId,
                                    UINT32 fileId)
{
	WINPR_ASSERT(callbackData);

	TEST_RDPDR_STATE* state = callbackData;
	state->openCalls++;
	state->openStatus = ioStatus;
	state->openDeviceId = deviceId;
	state->openFileId = fileId;
	(void)SetEvent(state->openEvent);
}

static BOOL send_client_announce(freerdp_peer* client)
{
	BYTE pdu[32] = WINPR_C_ARRAY_INIT;
	size_t pos = write_header(pdu, PAKID_CORE_CLIENTID_CONFIRM);
	write_u16(pdu + pos, RDPDR_VERSION_MAJOR);
	pos += 2;
	write_u16(pdu + pos, RDPDR_VERSION_MINOR_RDP6X);
	pos += 2;
	write_u32(pdu + pos, 0x12345678);
	pos += 4;
	return recv_pdu(client, pdu, pos);
}

static BOOL send_client_name(freerdp_peer* client)
{
	BYTE pdu[64] = WINPR_C_ARRAY_INIT;
	const char name[] = "test";
	size_t pos = write_header(pdu, PAKID_CORE_CLIENT_NAME);
	write_u32(pdu + pos, RDPDR_CLIENT_NAME_ASCII);
	pos += 4;
	write_u32(pdu + pos, 0);
	pos += 4;
	write_u32(pdu + pos, sizeof(name));
	pos += 4;
	memcpy(pdu + pos, name, sizeof(name));
	pos += sizeof(name);
	return recv_pdu(client, pdu, pos);
}

static BOOL send_client_caps(freerdp_peer* client)
{
	BYTE pdu[128] = WINPR_C_ARRAY_INIT;
	size_t pos = write_header(pdu, PAKID_CORE_CLIENT_CAPABILITY);
	write_u16(pdu + pos, 2);
	pos += 2;
	write_u16(pdu + pos, 0);
	pos += 2;

	/* General capability set, version 2: 8 byte header and 36 byte payload. */
	write_u16(pdu + pos, CAP_GENERAL_TYPE);
	pos += 2;
	write_u16(pdu + pos, 44);
	pos += 2;
	write_u32(pdu + pos, GENERAL_CAPABILITY_VERSION_02);
	pos += 4;
	write_u32(pdu + pos, 0);
	pos += 4;
	write_u32(pdu + pos, 0);
	pos += 4;
	write_u16(pdu + pos, RDPDR_VERSION_MAJOR);
	pos += 2;
	write_u16(pdu + pos, RDPDR_VERSION_MINOR_RDP6X);
	pos += 2;
	write_u32(pdu + pos, 0x0000ffff);
	pos += 4;
	write_u32(pdu + pos, 0);
	pos += 4;
	write_u32(pdu + pos, RDPDR_CLIENT_DISPLAY_NAME_PDU);
	pos += 4;
	write_u32(pdu + pos, 0);
	pos += 4;
	write_u32(pdu + pos, 0);
	pos += 4;
	write_u32(pdu + pos, 0);
	pos += 4;

	/* Drive capability set, version 2: header only. */
	write_u16(pdu + pos, CAP_DRIVE_TYPE);
	pos += 2;
	write_u16(pdu + pos, 8);
	pos += 2;
	write_u32(pdu + pos, DRIVE_CAPABILITY_VERSION_02);
	pos += 4;

	return recv_pdu(client, pdu, pos);
}

static void write_device_announce(BYTE* pdu, size_t* pos, UINT32 deviceId, char name0)
{
	write_u32(pdu + *pos, RDPDR_DTYP_FILESYSTEM);
	*pos += 4;
	write_u32(pdu + *pos, deviceId);
	*pos += 4;
	pdu[(*pos)++] = (BYTE)name0;
	for (int i = 1; i < 8; i++)
		pdu[(*pos)++] = 0;
	write_u32(pdu + *pos, 0);
	*pos += 4;
}

static BOOL send_device_announce(freerdp_peer* client)
{
	BYTE pdu[128] = WINPR_C_ARRAY_INIT;
	size_t pos = write_header(pdu, PAKID_CORE_DEVICELIST_ANNOUNCE);
	write_u32(pdu + pos, 2);
	pos += 4;
	write_device_announce(pdu, &pos, TEST_RDPDR_DEVICE_ID, 'C');
	write_device_announce(pdu, &pos, TEST_RDPDR_OTHER_DEVICE_ID, 'D');
	return recv_pdu(client, pdu, pos);
}

static BOOL send_io_completion(freerdp_peer* client, UINT32 deviceId, UINT32 completionId)
{
	BYTE pdu[64] = WINPR_C_ARRAY_INIT;
	size_t pos = write_header(pdu, PAKID_CORE_DEVICE_IOCOMPLETION);
	write_u32(pdu + pos, deviceId);
	pos += 4;
	write_u32(pdu + pos, completionId);
	pos += 4;
	write_u32(pdu + pos, STATUS_SUCCESS);
	pos += 4;
	write_u32(pdu + pos, 42);
	pos += 4;
	pdu[pos++] = FILE_OPENED;
	return recv_pdu(client, pdu, pos);
}

static BOOL issue_open_file(HANDLE vcm, RdpdrServerContext* rdpdr, TEST_RDPDR_STATE* state,
                            UINT32* completionId)
{
	WINPR_ASSERT(rdpdr);
	WINPR_ASSERT(state);
	WINPR_ASSERT(completionId);

	BYTE packet[TEST_RDPDR_MAX_PACKET_SIZE] = WINPR_C_ARRAY_INIT;
	size_t length = 0;
	if (rdpdr->DriveOpenFile(rdpdr, state, TEST_RDPDR_DEVICE_ID, "test", 0, FILE_OPEN) !=
	    CHANNEL_RC_OK)
		return FALSE;

	if (!wait_for_packet(vcm, state, PAKID_CORE_DEVICE_IOREQUEST, packet, &length))
		return FALSE;
	if ((length < 24) || (read_u32(packet + 4) != TEST_RDPDR_DEVICE_ID) ||
	    (read_u32(packet + 16) != IRP_MJ_CREATE))
		return FALSE;

	*completionId = read_u32(packet + 12);
	return TRUE;
}

static BOOL test_rdpdr_completion_validation(UINT32 testCase)
{
	BOOL rc = FALSE;
	BOOL started = FALSE;
	HANDLE vcm = INVALID_HANDLE_VALUE;
	RdpdrServerContext* rdpdr = nullptr;
	TEST_RDPDR_STATE state = WINPR_C_ARRAY_INIT;
	BYTE packet[TEST_RDPDR_MAX_PACKET_SIZE] = WINPR_C_ARRAY_INIT;
	size_t length = 0;
	UINT32 completionId = 0;

	InitializeCriticalSection(&state.packetLock);
	state.openEvent = CreateEvent(nullptr, TRUE, FALSE, nullptr);
	if (!state.openEvent)
	{
		DeleteCriticalSection(&state.packetLock);
		return FALSE;
	}

	freerdp_peer* client = calloc(1, sizeof(freerdp_peer));
	if (!client)
		goto fail;

	client->ContextSize = sizeof(rdpContext);
	if (!freerdp_peer_context_new(client))
		goto fail;
	client->ContextExtra = &state;
	client->SendChannelData = test_send_channel_data;

	rdpMcs* mcs = client->context->rdp->mcs;
	mcs->channelCount = 1;
	(void)strncpy(mcs->channels[0].Name, RDPDR_SVC_CHANNEL_NAME, CHANNEL_NAME_LEN);
	mcs->channels[0].ChannelId = TEST_RDPDR_CHANNEL_ID;
	mcs->channels[0].joined = TRUE;

	vcm = WTSOpenServerA((LPSTR)client->context);
	if (!vcm || (vcm == INVALID_HANDLE_VALUE))
		goto fail;

	rdpdr = rdpdr_server_context_new(vcm);
	if (!rdpdr)
		goto fail;
	rdpdr->rdpcontext = client->context;
	rdpdr->OnDriveOpenFileComplete = test_open_file_complete;
	if (rdpdr->Start(rdpdr) != CHANNEL_RC_OK)
		goto fail;
	started = TRUE;

	if (!wait_for_packet(vcm, &state, PAKID_CORE_SERVER_ANNOUNCE, packet, &length))
		goto fail;
	if (!send_client_announce(client) || !send_client_name(client))
		goto fail;
	if (!wait_for_packet(vcm, &state, PAKID_CORE_SERVER_CAPABILITY, packet, &length))
		goto fail;
	if (!wait_for_packet(vcm, &state, PAKID_CORE_CLIENTID_CONFIRM, packet, &length))
		goto fail;
	if (!send_client_caps(client) || !send_device_announce(client))
		goto fail;
	if (!wait_for_packet(vcm, &state, PAKID_CORE_DEVICE_REPLY, packet, &length))
		goto fail;
	if (!wait_for_packet(vcm, &state, PAKID_CORE_DEVICE_REPLY, packet, &length))
		goto fail;

	/* A completion matching both the completion and device IDs is accepted. */
	if (!issue_open_file(vcm, rdpdr, &state, &completionId))
		goto fail;
	if (!send_io_completion(client, TEST_RDPDR_DEVICE_ID, completionId))
		goto fail;
	if (WaitForSingleObject(state.openEvent, 5000) != WAIT_OBJECT_0)
	{
		(void)fprintf(stderr, "valid RDPDR completion was not accepted\n");
		goto fail;
	}
	if ((state.openCalls != 1) || (state.openDeviceId != TEST_RDPDR_DEVICE_ID) ||
	    (state.openFileId != 42) || (state.openStatus != STATUS_SUCCESS))
	{
		(void)fprintf(stderr, "valid RDPDR completion callback contents mismatch\n");
		goto fail;
	}

	/* [MS-RDPEFS] 2.2.1.5 requires both IDs to match the corresponding request.
	 * Section 3.1.5.2 requires the channel to be terminated for unknown
	 * completion IDs or device IDs that were never announced. */
	if (!issue_open_file(vcm, rdpdr, &state, &completionId))
		goto fail;
	(void)ResetEvent(state.openEvent);

	UINT32 badDeviceId = TEST_RDPDR_OTHER_DEVICE_ID;
	UINT32 badCompletionId = completionId;
	const char* caseName = "mismatched device";
	switch (testCase)
	{
		case 0:
			break;
		case 1:
			badDeviceId = TEST_RDPDR_DEVICE_ID;
			badCompletionId = completionId + 1000;
			caseName = "unknown completion";
			break;
		default:
			badDeviceId = TEST_RDPDR_UNANNOUNCED_DEVICE_ID;
			caseName = "unannounced device";
			break;
	}

	if (!send_io_completion(client, badDeviceId, badCompletionId))
		goto fail;
	if (WaitForSingleObject(client->context->channelErrorEvent, 5000) != WAIT_OBJECT_0)
	{
		(void)fprintf(stderr, "%s RDPDR completion did not fail the channel\n", caseName);
		goto fail;
	}
	if (state.openCalls != 1)
	{
		(void)fprintf(stderr, "%s RDPDR completion completed the IRP\n", caseName);
		goto fail;
	}

	rc = TRUE;
fail:
	if (rdpdr)
	{
		if (started && rdpdr->Stop)
			rdpdr->Stop(rdpdr);
		rdpdr_server_context_free(rdpdr);
	}
	if (vcm != INVALID_HANDLE_VALUE)
		WTSCloseServer(vcm);
	if (client)
	{
		if (client->context)
			freerdp_peer_context_free(client);
		free(client);
	}
	if (state.openEvent)
		CloseHandle(state.openEvent);
	DeleteCriticalSection(&state.packetLock);
	return rc;
}

int TestRdpdrServerCompletion(WINPR_ATTR_UNUSED int argc, WINPR_ATTR_UNUSED char* argv[])
{
	if (!WTSRegisterWtsApiFunctionTable(FreeRDP_InitWtsApi()))
		return -1;
	for (UINT32 testCase = 0; testCase < 3; testCase++)
	{
		if (!test_rdpdr_completion_validation(testCase))
			return -1;
	}
	return 0;
}
