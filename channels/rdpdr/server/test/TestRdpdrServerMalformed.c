/**
 * FreeRDP: A Remote Desktop Protocol Implementation
 * RDPDR server channel malformed completion regression test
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
#define TEST_RDPDR_MAX_PACKETS 32
#define TEST_RDPDR_MAX_PACKET_SIZE 512

typedef struct
{
	BYTE packets[TEST_RDPDR_MAX_PACKETS][TEST_RDPDR_MAX_PACKET_SIZE];
	size_t packetLength[TEST_RDPDR_MAX_PACKETS];
	size_t packetCount;
	size_t packetCursor;
	CRITICAL_SECTION packetLock;
	UINT32 callbackCalls;
} TEST_RDPDR_STATE;

typedef struct
{
	TEST_RDPDR_STATE state;
	freerdp_peer* client;
	HANDLE vcm;
	RdpdrServerContext* rdpdr;
	BOOL contextCreated;
	BOOL started;
	BOOL lockInitialized;
} TEST_RDPDR_PEER;

typedef UINT (*TEST_RDPDR_ACTION)(RdpdrServerContext* rdpdr, TEST_RDPDR_STATE* state);

typedef struct
{
	const char* name;
	TEST_RDPDR_ACTION action;
	UINT32 firstMajorFunction;
} TEST_RDPDR_INITIAL_CASE;

typedef struct
{
	const char* name;
	TEST_RDPDR_ACTION action;
	UINT32 secondMajorFunction;
} TEST_RDPDR_SECOND_CASE;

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

static BOOL wait_for_io_request(HANDLE vcm, TEST_RDPDR_STATE* state, UINT32 majorFunction,
                                UINT32* completionId)
{
	BYTE packet[TEST_RDPDR_MAX_PACKET_SIZE] = WINPR_C_ARRAY_INIT;
	size_t length = 0;

	WINPR_ASSERT(completionId);
	if (!wait_for_packet(vcm, state, PAKID_CORE_DEVICE_IOREQUEST, packet, &length))
		return FALSE;
	if ((length < 24) || (read_u32(packet + 4) != TEST_RDPDR_DEVICE_ID) ||
	    (read_u32(packet + 16) != majorFunction))
		return FALSE;

	*completionId = read_u32(packet + 12);
	return TRUE;
}

static BOOL recv_pdu(freerdp_peer* client, const BYTE* data, size_t size)
{
	WINPR_ASSERT(client);
	WINPR_ASSERT(client->ReceiveChannelData);
	return client->ReceiveChannelData(client, TEST_RDPDR_CHANNEL_ID, data, size,
	                                  CHANNEL_FLAG_FIRST | CHANNEL_FLAG_LAST, size);
}

static void count_callback(TEST_RDPDR_STATE* state)
{
	WINPR_ASSERT(state);
	EnterCriticalSection(&state->packetLock);
	state->callbackCalls++;
	LeaveCriticalSection(&state->packetLock);
}

static UINT32 callback_count(TEST_RDPDR_STATE* state)
{
	UINT32 count = 0;
	WINPR_ASSERT(state);
	EnterCriticalSection(&state->packetLock);
	count = state->callbackCalls;
	LeaveCriticalSection(&state->packetLock);
	return count;
}

static void test_status_complete(WINPR_ATTR_UNUSED RdpdrServerContext* context, void* callbackData,
                                 UINT32 ioStatus)
{
	WINPR_UNUSED(ioStatus);
	count_callback(callbackData);
}

static void test_query_directory_complete(WINPR_ATTR_UNUSED RdpdrServerContext* context,
                                          void* callbackData, UINT32 ioStatus,
                                          FILE_DIRECTORY_INFORMATION* fdi)
{
	WINPR_UNUSED(ioStatus);
	WINPR_UNUSED(fdi);
	count_callback(callbackData);
}

static void test_open_file_complete(WINPR_ATTR_UNUSED RdpdrServerContext* context,
                                    void* callbackData, UINT32 ioStatus, UINT32 deviceId,
                                    UINT32 fileId)
{
	WINPR_UNUSED(ioStatus);
	WINPR_UNUSED(deviceId);
	WINPR_UNUSED(fileId);
	count_callback(callbackData);
}

static void test_read_file_complete(WINPR_ATTR_UNUSED RdpdrServerContext* context,
                                    void* callbackData, UINT32 ioStatus, const char* buffer,
                                    UINT32 length)
{
	WINPR_UNUSED(ioStatus);
	WINPR_UNUSED(buffer);
	WINPR_UNUSED(length);
	count_callback(callbackData);
}

static void test_write_file_complete(WINPR_ATTR_UNUSED RdpdrServerContext* context,
                                     void* callbackData, UINT32 ioStatus, UINT32 bytesWritten)
{
	WINPR_UNUSED(ioStatus);
	WINPR_UNUSED(bytesWritten);
	count_callback(callbackData);
}

static void test_query_volume_complete(WINPR_ATTR_UNUSED RdpdrServerContext* context,
                                       void* callbackData, UINT32 ioStatus, UINT64 totalBytes,
                                       UINT64 availableBytes)
{
	WINPR_UNUSED(ioStatus);
	WINPR_UNUSED(totalBytes);
	WINPR_UNUSED(availableBytes);
	count_callback(callbackData);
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

static BOOL send_device_announce(freerdp_peer* client)
{
	BYTE pdu[64] = WINPR_C_ARRAY_INIT;
	size_t pos = write_header(pdu, PAKID_CORE_DEVICELIST_ANNOUNCE);
	write_u32(pdu + pos, 1);
	pos += 4;
	write_u32(pdu + pos, RDPDR_DTYP_FILESYSTEM);
	pos += 4;
	write_u32(pdu + pos, TEST_RDPDR_DEVICE_ID);
	pos += 4;
	pdu[pos++] = 'C';
	for (int i = 1; i < 8; i++)
		pdu[pos++] = 0;
	write_u32(pdu + pos, 0);
	pos += 4;
	return recv_pdu(client, pdu, pos);
}

static BOOL send_io_completion(freerdp_peer* client, UINT32 deviceId, UINT32 completionId,
                               UINT32 ioStatus, const BYTE* payload, size_t payloadLength)
{
	BYTE pdu[128] = WINPR_C_ARRAY_INIT;
	size_t pos = write_header(pdu, PAKID_CORE_DEVICE_IOCOMPLETION);
	write_u32(pdu + pos, deviceId);
	pos += 4;
	write_u32(pdu + pos, completionId);
	pos += 4;
	write_u32(pdu + pos, ioStatus);
	pos += 4;
	if (payloadLength > 0)
	{
		memcpy(pdu + pos, payload, payloadLength);
		pos += payloadLength;
	}
	return recv_pdu(client, pdu, pos);
}

static BOOL send_valid_create_completion(freerdp_peer* client, UINT32 completionId)
{
	BYTE payload[5] = WINPR_C_ARRAY_INIT;
	write_u32(payload, 42);
	payload[4] = FILE_OPENED;
	return send_io_completion(client, TEST_RDPDR_DEVICE_ID, completionId, STATUS_SUCCESS, payload,
	                          sizeof(payload));
}

static void test_peer_cleanup(TEST_RDPDR_PEER* peer)
{
	WINPR_ASSERT(peer);

	if (peer->rdpdr)
	{
		if (peer->started && peer->rdpdr->Stop)
			peer->rdpdr->Stop(peer->rdpdr);
		rdpdr_server_context_free(peer->rdpdr);
		peer->rdpdr = nullptr;
	}
	if (peer->vcm && (peer->vcm != INVALID_HANDLE_VALUE))
	{
		WTSCloseServer(peer->vcm);
		peer->vcm = INVALID_HANDLE_VALUE;
	}
	if (peer->client)
	{
		if (peer->contextCreated)
			freerdp_peer_context_free(peer->client);
		free(peer->client);
		peer->client = nullptr;
	}
	if (peer->lockInitialized)
	{
		DeleteCriticalSection(&peer->state.packetLock);
		peer->lockInitialized = FALSE;
	}
}

static BOOL test_peer_start(TEST_RDPDR_PEER* peer)
{
	WINPR_ASSERT(peer);

	*peer = (TEST_RDPDR_PEER){ .vcm = INVALID_HANDLE_VALUE };
	InitializeCriticalSection(&peer->state.packetLock);
	peer->lockInitialized = TRUE;

	peer->client = calloc(1, sizeof(freerdp_peer));
	if (!peer->client)
		goto fail;

	peer->client->ContextSize = sizeof(rdpContext);
	if (!freerdp_peer_context_new(peer->client))
		goto fail;
	peer->contextCreated = TRUE;
	peer->client->ContextExtra = &peer->state;
	peer->client->SendChannelData = test_send_channel_data;

	rdpMcs* mcs = peer->client->context->rdp->mcs;
	mcs->channelCount = 1;
	(void)strncpy(mcs->channels[0].Name, RDPDR_SVC_CHANNEL_NAME, CHANNEL_NAME_LEN);
	mcs->channels[0].ChannelId = TEST_RDPDR_CHANNEL_ID;
	mcs->channels[0].joined = TRUE;

	peer->vcm = WTSOpenServerA((LPSTR)peer->client->context);
	if (!peer->vcm || (peer->vcm == INVALID_HANDLE_VALUE))
		goto fail;

	peer->rdpdr = rdpdr_server_context_new(peer->vcm);
	if (!peer->rdpdr)
		goto fail;
	peer->rdpdr->rdpcontext = peer->client->context;
	peer->rdpdr->OnDriveCreateDirectoryComplete = test_status_complete;
	peer->rdpdr->OnDriveDeleteDirectoryComplete = test_status_complete;
	peer->rdpdr->OnDriveQueryDirectoryComplete = test_query_directory_complete;
	peer->rdpdr->OnDriveOpenFileComplete = test_open_file_complete;
	peer->rdpdr->OnDriveReadFileComplete = test_read_file_complete;
	peer->rdpdr->OnDriveWriteFileComplete = test_write_file_complete;
	peer->rdpdr->OnDriveCloseFileComplete = test_status_complete;
	peer->rdpdr->OnDriveDeleteFileComplete = test_status_complete;
	peer->rdpdr->OnDriveRenameFileComplete = test_status_complete;
	peer->rdpdr->OnDriveSetFileInformationComplete = test_status_complete;
	peer->rdpdr->OnDriveQueryVolumeInformationComplete = test_query_volume_complete;

	if (peer->rdpdr->Start(peer->rdpdr) != CHANNEL_RC_OK)
		goto fail;
	peer->started = TRUE;
	return TRUE;

fail:
	test_peer_cleanup(peer);
	return FALSE;
}

static BOOL test_peer_handshake(TEST_RDPDR_PEER* peer)
{
	BYTE packet[TEST_RDPDR_MAX_PACKET_SIZE] = WINPR_C_ARRAY_INIT;
	size_t length = 0;

	WINPR_ASSERT(peer);
	if (!wait_for_packet(peer->vcm, &peer->state, PAKID_CORE_SERVER_ANNOUNCE, packet, &length))
		return FALSE;
	if (!send_client_announce(peer->client) || !send_client_name(peer->client))
		return FALSE;
	if (!wait_for_packet(peer->vcm, &peer->state, PAKID_CORE_SERVER_CAPABILITY, packet, &length))
		return FALSE;
	if (!wait_for_packet(peer->vcm, &peer->state, PAKID_CORE_CLIENTID_CONFIRM, packet, &length))
		return FALSE;
	if (!send_client_caps(peer->client) || !send_device_announce(peer->client))
		return FALSE;
	return wait_for_packet(peer->vcm, &peer->state, PAKID_CORE_DEVICE_REPLY, packet, &length);
}

static UINT action_create_directory(RdpdrServerContext* rdpdr, TEST_RDPDR_STATE* state)
{
	return rdpdr->DriveCreateDirectory(rdpdr, state, TEST_RDPDR_DEVICE_ID, "test");
}

static UINT action_delete_directory(RdpdrServerContext* rdpdr, TEST_RDPDR_STATE* state)
{
	return rdpdr->DriveDeleteDirectory(rdpdr, state, TEST_RDPDR_DEVICE_ID, "test");
}

static UINT action_query_directory(RdpdrServerContext* rdpdr, TEST_RDPDR_STATE* state)
{
	return rdpdr->DriveQueryDirectory(rdpdr, state, TEST_RDPDR_DEVICE_ID, "test");
}

static UINT action_open_file(RdpdrServerContext* rdpdr, TEST_RDPDR_STATE* state)
{
	return rdpdr->DriveOpenFile(rdpdr, state, TEST_RDPDR_DEVICE_ID, "test", 0, FILE_OPEN);
}

static UINT action_read_file(RdpdrServerContext* rdpdr, TEST_RDPDR_STATE* state)
{
	return rdpdr->DriveReadFile(rdpdr, state, TEST_RDPDR_DEVICE_ID, 42, 8, 0);
}

static UINT action_write_file(RdpdrServerContext* rdpdr, TEST_RDPDR_STATE* state)
{
	return rdpdr->DriveWriteFile(rdpdr, state, TEST_RDPDR_DEVICE_ID, 42, "test", 4, 0);
}

static UINT action_close_file(RdpdrServerContext* rdpdr, TEST_RDPDR_STATE* state)
{
	return rdpdr->DriveCloseFile(rdpdr, state, TEST_RDPDR_DEVICE_ID, 42);
}

static UINT action_delete_file(RdpdrServerContext* rdpdr, TEST_RDPDR_STATE* state)
{
	return rdpdr->DriveDeleteFile(rdpdr, state, TEST_RDPDR_DEVICE_ID, "test");
}

static UINT action_rename_file(RdpdrServerContext* rdpdr, TEST_RDPDR_STATE* state)
{
	return rdpdr->DriveRenameFile(rdpdr, state, TEST_RDPDR_DEVICE_ID, "old", "new");
}

static UINT action_set_file_size(RdpdrServerContext* rdpdr, TEST_RDPDR_STATE* state)
{
	return rdpdr->DriveSetFileSize(rdpdr, state, TEST_RDPDR_DEVICE_ID, "test", 4096);
}

static UINT action_query_volume(RdpdrServerContext* rdpdr, TEST_RDPDR_STATE* state)
{
	return rdpdr->DriveQueryVolumeInformation(rdpdr, state, TEST_RDPDR_DEVICE_ID);
}

static BOOL wait_for_callback_count(TEST_RDPDR_STATE* state, UINT32 expected)
{
	for (int i = 0; i < 100; i++)
	{
		if (callback_count(state) == expected)
			return TRUE;
		Sleep(10);
	}
	return FALSE;
}

static BOOL check_malformed_completion(TEST_RDPDR_PEER* peer, const char* caseName)
{
	if (WaitForSingleObject(peer->client->context->channelErrorEvent, 5000) != WAIT_OBJECT_0)
	{
		(void)fprintf(stderr, "%s malformed completion did not fail the channel\n", caseName);
		return FALSE;
	}
	if (callback_count(&peer->state) != 0)
	{
		(void)fprintf(stderr, "%s malformed completion invoked a completion callback\n", caseName);
		return FALSE;
	}
	return TRUE;
}

static BOOL test_initial_malformed_ex(const TEST_RDPDR_INITIAL_CASE* testCase, BOOL lengthOnly,
                                      UINT32 length)
{
	BOOL rc = FALSE;
	TEST_RDPDR_PEER peer = WINPR_C_ARRAY_INIT;
	UINT32 completionId = 0;
	BYTE lengthPayload[4] = WINPR_C_ARRAY_INIT;
	const BYTE* payload = nullptr;
	size_t payloadLength = 0;

	if (lengthOnly)
	{
		write_u32(lengthPayload, length);
		payload = lengthPayload;
		payloadLength = sizeof(lengthPayload);
	}

	if (!test_peer_start(&peer) || !test_peer_handshake(&peer))
		goto fail;
	if (testCase->action(peer.rdpdr, &peer.state) != CHANNEL_RC_OK)
		goto fail;
	if (!wait_for_io_request(peer.vcm, &peer.state, testCase->firstMajorFunction, &completionId))
		goto fail;
	if (!send_io_completion(peer.client, TEST_RDPDR_DEVICE_ID, completionId, STATUS_SUCCESS,
	                        payload, payloadLength))
		goto fail;
	if (!check_malformed_completion(&peer, testCase->name))
		goto fail;

	rc = TRUE;
fail:
	test_peer_cleanup(&peer);
	return rc;
}

static BOOL test_initial_malformed(const TEST_RDPDR_INITIAL_CASE* testCase)
{
	return test_initial_malformed_ex(testCase, FALSE, 0);
}

static BOOL test_initial_length_malformed(const TEST_RDPDR_INITIAL_CASE* testCase, UINT32 length)
{
	return test_initial_malformed_ex(testCase, TRUE, length);
}

static BOOL test_valid_open_completion(void)
{
	BOOL rc = FALSE;
	TEST_RDPDR_PEER peer = WINPR_C_ARRAY_INIT;
	UINT32 completionId = 0;

	if (!test_peer_start(&peer) || !test_peer_handshake(&peer))
		goto fail;
	if (action_open_file(peer.rdpdr, &peer.state) != CHANNEL_RC_OK)
		goto fail;
	if (!wait_for_io_request(peer.vcm, &peer.state, IRP_MJ_CREATE, &completionId))
		goto fail;
	if (!send_valid_create_completion(peer.client, completionId))
		goto fail;
	if (!wait_for_callback_count(&peer.state, 1))
	{
		(void)fprintf(stderr, "valid open completion did not invoke the completion callback\n");
		goto fail;
	}

	rc = TRUE;
fail:
	test_peer_cleanup(&peer);
	return rc;
}

static BOOL test_second_malformed_ex(const TEST_RDPDR_SECOND_CASE* testCase, BOOL lengthOnly,
                                     UINT32 length)
{
	BOOL rc = FALSE;
	TEST_RDPDR_PEER peer = WINPR_C_ARRAY_INIT;
	UINT32 completionId = 0;
	BYTE lengthPayload[4] = WINPR_C_ARRAY_INIT;
	const BYTE* payload = nullptr;
	size_t payloadLength = 0;

	if (lengthOnly)
	{
		write_u32(lengthPayload, length);
		payload = lengthPayload;
		payloadLength = sizeof(lengthPayload);
	}

	if (!test_peer_start(&peer) || !test_peer_handshake(&peer))
		goto fail;
	if (testCase->action(peer.rdpdr, &peer.state) != CHANNEL_RC_OK)
		goto fail;
	if (!wait_for_io_request(peer.vcm, &peer.state, IRP_MJ_CREATE, &completionId))
		goto fail;
	if (!send_valid_create_completion(peer.client, completionId))
		goto fail;
	if (!wait_for_io_request(peer.vcm, &peer.state, testCase->secondMajorFunction, &completionId))
		goto fail;
	if (!send_io_completion(peer.client, TEST_RDPDR_DEVICE_ID, completionId, STATUS_SUCCESS,
	                        payload, payloadLength))
		goto fail;
	if (!check_malformed_completion(&peer, testCase->name))
		goto fail;

	rc = TRUE;
fail:
	test_peer_cleanup(&peer);
	return rc;
}

static BOOL test_second_malformed(const TEST_RDPDR_SECOND_CASE* testCase)
{
	return test_second_malformed_ex(testCase, FALSE, 0);
}

static BOOL test_second_length_malformed(const TEST_RDPDR_SECOND_CASE* testCase, UINT32 length)
{
	return test_second_malformed_ex(testCase, TRUE, length);
}

int TestRdpdrServerMalformed(WINPR_ATTR_UNUSED int argc, WINPR_ATTR_UNUSED char* argv[])
{
	const TEST_RDPDR_INITIAL_CASE initialCases[] = {
		{ "create directory open", action_create_directory, IRP_MJ_CREATE },
		{ "delete directory open", action_delete_directory, IRP_MJ_CREATE },
		{ "query directory open", action_query_directory, IRP_MJ_CREATE },
		{ "open file", action_open_file, IRP_MJ_CREATE },
		{ "read file", action_read_file, IRP_MJ_READ },
		{ "write file", action_write_file, IRP_MJ_WRITE },
		{ "close file", action_close_file, IRP_MJ_CLOSE },
		{ "delete file open", action_delete_file, IRP_MJ_CREATE },
		{ "rename file open", action_rename_file, IRP_MJ_CREATE },
		{ "set file size open", action_set_file_size, IRP_MJ_CREATE },
		{ "query volume open", action_query_volume, IRP_MJ_CREATE },
	};
	const TEST_RDPDR_SECOND_CASE secondCases[] = {
		{ "query directory result", action_query_directory, IRP_MJ_DIRECTORY_CONTROL },
		{ "rename file result", action_rename_file, IRP_MJ_SET_INFORMATION },
		{ "set file size result", action_set_file_size, IRP_MJ_SET_INFORMATION },
		{ "query volume result", action_query_volume, IRP_MJ_QUERY_VOLUME_INFORMATION },
	};

	if (!WTSRegisterWtsApiFunctionTable(FreeRDP_InitWtsApi()))
		return -1;

	if (!test_valid_open_completion())
		return -1;

	for (size_t i = 0; i < ARRAYSIZE(initialCases); i++)
	{
		if (!test_initial_malformed(&initialCases[i]))
			return -1;
	}
	for (size_t i = 0; i < ARRAYSIZE(secondCases); i++)
	{
		if (!test_second_malformed(&secondCases[i]))
			return -1;
	}

	const TEST_RDPDR_INITIAL_CASE readDataCase = { "read file short data", action_read_file,
		                                           IRP_MJ_READ };
	if (!test_initial_length_malformed(&readDataCase, 8))
		return -1;

	const TEST_RDPDR_SECOND_CASE queryPaddingCase = { "query directory missing padding",
		                                              action_query_directory,
		                                              IRP_MJ_DIRECTORY_CONTROL };
	if (!test_second_length_malformed(&queryPaddingCase, 0))
		return -1;

	const TEST_RDPDR_SECOND_CASE queryEntryCase = { "query directory malformed entry",
		                                            action_query_directory,
		                                            IRP_MJ_DIRECTORY_CONTROL };
	if (!test_second_length_malformed(&queryEntryCase, 1))
		return -1;

	const TEST_RDPDR_SECOND_CASE volumeDataCase = { "query volume short data", action_query_volume,
		                                            IRP_MJ_QUERY_VOLUME_INFORMATION };
	if (!test_second_length_malformed(&volumeDataCase, 32))
		return -1;
	return 0;
}
