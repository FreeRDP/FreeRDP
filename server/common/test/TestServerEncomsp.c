/**
 * FreeRDP: A Remote Desktop Protocol Implementation
 * ENCOMSP server channel regression test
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
#include <freerdp/server/encomsp.h>

#include "../../../libfreerdp/core/mcs.h"
#include "../../../libfreerdp/core/rdp.h"

#define TEST_ENCOMSP_CHANNEL_ID 1004

typedef struct
{
	HANDLE event;
	UINT32 calls;
	UINT16 flags;
	UINT32 participantId;
} TEST_ENCOMSP_CALLBACK;

static UINT test_change_participant_control_level(EncomspServerContext* context,
                                                  ENCOMSP_CHANGE_PARTICIPANT_CONTROL_LEVEL_PDU* pdu)
{
	WINPR_ASSERT(context);
	WINPR_ASSERT(pdu);

	TEST_ENCOMSP_CALLBACK* result = context->custom;
	WINPR_ASSERT(result);

	result->calls++;
	result->flags = pdu->Flags;
	result->participantId = pdu->ParticipantId;
	if (result->calls == 2)
		(void)SetEvent(result->event);
	return CHANNEL_RC_OK;
}

static BOOL recv_channel_data(freerdp_peer* client, const BYTE* data, size_t size, UINT32 flags,
                              size_t totalSize)
{
	WINPR_ASSERT(client);
	WINPR_ASSERT(client->ReceiveChannelData);
	return client->ReceiveChannelData(client, TEST_ENCOMSP_CHANNEL_ID, data, size, flags,
	                                  totalSize);
}

/* Feed two concatenated ChangeParticipantControlLevel PDUs through the real
 * static-channel receive path. */
static BOOL test_encomsp_server_receive(void)
{
	BOOL rc = FALSE;
	HANDLE vcm = INVALID_HANDLE_VALUE;
	EncomspServerContext* encomsp = nullptr;
	BOOL started = FALSE;
	TEST_ENCOMSP_CALLBACK result = WINPR_C_ARRAY_INIT;

	result.event = CreateEvent(nullptr, TRUE, FALSE, nullptr);
	if (!result.event)
		return FALSE;

	freerdp_peer* client = calloc(1, sizeof(freerdp_peer));
	if (!client)
		goto fail;

	client->ContextSize = sizeof(rdpContext);
	if (!freerdp_peer_context_new(client))
		goto fail;

	rdpMcs* mcs = client->context->rdp->mcs;
	mcs->channelCount = 1;
	(void)strncpy(mcs->channels[0].Name, ENCOMSP_SVC_CHANNEL_NAME, CHANNEL_NAME_LEN);
	mcs->channels[0].ChannelId = TEST_ENCOMSP_CHANNEL_ID;
	mcs->channels[0].joined = TRUE;

	vcm = WTSOpenServerA((LPSTR)client->context);
	if (!vcm || (vcm == INVALID_HANDLE_VALUE))
		goto fail;

	encomsp = encomsp_server_context_new(vcm);
	if (!encomsp)
		goto fail;

	encomsp->rdpcontext = client->context;
	encomsp->custom = &result;
	encomsp->ChangeParticipantControlLevel = test_change_participant_control_level;
	if (encomsp->Start(encomsp) != CHANNEL_RC_OK)
		goto fail;
	started = TRUE;

	/* Type 9, length 10. The first PDU uses flags 3 and ParticipantId
	 * 0x12345678, the concatenated second PDU uses flags 1 and ParticipantId
	 * 0x87654321. */
	const BYTE pdus[] = { 0x09, 0x00, 0x0a, 0x00, 0x03, 0x00, 0x78, 0x56, 0x34, 0x12,
		                  0x09, 0x00, 0x0a, 0x00, 0x01, 0x00, 0x21, 0x43, 0x65, 0x87 };
	if (!recv_channel_data(client, pdus, sizeof(pdus), CHANNEL_FLAG_FIRST | CHANNEL_FLAG_LAST,
	                       sizeof(pdus)))
		goto fail;

	if (WaitForSingleObject(result.event, 5000) != WAIT_OBJECT_0)
	{
		(void)fprintf(stderr, "ENCOMSP ChangeParticipantControlLevel was not dispatched\n");
		goto fail;
	}

	if ((result.calls != 2) || (result.flags != 1) || (result.participantId != 0x87654321))
	{
		(void)fprintf(stderr, "ENCOMSP callback contents mismatch\n");
		goto fail;
	}

	rc = TRUE;
fail:
	if (encomsp)
	{
		if (started && encomsp->Stop)
			encomsp->Stop(encomsp);
		encomsp_server_context_free(encomsp);
	}
	if (vcm != INVALID_HANDLE_VALUE)
		WTSCloseServer(vcm);
	if (client)
	{
		if (client->context)
			freerdp_peer_context_free(client);
		free(client);
	}
	if (result.event)
		CloseHandle(result.event);
	return rc;
}

int TestServerEncomsp(WINPR_ATTR_UNUSED int argc, WINPR_ATTR_UNUSED char* argv[])
{
	if (!WTSRegisterWtsApiFunctionTable(FreeRDP_InitWtsApi()))
		return -1;
	if (!test_encomsp_server_receive())
		return -1;
	return 0;
}
