/**
 * FreeRDP: A Remote Desktop Protocol Implementation
 * HTTP RD SimGateway channel reuse regression tests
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
#include <stdlib.h>
#include <string.h>

#include <winpr/crt.h>
#include <winpr/environment.h>
#include <winpr/sysinfo.h>

#include <freerdp/error.h>

#include "../connection.h"
#include "../gateway/gateway.h"
#include "../gateway/rdg_private.h"
#include "../gateway/websocket.h"
#include "../tcp.h"
#include "../utils.h"

#define CHANNEL_CREATE 0x08
#define CHANNEL_RESPONSE 0x09
#define DATA 0x0A
#define SERVICE_MESSAGE 0x0B
#define KEEPALIVE 0x0D
#define CLOSE_CHANNEL 0x10
#define CLOSE_RESPONSE 0x11

#define CHECK(cond)                                                          \
	do                                                                       \
	{                                                                        \
		if (!(cond))                                                         \
		{                                                                    \
			(void)fprintf(stderr, "%s:%d: %s\n", __func__, __LINE__, #cond); \
			goto fail;                                                       \
		}                                                                    \
	} while (0)

typedef struct
{
	UINT16 expected;
	BYTE reply[256];
	size_t length;
} GatewayStep;

typedef struct
{
	freerdp* instance;
	rdpGateway* gateway; /* owns rdg */
	rdpRdg* rdg;
	BIO_METHOD* methods;
	GatewayStep steps[12];
	size_t stepCount;
	size_t stepIndex;
	BYTE wire[8192];
	size_t wireLength;
	size_t parsed;
	BYTE incoming[8192];
	size_t incomingLength;
	size_t readOffset;
	size_t maxRead;
	size_t maxWrite;
	size_t readCalls;
	size_t retryEvery;
	size_t blockedWrites;
	size_t waits;
	UINT64 readableAfter;
	UINT32 responseDelay;
	BOOL chunked; /* HTTP: chunked encoding. Websocket: fragmented messages with pings. */
	BOOL websocket;
	size_t pongs;
	BOOL failed;
	BOOL cancelRead;
	BOOL cancelWrite;
	BOOL fatalWrite;
	BOOL transportOwnsGateway;
	size_t serviceMessages;
} SimGateway;

typedef struct
{
	rdpContext context;
	SimGateway* gateway;
} GatewayContext;

static BOOL append_bytes(BYTE* dst, size_t capacity, size_t* length, const void* data, size_t size)
{
	if (size > capacity - *length)
		return FALSE;
	memcpy(dst + *length, data, size);
	*length += size;
	return TRUE;
}

/* Run the scenarios over the HTTP transport's websocket mode instead of two HTTP connections. */
static BOOL simWebsocket = FALSE;

static BOOL append_ws_frame(SimGateway* gw, BYTE finAndOpcode, const BYTE* data, size_t length)
{
	/* Server frames are not masked ([RFC6455] 5.1). */
	BYTE header[4] = { finAndOpcode };
	size_t headerLength = 2;
	if (length < 126)
		header[1] = (BYTE)length;
	else if (length <= UINT16_MAX)
	{
		header[1] = 126;
		header[2] = (BYTE)(length >> 8);
		header[3] = (BYTE)length;
		headerLength = 4;
	}
	else
		return FALSE;
	return append_bytes(gw->incoming, sizeof(gw->incoming), &gw->incomingLength, header,
	                    headerLength) &&
	       append_bytes(gw->incoming, sizeof(gw->incoming), &gw->incomingLength, data, length);
}

static BOOL enqueue_ws_reply(SimGateway* gw, const GatewayStep* step)
{
	if (step->length == 0)
		return TRUE;
	if (!gw->chunked)
		return append_ws_frame(gw, 0x80 | 0x02, step->reply, step->length);

	/* Split into a binary frame and continuation frames, with a ping between two of them. */
	for (size_t offset = 0; offset < step->length;)
	{
		const size_t block = MIN(5, step->length - offset);
		BYTE finAndOpcode = (offset == 0) ? 0x02 : 0x00;
		if (offset + block == step->length)
			finAndOpcode |= 0x80;
		if (!append_ws_frame(gw, finAndOpcode, step->reply + offset, block))
			return FALSE;
		if ((offset == 0) && (block < step->length) &&
		    !append_ws_frame(gw, 0x80 | 0x09, (const BYTE*)"p", 1))
			return FALSE;
		offset += block;
	}
	return TRUE;
}

static BOOL enqueue_reply(SimGateway* gw, const GatewayStep* step)
{
	if (gw->websocket)
		return enqueue_ws_reply(gw, step);
	if (!gw->chunked)
		return append_bytes(gw->incoming, sizeof(gw->incoming), &gw->incomingLength, step->reply,
		                    step->length);

	/* Split across HTTP chunks as well as across BIO reads. */
	for (size_t offset = 0; offset < step->length;)
	{
		char header[16] = WINPR_C_ARRAY_INIT;
		const size_t block = MIN(5, step->length - offset);
		const int n = snprintf(header, sizeof(header), "%" PRIXz "\r\n", block);
		if ((n <= 0) ||
		    !append_bytes(gw->incoming, sizeof(gw->incoming), &gw->incomingLength, header,
		                  (size_t)n) ||
		    !append_bytes(gw->incoming, sizeof(gw->incoming), &gw->incomingLength,
		                  step->reply + offset, block) ||
		    !append_bytes(gw->incoming, sizeof(gw->incoming), &gw->incomingLength, "\r\n", 2))
			return FALSE;
		offset += block;
	}
	return TRUE;
}

/* A gateway packet from the client: the next expected step, answered with its reply. */
static BOOL accept_packet(SimGateway* gw, const BYTE* packet)
{
	if (gw->stepIndex >= gw->stepCount)
		return FALSE;
	GatewayStep* step = &gw->steps[gw->stepIndex];
	const UINT16 type = (UINT16)(packet[0] | (packet[1] << 8));
	if (step->expected != type)
		return FALSE;
	if (!enqueue_reply(gw, step))
		return FALSE;
	gw->readableAfter = GetTickCount64() + gw->responseDelay;
	gw->stepIndex++;
	return TRUE;
}

static BOOL process_ws_writes(SimGateway* gw)
{
	while (gw->parsed < gw->wireLength)
	{
		const BYTE* frame = &gw->wire[gw->parsed];
		const size_t available = gw->wireLength - gw->parsed;
		if (available < 2)
			return TRUE;
		/* One complete, masked frame per gateway packet ([RFC6455] 5.3). */
		if (!(frame[0] & 0x80) || !(frame[1] & 0x80))
			return FALSE;
		const BYTE opcode = frame[0] & 0x0F;
		size_t length = frame[1] & 0x7F;
		size_t header = 2;
		if (length == 126)
		{
			if (available < 4)
				return TRUE;
			length = ((size_t)frame[2] << 8) | frame[3];
			header = 4;
		}
		else if (length == 127)
			return FALSE;
		if (available < header + 4 + length)
			return TRUE;
		BYTE payload[1024] = WINPR_C_ARRAY_INIT;
		if (length > sizeof(payload))
			return FALSE;
		const BYTE* mask = &frame[header];
		for (size_t i = 0; i < length; i++)
			payload[i] = frame[header + 4 + i] ^ mask[i % 4];
		gw->parsed += header + 4 + length;

		if ((opcode == 0x0A) && (length == 1) && (payload[0] == 'p'))
		{
			gw->pongs++;
			continue;
		}
		if ((opcode != 0x02) || (length < 8) ||
		    (length != ((size_t)payload[4] | ((size_t)payload[5] << 8) |
		                ((size_t)payload[6] << 16) | ((size_t)payload[7] << 24))))
			return FALSE;
		if (!accept_packet(gw, payload))
			return FALSE;
	}
	return TRUE;
}

static BOOL process_writes(SimGateway* gw)
{
	if (gw->websocket)
		return process_ws_writes(gw);
	while (gw->parsed < gw->wireLength)
	{
		size_t end = gw->parsed;
		while ((end + 1 < gw->wireLength) &&
		       ((gw->wire[end] != '\r') || (gw->wire[end + 1] != '\n')))
			end++;
		if (end + 1 >= gw->wireLength)
			return TRUE;
		char header[16] = WINPR_C_ARRAY_INIT;
		const size_t headerLength = end - gw->parsed;
		if (headerLength >= sizeof(header))
			return FALSE;
		memcpy(header, gw->wire + gw->parsed, headerLength);
		const unsigned long length = strtoul(header, nullptr, 16);
		if ((length < 8) || (length > 1024))
			return FALSE;
		const size_t body = end + 2;
		if (gw->wireLength - body < length + 2)
			return TRUE;
		if (!accept_packet(gw, &gw->wire[body]))
			return FALSE;
		gw->parsed = body + length + 2;
	}
	return TRUE;
}

static int sim_gateway_write(BIO* bio, const char* data, int length)
{
	SimGateway* gw = BIO_get_data(bio);
	BIO_clear_retry_flags(bio);
	if (gw->cancelWrite)
	{
		if (!freerdp_abort_connect_context(gw->instance->context))
			gw->failed = TRUE;
		BIO_set_retry_write(bio);
		return -1;
	}
	if (gw->fatalWrite)
		return -1;
	if (gw->blockedWrites > 0)
	{
		gw->blockedWrites--;
		BIO_set_retry_write(bio);
		return -1;
	}
	const size_t block = MIN((size_t)length, gw->maxWrite);
	if (!append_bytes(gw->wire, sizeof(gw->wire), &gw->wireLength, data, block) ||
	    !process_writes(gw))
	{
		gw->failed = TRUE;
		return -1;
	}
	return (int)block;
}

static int sim_gateway_read(BIO* bio, char* data, int length)
{
	SimGateway* gw = BIO_get_data(bio);
	BIO_clear_retry_flags(bio);
	gw->readCalls++;
	if (gw->cancelRead && !freerdp_abort_connect_context(gw->instance->context))
		gw->failed = TRUE;
	if (gw->cancelRead || (GetTickCount64() < gw->readableAfter) ||
	    ((gw->retryEvery > 0) && (gw->readCalls % gw->retryEvery == 0)) ||
	    (gw->readOffset == gw->incomingLength))
	{
		BIO_set_retry_read(bio);
		return -1;
	}
	const size_t block = MIN(MIN((size_t)length, gw->maxRead), gw->incomingLength - gw->readOffset);
	memcpy(data, gw->incoming + gw->readOffset, block);
	gw->readOffset += block;
	return (int)block;
}

static long sim_gateway_ctrl(BIO* bio, int cmd, long value, WINPR_ATTR_UNUSED void* arg)
{
	SimGateway* gw = BIO_get_data(bio);
	switch (cmd)
	{
		case BIO_CTRL_FLUSH:
			return 1;
		case BIO_C_WAIT_READ:
		case BIO_C_WAIT_WRITE:
			gw->waits++;
			Sleep((DWORD)MIN(1, value));
			return 1;
		default:
			return 0;
	}
}

static GatewayStep* add_step(SimGateway* gw, UINT16 expected)
{
	if (gw->stepCount >= ARRAYSIZE(gw->steps))
		return nullptr;
	GatewayStep* step = &gw->steps[gw->stepCount++];
	step->expected = expected;
	return step;
}

static BOOL add_reply(GatewayStep* step, UINT16 type, UINT32 result)
{
	if (!step)
		return FALSE;
	const size_t length = type == KEEPALIVE ? 8 : type == CHANNEL_RESPONSE ? 16 : 12;
	if (length > sizeof(step->reply) - step->length)
		return FALSE;
	wStream buffer = WINPR_C_ARRAY_INIT;
	wStream* s = Stream_StaticInit(&buffer, step->reply + step->length, length);
	Stream_Write_UINT16(s, type);
	Stream_Write_UINT16(s, 0);
	Stream_Write_UINT32(s, (UINT32)length);
	if (length >= 12)
		Stream_Write_UINT32(s, result);
	if (length >= 16)
		Stream_Write_UINT32(s, 0);
	step->length += length;
	return TRUE;
}

static void sim_gateway_free(SimGateway* gw)
{
	if (!gw)
		return;
	if (!gw->transportOwnsGateway)
		gateway_free(gw->gateway);
	if (gw->instance)
	{
		freerdp_context_free(gw->instance);
		freerdp_free(gw->instance);
	}
	BIO_meth_free(gw->methods);
	free(gw);
}

static BOOL sim_gateway_detach(SimGateway* gw, BIO* old)
{
	const BOOL detached = gateway_detach_for_redirect(gw->gateway);
	BIO_free_all(old);
	return detached;
}

static SimGateway* sim_gateway_new_ex(BOOL buffered, BOOL chunked, BOOL detach)
{
	SimGateway* gw = calloc(1, sizeof(SimGateway));
	if (!gw)
		return nullptr;
	gw->maxRead = 1024;
	gw->maxWrite = 1024;
	gw->chunked = chunked;
	gw->websocket = simWebsocket;
	gw->instance = freerdp_new();
	if (!gw->instance)
		goto fail;
	gw->instance->ContextSize = sizeof(GatewayContext);
	if (!freerdp_context_new(gw->instance))
		goto fail;
	((GatewayContext*)gw->instance->context)->gateway = gw;
	rdpSettings* settings = gw->instance->context->settings;
	if (!freerdp_settings_set_string(settings, FreeRDP_GatewayHostname, "gateway.example") ||
	    !freerdp_settings_set_string(settings, FreeRDP_ServerHostname, "session.example") ||
	    !freerdp_settings_set_bool(settings, FreeRDP_GatewayEnabled, TRUE) ||
	    !freerdp_settings_set_bool(settings, FreeRDP_GatewayHttpTransport, TRUE) ||
	    !freerdp_settings_set_uint32(settings, FreeRDP_GatewayResponseTimeout, 2000))
		goto fail;
	gw->rdg = rdg_new(gw->instance->context);
	gw->gateway = gateway_wrap(gw->instance->context, GATEWAY_TYPE_RDG, gw->rdg);
	if (!gw->gateway)
	{
		gw->rdg = nullptr; /* freed by gateway_wrap */
		goto fail;
	}
	gw->methods = BIO_meth_new(BIO_TYPE_SOURCE_SINK, "RDG test gateway");
	if (!gw->rdg || !gw->methods || !BIO_meth_set_read(gw->methods, sim_gateway_read) ||
	    !BIO_meth_set_write(gw->methods, sim_gateway_write) ||
	    !BIO_meth_set_ctrl(gw->methods, sim_gateway_ctrl))
		goto fail;
	gw->rdg->tlsOut->bio = BIO_new(gw->methods);
	gw->rdg->tlsIn->bio = BIO_new(gw->methods);
	if (!gw->rdg->tlsOut->bio || !gw->rdg->tlsIn->bio)
		goto fail;
	BIO_set_data(gw->rdg->tlsOut->bio, gw);
	BIO_set_data(gw->rdg->tlsIn->bio, gw);
	BIO_set_init(gw->rdg->tlsOut->bio, 1);
	BIO_set_init(gw->rdg->tlsIn->bio, 1);
	if (buffered)
	{
		BIO* b = BIO_new(BIO_s_buffered_socket());
		if (!b)
			goto fail;
		/* Buffer whichever connection carries the client's packets. */
		if (gw->websocket)
			gw->rdg->tlsOut->bio = BIO_push(b, gw->rdg->tlsOut->bio);
		else
			gw->rdg->tlsIn->bio = BIO_push(b, gw->rdg->tlsIn->bio);
	}
	gw->rdg->transferEncoding.httpTransferEncoding =
	    chunked ? TransferEncodingChunked : TransferEncodingIdentity;
	if (gw->websocket)
	{
		gw->rdg->transferEncoding.httpTransferEncoding = TransferEncodingIdentity;
		gw->rdg->transferEncoding.isWebsocketTransport = TRUE;
		if (!websocket_context_reset(gw->rdg->transferEncoding.websocket))
			goto fail;
	}
	gw->rdg->state = RDG_CLIENT_STATE_OPENED;
	if (detach && !sim_gateway_detach(gw, rdg_get_front_bio_and_take_ownership(gw->rdg)))
		goto fail;
	return gw;
fail:
	sim_gateway_free(gw);
	return nullptr;
}

static SimGateway* sim_gateway_new(BOOL buffered, BOOL chunked)
{
	return sim_gateway_new_ex(buffered, chunked, TRUE);
}

static BOOL test_redirect_with_unread_data(BOOL chunked, BOOL truncated)
{
	BOOL rc = FALSE;
	SimGateway* gw = sim_gateway_new_ex(TRUE, chunked, FALSE);
	CHECK(gw);
	/* Advertise 57 bytes, deliver four to the old RDP reader, and leave 53 pending. */
	GatewayStep oldData = { .length = truncated ? 17 : 67,
		                    .reply = { DATA, 0, 0, 0, 67, 0, 0, 0, 57, 0 } };
	CHECK(enqueue_reply(gw, &oldData));
	BIO* old = rdg_get_front_bio_and_take_ownership(gw->rdg);
	BYTE redirect[4];
	const int got = BIO_read(old, redirect, sizeof(redirect));
	CHECK(sim_gateway_detach(gw, old));
	CHECK(got == sizeof(redirect) && gw->rdg->packetRemainingCount == 53);
	GatewayStep* close = add_step(gw, CLOSE_CHANNEL);
	CHECK(close);
	if (truncated)
	{
		CHECK(freerdp_settings_set_uint32(gw->instance->context->settings,
		                                  FreeRDP_GatewayResponseTimeout, 40));
		const UINT64 start = GetTickCount64();
		CHECK(!rdg_reopen_channel(gw->rdg));
		const UINT64 elapsed = GetTickCount64() - start;
		CHECK(elapsed >= 40 && elapsed < 1000);
		CHECK(!gw->rdg->frontBio && (gw->stepIndex == 1));
	}
	else
	{
		gw->maxRead = 3;
		gw->retryEvery = 3;
		CHECK(add_reply(close, CLOSE_RESPONSE, S_OK));
		CHECK(add_reply(add_step(gw, CHANNEL_CREATE), CHANNEL_RESPONSE, S_OK));
		CHECK(rdg_reopen_channel(gw->rdg));
		CHECK(gw->rdg->frontBio && (gw->rdg->packetRemainingCount == 0));
		CHECK(gw->stepIndex == gw->stepCount);
	}
	CHECK(!gw->failed && (gw->rdg->redirectDeadline == 0));
	rc = TRUE;
fail:
	sim_gateway_free(gw);
	return rc;
}

static BOOL test_reopen(BOOL buffered, BOOL chunked, BOOL crossed)
{
	BOOL rc = FALSE;
	SimGateway* gw = sim_gateway_new(buffered, chunked);
	CHECK(gw);
	gw->maxRead = 1;
	gw->maxWrite = 3;
	gw->retryEvery = 3;
	gw->blockedWrites = 2;
	GatewayStep* close = add_step(gw, CLOSE_CHANNEL);
	CHECK(add_reply(close, DATA, 0));
	if (crossed)
	{
		CHECK(add_reply(close, CLOSE_CHANNEL, 0));
		CHECK(add_step(gw, CLOSE_RESPONSE));
	}
	CHECK(add_reply(close, CLOSE_RESPONSE, 0));
	CHECK(add_reply(add_step(gw, CHANNEL_CREATE), CHANNEL_RESPONSE, S_OK));
	CHECK(rdg_reopen_channel(gw->rdg));
	CHECK(!gw->failed && (gw->stepIndex == gw->stepCount));
	CHECK(gw->rdg->frontBio && !gw->rdg->closeResponsePending && !gw->rdg->channelClosed);
	CHECK(gw->rdg->redirectDeadline == 0);
	CHECK(BIO_wpending(gw->websocket ? gw->rdg->tlsOut->bio : gw->rdg->tlsIn->bio) == 0);
	CHECK(!gw->websocket || !chunked || (gw->pongs > 0));
	rc = TRUE;
fail:
	sim_gateway_free(gw);
	return rc;
}

static BOOL test_missing_close_response(void)
{
	BOOL rc = FALSE;
	SimGateway* gw = sim_gateway_new(TRUE, FALSE);
	CHECK(gw);
	CHECK(freerdp_settings_set_uint32(gw->instance->context->settings,
	                                  FreeRDP_GatewayResponseTimeout, 30));
	CHECK(add_reply(add_step(gw, CLOSE_CHANNEL), CLOSE_CHANNEL, 0));
	CHECK(add_step(gw, CLOSE_RESPONSE));
	CHECK(!rdg_reopen_channel(gw->rdg));
	CHECK(!gw->failed && (gw->stepIndex == 2));
	CHECK(gw->rdg->closeResponsePending && !gw->rdg->frontBio);
	CHECK(freerdp_get_last_error(gw->instance->context) == FREERDP_ERROR_CONNECT_TRANSPORT_FAILED);
	rc = TRUE;
fail:
	sim_gateway_free(gw);
	return rc;
}

static BOOL test_channel_result(UINT32 result)
{
	BOOL rc = FALSE;
	SimGateway* gw = sim_gateway_new(TRUE, FALSE);
	CHECK(gw);
	CHECK(add_reply(add_step(gw, CLOSE_CHANNEL), CLOSE_RESPONSE, S_OK));
	CHECK(add_reply(add_step(gw, CHANNEL_CREATE), CHANNEL_RESPONSE, result));
	CHECK(!rdg_reopen_channel(gw->rdg));
	CHECK(!gw->failed && !gw->rdg->frontBio);
	CHECK(freerdp_get_last_error(gw->instance->context) == result);
	rc = TRUE;
fail:
	sim_gateway_free(gw);
	return rc;
}

static BOOL test_keepalive_failure(void)
{
	BOOL rc = FALSE;
	SimGateway* gw = sim_gateway_new(FALSE, FALSE);
	CHECK(gw);
	GatewayStep* close = add_step(gw, CLOSE_CHANNEL);
	CHECK(add_reply(close, KEEPALIVE, 0));
	CHECK(add_reply(close, CLOSE_RESPONSE, 0));
	/* No write step for the keepalive reply: the fake socket fails that write. */
	CHECK(!rdg_reopen_channel(gw->rdg));
	CHECK(gw->failed && (gw->stepIndex == 1));
	/* Exactly the keepalive was consumed: 8 bytes, plus a 2 byte frame header over websocket. */
	CHECK(gw->readOffset == (gw->websocket ? 10u : 8u));
	CHECK(!gw->rdg->frontBio);
	rc = TRUE;
fail:
	sim_gateway_free(gw);
	return rc;
}

static BOOL test_budget_and_cancel(BOOL opening, BOOL cancel, BOOL writing)
{
	BOOL rc = FALSE;
	SimGateway* gw = sim_gateway_new(TRUE, TRUE);
	CHECK(gw);
	CHECK(freerdp_settings_set_uint32(gw->instance->context->settings,
	                                  FreeRDP_GatewayResponseTimeout, 40));
	gw->rdg->channelClosed = opening;
	gw->cancelRead = cancel && !writing;
	gw->cancelWrite = cancel && writing;
	if (writing)
		gw->blockedWrites = SIZE_MAX;
	CHECK(add_step(gw, opening ? CHANNEL_CREATE : CLOSE_CHANNEL));
	const UINT64 start = GetTickCount64();
	CHECK(!rdg_reopen_channel(gw->rdg));
	const UINT64 elapsed = GetTickCount64() - start;
	CHECK(elapsed < 1000);
	CHECK(cancel || (elapsed >= 40));
	CHECK(!gw->failed && (gw->rdg->redirectDeadline == 0));
	CHECK(freerdp_get_last_error(gw->instance->context) ==
	      (cancel ? FREERDP_ERROR_CONNECT_CANCELLED : FREERDP_ERROR_CONNECT_TRANSPORT_FAILED));
	rc = TRUE;
fail:
	sim_gateway_free(gw);
	return rc;
}

static BOOL test_delayed_reply(void)
{
	BOOL rc = FALSE;
	SimGateway* gw = sim_gateway_new(TRUE, TRUE);
	CHECK(gw);
	CHECK(freerdp_settings_set_uint32(gw->instance->context->settings,
	                                  FreeRDP_GatewayResponseTimeout, 500));
	gw->responseDelay = 60;
	CHECK(add_reply(add_step(gw, CLOSE_CHANNEL), CLOSE_RESPONSE, S_OK));
	CHECK(add_reply(add_step(gw, CHANNEL_CREATE), CHANNEL_RESPONSE, S_OK));
	CHECK(rdg_reopen_channel(gw->rdg));
	CHECK(!gw->failed && (gw->waits > 0));
	rc = TRUE;
fail:
	sim_gateway_free(gw);
	return rc;
}

static BOOL test_service_message(freerdp* instance, UINT32 type, BOOL mandatory, BOOL consent,
                                 size_t length, const WCHAR* message)
{
	SimGateway* gw = ((GatewayContext*)instance->context)->gateway;
	WINPR_UNUSED(mandatory);
	WINPR_UNUSED(consent);
	if (!gw || (type != GATEWAY_MESSAGE_SERVICE) || (length != 2) || !message ||
	    (message[0] != 'x'))
		return FALSE;
	gw->serviceMessages++;
	return TRUE;
}

static BOOL test_control_messages(void)
{
	BOOL rc = FALSE;
	SimGateway* gw = sim_gateway_new(TRUE, TRUE);
	CHECK(gw);
	gw->instance->PresentGatewayMessage = test_service_message;
	GatewayStep* close = add_step(gw, CLOSE_CHANNEL);
	CHECK(add_reply(close, DATA, 0));
	CHECK(add_reply(close, KEEPALIVE, 0));
	CHECK(add_reply(close, SERVICE_MESSAGE, 0x00780002));
	CHECK(add_reply(close, CLOSE_RESPONSE, S_OK));
	CHECK(add_step(gw, KEEPALIVE));
	CHECK(add_reply(add_step(gw, CHANNEL_CREATE), CHANNEL_RESPONSE, S_OK));
	CHECK(rdg_reopen_channel(gw->rdg));
	CHECK(!gw->failed && (gw->stepIndex == gw->stepCount) && (gw->serviceMessages == 1));
	rc = TRUE;
fail:
	sim_gateway_free(gw);
	return rc;
}

static BOOL test_already_closed(void)
{
	BOOL rc = FALSE;
	SimGateway* gw = sim_gateway_new(TRUE, FALSE);
	CHECK(gw);
	gw->rdg->channelClosed = TRUE;
	CHECK(add_reply(add_step(gw, CHANNEL_CREATE), CHANNEL_RESPONSE, S_OK));
	CHECK(rdg_reopen_channel(gw->rdg));
	CHECK(!gw->failed && (gw->stepIndex == 1) && !gw->rdg->channelClosed);
	rc = TRUE;
fail:
	sim_gateway_free(gw);
	return rc;
}

static BOOL test_two_redirects(void)
{
	BOOL rc = FALSE;
	SimGateway* gw = sim_gateway_new(TRUE, TRUE);
	CHECK(gw);
	for (size_t i = 0; i < 2; i++)
	{
		CHECK(add_reply(add_step(gw, CLOSE_CHANNEL), CLOSE_RESPONSE, S_OK));
		CHECK(add_reply(add_step(gw, CHANNEL_CREATE), CHANNEL_RESPONSE, S_OK));
	}
	transport_stage_gateway_redirect(gw->instance->context->rdp->transport, gw->gateway);
	gw->transportOwnsGateway = TRUE;
	for (size_t i = 0; i < 2; i++)
	{
		rdpTransport* transport = gw->instance->context->rdp->transport;
		transport_set_gateway_enabled(transport, TRUE);
		CHECK(transport_connect(transport, "session.example", 3389, 1000));
		CHECK(!transport_has_gateway_redirect(transport));
		CHECK(transport_take_gateway_for_redirect(transport) == gw->gateway);
		gw->transportOwnsGateway = FALSE;
		CHECK(rdp_client_disconnect_and_clear(gw->instance->context->rdp));
		transport_stage_gateway_redirect(gw->instance->context->rdp->transport, gw->gateway);
		gw->transportOwnsGateway = TRUE;
	}
	CHECK(!gw->failed && (gw->stepIndex == 4));
	rc = TRUE;
fail:
	sim_gateway_free(gw);
	return rc;
}

static BOOL test_transport_failure(void)
{
	BOOL rc = FALSE;
	SimGateway* gw = sim_gateway_new(TRUE, FALSE);
	CHECK(gw);
	CHECK(add_reply(add_step(gw, CLOSE_CHANNEL), CLOSE_RESPONSE, S_OK));
	CHECK(add_reply(add_step(gw, CHANNEL_CREATE), CHANNEL_RESPONSE, 0x80004005));
	rdpTransport* transport = freerdp_get_transport(gw->instance->context);
	transport_stage_gateway_redirect(transport, gw->gateway);
	gw->transportOwnsGateway = TRUE;
	transport_set_gateway_enabled(transport, TRUE);
	CHECK(!transport_connect(transport, "session.example", 3389, 1000));
	CHECK(!gw->failed);
	CHECK(!transport_has_gateway_redirect(transport) && (gw->stepIndex == 2));
	CHECK(!transport_take_gateway_for_redirect(transport));
	CHECK(freerdp_get_last_error(gw->instance->context) == 0x80004005);
	rc = TRUE;
fail:
	sim_gateway_free(gw);
	return rc;
}

static int test_cases(void)
{
	for (size_t b = 0; b < 2; b++)
	{
		for (size_t c = 0; c < 2; c++)
		{
			if (!test_reopen(b != 0, c != 0, FALSE) || !test_reopen(b != 0, c != 0, TRUE))
				return -1;
		}
	}
	if (!test_missing_close_response() || !test_channel_result(S_FALSE) ||
	    !test_channel_result(0x80004005) || !test_keepalive_failure() || !test_delayed_reply() ||
	    !test_two_redirects() || !test_control_messages() || !test_already_closed() ||
	    !test_transport_failure() || !test_redirect_with_unread_data(FALSE, FALSE) ||
	    !test_redirect_with_unread_data(TRUE, FALSE) || !test_redirect_with_unread_data(TRUE, TRUE))
		return -1;
	for (size_t o = 0; o < 2; o++)
	{
		for (size_t c = 0; c < 2; c++)
		{
			for (size_t w = 0; w < 2; w++)
			{
				if (!test_budget_and_cancel(o != 0, c != 0, w != 0))
					return -1;
			}
		}
	}
	return 0;
}

static BOOL test_reuse_always_enabled(void)
{
	BOOL rc = FALSE;
	SimGateway* gw = nullptr;

	/* Reuse is always enabled: an eligible tunnel detaches without any opt-in, records the
	 * gateway it belongs to, and cannot be detached twice. */
	gw = sim_gateway_new_ex(TRUE, FALSE, FALSE);
	CHECK(gw);
	BIO* front = rdg_get_front_bio_and_take_ownership(gw->rdg);
	CHECK(front);
	CHECK(gateway_detach_for_redirect(gw->gateway));
	CHECK(!gw->rdg->attached && !gw->rdg->frontBio);
	CHECK(gateway_redirect_matches(gw->gateway, gw->instance->context->settings));
	CHECK(!gateway_detach_for_redirect(gw->gateway));
	BIO_free_all(front);
	rc = TRUE;
fail:
	sim_gateway_free(gw);
	return rc;
}

static BOOL test_detach_mid_packet(void)
{
	BOOL rc = FALSE;
	SimGateway* gw = sim_gateway_new_ex(TRUE, FALSE, FALSE);
	CHECK(gw);
	BIO* front = rdg_get_front_bio_and_take_ownership(gw->rdg);
	CHECK(front);
	/* Half of a data packet's length field has been read: the channel cannot be replaced. */
	gw->rdg->nextDataLengthRead = 1;
	CHECK(!gateway_detach_for_redirect(gw->gateway));
	CHECK(gw->rdg->attached);
	gw->rdg->nextDataLengthRead = 0;
	CHECK(sim_gateway_detach(gw, front));
	CHECK(!gw->rdg->attached);
	rc = TRUE;
fail:
	sim_gateway_free(gw);
	return rc;
}

static BOOL test_redirect_other_gateway(void)
{
	BOOL rc = FALSE;
	SimGateway* gw = sim_gateway_new(TRUE, FALSE);
	CHECK(gw);
	rdpSettings* settings = gw->instance->context->settings;
	rdpTransport* transport = freerdp_get_transport(gw->instance->context);
	CHECK(gateway_redirect_matches(gw->gateway, settings));

	/* The gateway is compared without regard to case, like a DNS name. */
	CHECK(freerdp_settings_set_string(settings, FreeRDP_GatewayHostname, "GATEWAY.example"));
	CHECK(gateway_redirect_matches(gw->gateway, settings));

	/* A redirection through another gateway, port or protocol must not reuse the tunnel. */
	CHECK(freerdp_settings_set_string(settings, FreeRDP_GatewayHostname, "other.example"));
	CHECK(!gateway_redirect_matches(gw->gateway, settings));
	transport_stage_gateway_redirect(transport, gw->gateway);
	gw->transportOwnsGateway = TRUE;
	CHECK(!transport_has_gateway_redirect(transport));
	CHECK(freerdp_settings_set_string(settings, FreeRDP_GatewayHostname, "gateway.example"));
	CHECK(transport_has_gateway_redirect(transport));

	CHECK(freerdp_settings_set_uint32(settings, FreeRDP_GatewayPort, 4443));
	CHECK(!transport_has_gateway_redirect(transport));
	CHECK(freerdp_settings_set_uint32(settings, FreeRDP_GatewayPort, 443));
	CHECK(transport_has_gateway_redirect(transport));

	CHECK(freerdp_settings_set_bool(settings, FreeRDP_GatewayArmTransport, TRUE));
	CHECK(!transport_has_gateway_redirect(transport));
	CHECK(freerdp_settings_set_bool(settings, FreeRDP_GatewayArmTransport, FALSE));
	CHECK(freerdp_settings_set_bool(settings, FreeRDP_GatewayEnabled, FALSE));
	CHECK(!transport_has_gateway_redirect(transport));
	CHECK(freerdp_settings_set_bool(settings, FreeRDP_GatewayEnabled, TRUE));
	CHECK(transport_has_gateway_redirect(transport));
	CHECK(!gw->failed && (gw->stepIndex == 0));
	rc = TRUE;
fail:
	sim_gateway_free(gw);
	return rc;
}

static BOOL test_websocket_closing(void)
{
	if (!simWebsocket)
		return TRUE;

	BOOL rc = FALSE;
	SimGateway* gw = sim_gateway_new_ex(TRUE, FALSE, FALSE);
	CHECK(gw);
	BIO* front = rdg_get_front_bio_and_take_ownership(gw->rdg);
	CHECK(front);
	/* Once a close frame went out nothing else may be sent, so no new channel either. */
	BYTE status[2] = { 0x03, 0xE8 };
	wStream buffer = WINPR_C_ARRAY_INIT;
	wStream* s = Stream_StaticInit(&buffer, status, sizeof(status));
	wStream* frame =
	    websocket_context_frame_new(gw->rdg->transferEncoding.websocket, s, WebsocketCloseOpcode);
	CHECK(frame);
	Stream_Free(frame, TRUE);
	CHECK(websocket_context_is_closing(gw->rdg->transferEncoding.websocket));
	CHECK(!gateway_detach_for_redirect(gw->gateway));
	CHECK(gw->rdg->attached && (gw->rdg->frontBio == front));
	BIO_free_all(front);
	rc = TRUE;
fail:
	sim_gateway_free(gw);
	return rc;
}

static BOOL test_channel_response_udp_cookie(void)
{
	BOOL rc = FALSE;
	SimGateway* gw = sim_gateway_new(TRUE, FALSE);
	CHECK(gw);

	const BYTE cookie[] = {
		0xDE, 0xAD, 0xBE, 0xEF, 0x10, 0x20, 0x30, 0x40, 0x55, 0x66, 0x77, 0x88
	};
	const UINT16 udpPort = 3391;

	/* First reopen: server returns channelId + udpPort + authnCookie */
	CHECK(add_reply(add_step(gw, CLOSE_CHANNEL), CLOSE_RESPONSE, 0));
	GatewayStep* createStep = add_step(gw, CHANNEL_CREATE);
	CHECK(createStep);
	{
		const size_t total = 8u + 8u + 4u + 2u + 2u + sizeof(cookie);
		CHECK(total <= sizeof(createStep->reply));
		wStream buffer = WINPR_C_ARRAY_INIT;
		wStream* s = Stream_StaticInit(&buffer, createStep->reply, total);
		CHECK(s);
		Stream_Write_UINT16(s, CHANNEL_RESPONSE);
		Stream_Write_UINT16(s, 0);
		Stream_Write_UINT32(s, (UINT32)total);
		Stream_Write_UINT32(s, 0);    /* S_OK */
		Stream_Write_UINT16(s, 0x07); /* CHANNELID | AUTHNCOOKIE | UDPPORT */
		Stream_Write_UINT16(s, 0);    /* reserved */
		Stream_Write_UINT32(s, 42);   /* channelId */
		Stream_Write_UINT16(s, udpPort);
		Stream_Write_UINT16(s, (UINT16)sizeof(cookie));
		Stream_Write(s, cookie, sizeof(cookie));
		createStep->length = total;
	}

	CHECK(gateway_reopen_for_redirect(gw->gateway, "target.example", 3389, 1000));
	CHECK(gw->rdg->udpPort == udpPort);
	CHECK(gw->rdg->udpAuthnCookie != nullptr);
	CHECK(gw->rdg->udpAuthnCookieLength == sizeof(cookie));
	CHECK(memcmp(gw->rdg->udpAuthnCookie, cookie, sizeof(cookie)) == 0);

	/* Second reopen without UDP fields must clear the old cookie/port */
	BIO* front = gateway_get_front_bio_and_take_ownership(gw->gateway);
	CHECK(front);
	CHECK(sim_gateway_detach(gw, front));
	CHECK(add_reply(add_step(gw, CLOSE_CHANNEL), CLOSE_RESPONSE, 0));
	CHECK(add_reply(add_step(gw, CHANNEL_CREATE), CHANNEL_RESPONSE, 0));
	CHECK(gateway_reopen_for_redirect(gw->gateway, "target2.example", 3389, 1000));
	CHECK(gw->rdg->udpPort == 0);
	CHECK(gw->rdg->udpAuthnCookie == nullptr);
	CHECK(gw->rdg->udpAuthnCookieLength == 0);

	rc = TRUE;
fail:
	sim_gateway_free(gw);
	return rc;
}

static int run_all(void)
{
	if (!test_reuse_always_enabled())
		return -1;
	if (!test_detach_mid_packet())
		return -1;
	if (!test_redirect_other_gateway())
		return -1;
	if (!test_websocket_closing())
		return -1;
	if (!test_channel_response_udp_cookie())
		return -1;
	return test_cases();
}

int TestRdg(WINPR_ATTR_UNUSED int argc, WINPR_ATTR_UNUSED char* argv[])
{
	BOOL ok = TRUE;
	int rc = ok ? 0 : -1;
	for (size_t websocket = 0; (websocket < 2) && (rc == 0); websocket++)
	{
		simWebsocket = (websocket != 0);
		rc = run_all();
		if (rc != 0)
			(void)fprintf(stderr, "failed over the %s transport\n",
			              simWebsocket ? "websocket" : "two-connection HTTP");
	}
	return rc;
}
