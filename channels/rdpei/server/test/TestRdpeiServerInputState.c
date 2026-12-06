/**
 * FreeRDP: A Remote Desktop Protocol Implementation
 * RDPEI server input sequencing regression test
 *
 * Copyright 2026 caomengxuan666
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

#include <winpr/crt.h>
#include <winpr/wtsapi.h>

#include <freerdp/channels/channels.h>
#include <freerdp/channels/drdynvc.h>
#include <freerdp/constants.h>
#include <freerdp/peer.h>
#include <freerdp/server/rdpei.h>

#include "../../rdpei_common.h"
#include "../../../../libfreerdp/core/mcs.h"
#include "../../../../libfreerdp/core/rdp.h"

#define TEST_DRDYNVC_CHANNEL_ID 1004

typedef struct
{
	freerdp_peer* client;
	HANDLE vcm;
	RdpeiServerContext* rdpei;
	UINT32 channelId;
	UINT32 readyCalls;
	UINT32 touchCalls;
	UINT32 penCalls;
	UINT32 releaseCalls;
} RdpeiServerTestFixture;

static UINT test_client_ready(RdpeiServerContext* context)
{
	RdpeiServerTestFixture* fixture = context->user_data;
	fixture->readyCalls++;
	return CHANNEL_RC_OK;
}

static UINT test_touch_event(RdpeiServerContext* context, const RDPINPUT_TOUCH_EVENT* touchEvent)
{
	RdpeiServerTestFixture* fixture = context->user_data;
	WINPR_ASSERT(touchEvent);
	WINPR_ASSERT(touchEvent->frameCount == 1);
	WINPR_ASSERT(touchEvent->frames[0].contactCount == 1);

	fixture->touchCalls++;
	return CHANNEL_RC_OK;
}

static UINT test_pen_event(RdpeiServerContext* context, const RDPINPUT_PEN_EVENT* penEvent)
{
	RdpeiServerTestFixture* fixture = context->user_data;
	WINPR_ASSERT(penEvent);
	WINPR_ASSERT(penEvent->frameCount == 1);
	WINPR_ASSERT(penEvent->frames[0].contactCount == 1);

	fixture->penCalls++;
	return CHANNEL_RC_OK;
}

static UINT test_touch_released(RdpeiServerContext* context, BYTE contactId)
{
	RdpeiServerTestFixture* fixture = context->user_data;
	WINPR_ASSERT(contactId == 0);

	fixture->releaseCalls++;
	return CHANNEL_RC_OK;
}

static BOOL test_channel_id_assigned(RdpeiServerContext* context, UINT32 channelId)
{
	RdpeiServerTestFixture* fixture = context->user_data;
	fixture->channelId = channelId;
	return TRUE;
}

static void test_fixture_free(RdpeiServerTestFixture* fixture)
{
	if (!fixture)
		return;

	if (fixture->rdpei)
		rdpei_server_context_free(fixture->rdpei);
	if (fixture->vcm && (fixture->vcm != INVALID_HANDLE_VALUE))
		WTSCloseServer(fixture->vcm);
	if (fixture->client)
	{
		if (fixture->client->context)
			freerdp_peer_context_free(fixture->client);
		free(fixture->client);
	}
	ZeroMemory(fixture, sizeof(*fixture));
}

static BOOL test_receive_drdynvc(RdpeiServerTestFixture* fixture, const BYTE* data, size_t size)
{
	WINPR_ASSERT(size <= UINT32_MAX);
	return fixture->client->ReceiveChannelData(fixture->client, TEST_DRDYNVC_CHANNEL_ID, data,
	                                           (UINT32)size, CHANNEL_FLAG_FIRST | CHANNEL_FLAG_LAST,
	                                           (UINT32)size);
}

static BOOL test_fixture_new(RdpeiServerTestFixture* fixture)
{
	ZeroMemory(fixture, sizeof(*fixture));

	fixture->client = calloc(1, sizeof(freerdp_peer));
	if (!fixture->client)
		return FALSE;

	fixture->client->ContextSize = sizeof(rdpContext);
	if (!freerdp_peer_context_new(fixture->client))
		goto fail;

	rdpMcs* mcs = fixture->client->context->rdp->mcs;
	mcs->channelCount = 1;
	(void)strncpy(mcs->channels[0].Name, DRDYNVC_SVC_CHANNEL_NAME, CHANNEL_NAME_LEN);
	mcs->channels[0].ChannelId = TEST_DRDYNVC_CHANNEL_ID;
	mcs->channels[0].joined = TRUE;

	fixture->vcm = WTSOpenServerA((LPSTR)fixture->client->context);
	if (!fixture->vcm || (fixture->vcm == INVALID_HANDLE_VALUE))
		goto fail;
	if (!WTSVirtualChannelManagerOpen(fixture->vcm))
		goto fail;

	/* DYNVC_CAPS_RSP, moves the drdynvc channel to DRDYNVC_STATE_READY. */
	const BYTE capsRsp[] = { 0x50, 0x00, 0x01, 0x00 };
	if (!test_receive_drdynvc(fixture, capsRsp, sizeof(capsRsp)))
		goto fail;

	fixture->rdpei = rdpei_server_context_new(fixture->vcm);
	if (!fixture->rdpei)
		goto fail;

	fixture->rdpei->user_data = fixture;
	fixture->rdpei->onClientReady = test_client_ready;
	fixture->rdpei->onTouchEvent = test_touch_event;
	fixture->rdpei->onPenEvent = test_pen_event;
	fixture->rdpei->onTouchReleased = test_touch_released;
	fixture->rdpei->onChannelIdAssigned = test_channel_id_assigned;

	if (rdpei_server_init(fixture->rdpei) != CHANNEL_RC_OK)
		goto fail;
	if (!fixture->channelId || (fixture->channelId > UINT8_MAX))
		goto fail;

	/* DYNVC_CREATE_RSP for the RDPEI channel, HRESULT 0. */
	const BYTE createRsp[] = { 0x10, (BYTE)fixture->channelId, 0x00, 0x00, 0x00, 0x00 };
	if (!test_receive_drdynvc(fixture, createRsp, sizeof(createRsp)))
		goto fail;

	return TRUE;

fail:
	test_fixture_free(fixture);
	return FALSE;
}

static BOOL test_handle_client_pdu(RdpeiServerTestFixture* fixture)
{
	UINT error = rdpei_server_handle_messages(fixture->rdpei);
	if (error != CHANNEL_RC_OK)
		return FALSE;
	error = rdpei_server_handle_messages(fixture->rdpei);
	return error == CHANNEL_RC_OK;
}

static BOOL test_send_input_pdu(RdpeiServerTestFixture* fixture, UINT16 eventId, const BYTE* body,
                                size_t bodySize)
{
	BYTE pdu[128] = WINPR_C_ARRAY_INIT;
	BYTE dynvcPdu[sizeof(pdu) + 2] = WINPR_C_ARRAY_INIT;
	const UINT32 pduLength = WINPR_ASSERTING_INT_CAST(UINT32, RDPINPUT_HEADER_LENGTH + bodySize);

	if (bodySize > sizeof(pdu) - RDPINPUT_HEADER_LENGTH)
		return FALSE;

	pdu[0] = (BYTE)(eventId & 0xff);
	pdu[1] = (BYTE)(eventId >> 8);
	pdu[2] = (BYTE)(pduLength & 0xff);
	pdu[3] = (BYTE)((pduLength >> 8) & 0xff);
	pdu[4] = (BYTE)((pduLength >> 16) & 0xff);
	pdu[5] = (BYTE)((pduLength >> 24) & 0xff);
	if (bodySize)
		CopyMemory(&pdu[RDPINPUT_HEADER_LENGTH], body, bodySize);

	/* DYNVC_DATA with a one byte ChannelId. */
	dynvcPdu[0] = 0x30;
	dynvcPdu[1] = (BYTE)fixture->channelId;
	CopyMemory(&dynvcPdu[2], pdu, pduLength);

	if (!test_receive_drdynvc(fixture, dynvcPdu, pduLength + 2))
		return FALSE;
	return test_handle_client_pdu(fixture);
}

static BOOL test_send_cs_ready(RdpeiServerTestFixture* fixture)
{
	const BYTE body[] = { 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x03, 0x00, 0x0a, 0x00 };
	return test_send_input_pdu(fixture, EVENTID_CS_READY, body, sizeof(body));
}

/* One frame with one contact. All variable-length integers use their shortest
 * encoding; x and y are both 100 and contactFlags are DOWN|INRANGE|INCONTACT. */
static BOOL test_send_touch(RdpeiServerTestFixture* fixture)
{
	const BYTE body[] = { 0x00, 0x01, 0x01, 0x00, 0x00, 0x00, 0x40, 0x64, 0x40, 0x64, 0x19 };
	return test_send_input_pdu(fixture, EVENTID_TOUCH, body, sizeof(body));
}

static BOOL test_send_pen(RdpeiServerTestFixture* fixture)
{
	const BYTE body[] = { 0x00, 0x01, 0x01, 0x00, 0x00, 0x00, 0x40, 0x64, 0x40, 0x64, 0x19 };
	return test_send_input_pdu(fixture, EVENTID_PEN, body, sizeof(body));
}

static BOOL test_send_dismiss_hovering(RdpeiServerTestFixture* fixture)
{
	const BYTE body[] = { 0x00 };
	return test_send_input_pdu(fixture, EVENTID_DISMISS_HOVERING_CONTACT, body, sizeof(body));
}

static BOOL test_input_before_client_ready_is_ignored(void)
{
	RdpeiServerTestFixture fixture = WINPR_C_ARRAY_INIT;
	BOOL rc = FALSE;

	if (!test_fixture_new(&fixture))
		return FALSE;

	if (rdpei_server_send_sc_ready(fixture.rdpei, RDPINPUT_PROTOCOL_V300, 0) != CHANNEL_RC_OK)
	{
		(void)fprintf(stderr, "sending SC_READY failed\n");
		goto fail;
	}

	if (!test_send_touch(&fixture) || !test_send_pen(&fixture) ||
	    !test_send_dismiss_hovering(&fixture))
	{
		(void)fprintf(stderr, "injecting pre-ready input failed\n");
		goto fail;
	}

	if ((fixture.touchCalls != 0) || (fixture.penCalls != 0) || (fixture.releaseCalls != 0))
	{
		(void)fprintf(stderr,
		              "input before CS_READY was dispatched: touch=%" PRIu32 " pen=%" PRIu32
		              " release=%" PRIu32 "\n",
		              fixture.touchCalls, fixture.penCalls, fixture.releaseCalls);
		goto fail;
	}

	if (!test_send_cs_ready(&fixture) || (fixture.readyCalls != 1))
	{
		(void)fprintf(stderr, "CS_READY was not accepted\n");
		goto fail;
	}

	if (!test_send_touch(&fixture) || (fixture.touchCalls != 1))
	{
		(void)fprintf(stderr, "touch after CS_READY was not dispatched\n");
		goto fail;
	}
	if (!test_send_pen(&fixture) || (fixture.penCalls != 1))
	{
		(void)fprintf(stderr, "pen after CS_READY was not dispatched\n");
		goto fail;
	}
	if (!test_send_dismiss_hovering(&fixture) || (fixture.releaseCalls != 1))
	{
		(void)fprintf(stderr, "dismiss after CS_READY was not dispatched\n");
		goto fail;
	}

	rc = TRUE;
fail:
	test_fixture_free(&fixture);
	return rc;
}

int TestRdpeiServerInputState(WINPR_ATTR_UNUSED int argc, WINPR_ATTR_UNUSED char* argv[])
{
	if (!WTSRegisterWtsApiFunctionTable(FreeRDP_InitWtsApi()))
		return -1;
	if (!test_input_before_client_ready_is_ignored())
		return -1;
	return 0;
}
