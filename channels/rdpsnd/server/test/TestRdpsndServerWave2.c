/**
 * FreeRDP: A Remote Desktop Protocol Implementation
 * Server Audio Virtual Channel wave2 wire format test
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

#include <winpr/crt.h>
#include <winpr/stream.h>
#include <winpr/wtsapi.h>

#include <freerdp/channels/channels.h>
#include <freerdp/constants.h>
#include <freerdp/peer.h>
#include <freerdp/server/rdpsnd.h>

#include "../../common/rdpsnd_common.h"
#include "../../../../libfreerdp/core/mcs.h"
#include "../../../../libfreerdp/core/rdp.h"

#define TEST_RDPSND_CHANNEL_ID 1005
#define TEST_CAPTURE_SIZE 4096

typedef struct
{
	freerdp_peer* client;
	HANDLE vcm;
	RdpsndServerContext* rdpsnd;
	BOOL activated;
	UINT selectError;
	BYTE capture[TEST_CAPTURE_SIZE];
	size_t captureSize;
} RdpsndServerTestFixture;

static RdpsndServerTestFixture* g_fixture = nullptr;

WINPR_ATTR_NODISCARD
static BOOL test_send_channel_data(freerdp_peer* peer, UINT16 channelId, const BYTE* data,
                                   size_t size)
{
	RdpsndServerTestFixture* fixture = g_fixture;
	if (!fixture || (peer != fixture->client))
		return FALSE;

	if (channelId != TEST_RDPSND_CHANNEL_ID)
		return TRUE;

	if (size > sizeof(fixture->capture) - fixture->captureSize)
		return FALSE;

	CopyMemory(fixture->capture + fixture->captureSize, data, size);
	fixture->captureSize += size;
	return TRUE;
}

static void test_capture_reset(RdpsndServerTestFixture* fixture)
{
	fixture->captureSize = 0;
}

WINPR_ATTR_NODISCARD
static BOOL test_drain_server(RdpsndServerTestFixture* fixture)
{
	return WTSVirtualChannelManagerCheckFileDescriptorEx(fixture->vcm, FALSE);
}

static void test_rdpsnd_activated(RdpsndServerContext* context)
{
	WINPR_ASSERT(context);
	WINPR_ASSERT(context->SelectFormat);

	RdpsndServerTestFixture* fixture = (RdpsndServerTestFixture*)context->data;
	fixture->selectError = context->SelectFormat(context, 0);
	fixture->activated = TRUE;
}

static void test_fixture_free(RdpsndServerTestFixture* fixture)
{
	if (!fixture)
		return;

	if (fixture->rdpsnd)
		rdpsnd_server_context_free(fixture->rdpsnd);
	if (fixture->vcm && (fixture->vcm != INVALID_HANDLE_VALUE))
		WTSCloseServer(fixture->vcm);
	if (fixture->client)
	{
		freerdp_peer_context_free(fixture->client);
		free(fixture->client);
	}
	g_fixture = nullptr;
	ZeroMemory(fixture, sizeof(*fixture));
}

WINPR_ATTR_NODISCARD
static BOOL test_fixture_new(RdpsndServerTestFixture* fixture, const AUDIO_FORMAT* format)
{
	ZeroMemory(fixture, sizeof(*fixture));

	fixture->client = (freerdp_peer*)calloc(1, sizeof(freerdp_peer));
	if (!fixture->client)
		return FALSE;

	g_fixture = fixture;
	fixture->client->ContextSize = sizeof(rdpContext);
	if (!freerdp_peer_context_new(fixture->client))
		goto fail;
	fixture->client->SendChannelData = test_send_channel_data;

	rdpMcs* mcs = fixture->client->context->rdp->mcs;
	mcs->channelCount = 1;
	(void)strncpy(mcs->channels[0].Name, RDPSND_CHANNEL_NAME, CHANNEL_NAME_LEN);
	mcs->channels[0].ChannelId = TEST_RDPSND_CHANNEL_ID;
	mcs->channels[0].joined = TRUE;

	fixture->vcm = WTSOpenServerA((LPSTR)fixture->client->context);
	if (!fixture->vcm || (fixture->vcm == INVALID_HANDLE_VALUE))
		goto fail;
	if (!WTSVirtualChannelManagerOpen(fixture->vcm))
		goto fail;

	fixture->rdpsnd = rdpsnd_server_context_new(fixture->vcm);
	if (!fixture->rdpsnd)
		goto fail;

	fixture->rdpsnd->data = fixture;
	fixture->rdpsnd->Activated = test_rdpsnd_activated;
	fixture->rdpsnd->latency = 1;
	fixture->rdpsnd->server_formats = audio_formats_new(1);
	if (!fixture->rdpsnd->server_formats)
		goto fail;
	if (!audio_format_copy(format, fixture->rdpsnd->server_formats))
		goto fail;
	fixture->rdpsnd->num_server_formats = 1;
	fixture->rdpsnd->src_format = fixture->rdpsnd->server_formats;

	if (fixture->rdpsnd->Initialize(fixture->rdpsnd, FALSE) != CHANNEL_RC_OK)
		goto fail;
	if (!test_drain_server(fixture))
		goto fail;

	return TRUE;

fail:
	test_fixture_free(fixture);
	g_fixture = nullptr;
	return FALSE;
}

WINPR_ATTR_NODISCARD
static BOOL test_handle_client_pdu(RdpsndServerTestFixture* fixture)
{
	UINT error = rdpsnd_server_handle_messages(fixture->rdpsnd);
	if (error != CHANNEL_RC_OK)
		return FALSE;
	error = rdpsnd_server_handle_messages(fixture->rdpsnd);
	return error == CHANNEL_RC_OK;
}

WINPR_ATTR_NODISCARD
static BOOL test_recv_pdu(RdpsndServerTestFixture* fixture, wStream* s)
{
	const size_t size = Stream_GetPosition(s);
	WINPR_ASSERT(size <= UINT32_MAX);
	if (!fixture->client->ReceiveChannelData(fixture->client, TEST_RDPSND_CHANNEL_ID,
	                                         Stream_Buffer(s), (UINT32)size,
	                                         CHANNEL_FLAG_FIRST | CHANNEL_FLAG_LAST, (UINT32)size))
		return FALSE;
	return test_handle_client_pdu(fixture);
}

WINPR_ATTR_NODISCARD
static BOOL test_send_client_formats(RdpsndServerTestFixture* fixture, const AUDIO_FORMAT* format)
{
	BYTE buffer[128] = WINPR_C_ARRAY_INIT;
	wStream staticStream = WINPR_C_ARRAY_INIT;
	wStream* s = Stream_StaticInit(&staticStream, buffer, sizeof(buffer));

	Stream_Write_UINT8(s, SNDC_FORMATS);
	Stream_Write_UINT8(s, 0);
	Stream_Write_UINT16(s, 20 + 18 + format->cbSize);
	Stream_Write_UINT32(s, TSSNDCAPS_ALIVE | TSSNDCAPS_VOLUME);
	Stream_Write_UINT32(s, 0);
	Stream_Write_UINT32(s, 0);
	Stream_Write_UINT16(s, 0);
	Stream_Write_UINT16(s, 1);
	Stream_Write_UINT8(s, 0);
	Stream_Write_UINT16(s, CHANNEL_VERSION_WIN_8);
	Stream_Write_UINT8(s, 0);
	if (!audio_format_write(s, format))
		return FALSE;

	return test_recv_pdu(fixture, s);
}

WINPR_ATTR_NODISCARD
static BOOL test_send_quality_mode(RdpsndServerTestFixture* fixture)
{
	BYTE buffer[8] = WINPR_C_ARRAY_INIT;
	wStream staticStream = WINPR_C_ARRAY_INIT;
	wStream* s = Stream_StaticInit(&staticStream, buffer, sizeof(buffer));

	Stream_Write_UINT8(s, SNDC_QUALITYMODE);
	Stream_Write_UINT8(s, 0);
	Stream_Write_UINT16(s, 4);
	Stream_Write_UINT16(s, HIGH_QUALITY);
	Stream_Write_UINT16(s, 0);

	return test_recv_pdu(fixture, s);
}

WINPR_ATTR_NODISCARD
static UINT16 test_read_uint16(const BYTE* data)
{
	return (UINT16)(data[0] | ((UINT16)data[1] << 8));
}

WINPR_ATTR_NODISCARD
static BOOL test_wave2_case(const AUDIO_FORMAT* format, const void* sample, size_t sampleSize)
{
	RdpsndServerTestFixture fixture = WINPR_C_ARRAY_INIT;
	BOOL rc = FALSE;
	BYTE initialBlock = 0;

	if (!test_fixture_new(&fixture, format))
		return FALSE;

	/* SERVER_AUDIO_VERSION_AND_FORMATS: 4 byte RDPSND header, 20 byte fixed body,
	 * one 18 byte AUDIO_FORMAT without extra data. */
	if (fixture.captureSize != 42)
	{
		(void)fprintf(stderr, "unexpected formats PDU size %" PRIuz "\n", fixture.captureSize);
		goto fail;
	}
	if ((fixture.capture[0] != SNDC_FORMATS) || (test_read_uint16(&fixture.capture[2]) != 38))
	{
		(void)fprintf(stderr, "unexpected formats PDU header\n");
		goto fail;
	}
	initialBlock = fixture.capture[20];
	test_capture_reset(&fixture);

	if (!test_send_client_formats(&fixture, format) || !test_send_quality_mode(&fixture))
	{
		(void)fprintf(stderr, "client negotiation failed\n");
		goto fail;
	}
	if (!fixture.activated || (fixture.selectError != CHANNEL_RC_OK))
	{
		(void)fprintf(stderr, "server was not activated, select error %" PRIu32 "\n",
		              fixture.selectError);
		goto fail;
	}

	if (fixture.rdpsnd->SendSamples(fixture.rdpsnd, sample, 1, 1234) != CHANNEL_RC_OK)
	{
		(void)fprintf(stderr, "SendSamples failed\n");
		goto fail;
	}
	if (!test_drain_server(&fixture))
	{
		(void)fprintf(stderr, "draining wave2 failed\n");
		goto fail;
	}

	if (fixture.captureSize < 16)
	{
		(void)fprintf(stderr, "short wave2 capture %" PRIuz "\n", fixture.captureSize);
		goto fail;
	}
	if (fixture.capture[0] != SNDC_WAVE2)
	{
		(void)fprintf(stderr, "unexpected wave2 type %" PRIu8 "\n", fixture.capture[0]);
		goto fail;
	}

	const UINT16 bodySize = test_read_uint16(&fixture.capture[2]);
	const size_t payloadSize = bodySize - 12;
	if (fixture.captureSize != (size_t)bodySize + 4)
	{
		(void)fprintf(stderr, "wave2 body size %" PRIu16 " does not match capture %" PRIuz "\n",
		              bodySize, fixture.captureSize);
		goto fail;
	}
	if (test_read_uint16(&fixture.capture[4]) != 1234)
	{
		(void)fprintf(stderr, "wave2 timestamp mismatch\n");
		goto fail;
	}
	if (test_read_uint16(&fixture.capture[6]) != 0)
	{
		(void)fprintf(stderr, "wave2 format mismatch\n");
		goto fail;
	}

	const BYTE expectedBlock = (BYTE)(initialBlock + 1);
	if (fixture.capture[8] != expectedBlock)
	{
		(void)fprintf(stderr,
		              "wave2 block %" PRIu8 " is not initial %" PRIu8 " plus one (%" PRIu8 ")\n",
		              fixture.capture[8], initialBlock, expectedBlock);
		goto fail;
	}

	size_t alignedSampleSize = sampleSize;
	const size_t align = alignedSampleSize % format->nBlockAlign;
	if (align)
		alignedSampleSize += format->nBlockAlign - align;
	if (payloadSize != alignedSampleSize)
	{
		(void)fprintf(stderr, "wave2 payload size %" PRIuz ", expected %" PRIuz "\n", payloadSize,
		              alignedSampleSize);
		goto fail;
	}
	const BYTE* data = &fixture.capture[16];
	if (memcmp(data, sample, sampleSize) != 0)
	{
		(void)fprintf(stderr, "wave2 payload data mismatch\n");
		goto fail;
	}

	rc = TRUE;
fail:
	test_fixture_free(&fixture);
	return rc;
}

int TestRdpsndServerWave2(WINPR_ATTR_UNUSED int argc, WINPR_ATTR_UNUSED char* argv[])
{
	if (!WTSRegisterWtsApiFunctionTable(FreeRDP_InitWtsApi()))
		return -1;

	static const AUDIO_FORMAT pcm8 = { WAVE_FORMAT_PCM, 2, 1000, 4000, 4, 8, 0, nullptr };
	static const BYTE pcm8Sample[2] = { 0x23, 0x42 };
	if (!test_wave2_case(&pcm8, pcm8Sample, sizeof(pcm8Sample)))
		return -1;

	static const AUDIO_FORMAT pcm16 = { WAVE_FORMAT_PCM, 2, 1000, 4000, 4, 16, 0, nullptr };
	static const INT16 pcm16Sample[4] = { 12, 34 };
	if (!test_wave2_case(&pcm16, pcm16Sample, ARRAYSIZE(pcm16Sample)))
		return -1;

	return 0;
}
