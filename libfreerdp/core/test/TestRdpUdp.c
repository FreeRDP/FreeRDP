/**
 * FreeRDP: A Remote Desktop Protocol Implementation
 * RDP-UDP transport unit test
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

/* The client side of RDP-UDP against a server played by the test over a loopback socket.
 *
 * Nothing in rdpudp.c is opened up for this: the test answers the SYN, sends the datagrams a
 * Windows server would, and reads what the client delivers through its receive callback and
 * sends back on the wire. */

#include <stdio.h>
#include <string.h>

#include <winpr/wtypes.h>
#include <winpr/crt.h>
#include <winpr/stream.h>
#include <winpr/synch.h>
#include <winpr/sysinfo.h>
#include <winpr/winsock.h>
#include <winpr/wlog.h>

#if !defined(_WIN32)
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#endif

#include "../rdpudp.h"

#define TAG "com.freerdp.core.test.rdpudp"

/* [MS-RDPEUDP] 2.2.2.1 uFlags */
#define FLAG_SYN 0x0001
#define FLAG_ACK 0x0004
#define FLAG_DATA 0x0008
#define FLAG_SYNEX 0x1000

/* [MS-RDPEUDP2] 2.2.1.1 Flags */
#define V3_ACK 0x001
#define V3_DATA 0x004
#define V3_ACKVEC 0x008
#define V3_AOA 0x010
#define V3_OVERHEADSIZE 0x040
#define V3_DELAYACKINFO 0x100

#define V3_TYPE_STANDARD 0
#define V3_TYPE_DUMMY 8

#define SYN_LENGTH 1232
#define FIRST_SEQUENCE 100

#define CHECK(cond)                                                                        \
	do                                                                                     \
	{                                                                                      \
		if (!(cond))                                                                       \
		{                                                                                  \
			(void)fprintf(stderr, "%s:%d: check failed: %s\n", __FILE__, __LINE__, #cond); \
			goto fail;                                                                     \
		}                                                                                  \
	} while (0)

/* A datagram the client sent, decoded. */
typedef struct
{
	UINT16 flags;
	BYTE logWindow;
	UINT16 ack;
	BOOL hasAoA;
	UINT16 aoa;
	BOOL hasData;
	UINT16 dataSeq;
	UINT16 channelSeq;
	BYTE payload[64];
	size_t payloadLength;
	UINT16 vecBase;
	BYTE vec[127];
	size_t vecLength;
} V3Packet;

#define MAX_SEEN 256

typedef struct
{
	SOCKET server;
	struct sockaddr_in serverAddr;
	rdpUdp* udp;
	wStream* delivered;

	/* what the client sent since the last drain, the newest MAX_SEEN of it */
	V3Packet seen[MAX_SEEN];
	size_t seenCount;
} TestCtx;

/* ---------------------------------------------------------------------------------------- */
/* The server's socket                                                                       */
/* ---------------------------------------------------------------------------------------- */

static BOOL on_receive(void* custom, const BYTE* data, size_t length)
{
	TestCtx* ctx = custom;
	if (!Stream_EnsureRemainingCapacity(ctx->delivered, length))
		return FALSE;
	Stream_Write(ctx->delivered, data, length);
	return TRUE;
}

static BOOL server_open(TestCtx* ctx)
{
	ctx->server = _socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
	if (ctx->server == INVALID_SOCKET)
		return FALSE;

	struct sockaddr_in addr = WINPR_C_ARRAY_INIT;
	addr.sin_family = AF_INET;
	addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	addr.sin_port = 0;
	if (_bind(ctx->server, (const struct sockaddr*)&addr, sizeof(addr)) != 0)
		return FALSE;

	socklen_t length = sizeof(ctx->serverAddr);
	if (_getsockname(ctx->server, (struct sockaddr*)&ctx->serverAddr, &length) != 0)
		return FALSE;

	u_long arg = 1;
	return _ioctlsocket(ctx->server, FIONBIO, &arg) == 0;
}

/* One datagram from the client, waiting up to timeoutMs for it. 0 when none came. */
static size_t server_recv(TestCtx* ctx, BYTE* buffer, size_t size, UINT32 timeoutMs)
{
	const UINT64 deadline = GetTickCount64() + timeoutMs;
	while (TRUE)
	{
		const int rc = _recv(ctx->server, (char*)buffer, (int)size, 0);
		if (rc > 0)
			return (size_t)rc;
		if (GetTickCount64() >= deadline)
			return 0;
		Sleep(1);
	}
}

static BOOL server_send_raw(TestCtx* ctx, const BYTE* data, size_t length)
{
	return _send(ctx->server, (const char*)data, (int)length, 0) == (int)length;
}

/* Lets the client read what arrived and run its timers. */
static BOOL pump(TestCtx* ctx)
{
	Sleep(1);
	return rdpudp_check(ctx->udp);
}

/* ---------------------------------------------------------------------------------------- */
/* RDP-UDP2 packets ([MS-RDPEUDP2] 2.2.1)                                                    */
/* ---------------------------------------------------------------------------------------- */

static void write_uint24(wStream* s, UINT32 value)
{
	Stream_Write_UINT8(s, (BYTE)(value & 0xFF));
	Stream_Write_UINT8(s, (BYTE)((value >> 8) & 0xFF));
	Stream_Write_UINT8(s, (BYTE)((value >> 16) & 0xFF));
}

/* What the test server puts in one packet. */
typedef struct
{
	BOOL dummy;
	BOOL hasAck;
	UINT16 ack;
	BOOL hasDelayAck;
	BYTE maxDelayedAcks;
	UINT16 delayedAckTimeout;
	BOOL hasAoA;
	UINT16 aoa;
	BOOL hasData;
	UINT16 dataSeq;
	UINT16 channelSeq;
	const BYTE* payload;
	size_t payloadLength;
} V3Out;

/* Encodes the packet the way Windows puts it on the wire: prefix byte in front, a short layout
 * padded to 7 bytes, then the first and eighth byte swapped. */
static BOOL server_send_v3(TestCtx* ctx, const V3Out* out)
{
	BYTE wire[1500] = WINPR_C_ARRAY_INIT;
	wStream sbuffer = WINPR_C_ARRAY_INIT;
	wStream* s = Stream_StaticInit(&sbuffer, wire, sizeof(wire));

	UINT16 flags = 0;
	if (out->hasAck)
		flags |= V3_ACK;
	if (out->hasDelayAck)
		flags |= V3_DELAYACKINFO;
	if (out->hasAoA)
		flags |= V3_AOA;
	if (out->hasData)
		flags |= V3_DATA;

	Stream_Seek(s, 1); /* the prefix byte */
	Stream_Write_UINT16(s, (UINT16)(flags | (15u << 12)));
	if (out->hasAck)
	{
		Stream_Write_UINT16(s, out->ack); /* SeqNum */
		write_uint24(s, 0);               /* receivedTS */
		Stream_Write_UINT8(s, 0);         /* sendAckTimeGapInMs */
		Stream_Write_UINT8(s, 0);         /* numDelayedAcks */
	}
	if (out->hasDelayAck)
	{
		Stream_Write_UINT8(s, out->maxDelayedAcks);     /* MaxDelayedAcks */
		Stream_Write_UINT16(s, out->delayedAckTimeout); /* DelayedAckTimeoutInMs */
	}
	if (out->hasAoA)
		Stream_Write_UINT16(s, out->aoa);
	if (out->hasData)
	{
		Stream_Write_UINT16(s, out->dataSeq);
		Stream_Write_UINT16(s, out->channelSeq);
		Stream_Write(s, out->payload, out->payloadLength);
	}

	const size_t layout = Stream_GetPosition(s) - 1;
	BYTE shortLength = 7;
	if (layout < 7)
	{
		shortLength = (BYTE)layout;
		Stream_Zero(s, 7 - layout);
	}
	const size_t length = Stream_GetPosition(s);
	const BYTE type = out->dummy ? V3_TYPE_DUMMY : V3_TYPE_STANDARD;
	wire[0] = (BYTE)((shortLength << 5) | (type << 1));
	const BYTE eighth = wire[7];
	wire[7] = wire[0];
	wire[0] = eighth;
	return server_send_raw(ctx, wire, length);
}

static BOOL send_data(TestCtx* ctx, UINT16 dataSeq, UINT16 channelSeq, const char* text)
{
	const V3Out out = { .hasData = TRUE,
		                .dataSeq = dataSeq,
		                .channelSeq = channelSeq,
		                .payload = (const BYTE*)text,
		                .payloadLength = strlen(text) };
	return server_send_v3(ctx, &out);
}

static BOOL send_aoa(TestCtx* ctx, UINT16 aoa)
{
	const V3Out out = { .hasAoA = TRUE, .aoa = aoa };
	return server_send_v3(ctx, &out);
}

/* A version 1/2 source data packet, fed to the client directly through rdpudp_receive. */
static BOOL inject_v1_data(TestCtx* ctx, UINT32 seq, const BYTE* payload, size_t payloadLength)
{
	BYTE wire[0x10000] = WINPR_C_ARRAY_INIT;
	wStream sbuffer = WINPR_C_ARRAY_INIT;
	wStream* s = Stream_StaticInit(&sbuffer, wire, sizeof(wire));
	Stream_Write_UINT32_BE(s, 0);  /* snSourceAck: nothing of ours is acknowledged */
	Stream_Write_UINT16_BE(s, 64); /* uReceiveWindowSize */
	Stream_Write_UINT16_BE(s, FLAG_DATA);
	Stream_Write_UINT32_BE(s, seq); /* snCoded */
	Stream_Write_UINT32_BE(s, seq); /* snSourceStart */
	Stream_Write(s, payload, payloadLength);
	return rdpudp_receive(ctx->udp, wire, Stream_GetPosition(s));
}

/* Encodes a version 3 data packet the way server_send_v3 does, but feeds it to the client
 * directly through rdpudp_receive: arrival does not depend on socket buffers, and the
 * datagrams can be exactly as large as a hostile server would make them. */
static BOOL inject_v3_data(TestCtx* ctx, UINT16 dataSeq, UINT16 channelSeq, const BYTE* payload,
                           size_t payloadLength)
{
	BYTE wire[0x10000] = WINPR_C_ARRAY_INIT;
	wStream sbuffer = WINPR_C_ARRAY_INIT;
	wStream* s = Stream_StaticInit(&sbuffer, wire, sizeof(wire));

	Stream_Seek(s, 1); /* the prefix byte */
	Stream_Write_UINT16(s, (UINT16)(V3_DATA | (15u << 12)));
	Stream_Write_UINT16(s, dataSeq);
	Stream_Write_UINT16(s, channelSeq);
	Stream_Write(s, payload, payloadLength);
	if (Stream_GetPosition(s) < 8)
		return FALSE;

	const size_t length = Stream_GetPosition(s);
	wire[0] = (BYTE)((7 << 5) | (V3_TYPE_STANDARD << 1));
	const BYTE eighth = wire[7];
	wire[7] = wire[0];
	wire[0] = eighth;
	return rdpudp_receive(ctx->udp, wire, length);
}

static BOOL send_ack(TestCtx* ctx, UINT16 ack)
{
	const V3Out out = { .hasAck = TRUE, .ack = ack };
	return server_send_v3(ctx, &out);
}

static BOOL parse_v3(const BYTE* wire, size_t length, V3Packet* packet)
{
	BYTE buffer[1500] = WINPR_C_ARRAY_INIT;
	if ((length < 8) || (length > sizeof(buffer)))
		return FALSE;
	memcpy(buffer, wire, length);
	const BYTE eighth = buffer[7];
	buffer[7] = buffer[0];
	buffer[0] = eighth;

	memset(packet, 0, sizeof(*packet));
	const BYTE prefix = buffer[0];
	const BYTE shortLength = prefix >> 5;
	if (shortLength < 7)
		length = 1ull + shortLength;

	wStream sbuffer = WINPR_C_ARRAY_INIT;
	wStream* s = Stream_StaticConstInit(&sbuffer, buffer + 1, length - 1);
	if (!Stream_CheckAndLogRequiredLength(TAG, s, 2))
		return FALSE;
	const UINT16 header = Stream_Get_UINT16(s);
	packet->flags = header & 0x0FFF;
	packet->logWindow = (BYTE)(header >> 12);

	if (packet->flags & V3_ACK)
	{
		if (!Stream_CheckAndLogRequiredLength(TAG, s, 7))
			return FALSE;
		packet->ack = Stream_Get_UINT16(s);
		Stream_Seek(s, 4); /* receivedTS, sendAckTimeGapInMs */
		const size_t delayed = Stream_Get_UINT8(s) & 0x0F;
		if (!Stream_SafeSeek(s, delayed))
			return FALSE;
	}
	if ((packet->flags & V3_OVERHEADSIZE) && !Stream_SafeSeek(s, 1))
		return FALSE;
	if ((packet->flags & V3_DELAYACKINFO) && !Stream_SafeSeek(s, 3))
		return FALSE;
	if (packet->flags & V3_AOA)
	{
		if (!Stream_CheckAndLogRequiredLength(TAG, s, 2))
			return FALSE;
		packet->hasAoA = TRUE;
		packet->aoa = Stream_Get_UINT16(s);
	}
	if (packet->flags & V3_DATA)
	{
		if (!Stream_CheckAndLogRequiredLength(TAG, s, 2))
			return FALSE;
		packet->dataSeq = Stream_Get_UINT16(s);
	}
	if (packet->flags & V3_ACKVEC)
	{
		if (!Stream_CheckAndLogRequiredLength(TAG, s, 3))
			return FALSE;
		packet->vecBase = Stream_Get_UINT16(s);
		const BYTE control = Stream_Get_UINT8(s);
		if ((control & 0x80) && !Stream_SafeSeek(s, 4)) /* TimeStamp, SendAckTimeGapInMs */
			return FALSE;
		packet->vecLength = control & 0x7F;
		if (!Stream_CheckAndLogRequiredLength(TAG, s, packet->vecLength))
			return FALSE;
		Stream_Read(s, packet->vec, packet->vecLength);
	}
	if (packet->flags & V3_DATA)
	{
		if (!Stream_CheckAndLogRequiredLength(TAG, s, 2))
			return FALSE;
		packet->hasData = TRUE;
		packet->channelSeq = Stream_Get_UINT16(s);
		packet->payloadLength = Stream_GetRemainingLength(s);
		if (packet->payloadLength > sizeof(packet->payload))
			packet->payloadLength = sizeof(packet->payload);
		Stream_Read(s, packet->payload, packet->payloadLength);
	}
	return TRUE;
}

/* Reads everything the client sent, until nothing more arrives for waitMs. */
static BOOL drain(TestCtx* ctx, UINT32 waitMs)
{
	BYTE buffer[1500] = WINPR_C_ARRAY_INIT;
	ctx->seenCount = 0;
	size_t length = 0;
	while ((length = server_recv(ctx, buffer, sizeof(buffer), waitMs)) > 0)
	{
		V3Packet packet = WINPR_C_ARRAY_INIT;
		if (!parse_v3(buffer, length, &packet))
			return FALSE;
		if (ctx->seenCount == MAX_SEEN)
		{
			memmove(&ctx->seen[0], &ctx->seen[1], sizeof(ctx->seen[0]) * (MAX_SEEN - 1));
			ctx->seenCount--;
		}
		ctx->seen[ctx->seenCount++] = packet;
	}
	return TRUE;
}

/* Reads what the client sent until want DATA packets are in, or timeoutMs passed. */
static BOOL collect_data(TestCtx* ctx, size_t want, UINT32 timeoutMs)
{
	BYTE buffer[1500] = WINPR_C_ARRAY_INIT;
	ctx->seenCount = 0;
	size_t count = 0;
	while (count < want)
	{
		const size_t length = server_recv(ctx, buffer, sizeof(buffer), timeoutMs);
		if (length == 0)
			return FALSE;
		if (ctx->seenCount == MAX_SEEN)
			return FALSE;
		V3Packet* packet = &ctx->seen[ctx->seenCount++];
		if (!parse_v3(buffer, length, packet))
			return FALSE;
		if (packet->hasData)
			count++;
	}
	return TRUE;
}

/* The newest acknowledgement the client sent, ACK or ACK vector. */
static const V3Packet* last_ack(const TestCtx* ctx)
{
	for (size_t x = ctx->seenCount; x > 0; x--)
	{
		const V3Packet* packet = &ctx->seen[x - 1];
		if (packet->flags & (V3_ACK | V3_ACKVEC))
			return packet;
	}
	return nullptr;
}

static size_t count_data(const TestCtx* ctx)
{
	size_t count = 0;
	for (size_t x = 0; x < ctx->seenCount; x++)
	{
		if (ctx->seen[x].hasData)
			count++;
	}
	return count;
}

static const V3Packet* first_data(const TestCtx* ctx)
{
	for (size_t x = 0; x < ctx->seenCount; x++)
	{
		if (ctx->seen[x].hasData)
			return &ctx->seen[x];
	}
	return nullptr;
}

static BOOL delivered_is(const TestCtx* ctx, const char* expected)
{
	const size_t length = strlen(expected);
	return (Stream_GetPosition(ctx->delivered) == length) &&
	       (memcmp(Stream_Buffer(ctx->delivered), expected, length) == 0);
}

/* What was delivered after the first offset bytes. */
static BOOL delivered_tail_is(const TestCtx* ctx, size_t offset, const char* expected)
{
	const size_t length = strlen(expected);
	return (Stream_GetPosition(ctx->delivered) == offset + length) &&
	       (memcmp(Stream_Buffer(ctx->delivered) + offset, expected, length) == 0);
}

/* ---------------------------------------------------------------------------------------- */
/* Connection setup                                                                          */
/* ---------------------------------------------------------------------------------------- */

static const BYTE cookieHash[32] = { 0xAA, 0xAA, 0xAA, 0xAA, 0xAA, 0xAA, 0xAA, 0xAA,
	                                 0xAA, 0xAA, 0xAA, 0xAA, 0xAA, 0xAA, 0xAA, 0xAA,
	                                 0xAA, 0xAA, 0xAA, 0xAA, 0xAA, 0xAA, 0xAA, 0xAA,
	                                 0xAA, 0xAA, 0xAA, 0xAA, 0xAA, 0xAA, 0xAA, 0xAA };

typedef struct
{
	size_t length;
	UINT16 flags;
	UINT32 initialSequence;
	UINT16 version;
	BYTE cookie[32];
	BYTE raw[SYN_LENGTH]; /* the datagram as it came */
} SynInfo;

static void ctx_free(TestCtx* ctx)
{
	rdpudp_free(ctx->udp);
	if (ctx->server != INVALID_SOCKET)
		closesocket(ctx->server);
	Stream_Free(ctx->delivered, TRUE);
	memset(ctx, 0, sizeof(*ctx));
	ctx->server = INVALID_SOCKET;
}

/* Starts the client and reads its SYN, the connection is left in SYN_SENT. */
static BOOL ctx_start(TestCtx* ctx, BOOL offerV3, SynInfo* syn)
{
	memset(ctx, 0, sizeof(*ctx));
	ctx->server = INVALID_SOCKET;
	ctx->delivered = Stream_New(nullptr, 1024);
	if (!ctx->delivered || !server_open(ctx))
		return FALSE;

	ctx->udp = rdpudp_new(WLog_Get(TAG), offerV3 ? cookieHash : nullptr, on_receive, ctx);
	if (!ctx->udp)
		return FALSE;
	if (!rdpudp_connect(ctx->udp, (const struct sockaddr*)&ctx->serverAddr,
	                    sizeof(ctx->serverAddr)))
		return FALSE;

	BYTE buffer[1500] = WINPR_C_ARRAY_INIT;
	struct sockaddr_in from = WINPR_C_ARRAY_INIT;
	int fromLength = sizeof(from);
	const UINT64 deadline = GetTickCount64() + 1000;
	int rc = -1;
	while ((rc = _recvfrom(ctx->server, (char*)buffer, sizeof(buffer), 0, (struct sockaddr*)&from,
	                       &fromLength)) <= 0)
	{
		if (GetTickCount64() >= deadline)
			return FALSE;
		Sleep(1);
	}
	if (_connect(ctx->server, (const struct sockaddr*)&from, fromLength) != 0)
		return FALSE;

	wStream sbuffer = WINPR_C_ARRAY_INIT;
	wStream* s = Stream_StaticConstInit(&sbuffer, buffer, (size_t)rc);
	if (!Stream_CheckAndLogRequiredLength(TAG, s, 20))
		return FALSE;
	syn->length = (size_t)rc;
	if (syn->length <= sizeof(syn->raw))
		memcpy(syn->raw, buffer, syn->length);
	Stream_Seek(s, 6); /* snSourceAck, uReceiveWindowSize */
	syn->flags = Stream_Get_UINT16_BE(s);
	syn->initialSequence = Stream_Get_UINT32_BE(s);
	Stream_Seek(s, 6); /* MTUs, uSynExFlags */
	syn->version = Stream_Get_UINT16_BE(s);
	if (Stream_GetRemainingLength(s) >= sizeof(syn->cookie))
		Stream_Read(s, syn->cookie, sizeof(syn->cookie));
	return TRUE;
}

static BOOL send_syn_ack(TestCtx* ctx, UINT32 acknowledged, UINT16 version)
{
	BYTE wire[20] = WINPR_C_ARRAY_INIT;
	wStream sbuffer = WINPR_C_ARRAY_INIT;
	wStream* s = Stream_StaticInit(&sbuffer, wire, sizeof(wire));
	Stream_Write_UINT32_BE(s, acknowledged); /* snSourceAck */
	Stream_Write_UINT16_BE(s, 64);           /* uReceiveWindowSize */
	Stream_Write_UINT16_BE(s, FLAG_SYN | FLAG_ACK | FLAG_SYNEX);
	Stream_Write_UINT32_BE(s, 0x1000); /* snInitialSequenceNumber */
	Stream_Write_UINT16_BE(s, SYN_LENGTH);
	Stream_Write_UINT16_BE(s, SYN_LENGTH);
	Stream_Write_UINT16_BE(s, 0x0001); /* RDPUDP_VERSION_INFO_VALID */
	Stream_Write_UINT16_BE(s, version);
	return server_send_raw(ctx, wire, sizeof(wire));
}

/* A client connected with RDP-UDP version 3, the way a Windows server answers. */
static BOOL ctx_connect(TestCtx* ctx)
{
	SynInfo syn = WINPR_C_ARRAY_INIT;
	if (!ctx_start(ctx, TRUE, &syn))
		return FALSE;
	if (!send_syn_ack(ctx, syn.initialSequence, RDPUDP_PROTOCOL_VERSION_3))
		return FALSE;
	for (size_t x = 0; x < 100; x++)
	{
		if (!pump(ctx))
			return FALSE;
		if (rdpudp_get_state(ctx->udp) == RDPUDP_STATE_ESTABLISHED)
			return rdpudp_get_version(ctx->udp) == RDPUDP_PROTOCOL_VERSION_3;
	}
	return FALSE;
}

/* A client connected with RDP-UDP version 2. */
static BOOL ctx_connect_v2(TestCtx* ctx)
{
	SynInfo syn = WINPR_C_ARRAY_INIT;
	if (!ctx_start(ctx, FALSE, &syn))
		return FALSE;
	if (!send_syn_ack(ctx, syn.initialSequence, RDPUDP_PROTOCOL_VERSION_2))
		return FALSE;
	for (size_t x = 0; x < 100; x++)
	{
		if (!pump(ctx))
			return FALSE;
		if (rdpudp_get_state(ctx->udp) == RDPUDP_STATE_ESTABLISHED)
			return rdpudp_get_version(ctx->udp) == RDPUDP_PROTOCOL_VERSION_2;
	}
	return FALSE;
}

/* Delivers count chunks of one byte from the server, the stream moving on from channel
 * sequence *channel and data sequence *dataSeq. A batch stays well inside the socket buffer of
 * the client, which loses datagrams beyond it like any other. */
static BOOL stream_ahead(TestCtx* ctx, UINT16* dataSeq, UINT16* channel, size_t count)
{
	while (count > 0)
	{
		const size_t batch = (count > 64) ? 64 : count;
		for (size_t x = 0; x < batch; x++)
		{
			if (!send_data(ctx, *dataSeq, *channel, "."))
				return FALSE;
			(*dataSeq)++;
			(*channel)++;
		}
		if (!pump(ctx) || !drain(ctx, 0))
			return FALSE;
		count -= batch;
	}
	return TRUE;
}

/* ---------------------------------------------------------------------------------------- */
/* The SYN exchange                                                                          */
/* ---------------------------------------------------------------------------------------- */

static BOOL syn_offers_version_3_with_the_cookie_hash(void)
{
	BOOL rc = FALSE;
	TestCtx ctx = WINPR_C_ARRAY_INIT;
	SynInfo syn = WINPR_C_ARRAY_INIT;
	CHECK(ctx_start(&ctx, TRUE, &syn));
	/* [MS-RDPEUDP] 3.1.5.1.1: zero padded to the MTU, which validates the path MTU */
	CHECK(syn.length == SYN_LENGTH);
	CHECK((syn.flags & (FLAG_SYN | FLAG_SYNEX)) == (FLAG_SYN | FLAG_SYNEX));
	CHECK(syn.version == RDPUDP_PROTOCOL_VERSION_3);
	CHECK(memcmp(syn.cookie, cookieHash, sizeof(cookieHash)) == 0);
	rc = TRUE;
fail:
	ctx_free(&ctx);
	return rc;
}

static BOOL syn_offers_version_2_without_a_cookie_hash(void)
{
	BOOL rc = FALSE;
	TestCtx ctx = WINPR_C_ARRAY_INIT;
	SynInfo syn = WINPR_C_ARRAY_INIT;
	CHECK(ctx_start(&ctx, FALSE, &syn));
	CHECK(syn.length == SYN_LENGTH);
	CHECK(syn.version == RDPUDP_PROTOCOL_VERSION_2);
	rc = TRUE;
fail:
	ctx_free(&ctx);
	return rc;
}

/* ---------------------------------------------------------------------------------------- */
/* Receiving                                                                                 */
/* ---------------------------------------------------------------------------------------- */

static BOOL dummy_packets_are_acknowledged_but_not_delivered(void)
{
	BOOL rc = FALSE;
	TestCtx ctx = WINPR_C_ARRAY_INIT;
	CHECK(ctx_connect(&ctx));

	const V3Out dummy = { .dummy = TRUE,
		                  .hasData = TRUE,
		                  .dataSeq = FIRST_SEQUENCE,
		                  .channelSeq = 1,
		                  .payload = (const BYTE*)"junk",
		                  .payloadLength = 4 };
	CHECK(server_send_v3(&ctx, &dummy));
	CHECK(pump(&ctx));
	CHECK(delivered_is(&ctx, ""));

	/* the dummy took no channel sequence, this is the first chunk of the stream */
	CHECK(send_data(&ctx, FIRST_SEQUENCE + 1, 1, "payload"));
	CHECK(pump(&ctx));
	CHECK(delivered_is(&ctx, "payload"));

	CHECK(drain(&ctx, 20));
	const V3Packet* ack = last_ack(&ctx);
	CHECK(ack && (ack->flags & V3_ACK));
	CHECK(ack->ack == FIRST_SEQUENCE + 1);
	rc = TRUE;
fail:
	ctx_free(&ctx);
	return rc;
}

/* A lost chunk comes back under a new data sequence number with its original channel sequence,
 * so it arrives after the chunks that follow it. Handing the stream up in arrival order
 * corrupts the TLS record layer above. */
static BOOL retransmission_is_reordered_back_into_the_stream(void)
{
	BOOL rc = FALSE;
	TestCtx ctx = WINPR_C_ARRAY_INIT;
	CHECK(ctx_connect(&ctx));
	CHECK(send_data(&ctx, 100, 1, "a"));
	CHECK(send_data(&ctx, 101, 3, "c"));
	CHECK(send_data(&ctx, 102, 4, "d"));
	CHECK(pump(&ctx));
	CHECK(delivered_is(&ctx, "a"));

	CHECK(send_data(&ctx, 103, 2, "b"));
	CHECK(pump(&ctx));
	CHECK(delivered_is(&ctx, "abcd"));
	rc = TRUE;
fail:
	ctx_free(&ctx);
	return rc;
}

/* Received datagrams are not bounded by the MTU - Windows servers exceed it during the TLS
 * handshake - so chunks buffered behind a gap are bounded in total bytes instead. The window
 * is 32767 chunks deep; without the bound, datagrams of up to 64 KiB would buffer close to
 * 2 GiB per connection. Chunks beyond the budget are dropped as if lost: unacknowledged,
 * they come back as retransmissions once the gap has closed. */
static BOOL chunks_behind_a_gap_are_bounded_in_total_bytes(void)
{
	BOOL rc = FALSE;
	TestCtx ctx = WINPR_C_ARRAY_INIT;
	static BYTE payload[60000];
	memset(payload, 0x5A, sizeof(payload));
	CHECK(ctx_connect(&ctx));

	CHECK(send_data(&ctx, FIRST_SEQUENCE, 1, "a"));
	CHECK(pump(&ctx));
	CHECK(delivered_is(&ctx, "a"));

	/* channel 2 never arrives: behind the gap, 800 chunks of 60,000 bytes arrive, 48 MiB in
	 * total. The receive budget of window × MTU (32767 × 1232 = 40,368,944 bytes) holds 672
	 * of them; the rest are dropped as if lost. */
	const size_t chunkSize = sizeof(payload);
	const size_t count = 800;
	for (size_t x = 0; x < count; x++)
	{
		CHECK(inject_v3_data(&ctx, (UINT16)(FIRST_SEQUENCE + 1 + x), (UINT16)(3 + x), payload,
		                     chunkSize));
	}
	/* nothing moves while the gap is open */
	CHECK(Stream_GetPosition(ctx.delivered) == 1);

	/* the gap closes: the chunk next in line is exempt from the budget, and the buffered
	 * chunks drain behind it */
	CHECK(inject_v3_data(&ctx, (UINT16)(FIRST_SEQUENCE + 1 + count), 2, (const BYTE*)"b", 1));
	const size_t budgeted = (32767ull * 1232ull) / chunkSize;
	CHECK(budgeted < count);
	CHECK(Stream_GetPosition(ctx.delivered) == 2 + budgeted * chunkSize);

	/* the dropped chunks come back under new data sequence numbers and complete the stream,
	 * the budget drained by then */
	for (size_t x = budgeted; x < count; x++)
	{
		CHECK(inject_v3_data(&ctx, (UINT16)(FIRST_SEQUENCE + 2 + count + (x - budgeted)),
		                     (UINT16)(3 + x), payload, chunkSize));
	}
	CHECK(Stream_GetPosition(ctx.delivered) == 2 + count * chunkSize);
	CHECK(rdpudp_get_state(ctx.udp) == RDPUDP_STATE_ESTABLISHED);
	rc = TRUE;
fail:
	ctx_free(&ctx);
	return rc;
}

/* Versions 1 and 2 share the single sequence space of stream and datagrams; the byte budget
 * bounds their out-of-order buffering the same way. */
static BOOL v2_chunks_behind_a_gap_are_bounded_in_total_bytes(void)
{
	BOOL rc = FALSE;
	TestCtx ctx = WINPR_C_ARRAY_INIT;
	static BYTE payload[60000];
	memset(payload, 0x5A, sizeof(payload));
	CHECK(ctx_connect_v2(&ctx));

	/* the stream starts at the peer's initial sequence number plus one, 0x1001 here */
	CHECK(inject_v1_data(&ctx, 0x1001, (const BYTE*)"a", 1));
	CHECK(delivered_is(&ctx, "a"));

	/* 0x1002 never arrives: behind the gap, 800 chunks of 60,000 bytes arrive, 48 MiB in
	 * total. The receive budget of window × MTU (32767 × 1232 = 40,368,944 bytes) holds 672
	 * of them; the rest are dropped as if lost. */
	const size_t chunkSize = sizeof(payload);
	const size_t count = 800;
	for (size_t x = 0; x < count; x++)
		CHECK(inject_v1_data(&ctx, (UINT32)(0x1003 + x), payload, chunkSize));
	CHECK(Stream_GetPosition(ctx.delivered) == 1);

	/* the gap closes: the chunk next in line is exempt from the budget, and the buffered
	 * chunks drain behind it */
	CHECK(inject_v1_data(&ctx, 0x1002, (const BYTE*)"b", 1));
	const size_t budgeted = (32767ull * 1232ull) / chunkSize;
	CHECK(budgeted < count);
	CHECK(Stream_GetPosition(ctx.delivered) == 2 + budgeted * chunkSize);

	/* the dropped chunks come back and complete the stream, the budget drained by then */
	for (size_t x = budgeted; x < count; x++)
		CHECK(inject_v1_data(&ctx, (UINT32)(0x1003 + x), payload, chunkSize));
	CHECK(Stream_GetPosition(ctx.delivered) == 2 + count * chunkSize);
	CHECK(rdpudp_get_state(ctx.udp) == RDPUDP_STATE_ESTABLISHED);
	rc = TRUE;
fail:
	ctx_free(&ctx);
	return rc;
}

/* An AckOfAcks writes off a data sequence number the peer stopped resending (a dummy). It moves
 * the window, the stream is ordered by channel sequence and stays as it is. */
static BOOL ack_of_acks_advances_the_window_without_touching_the_stream(void)
{
	BOOL rc = FALSE;
	TestCtx ctx = WINPR_C_ARRAY_INIT;
	CHECK(ctx_connect(&ctx));
	CHECK(send_data(&ctx, 100, 1, "a"));
	/* 101 is a dummy that never arrives */
	CHECK(send_data(&ctx, 102, 2, "b"));
	CHECK(pump(&ctx));
	CHECK(delivered_is(&ctx, "ab"));
	CHECK(drain(&ctx, 20));
	const V3Packet* ack = last_ack(&ctx);
	CHECK(ack && (ack->flags & V3_ACKVEC) && (ack->vecBase == 101));

	CHECK(send_aoa(&ctx, 102));
	CHECK(pump(&ctx));
	CHECK(drain(&ctx, 20));
	ack = last_ack(&ctx);
	CHECK(ack && (ack->flags & V3_ACK));
	CHECK(ack->ack == 102);
	CHECK(delivered_is(&ctx, "ab"));
	rc = TRUE;
fail:
	ctx_free(&ctx);
	return rc;
}

/* An AckOfAcks with nothing else is how a server that has heard nothing for 8 seconds asks
 * whether the client is still there. Each one is answered with an ACK at once: the next
 * keepalive could be 4 seconds away, and the server's timeout closer than that. */
static BOOL ack_of_acks_on_its_own_is_answered(void)
{
	BOOL rc = FALSE;
	TestCtx ctx = WINPR_C_ARRAY_INIT;
	CHECK(ctx_connect(&ctx));
	CHECK(send_data(&ctx, 100, 1, "a"));
	CHECK(pump(&ctx));
	CHECK(drain(&ctx, 30));
	const V3Packet* ack = last_ack(&ctx);
	CHECK(ack && (ack->flags & V3_ACK) && (ack->ack == 100));

	for (size_t x = 0; x < 2; x++)
	{
		/* the base the client is at: nothing moves, and it still answers */
		CHECK(send_aoa(&ctx, 101));
		CHECK(pump(&ctx));
		CHECK(drain(&ctx, 30));
		ack = last_ack(&ctx);
		CHECK(ack && (ack->flags & V3_ACK) && (ack->ack == 100));
	}
	CHECK(delivered_is(&ctx, "a"));
	rc = TRUE;
fail:
	ctx_free(&ctx);
	return rc;
}

static BOOL send_data_aoa(TestCtx* ctx, UINT16 dataSeq, UINT16 channelSeq, const char* text,
                          UINT16 aoa)
{
	const V3Out out = { .hasAoA = TRUE,
		                .aoa = aoa,
		                .hasData = TRUE,
		                .dataSeq = dataSeq,
		                .channelSeq = channelSeq,
		                .payload = (const BYTE*)text,
		                .payloadLength = strlen(text) };
	return server_send_v3(ctx, &out);
}

/* Windows at times sends a data packet with the next sequence number as its AckOfAcks, past the
 * packet itself. Its chunk is still data: dropped but acknowledged, it is never resent and the
 * stream stops for good behind it. */
static BOOL ack_of_acks_past_its_own_packet_keeps_the_chunk(void)
{
	BOOL rc = FALSE;
	TestCtx ctx = WINPR_C_ARRAY_INIT;
	CHECK(ctx_connect(&ctx));
	CHECK(send_data(&ctx, 100, 1, "a"));
	CHECK(send_data_aoa(&ctx, 101, 2, "b", 102));
	CHECK(send_data_aoa(&ctx, 102, 3, "c", 102));
	CHECK(pump(&ctx));
	CHECK(delivered_is(&ctx, "abc"));
	CHECK(drain(&ctx, 20));
	const V3Packet* ack = last_ack(&ctx);
	CHECK(ack && (ack->flags & V3_ACK) && (ack->ack == 102));
	rc = TRUE;
fail:
	ctx_free(&ctx);
	return rc;
}

/* With its AckOfAcks past the packet itself, the peer has the acknowledgment for that packet
 * already. Windows ends the connection on an ACK vector reporting it: 00e4 with AckOfAcks 00e5 in
 * a capture, its ACK vector followed 0.8 s later. */
static BOOL ack_of_acks_past_its_own_packet_gets_no_ack_vector(void)
{
	BOOL rc = FALSE;
	TestCtx ctx = WINPR_C_ARRAY_INIT;
	CHECK(ctx_connect(&ctx));
	CHECK(send_data(&ctx, 100, 1, "a"));
	CHECK(pump(&ctx));
	CHECK(drain(&ctx, 20));

	CHECK(send_data_aoa(&ctx, 101, 2, "b", 102));
	CHECK(send_data_aoa(&ctx, 102, 3, "c", 102));
	CHECK(pump(&ctx));
	CHECK(delivered_is(&ctx, "abc"));
	CHECK(drain(&ctx, 20));
	for (size_t x = 0; x < ctx.seenCount; x++)
		CHECK(!(ctx.seen[x].flags & V3_ACKVEC));
	const V3Packet* ack = last_ack(&ctx);
	CHECK(ack && (ack->flags & V3_ACK) && (ack->ack == 102));
	rc = TRUE;
fail:
	ctx_free(&ctx);
	return rc;
}

/* The same further ahead: the chunk is kept and the sequence numbers the AckOfAcks gives up are
 * not reported missing afterwards. */
static BOOL ack_of_acks_far_past_its_own_packet_keeps_the_chunk(void)
{
	BOOL rc = FALSE;
	TestCtx ctx = WINPR_C_ARRAY_INIT;
	CHECK(ctx_connect(&ctx));
	CHECK(send_data(&ctx, 100, 1, "a"));
	CHECK(send_data_aoa(&ctx, 101, 2, "b", 104));
	CHECK(send_data(&ctx, 104, 3, "c"));
	CHECK(pump(&ctx));
	CHECK(delivered_is(&ctx, "abc"));
	CHECK(drain(&ctx, 20));
	const V3Packet* ack = last_ack(&ctx);
	CHECK(ack && (ack->flags & V3_ACK) && (ack->ack == 104));
	rc = TRUE;
fail:
	ctx_free(&ctx);
	return rc;
}

/* A packet the peer gave up on with an AckOfAcks can still arrive late. Its chunk fills the hole
 * at once ([MS-RDPEUDP2] 3.1.1.2.4.2), and the resend that follows is not handed up twice. */
static BOOL late_packet_behind_the_window_fills_the_hole(void)
{
	BOOL rc = FALSE;
	TestCtx ctx = WINPR_C_ARRAY_INIT;
	CHECK(ctx_connect(&ctx));
	CHECK(send_data(&ctx, 100, 1, "a"));
	/* 101, carrying channel sequence 2, is delayed */
	CHECK(send_data(&ctx, 102, 3, "c"));
	CHECK(send_aoa(&ctx, 102));
	CHECK(pump(&ctx));
	CHECK(delivered_is(&ctx, "a"));

	CHECK(send_data(&ctx, 101, 2, "b"));
	CHECK(pump(&ctx));
	CHECK(delivered_is(&ctx, "abc"));

	/* the peer's resend of channel sequence 2 */
	CHECK(send_data(&ctx, 103, 2, "b"));
	CHECK(send_data(&ctx, 104, 4, "d"));
	CHECK(pump(&ctx));
	CHECK(delivered_is(&ctx, "abcd"));
	rc = TRUE;
fail:
	ctx_free(&ctx);
	return rc;
}

/* The peer resends a packet when our acknowledgement got lost. Staying silent would make it
 * resend until it gives up. */
static BOOL retransmitted_packets_are_acknowledged_again(void)
{
	BOOL rc = FALSE;
	TestCtx ctx = WINPR_C_ARRAY_INIT;
	CHECK(ctx_connect(&ctx));
	CHECK(send_data(&ctx, 100, 1, "first"));
	CHECK(pump(&ctx));
	CHECK(drain(&ctx, 20));
	CHECK(last_ack(&ctx));

	CHECK(send_data(&ctx, 100, 1, "first"));
	CHECK(pump(&ctx));
	CHECK(delivered_is(&ctx, "first"));
	CHECK(drain(&ctx, 20));
	/* behind the window now, it is acknowledged on its own: one run of one received packet */
	const V3Packet* ack = last_ack(&ctx);
	CHECK(ack && (ack->flags & V3_ACKVEC) && (ack->vecBase == 100) && (ack->vecLength == 1) &&
	      (ack->vec[0] == (0x80 | 0x40 | 1)));
	rc = TRUE;
fail:
	ctx_free(&ctx);
	return rc;
}

typedef struct
{
	BOOL hasAck;
	UINT16 ack;
	BOOL hasVector;
	UINT16 vectorBase;
	UINT16 lastChannel;
	UINT16 watchedChannel;
	UINT32 watchedSends;
	size_t delivered; /* Number of data chunks passed to the receive callback */
	size_t sends;     /* Total number of datagrams sent */
	size_t dataSends; /* Number of datagrams carrying data */
	size_t aoaSends;  /* Count of data datagrams that also carry AckOfAcks */
	size_t baseSends; /* Datagrams with an AckOfAcks and nothing else */
	UINT16 base;      /* The AckOfAcks of the last of those */
	BOOL hasDataSeq;
	UINT16 lastDataSeq; /* Sequence number of the most recent data datagram */
} ServerSent;

/* Server test clock in nanoseconds; advanced manually instead of sleeping. */
static UINT64 g_serverTime = 1000000000000ULL;

static UINT64 server_clock(WINPR_ATTR_UNUSED void* custom)
{
	return g_serverTime;
}

static BOOL server_on_receive(void* custom, WINPR_ATTR_UNUSED const BYTE* data,
                              WINPR_ATTR_UNUSED size_t length)
{
	ServerSent* sent = custom;
	sent->delivered++;
	return TRUE;
}

static BOOL server_on_send(void* custom, const BYTE* data, size_t length)
{
	ServerSent* sent = custom;
	sent->sends++;
	V3Packet packet = WINPR_C_ARRAY_INIT;
	if (!parse_v3(data, length, &packet))
		return TRUE;
	if (packet.flags & V3_ACK)
	{
		sent->hasAck = TRUE;
		sent->ack = packet.ack;
	}
	if (packet.flags & V3_ACKVEC)
	{
		sent->hasVector = TRUE;
		sent->vectorBase = packet.vecBase;
	}
	if (packet.hasAoA && !packet.hasData && !(packet.flags & (V3_ACK | V3_ACKVEC)))
	{
		sent->baseSends++;
		sent->base = packet.aoa;
	}
	if (packet.hasData)
	{
		sent->hasDataSeq = TRUE;
		sent->lastDataSeq = packet.dataSeq;
		sent->lastChannel = packet.channelSeq;
		if (packet.channelSeq == sent->watchedChannel)
			sent->watchedSends++;
		sent->dataSends++;
		if (packet.hasAoA)
			sent->aoaSends++;
	}
	return TRUE;
}

static BOOL server_receive_data(rdpUdp* udp, UINT16 dataSeq, UINT16 channelSeq)
{
	BYTE wire[32] = WINPR_C_ARRAY_INIT;
	wStream sbuffer = WINPR_C_ARRAY_INIT;
	wStream* s = Stream_StaticInit(&sbuffer, wire, sizeof(wire));
	Stream_Seek(s, 1); /* Skip the prefix byte */
	Stream_Write_UINT16(s, (UINT16)(V3_DATA | (15u << 12)));
	Stream_Write_UINT16(s, dataSeq);
	Stream_Write_UINT16(s, channelSeq);
	Stream_Write(s, "abcd", 4);
	const size_t length = Stream_GetPosition(s);
	wire[0] = (BYTE)((7 << 5) | (V3_TYPE_STANDARD << 1));
	const BYTE eighth = wire[7];
	wire[7] = wire[0];
	wire[0] = eighth;
	return rdpudp_receive(udp, wire, length);
}

/* Data packet containing an AckOfAcks (AOA). */
static BOOL server_receive_data_with_aoa(rdpUdp* udp, UINT16 dataSeq, UINT16 channelSeq, UINT16 aoa)
{
	BYTE wire[32] = WINPR_C_ARRAY_INIT;
	wStream sbuffer = WINPR_C_ARRAY_INIT;
	wStream* s = Stream_StaticInit(&sbuffer, wire, sizeof(wire));
	Stream_Seek(s, 1); /* Skip the prefix byte */
	Stream_Write_UINT16(s, (UINT16)(V3_DATA | V3_AOA | (15u << 12)));
	Stream_Write_UINT16(s, aoa); /* Write the AckOfAcks field */
	Stream_Write_UINT16(s, dataSeq);
	Stream_Write_UINT16(s, channelSeq);
	Stream_Write(s, "abcd", 4);
	const size_t length = Stream_GetPosition(s);
	wire[0] = (BYTE)((7 << 5) | (V3_TYPE_STANDARD << 1));
	const BYTE eighth = wire[7];
	wire[7] = wire[0];
	wire[0] = eighth;
	return rdpudp_receive(udp, wire, length);
}

/* Data packet where AckOfAcks equals its own sequence number; the client will not resend
 * anything below it. */
static BOOL server_receive_data_aoa(rdpUdp* udp, UINT16 dataSeq, UINT16 channelSeq)
{
	return server_receive_data_with_aoa(udp, dataSeq, channelSeq, dataSeq);
}

/* Advance clock in 5ms steps, running timers after each step. */
static BOOL server_run_timers(rdpUdp* udp, UINT32 waitMs)
{
	for (UINT32 x = 0; x < waitMs; x += 5)
	{
		g_serverTime += 5ULL * 1000000ULL;
		if (!rdpudp_check(udp))
			return FALSE;
	}
	return TRUE;
}

/* Version 3 SYN padded to MTU. */
static void server_make_syn(BYTE syn[SYN_LENGTH])
{
	memset(syn, 0, SYN_LENGTH);
	wStream sbuffer = WINPR_C_ARRAY_INIT;
	wStream* s = Stream_StaticInit(&sbuffer, syn, SYN_LENGTH);
	Stream_Write_UINT32_BE(s, 0xFFFFFFFF);      /* Source acknowledgement number */
	Stream_Write_UINT16_BE(s, 64);              /* Receive window size */
	Stream_Write_UINT16_BE(s, 0x0001 | 0x1000); /* Set RDPUDP_FLAG_SYN and RDPUDP_FLAG_SYNEX */
	Stream_Write_UINT32_BE(s, 1000);            /* Initial sequence number */
	Stream_Write_UINT16_BE(s, SYN_LENGTH);      /* Upstream Maximum Transmission Unit (MTU) */
	Stream_Write_UINT16_BE(s, SYN_LENGTH);      /* Downstream MTU */
	Stream_Write_UINT16_BE(s, 0x0001);          /* Set the RDPUDP_VERSION_INFO_VALID flag */
	Stream_Write_UINT16_BE(s, RDPUDP_PROTOCOL_VERSION_3);
}

/* Server connection using the test clock that has accepted a version 3 SYN. */
static rdpUdp* server_accept(ServerSent* sent)
{
	rdpUdp* udp = rdpudp_new(WLog_Get(TAG), nullptr, server_on_receive, sent);
	if (!udp)
		return nullptr;
	rdpudp_set_clock(udp, server_clock, nullptr);

	BYTE syn[1232];
	server_make_syn(syn);
	if (!rdpudp_accept(udp, server_on_send, sent, syn, sizeof(syn)))
	{
		rdpudp_free(udp);
		return nullptr;
	}
	return udp;
}

/* mstsc closes the connection if it receives an ACK vector for a duplicate old packet. */
static BOOL server_does_not_report_a_packet_behind_its_window(void)
{
	BOOL rc = FALSE;
	ServerSent sent = WINPR_C_ARRAY_INIT;
	rdpUdp* udp = server_accept(&sent);
	if (!udp)
		return FALSE;

	/* The client's first data packet contains its AckOfAcks. */
	if (!server_receive_data_aoa(udp, 100, 1))
		goto out;
	for (UINT16 x = 1; x < 3; x++)
	{
		if (!server_receive_data(udp, (UINT16)(100 + x), (UINT16)(1 + x)))
			goto out;
	}
	if (!server_run_timers(udp, 100) || !sent.hasAck || (sent.ack != 102) || sent.hasVector)
		goto out;

	/* Duplicate already covered by cumulative ACK. */
	if (!server_receive_data(udp, 100, 1) || !server_run_timers(udp, 100) || sent.hasVector)
		goto out;

	/* Real gap should still be reported. */
	if (!server_receive_data(udp, 104, 5) || !server_run_timers(udp, 100) || !sent.hasVector ||
	    (sent.vectorBase != 103))
		goto out;

	rc = TRUE;
out:
	rdpudp_free(udp);
	return rc;
}

/* FreeRDP clients only include an AckOfAcks in the first data packet. If that packet is lost
 * or delayed, taking the base from a subsequent packet would place it below the window,
 * and the cumulative ACK would inform the client that it arrived. */
static BOOL server_takes_its_base_from_an_ackofacks(void)
{
	BOOL rc = FALSE;
	ServerSent sent = WINPR_C_ARRAY_INIT;
	rdpUdp* udp = server_accept(&sent);
	if (!udp)
		return FALSE;

	/* The second packet arrives first; no acknowledgments should be sent. */
	if (!server_receive_data(udp, 101, 2) || !server_run_timers(udp, 100) || sent.hasAck ||
	    sent.hasVector)
		goto out;
	/* Now receive the first packet, which contains the AckOfAcks. */
	if (!server_receive_data_aoa(udp, 102, 1) || !server_run_timers(udp, 100))
		goto out;
	/* The window base is now 102: packet 101 was ignored, and chunk 2 must be resent. */
	if (!sent.hasAck || (sent.ack != 102) || (sent.delivered != 1))
		goto out;
	rc = TRUE;
out:
	rdpudp_free(udp);
	return rc;
}

/* Input chunks with channel sequence numbers from first to last, one per packet. */
static BOOL server_receive_chunks(rdpUdp* udp, UINT16* dataSeq, UINT16 first, UINT16 last)
{
	for (UINT16 channel = first; channel <= last; channel++)
	{
		if (!server_receive_data(udp, (*dataSeq)++, channel))
			return FALSE;
	}
	return TRUE;
}

/* Buffer only a few chunks after a gap until the client proves its cookie to prevent memory
 * exhaustion by attackers who only know the cookie hash. */
static BOOL server_limits_buffered_chunks_until_verified(void)
{
	BOOL rc = FALSE;
	ServerSent unverified = WINPR_C_ARRAY_INIT;
	ServerSent verified = WINPR_C_ARRAY_INIT;
	rdpUdp* a = server_accept(&unverified);
	rdpUdp* b = server_accept(&verified);
	if (!a || !b)
		goto out;
	rdpudp_set_peer_verified(b);

	/* Chunk 129 arrives first (128 ahead of expected) with the client's first AckOfAcks,
	 * followed by chunks 1..128 to fill the gap. */
	UINT16 seqA = 101;
	UINT16 seqB = 101;
	if (!server_receive_data_aoa(a, 100, 129) || !server_receive_chunks(a, &seqA, 1, 128) ||
	    !server_receive_data_aoa(b, 100, 129) || !server_receive_chunks(b, &seqB, 1, 128))
		goto out;

	/* Unverified, chunk 129 is dropped and must be retransmitted. */
	rc = (unverified.delivered == 128) && (verified.delivered == 129);
out:
	rdpudp_free(a);
	rdpudp_free(b);
	return rc;
}

/* SYN must be padded to MTU; shorter SYNs from spoofed sources could be used for
 * amplification attacks via the larger SYN+ACK response. */
static BOOL server_refuses_a_short_syn(void)
{
	ServerSent sent = WINPR_C_ARRAY_INIT;
	rdpUdp* udp = rdpudp_new(WLog_Get(TAG), nullptr, server_on_receive, &sent);
	if (!udp)
		return FALSE;

	BYTE syn[1232];
	server_make_syn(syn);
	const BOOL refused = !rdpudp_accept(udp, server_on_send, &sent, syn, 64) &&
	                     !rdpudp_accept(udp, server_on_send, &sent, syn, sizeof(syn) - 1);
	BYTE hash[32] = WINPR_C_ARRAY_INIT;
	const BOOL noHash = !rdpudp_get_syn_cookie_hash(syn, 64, hash) &&
	                    rdpudp_get_syn_cookie_hash(syn, sizeof(syn), hash);
	rdpudp_free(udp);
	return refused && noHash && (sent.sends == 0);
}

/* Input a cumulative ACK from the client. */
static BOOL server_receive_ack(rdpUdp* udp, UINT16 ack)
{
	BYTE wire[32] = WINPR_C_ARRAY_INIT;
	wStream sbuffer = WINPR_C_ARRAY_INIT;
	wStream* s = Stream_StaticInit(&sbuffer, wire, sizeof(wire));
	Stream_Seek(s, 1); /* Skip the prefix byte */
	Stream_Write_UINT16(s, (UINT16)(V3_ACK | (15u << 12)));
	Stream_Write_UINT16(s, ack); /* Sequence number */
	write_uint24(s, 0);          /* Received timestamp */
	Stream_Write_UINT8(s, 0);    /* The sendAckTimeGap field */
	Stream_Write_UINT8(s, 0);    /* Number of delayed ACKs */
	const size_t length = Stream_GetPosition(s);
	wire[0] = (BYTE)((7 << 5) | (V3_TYPE_STANDARD << 1));
	const BYTE eighth = wire[7];
	wire[7] = wire[0];
	wire[0] = eighth;
	return rdpudp_receive(udp, wire, length);
}

/* Client determines the server's sequence space start from the first AckOfAcks. If initial
 * data is lost, a later packet without AckOfAcks may be used as the start, causing the
 * client to ack lost packets. Thus, every data packet carries AckOfAcks until the client
 * sends an ACK. */
static BOOL server_repeats_ack_of_acks_until_the_first_ack(void)
{
	BOOL rc = FALSE;
	ServerSent sent = WINPR_C_ARRAY_INIT;
	rdpUdp* udp = server_accept(&sent);
	if (!udp)
		return FALSE;

	for (size_t x = 0; x < 3; x++)
	{
		if (!rdpudp_send(udp, (const BYTE*)"abcd", 4))
			goto out;
	}
	if (!server_run_timers(udp, 5) || (sent.dataSends != 3) || (sent.aoaSends != 3))
	{
		(void)fprintf(stderr, "before the ACK: %" PRIuz " data, %" PRIuz " with AckOfAcks\n",
		              sent.dataSends, sent.aoaSends);
		goto out;
	}

	/* After the first ACK, AckOfAcks is only resent when the base moves. */
	if (!server_receive_ack(udp, 102))
		goto out;
	sent.dataSends = 0;
	sent.aoaSends = 0;
	for (size_t x = 0; x < 2; x++)
	{
		if (!rdpudp_send(udp, (const BYTE*)"efgh", 4))
			goto out;
	}
	if (!server_run_timers(udp, 5))
		goto out;
	rc = (sent.dataSends == 2) && (sent.aoaSends == 1);
	if (!rc)
		(void)fprintf(stderr, "after the ACK: %" PRIuz " data, %" PRIuz " with AckOfAcks\n",
		              sent.dataSends, sent.aoaSends);
out:
	rdpudp_free(udp);
	return rc;
}

/* An ACK past the last datagram the server sent can only be forged, e.g. by someone who saw
 * the cookie hash in the SYN and spoofs the client's address. It must not acknowledge
 * anything, so the data is still resent after the retransmit timeout. */
static BOOL server_ignores_an_ack_past_what_it_sent(void)
{
	BOOL rc = FALSE;
	ServerSent sent = WINPR_C_ARRAY_INIT;
	rdpUdp* udp = server_accept(&sent);
	if (!udp)
		return FALSE;

	for (size_t x = 0; x < 3; x++)
	{
		if (!rdpudp_send(udp, (const BYTE*)"abcd", 4))
			goto out;
	}
	if (!server_run_timers(udp, 5) || (sent.dataSends != 3))
		goto out;

	/* data sequence numbers 100 to 102 are out; 0x2000 is far past them */
	if (!server_receive_ack(udp, 0x2000))
		goto out;
	sent.dataSends = 0;
	if (!server_run_timers(udp, 1500))
		goto out;
	rc = (sent.dataSends >= 1);
	if (!rc)
		(void)fprintf(stderr, "a forged ACK stopped the resends\n");
out:
	rdpudp_free(udp);
	return rc;
}

/* A FreeRDP client that loses track of server sequence numbers after a silence may report a
 * packet in an ACK vector that only looks behind its window. The base is not the first
 * missing packet, meaning data below it was not received. */
static BOOL server_keeps_what_lies_below_a_behind_report(void)
{
	BOOL rc = FALSE;
	ServerSent sent = WINPR_C_ARRAY_INIT;
	rdpUdp* udp = server_accept(&sent);
	if (!udp)
		return FALSE;

	for (size_t x = 0; x < 3; x++)
	{
		if (!rdpudp_send(udp, (const BYTE*)"abcd", 4))
			goto out;
	}
	if (!server_run_timers(udp, 5) || (sent.dataSends != 3))
		goto out;

	/* ACK vector with base 101 reporting 101 as received; packet 100 remains unacknowledged. */
	BYTE wire[32] = WINPR_C_ARRAY_INIT;
	wStream sbuffer = WINPR_C_ARRAY_INIT;
	wStream* s = Stream_StaticInit(&sbuffer, wire, sizeof(wire));
	Stream_Seek(s, 1); /* Advance the stream pointer past the prefix byte */
	Stream_Write_UINT16(s, (UINT16)(V3_ACKVEC | (15u << 12)));
	Stream_Write_UINT16(s, 101);            /* Set the base sequence number */
	Stream_Write_UINT8(s, 1);               /* No timestamp; codedAckVecSize is 1 */
	Stream_Write_UINT8(s, 0x80 | 0x40 | 1); /* Indicates a run of one received packet */
	/* The prefix stores the length; 6 bytes follow it, and the datagram is padded to 8 bytes. */
	const size_t layout = Stream_GetPosition(s) - 1;
	const size_t length = 8;
	wire[0] = (BYTE)((layout << 5) | (V3_TYPE_STANDARD << 1));
	const BYTE eighth = wire[7];
	wire[7] = wire[0];
	wire[0] = eighth;
	if (!rdpudp_receive(udp, wire, length))
		goto out;

	/* Chunk 1 was sent in packet 100; it remains unacknowledged and should be resent. */
	sent.watchedChannel = 1;
	sent.watchedSends = 0;
	if (!server_run_timers(udp, 1500))
		goto out;
	rc = (sent.watchedSends >= 1);
	if (!rc)
		(void)fprintf(stderr, "the behind report acknowledged datagram 100\n");
out:
	rdpudp_free(udp);
	return rc;
}

/* First datagram after SYN+ACK provides the initial RTT sample. */
static rdpUdp* server_accept_with_rtt(ServerSent* sent, UINT32 rttMs)
{
	rdpUdp* udp = server_accept(sent);
	if (!udp)
		return nullptr;
	g_serverTime += 1000000ULL * rttMs;
	if (!server_receive_data(udp, 100, 1) || (rdpudp_get_rtt(udp) != rttMs))
	{
		(void)fprintf(stderr, "round trip %" PRIu32 " ms after the handshake\n",
		              rdpudp_get_rtt(udp));
		rdpudp_free(udp);
		return nullptr;
	}
	return udp;
}

/* The client never retransmits acked chunks; chunks too large to buffer must not be acked to
 * ensure the connection continues. */
static BOOL server_drops_an_oversized_chunk(void)
{
	BOOL rc = FALSE;
	ServerSent sent = WINPR_C_ARRAY_INIT;
	rdpUdp* udp = server_accept(&sent);
	if (!udp)
		return FALSE;

	BYTE wire[2100] = WINPR_C_ARRAY_INIT;
	wStream sbuffer = WINPR_C_ARRAY_INIT;
	wStream* s = Stream_StaticInit(&sbuffer, wire, sizeof(wire));
	Stream_Seek(s, 1); /* Skip prefix byte */
	Stream_Write_UINT16(s, (UINT16)(V3_DATA | V3_AOA | (15u << 12)));
	Stream_Write_UINT16(s, 100); /* AckOfAcks, as on a client's first data packet */
	Stream_Write_UINT16(s, 100); /* Data sequence number. */
	Stream_Write_UINT16(s, 1);   /* Write the channel sequence number. */
	Stream_Seek(s, 2049);
	const size_t length = Stream_GetPosition(s);
	wire[0] = (BYTE)((7 << 5) | (V3_TYPE_STANDARD << 1));
	const BYTE eighth = wire[7];
	wire[7] = wire[0];
	wire[0] = eighth;
	/* Server may send other ACKs, but none covering the dropped packet. */
	const BOOL dropped = rdpudp_receive(udp, wire, length) && server_run_timers(udp, 100) &&
	                     (!sent.hasAck || (sent.ack != 100)) && (sent.delivered == 0);
	const BOOL resent = server_receive_data_aoa(udp, 100, 1) && server_run_timers(udp, 100) &&
	                    (sent.delivered == 1);
	rc = dropped && resent && sent.hasAck && (sent.ack == 100);
	if (!rc)
		(void)fprintf(stderr,
		              "dropped %d, resent %d, ack %d of 0x%04" PRIx16 ", %" PRIuz " delivered\n",
		              dropped, resent, sent.hasAck, sent.ack, sent.delivered);
	rdpudp_free(udp);
	return rc;
}

/* The initial RTT sample is provided by the first datagram received after the SYN+ACK. */
static BOOL server_samples_the_rtt_from_the_handshake(void)
{
	ServerSent sent = WINPR_C_ARRAY_INIT;
	rdpUdp* udp = server_accept_with_rtt(&sent, 120);
	if (!udp)
		return FALSE;
	rdpudp_free(udp);
	return TRUE;
}

/* AckOfAcks can advance the window significantly in one datagram. The server must clear skipped
 * slots as ranges, even when wrapping around the slot arrays. */
static BOOL server_follows_large_ack_of_acks_jumps(void)
{
	BOOL rc = FALSE;
	ServerSent sent = WINPR_C_ARRAY_INIT;
	rdpUdp* udp = server_accept(&sent);
	if (!udp)
		return FALSE;

	/* Sequence: 100, 30100 (no wrap), 50100 (wrap), each followed by the next sequence number. */
	const UINT16 seqs[] = { 100, 101, 30100, 30101, 50100, 50101 };
	for (size_t x = 0; x < ARRAYSIZE(seqs); x++)
	{
		const UINT16 channel = (UINT16)(1 + x);
		const BOOL ok = (x % 2 == 0) ? server_receive_data_aoa(udp, seqs[x], channel)
		                             : server_receive_data(udp, seqs[x], channel);
		if (!ok)
			goto out;
	}
	if (!server_run_timers(udp, 100))
		goto out;
	rc = (sent.delivered == ARRAYSIZE(seqs)) && sent.hasAck && (sent.ack == 50101) &&
	     !sent.hasVector;
out:
	rdpudp_free(udp);
	return rc;
}

/* A packet arriving ahead of a gap and skipped by an AckOfAcks must remain missing when the
 * 16-bit sequence number wraps around 65536 later. Receive slots are not cleared as the
 * window moves; they only track the specific sequence number they were stamped with. */
static BOOL server_does_not_find_a_skipped_slot_a_wrap_later(void)
{
	BOOL rc = FALSE;
	ServerSent sent = WINPR_C_ARRAY_INIT;
	rdpUdp* udp = server_accept(&sent);
	if (!udp)
		return FALSE;

	/* Base 100; packet 105 arrives ahead of a gap, and an AckOfAcks at 110 skips past it. */
	if (!server_receive_data_aoa(udp, 100, 1) || !server_receive_data(udp, 105, 2) ||
	    !server_receive_data_aoa(udp, 110, 3))
		goto out;
	/* Wrap the sequence space to 104; the window then waits for 105 again. */
	if (!server_receive_data_aoa(udp, 30110, 4) || !server_receive_data_aoa(udp, 60110, 5) ||
	    !server_receive_data_aoa(udp, 104, 6) || !server_run_timers(udp, 100))
		goto out;
	sent.hasAck = FALSE;
	sent.hasVector = FALSE;
	/* Packet 106 arrives: 105 is missing, so it is reported in an ACK vector and not
	 * acknowledged. */
	if (!server_receive_data(udp, 106, 7) || !server_run_timers(udp, 100))
		goto out;
	rc = sent.hasVector && (sent.vectorBase == 105) && !(sent.hasAck && (sent.ack == 106));
out:
	rdpudp_free(udp);
	return rc;
}

/* ACKs were lost during silence, and the client's subsequent AckOfAcks is behind our
 * window. Since the sequence numbers did not wrap, the window remains in place and
 * acknowledging resumes. Moving the window back would report packets already covered
 * by a cumulative ACK (which causes mstsc to disconnect), while waiting for another
 * AckOfAcks would leave the client without ACKs indefinitely. */
static BOOL server_keeps_its_window_when_acks_were_lost_in_a_silence(void)
{
	BOOL rc = FALSE;
	ServerSent sent = WINPR_C_ARRAY_INIT;
	rdpUdp* udp = server_accept(&sent);
	if (!udp)
		return FALSE;

	if (!server_receive_data_aoa(udp, 100, 1) || !server_receive_data(udp, 101, 2) ||
	    !server_receive_data(udp, 102, 3) || !server_run_timers(udp, 100) || !sent.hasAck ||
	    (sent.ack != 102))
		goto out;

	/* Simulate a silence long enough for resynchronization, but short of the peer timeout. */
	if (!server_run_timers(udp, 9000))
		goto out;
	sent.hasAck = FALSE;
	sent.hasVector = FALSE;

	/* The client did not receive our ACKs; packet 100 remains its oldest unacknowledged
	 * packet. */
	if (!server_receive_data_with_aoa(udp, 103, 4, 100) || !server_run_timers(udp, 100))
		goto out;
	rc = sent.hasAck && (sent.ack == 103) && !sent.hasVector && (sent.delivered == 4);
	if (!rc)
		(void)fprintf(stderr,
		              "after the silence: ACK %d of 0x%04" PRIx16 ", vector %d, %" PRIuz
		              " delivered\n",
		              sent.hasAck, sent.ack, sent.hasVector, sent.delivered);
out:
	rdpudp_free(udp);
	return rc;
}

/* A test client that receives datagrams after a round-trip time (rttMs, based on packets
 * in flight at the time of sending) and acknowledges them in order. The application
 * keeps 256 chunks queued behind the window. The simulation runs for ms milliseconds
 * in 5 ms steps; *window is the maximum send window size during the final second. */
typedef UINT32 (*ServerRttFn)(UINT32 inFlight);

static BOOL server_run_paced(rdpUdp* udp, ServerSent* sent, ServerRttFn rttMs, UINT32 ms,
                             UINT64 due[65536], UINT16* nextSeq, UINT16* acked, size_t* window)
{
	*window = 0;
	for (UINT32 t = 0; t < ms; t += 5)
	{
		while (rdpudp_get_send_backlog(udp) < 256)
		{
			if (!rdpudp_send(udp, (const BYTE*)"abcd", 4))
				return FALSE;
		}
		g_serverTime += 5ULL * 1000000ULL;
		if (!rdpudp_check(udp))
			return FALSE;
		/* Record when the client receives the datagrams sent in this step */
		while (sent->hasDataSeq && (UINT16)(sent->lastDataSeq + 1 - *nextSeq) != 0 &&
		       (UINT16)(sent->lastDataSeq - *nextSeq) < 0x8000)
		{
			const UINT32 inFlight = (UINT16)(*nextSeq - *acked);
			due[*nextSeq] = g_serverTime + 1000000ULL * rttMs(inFlight);
			(*nextSeq)++;
		}
		/* Acknowledge received datagrams in sequence. */
		UINT16 ack = *acked;
		while ((ack != *nextSeq) && (due[ack] <= g_serverTime))
			ack++;
		if (ack != *acked)
		{
			*acked = ack;
			if (!server_receive_ack(udp, (UINT16)(ack - 1)))
				return FALSE;
		}
		if ((ms - t <= 1000) && (rdpudp_get_send_window(udp) > *window))
			*window = rdpudp_get_send_window(udp);
	}
	return TRUE;
}

static UINT32 rtt_2ms(WINPR_ATTR_UNUSED UINT32 inFlight)
{
	return 2;
}

static UINT32 rtt_100ms(WINPR_ATTR_UNUSED UINT32 inFlight)
{
	return 100;
}

/* Simulates a bottleneck queue: 2 ms base delay plus 0.1 ms per datagram in flight. */
static UINT32 rtt_queue(UINT32 inFlight)
{
	return 2 + inFlight / 10;
}

/* The same queuing delay, but on a path with a 100 ms base delay */
static UINT32 rtt_queue_100ms(UINT32 inFlight)
{
	return 100 + inFlight / 10;
}

/* The path delay increases from 2 ms to 100 ms mid-session (e.g., new route, VPN, handover).
 * Since reducing the window doesn't lower the RTT, this should be treated as the new base
 * delay. This allows the window to regrow rather than staying restricted for 10-20s until
 * the 1 ms minimum expires, which previously caused video to nearly stop in mstsc. */
static BOOL server_takes_a_lasting_delay_step_as_the_new_base(void)
{
	BOOL rc = FALSE;
	ServerSent sent = WINPR_C_ARRAY_INIT;
	static UINT64 due[65536];
	UINT16 nextSeq = 100;
	UINT16 acked = 100;
	size_t before = 0;
	size_t after = 0;
	rdpUdp* udp = server_accept(&sent);
	if (!udp)
		return FALSE;
	if (!server_receive_data_aoa(udp, 100, 1) ||
	    !server_run_paced(udp, &sent, rtt_2ms, 3000, due, &nextSeq, &acked, &before) ||
	    !server_run_paced(udp, &sent, rtt_100ms, 3000, due, &nextSeq, &acked, &after))
		goto out;
	rc = (before >= 1000) && (after * 2 >= before);
	if (!rc)
		(void)fprintf(stderr, "send window %" PRIuz " before the delay step, %" PRIuz " after\n",
		              before, after);
out:
	rdpudp_free(udp);
	return rc;
}

/* A queue built by the sender drains when the window is cut, reducing the round trip time
 * and keeping the window limited by the delay. This persists because if the minimum RTT
 * were updated to the lowest sample of the last few seconds, the standing queue would be
 * mistaken for the base delay, allowing the window to grow by the allowance. */
static BOOL server_keeps_cutting_for_its_own_queue(void)
{
	BOOL rc = FALSE;
	ServerSent sent = WINPR_C_ARRAY_INIT;
	static UINT64 due[65536];
	UINT16 nextSeq = 100;
	UINT16 acked = 100;
	size_t window = 0;
	rdpUdp* udp = server_accept(&sent);
	if (!udp)
		return FALSE;
	if (!server_receive_data_aoa(udp, 100, 1) ||
	    !server_run_paced(udp, &sent, rtt_queue, 45000, due, &nextSeq, &acked, &window))
		goto out;
	/* 1000 in-flight packets would be 102 ms, far exceeding the 2 ms base plus 30 ms allowance */
	rc = (window < 1000);
	if (!rc)
		(void)fprintf(stderr, "send window %" PRIuz " with a queue of its own\n", window);
out:
	rdpudp_free(udp);
	return rc;
}

/* The path delay drops from 100ms to 2ms while the sender maintains its own queue, so no
 * sample reflects the new delay and the minimum remains at 100ms; the queue fills the gap
 * left by the path. The drain probe finds the new minimum, reducing the round trip time. */
static BOOL server_follows_the_base_delay_down(void)
{
	BOOL rc = FALSE;
	ServerSent sent = WINPR_C_ARRAY_INIT;
	static UINT64 due[65536];
	UINT16 nextSeq = 100;
	UINT16 acked = 100;
	size_t window = 0;
	rdpUdp* udp = server_accept(&sent);
	if (!udp)
		return FALSE;
	/* Simulate the 100 ms delay incurred during the handshake. */
	g_serverTime += 100ULL * 1000000ULL;
	if (!server_receive_data_aoa(udp, 100, 1) ||
	    !server_run_paced(udp, &sent, rtt_queue_100ms, 5000, due, &nextSeq, &acked, &window) ||
	    !server_run_paced(udp, &sent, rtt_queue, 30000, due, &nextSeq, &acked, &window))
		goto out;
	/* 2 ms base delay plus a 30 ms allowance, and some growth (35 ms with the probe,
	 * 60 ms without). */
	rc = (rdpudp_get_rtt(udp) < 48);
	if (!rc)
		(void)fprintf(stderr, "round trip %" PRIu32 " ms after the delay fell to 2 ms\n",
		              rdpudp_get_rtt(udp));
out:
	rdpudp_free(udp);
	return rc;
}

/* mstsc sends a keepalive a little over every 4 seconds (4.01 to 4.02 in a capture). After
 * three lost ones the fourth arrives 16.06 seconds after the last one heard: the tunnel has to
 * be there for it still, as it is on Windows, which waits 16.5 seconds. */
static BOOL server_waits_for_the_fourth_keepalive(void)
{
	BOOL rc = FALSE;
	ServerSent sent = WINPR_C_ARRAY_INIT;
	rdpUdp* udp = server_accept(&sent);
	if (!udp)
		return FALSE;

	if (!server_receive_data_aoa(udp, 100, 1) || !server_run_timers(udp, 16060))
		goto out;
	sent.hasAck = FALSE;
	if (!server_receive_data_aoa(udp, 101, 2) || !server_run_timers(udp, 100))
		goto out;
	rc = (rdpudp_get_state(udp) == RDPUDP_STATE_ESTABLISHED) && sent.hasAck && (sent.ack == 101) &&
	     (sent.delivered == 2);
out:
	rdpudp_free(udp);
	return rc;
}

/* Silent clients are dropped after the peer timeout. */
static BOOL server_ends_a_silent_connection(void)
{
	BOOL rc = FALSE;
	ServerSent sent = WINPR_C_ARRAY_INIT;
	rdpUdp* udp = server_accept(&sent);
	if (!udp)
		return FALSE;

	if (!server_run_timers(udp, 5000))
		goto out;
	for (size_t x = 0; x < 60; x++)
	{
		g_serverTime += 1000ULL * 1000000ULL;
		if (!rdpudp_check(udp))
		{
			rc = rdpudp_get_state(udp) == RDPUDP_STATE_FAILED;
			break;
		}
	}
out:
	rdpudp_free(udp);
	return rc;
}

/* A receiver that cannot take more holds data back: packets are dropped unacknowledged while
 * the hold is on, and taken when the client sends them again after it. */
static BOOL server_takes_no_data_while_held(void)
{
	BOOL rc = FALSE;
	ServerSent sent = WINPR_C_ARRAY_INIT;
	rdpUdp* udp = server_accept(&sent);
	if (!udp)
		return FALSE;

	if (!server_receive_data_aoa(udp, 100, 1) || !server_run_timers(udp, 100) || !sent.hasAck ||
	    (sent.ack != 100) || (sent.delivered != 1))
		goto out;

	rdpudp_set_receive_hold(udp, TRUE);
	sent.hasAck = FALSE;
	if (!server_receive_data(udp, 101, 2) || !server_receive_data(udp, 102, 3) ||
	    !server_receive_data(udp, 103, 4) || !server_run_timers(udp, 100))
		goto out;
	if (sent.hasAck || sent.hasVector || (sent.delivered != 1))
	{
		(void)fprintf(stderr, "held: ACK %d, vector %d, %" PRIuz " delivered\n", sent.hasAck,
		              sent.hasVector, sent.delivered);
		goto out;
	}

	rdpudp_set_receive_hold(udp, FALSE);
	if (!server_receive_data(udp, 101, 2) || !server_receive_data(udp, 102, 3) ||
	    !server_receive_data(udp, 103, 4) || !server_run_timers(udp, 100))
		goto out;
	rc = sent.hasAck && (sent.ack == 103) && !sent.hasVector && (sent.delivered == 4);
	if (!rc)
		(void)fprintf(stderr, "released: ACK %d of 0x%04" PRIx16 ", %" PRIuz " delivered\n",
		              sent.hasAck, sent.ack, sent.delivered);
out:
	rdpudp_free(udp);
	return rc;
}

/* After a silence the server holds its ACKs back until an AckOfAcks comes. Its keepalive goes
 * on: an AckOfAcks of its own, which acknowledges nothing. */
static BOOL server_keepalive_after_a_silence_is_an_ack_of_acks(void)
{
	BOOL rc = FALSE;
	ServerSent sent = WINPR_C_ARRAY_INIT;
	rdpUdp* udp = server_accept(&sent);
	if (!udp)
		return FALSE;

	if (!server_receive_data_aoa(udp, 100, 1) || !server_run_timers(udp, 100) || !sent.hasAck)
		goto out;
	/* idle, the keepalive is an ACK */
	sent.hasAck = FALSE;
	if (!server_run_timers(udp, 4500) || !sent.hasAck || (sent.baseSends != 0))
		goto out;

	/* 8 seconds without a datagram from the client */
	if (!server_run_timers(udp, 4000))
		goto out;
	sent.hasAck = FALSE;
	sent.hasVector = FALSE;
	const size_t before = sent.sends;
	const size_t baseBefore = sent.baseSends;
	if (!server_run_timers(udp, 4500))
		goto out;
	const size_t bases = sent.baseSends - baseBefore;
	rc = (bases >= 1) && (sent.sends == before + bases) && !sent.hasAck && !sent.hasVector;
	if (!rc)
		(void)fprintf(stderr, "after the silence: %" PRIuz " AckOfAcks, %" PRIuz " sent, ACK %d\n",
		              bases, sent.sends - before, sent.hasAck);
out:
	rdpudp_free(udp);
	return rc;
}

/* A FreeRDP client and a FreeRDP server joined through the test's socket, both on the test
 * clock. */
typedef struct
{
	TestCtx client;
	rdpUdp* server;
	ServerSent sent;
	size_t loseToClient; /* datagrams of the server still to lose */
	size_t loseToServer; /* datagrams of the client still to lose */
	size_t loseBases;    /* AckOfAcks keepalives of the server still to lose */
} Pair;

static BOOL pair_on_send(void* custom, const BYTE* data, size_t length)
{
	Pair* pair = custom;
	/* counts what the server sends, see ServerSent */
	const size_t bases = pair->sent.baseSends;
	if (!server_on_send(&pair->sent, data, length))
		return FALSE;
	if ((pair->sent.baseSends != bases) && (pair->loseBases > 0))
	{
		pair->loseBases--;
		return TRUE;
	}
	if (pair->loseToClient > 0)
	{
		pair->loseToClient--;
		return TRUE;
	}
	return server_send_raw(&pair->client, data, length);
}

/* Moves the clock on in steps of 10 ms. FALSE when either end failed. */
static BOOL pair_run(Pair* pair, UINT32 ms)
{
	BYTE buffer[1500] = WINPR_C_ARRAY_INIT;
	for (UINT32 x = 0; x < ms; x += 10)
	{
		g_serverTime += 10ULL * 1000000ULL;
		if (!rdpudp_check(pair->client.udp))
			return FALSE;
		size_t length = 0;
		while ((length = server_recv(&pair->client, buffer, sizeof(buffer), 0)) > 0)
		{
			if (pair->loseToServer > 0)
			{
				pair->loseToServer--;
				continue;
			}
			if (!rdpudp_receive(pair->server, buffer, length))
				return FALSE;
		}
		if (!rdpudp_check(pair->server))
			return FALSE;
	}
	return TRUE;
}

static void pair_free(Pair* pair)
{
	rdpudp_free(pair->server);
	pair->server = nullptr;
	ctx_free(&pair->client);
}

/* Connected, with one chunk delivered each way, so both ends know the other's base. */
static BOOL pair_connect(Pair* pair)
{
	SynInfo syn = WINPR_C_ARRAY_INIT;
	if (!ctx_start(&pair->client, TRUE, &syn) || (syn.length > sizeof(syn.raw)))
		return FALSE;
	/* the test clock takes over from the system clock without going back */
	g_serverTime = GetTickCount64() * 1000000ULL;
	rdpudp_set_clock(pair->client.udp, server_clock, nullptr);

	pair->server = rdpudp_new(WLog_Get(TAG), nullptr, server_on_receive, &pair->sent);
	if (!pair->server)
		return FALSE;
	rdpudp_set_clock(pair->server, server_clock, nullptr);
	if (!rdpudp_accept(pair->server, pair_on_send, pair, syn.raw, syn.length))
		return FALSE;
	for (size_t x = 0;
	     (x < 100) && (rdpudp_get_state(pair->client.udp) != RDPUDP_STATE_ESTABLISHED); x++)
	{
		if (!pump(&pair->client))
			return FALSE;
	}
	if (rdpudp_get_state(pair->client.udp) != RDPUDP_STATE_ESTABLISHED)
		return FALSE;

	if (!rdpudp_send(pair->client.udp, (const BYTE*)"c", 1) ||
	    !rdpudp_send(pair->server, (const BYTE*)"s", 1))
		return FALSE;
	for (size_t x = 0; (x < 100) && ((pair->sent.delivered < 1) ||
	                                 (Stream_GetPosition(pair->client.delivered) < 1));
	     x++)
	{
		Sleep(1);
		if (!pair_run(pair, 10))
			return FALSE;
	}
	return (pair->sent.delivered == 1) && delivered_is(&pair->client, "s");
}

/* An idle tunnel loses one keepalive: the end that misses it hears nothing for two keepalive
 * intervals and holds its ACKs back from then on. Without a keepalive from an end in that state
 * the other end went the same way 8 seconds later, and the peer timeout ended a tunnel whose
 * path had lost a single datagram. */
static BOOL idle_pair_survives(BOOL fromServer)
{
	BOOL rc = FALSE;
	Pair pair = WINPR_C_ARRAY_INIT;
	pair.client.server = INVALID_SOCKET;
	CHECK(pair_connect(&pair));
	CHECK(pair_run(&pair, 1000));

	if (fromServer)
		pair.loseToClient = 1;
	else
		pair.loseToServer = 1;
	/* well past the 16 second peer timeout */
	CHECK(pair_run(&pair, 40000));
	CHECK((pair.loseToClient == 0) && (pair.loseToServer == 0));

	/* and the stream goes on in both directions */
	CHECK(rdpudp_send(pair.client.udp, (const BYTE*)"d", 1));
	CHECK(rdpudp_send(pair.server, (const BYTE*)"t", 1));
	for (size_t x = 0; (x < 100) && ((pair.sent.delivered < 2) ||
	                                 (Stream_GetPosition(pair.client.delivered) < 2));
	     x++)
	{
		Sleep(1);
		CHECK(pair_run(&pair, 10));
	}
	CHECK(pair.sent.delivered == 2);
	CHECK(delivered_is(&pair.client, "st"));
	rc = TRUE;
fail:
	pair_free(&pair);
	return rc;
}

/* Found with the Keepalive model: a client that missed one keepalive is in resync and sends
 * nothing, so the server hears nothing either and has to wake it with the AckOfAcks keepalive
 * before its own peer timeout. At the normal keepalive interval it gets two attempts; with both
 * lost, three lost datagrams in 16 seconds ended the tunnel. */
static BOOL idle_tunnel_survives_lost_wake_ups(void)
{
	BOOL rc = FALSE;
	Pair pair = WINPR_C_ARRAY_INIT;
	pair.client.server = INVALID_SOCKET;
	CHECK(pair_connect(&pair));
	CHECK(pair_run(&pair, 1000));

	/* the client misses a keepalive and falls silent, then the server's first two wake-ups
	 * are lost */
	pair.loseToClient = 1;
	pair.loseBases = 2;
	CHECK(pair_run(&pair, 40000));
	CHECK((pair.loseToClient == 0) && (pair.loseBases == 0));
	rc = TRUE;
fail:
	pair_free(&pair);
	return rc;
}

static BOOL idle_tunnel_survives_a_lost_server_keepalive(void)
{
	return idle_pair_survives(TRUE);
}

static BOOL idle_tunnel_survives_a_lost_client_keepalive(void)
{
	return idle_pair_survives(FALSE);
}

/* A burst of timeouts should double the RTO only once, not once per datagram (up to 64x),
 * to avoid leaving the tunnel silent for seconds. */
static BOOL server_backs_off_once_for_many_timeouts(void)
{
	BOOL rc = FALSE;
	ServerSent sent = WINPR_C_ARRAY_INIT;
	rdpUdp* udp = server_accept(&sent);
	if (!udp)
		return FALSE;

	/* Eight unacked datagrams time out simultaneously. */
	for (size_t x = 0; x < 8; x++)
	{
		if (!rdpudp_send(udp, (const BYTE*)"abcd", 4))
			goto out;
	}
	if (!server_run_timers(udp, 250))
		goto out;

	/* RTO should only double once, ensuring the next datagram is retransmitted within a few hundred
	 * ms. */
	sent.watchedChannel = (UINT16)(sent.lastChannel + 1);
	sent.watchedSends = 0;
	if (!rdpudp_send(udp, (const BYTE*)"efgh", 4) || !server_run_timers(udp, 700))
		goto out;
	rc = sent.watchedSends >= 2;
out:
	rdpudp_free(udp);
	return rc;
}

/* A client resends a datagram that is never acknowledged at least every 2 seconds. Doubling up
 * to 120 seconds, a chunk lost five times in a row came back after the server had waited 16
 * seconds for it and ended the stream; at 20% loss that happened in a few percent of tunnels. */
static BOOL client_resends_at_least_every_two_seconds(void)
{
	BOOL rc = FALSE;
	TestCtx ctx = WINPR_C_ARRAY_INIT;
	SynInfo syn = WINPR_C_ARRAY_INIT;
	CHECK(ctx_start(&ctx, TRUE, &syn));
	/* the test clock takes over from the system clock without going back */
	g_serverTime = GetTickCount64() * 1000000ULL;
	rdpudp_set_clock(ctx.udp, server_clock, nullptr);
	CHECK(send_syn_ack(&ctx, syn.initialSequence, RDPUDP_PROTOCOL_VERSION_3));
	for (size_t x = 0; (x < 100) && (rdpudp_get_state(ctx.udp) != RDPUDP_STATE_ESTABLISHED); x++)
		CHECK(pump(&ctx));
	CHECK(rdpudp_get_state(ctx.udp) == RDPUDP_STATE_ESTABLISHED);

	CHECK(rdpudp_send(ctx.udp, (const BYTE*)"x", 1));
	CHECK(drain(&ctx, 20));
	CHECK(count_data(&ctx) == 1);

	/* 12 seconds without an acknowledgement, short of the 16 second peer timeout */
	UINT64 lastSend = g_serverTime;
	UINT64 longestGap = 0;
	size_t resends = 0;
	for (size_t step = 0; step < 1200; step++)
	{
		g_serverTime += 10ULL * 1000000ULL;
		CHECK(rdpudp_check(ctx.udp));
		CHECK(drain(&ctx, 0));
		if (count_data(&ctx) == 0)
			continue;
		const UINT64 gap = g_serverTime - lastSend;
		if (gap > longestGap)
			longestGap = gap;
		lastSend = g_serverTime;
		resends++;
	}
	CHECK(resends >= 6);
	CHECK(longestGap <= 2000ULL * 1000000ULL);
	CHECK(g_serverTime - lastSend <= 2000ULL * 1000000ULL);
	rc = TRUE;
fail:
	ctx_free(&ctx);
	return rc;
}

/* An ACK vector whose base is reported as received: count datagrams from base on arrived, and
 * nothing is said about those below it. */
static BOOL send_ack_vector(TestCtx* ctx, UINT16 base, size_t count)
{
	BYTE wire[8] = WINPR_C_ARRAY_INIT;
	wStream sbuffer = WINPR_C_ARRAY_INIT;
	wStream* s = Stream_StaticInit(&sbuffer, wire, sizeof(wire));
	if ((count == 0) || (count > 63))
		return FALSE;
	Stream_Seek(s, 1); /* the prefix byte */
	Stream_Write_UINT16(s, (UINT16)(V3_ACKVEC | (15u << 12)));
	Stream_Write_UINT16(s, base);                       /* BaseSeqNum */
	Stream_Write_UINT8(s, 1);                           /* codedAckVecSize, no timestamp */
	Stream_Write_UINT8(s, (BYTE)(0x80 | 0x40 | count)); /* a run of received packets */
	const size_t layout = Stream_GetPosition(s) - 1;
	wire[0] = (BYTE)((layout << 5) | (V3_TYPE_STANDARD << 1));
	const BYTE eighth = wire[7];
	wire[7] = wire[0];
	wire[0] = eighth;
	return server_send_raw(ctx, wire, sizeof(wire));
}

/* A client's window only counts the datagrams in flight. Its oldest one and the one after it
 * stay unacknowledged here, and every later one is acknowledged with an ACK vector that says
 * nothing about what lies below its base, until the client sends no new ones. The oldest has
 * timed out once by then, which leaves it the longer timeout of the two; after that the clock
 * stands still. */
static BOOL client_sends_on_past_an_unacknowledged_datagram(TestCtx* ctx, V3Packet* oldest,
                                                            UINT16* newest)
{
	SynInfo syn = WINPR_C_ARRAY_INIT;
	if (!ctx_start(ctx, TRUE, &syn))
		return FALSE;
	/* the test clock takes over from the system clock without going back */
	g_serverTime = GetTickCount64() * 1000000ULL;
	rdpudp_set_clock(ctx->udp, server_clock, nullptr);
	if (!send_syn_ack(ctx, syn.initialSequence, RDPUDP_PROTOCOL_VERSION_3))
		return FALSE;
	for (size_t x = 0; (x < 100) && (rdpudp_get_state(ctx->udp) != RDPUDP_STATE_ESTABLISHED); x++)
	{
		if (!pump(ctx))
			return FALSE;
	}
	if (rdpudp_get_state(ctx->udp) != RDPUDP_STATE_ESTABLISHED)
		return FALSE;

	if (!rdpudp_send(ctx->udp, (const BYTE*)"x", 1) || !collect_data(ctx, 1, 1000))
		return FALSE;
	/* its first timeout, the resend has a new data sequence number */
	g_serverTime += 300ULL * 1000000ULL;
	if (!rdpudp_check(ctx->udp) || !collect_data(ctx, 1, 1000))
		return FALSE;
	const V3Packet* sent = first_data(ctx);
	if (!sent)
		return FALSE;
	*oldest = *sent;
	if (!rdpudp_send(ctx->udp, (const BYTE*)"x", 1) || !collect_data(ctx, 1, 1000))
		return FALSE;
	sent = first_data(ctx);
	if (!sent)
		return FALSE;
	*newest = sent->dataSeq;

	for (size_t total = 0; total < 0x10000;)
	{
		for (size_t x = 0; x < 60; x++)
		{
			if (!rdpudp_send(ctx->udp, (const BYTE*)"x", 1))
				return FALSE;
		}
		if (!pump(ctx) || !drain(ctx, 0))
			return FALSE;
		/* nothing, and nothing a little later either: the client has stopped */
		if ((count_data(ctx) == 0) && !drain(ctx, 20))
			return FALSE;
		const size_t count = count_data(ctx);
		if (count == 0)
			break;
		sent = first_data(ctx);
		if (!sent || (sent->dataSeq != (UINT16)(*newest + 1)) ||
		    !send_ack_vector(ctx, sent->dataSeq, count))
			return FALSE;
		*newest = (UINT16)(*newest + count);
		total += count;
	}
	return TRUE;
}

/* A server that acknowledged all but the oldest datagram led the client's data sequence numbers
 * once around the space and back onto that datagram. Acknowledged then, it left sendBase on the
 * next sequence number with a datagram still in flight, which send_base_advance asserts cannot
 * happen. The client stops short of half the space ([MS-RDPEUDP2] 3.1.1.1.3) and goes on when the
 * oldest datagram is acknowledged. */
static BOOL client_keeps_its_sequence_numbers_within_half_the_space(void)
{
	BOOL rc = FALSE;
	TestCtx ctx = WINPR_C_ARRAY_INIT;
	V3Packet oldest = WINPR_C_ARRAY_INIT;
	UINT16 newest = 0;
	CHECK(client_sends_on_past_an_unacknowledged_datagram(&ctx, &oldest, &newest));
	CHECK((UINT16)(newest - oldest.dataSeq) < 32767);

	CHECK(send_ack(&ctx, oldest.dataSeq));
	CHECK(pump(&ctx));
	CHECK(drain(&ctx, 20));
	CHECK(rdpudp_get_state(ctx.udp) == RDPUDP_STATE_ESTABLISHED);
	const V3Packet* sent = first_data(&ctx);
	CHECK(sent && (sent->dataSeq == (UINT16)(newest + 1)));
	CHECK(sent->hasAoA && (sent->aoa == (UINT16)(oldest.dataSeq + 1)));
	rc = TRUE;
fail:
	ctx_free(&ctx);
	return rc;
}

/* A resend takes a new data sequence number, and at that limit there is no room for one either.
 * When the second datagram times out the oldest is resent first, before its own timeout, which
 * moves sendBase on. */
static BOOL client_resends_its_oldest_datagram_first_at_the_limit(void)
{
	BOOL rc = FALSE;
	TestCtx ctx = WINPR_C_ARRAY_INIT;
	V3Packet oldest = WINPR_C_ARRAY_INIT;
	UINT16 newest = 0;
	CHECK(client_sends_on_past_an_unacknowledged_datagram(&ctx, &oldest, &newest));

	g_serverTime += 300ULL * 1000000ULL;
	CHECK(rdpudp_check(ctx.udp));
	CHECK(rdpudp_check(ctx.udp));
	CHECK(drain(&ctx, 20));
	CHECK(count_data(&ctx) == 2);
	const V3Packet* sent = first_data(&ctx);
	CHECK(sent && (sent->channelSeq == oldest.channelSeq));
	CHECK(sent->dataSeq == (UINT16)(newest + 1));
	CHECK(sent->hasAoA && (sent->aoa == (UINT16)(oldest.dataSeq + 1)));
	rc = TRUE;
fail:
	ctx_free(&ctx);
	return rc;
}

/* A data packet of ours carries a cumulative ACK when one is pending. While a packet behind the
 * window waits for its ACK vector, that ACK would take the vector's place, and nothing would send
 * the vector until the next standalone ACK. */
static BOOL ack_vector_is_not_lost_to_outgoing_data(void)
{
	BOOL rc = FALSE;
	TestCtx ctx = WINPR_C_ARRAY_INIT;
	CHECK(ctx_connect(&ctx));
	/* the peer lets our acknowledgements wait 200 ms */
	const V3Out first = { .hasDelayAck = TRUE,
		                  .maxDelayedAcks = 8,
		                  .delayedAckTimeout = 200,
		                  .hasData = TRUE,
		                  .dataSeq = 100,
		                  .channelSeq = 1,
		                  .payload = (const BYTE*)"first",
		                  .payloadLength = 5 };
	CHECK(server_send_v3(&ctx, &first));
	CHECK(pump(&ctx));
	Sleep(250);
	CHECK(pump(&ctx));
	CHECK(drain(&ctx, 20));
	CHECK(last_ack(&ctx));

	/* the peer resends it, behind the window now, and our data goes out before its ACK is due */
	CHECK(send_data(&ctx, 100, 1, "first"));
	CHECK(pump(&ctx));
	CHECK(rdpudp_send(ctx.udp, (const BYTE*)"x", 1));
	CHECK(drain(&ctx, 20));
	const V3Packet* sent = first_data(&ctx);
	CHECK(sent && !(sent->flags & V3_ACK));

	/* once due, the resent packet is acknowledged on its own */
	Sleep(250);
	CHECK(pump(&ctx));
	CHECK(drain(&ctx, 20));
	BOOL vector = FALSE;
	for (size_t x = 0; x < ctx.seenCount; x++)
	{
		const V3Packet* p = &ctx.seen[x];
		if ((p->flags & V3_ACKVEC) && (p->vecBase == 100) && (p->vecLength == 1) &&
		    (p->vec[0] == (0x80 | 0x40 | 1)))
			vector = TRUE;
	}
	CHECK(vector);
	CHECK(delivered_is(&ctx, "first"));
	rc = TRUE;
fail:
	ctx_free(&ctx);
	return rc;
}

/* A resend under a new data sequence number repeats a channel sequence already handed up.
 * Delivering it again duplicates bytes in the stream. */
static BOOL retransmitted_channel_data_is_not_delivered_twice(void)
{
	BOOL rc = FALSE;
	TestCtx ctx = WINPR_C_ARRAY_INIT;
	CHECK(ctx_connect(&ctx));
	CHECK(send_data(&ctx, 100, 1, "a"));
	CHECK(send_data(&ctx, 101, 2, "b"));
	CHECK(send_data(&ctx, 102, 2, "b"));
	CHECK(send_data(&ctx, 103, 3, "c"));
	CHECK(pump(&ctx));
	CHECK(delivered_is(&ctx, "abc"));
	rc = TRUE;
fail:
	ctx_free(&ctx);
	return rc;
}

static BOOL gap_produces_an_ack_vector_rather_than_a_cumulative_ack(void)
{
	BOOL rc = FALSE;
	TestCtx ctx = WINPR_C_ARRAY_INIT;
	CHECK(ctx_connect(&ctx));
	CHECK(send_data(&ctx, 100, 1, "a"));
	CHECK(send_data(&ctx, 102, 3, "c"));
	CHECK(pump(&ctx));
	CHECK(drain(&ctx, 20));
	const V3Packet* ack = last_ack(&ctx);
	CHECK(ack);
	CHECK((ack->flags & V3_ACKVEC) && !(ack->flags & V3_ACK));
	CHECK(ack->vecBase == 101);
	/* bit 0 is the base (101, missing), bit 1 is 102 (received) */
	CHECK((ack->vecLength == 1) && (ack->vec[0] == 0x02));
	rc = TRUE;
fail:
	ctx_free(&ctx);
	return rc;
}

static BOOL ack_advertises_the_largest_window(void)
{
	BOOL rc = FALSE;
	TestCtx ctx = WINPR_C_ARRAY_INIT;
	CHECK(ctx_connect(&ctx));
	CHECK(send_data(&ctx, 100, 1, "a"));
	CHECK(pump(&ctx));
	CHECK(drain(&ctx, 20));
	const V3Packet* ack = last_ack(&ctx);
	CHECK(ack && (ack->flags & V3_ACK) && (ack->ack == 100));
	/* Windows always advertises 2^15 * MTU, a smaller window throttles its sender */
	CHECK(ack->logWindow == 15);
	rc = TRUE;
fail:
	ctx_free(&ctx);
	return rc;
}

/* Windows wraps the channel sequence 65535 -> 1, skipping 0. Waiting for a 0 the peer never sends
 * stalls the stream for good while the transport stays healthy. */
static BOOL channel_sequence_wraps_past_zero(void)
{
	BOOL rc = FALSE;
	TestCtx ctx = WINPR_C_ARRAY_INIT;
	CHECK(ctx_connect(&ctx));
	UINT16 dataSeq = FIRST_SEQUENCE;
	UINT16 channel = 1;
	CHECK(stream_ahead(&ctx, &dataSeq, &channel, 65534));
	CHECK(channel == 65535);
	const size_t before = Stream_GetPosition(ctx.delivered);
	CHECK(before == 65534);

	CHECK(send_data(&ctx, dataSeq, 65535, "f"));
	CHECK(send_data(&ctx, (UINT16)(dataSeq + 1), 1, "a"));
	CHECK(pump(&ctx));
	CHECK(delivered_tail_is(&ctx, before, "fa"));

	CHECK(send_data(&ctx, (UINT16)(dataSeq + 2), 2, "b"));
	CHECK(pump(&ctx));
	CHECK(delivered_tail_is(&ctx, before, "fab"));
	rc = TRUE;
fail:
	ctx_free(&ctx);
	return rc;
}

/* A packet captured from Windows: an ACK with one delayed acknowledgement ahead of the data.
 * Reading numDelayedAcks from the wrong nibble shifts DataHeader and loses the payload. */
static BOOL real_server_ack_with_delayed_acks_and_data(void)
{
	static const BYTE raw[] = { 0x00, 0x45, 0xf0, 0x66, 0x00, 0x03, 0x22, 0xe0,
		                        0x00, 0x01, 0x54, 0x08, 0xe0, 0x00, 0x02, 0x00,
		                        0x17, 0x03, 0x03, 0x00, 0x62, 0x56, 0x2c, 0x9f };
	BOOL rc = FALSE;
	TestCtx ctx = WINPR_C_ARRAY_INIT;
	CHECK(ctx_connect(&ctx));
	/* the captured packet is data sequence 224 carrying channel sequence 2 */
	CHECK(send_data(&ctx, 223, 1, "a"));
	CHECK(server_send_raw(&ctx, raw, sizeof(raw)));
	CHECK(pump(&ctx));
	CHECK(Stream_GetPosition(ctx.delivered) > 6);
	CHECK(memcmp(Stream_Buffer(ctx.delivered), "a\x17\x03\x03\x00\x62", 6) == 0);
	rc = TRUE;
fail:
	ctx_free(&ctx);
	return rc;
}

/* ---------------------------------------------------------------------------------------- */
/* Sending                                                                                   */
/* ---------------------------------------------------------------------------------------- */

/* AckOfAcks is the lowest data sequence number still awaiting acknowledgement. Sending the
 * current sequence number would lead the peer to abandon all in-flight packets. Until the
 * peer acknowledges any packet, AoA is included in every data packet so the peer can
 * determine the start of the sequence space and detect lost initial packets
 * ([MS-RDPEUDP2] 3.1.5.3). Thereafter, it is only sent when the value changes. */
static BOOL ack_of_acks_reports_the_oldest_unacknowledged_packet(void)
{
	BOOL rc = FALSE;
	TestCtx ctx = WINPR_C_ARRAY_INIT;
	CHECK(ctx_connect(&ctx));
	CHECK(rdpudp_send(ctx.udp, (const BYTE*)"1", 1));
	CHECK(drain(&ctx, 20));
	const V3Packet* sent = first_data(&ctx);
	CHECK(sent && sent->hasAoA && (sent->aoa == FIRST_SEQUENCE));

	/* Still unacknowledged: the AoA value is repeated. */
	CHECK(rdpudp_send(ctx.udp, (const BYTE*)"2", 1));
	CHECK(drain(&ctx, 20));
	sent = first_data(&ctx);
	CHECK(sent && sent->hasAoA && (sent->aoa == FIRST_SEQUENCE));

	CHECK(send_ack(&ctx, FIRST_SEQUENCE));
	CHECK(pump(&ctx));
	CHECK(rdpudp_send(ctx.udp, (const BYTE*)"3", 1));
	CHECK(drain(&ctx, 20));
	sent = first_data(&ctx);
	CHECK(sent && sent->hasAoA && (sent->aoa == FIRST_SEQUENCE + 1));

	/* Acknowledged and unchanged: AoA is omitted. */
	CHECK(rdpudp_send(ctx.udp, (const BYTE*)"4", 1));
	CHECK(drain(&ctx, 20));
	sent = first_data(&ctx);
	CHECK(sent && !sent->hasAoA);
	rc = TRUE;
fail:
	ctx_free(&ctx);
	return rc;
}

/* Once the 16 bit data sequence wraps, a cumulative ACK has to be compared with serial
 * arithmetic: a plain comparison keeps every outstanding packet and resends them all. */
static BOOL acknowledgements_survive_sequence_wraparound(void)
{
	BOOL rc = FALSE;
	TestCtx ctx = WINPR_C_ARRAY_INIT;
	CHECK(ctx_connect(&ctx));

	/* send and acknowledge until the next data sequence is 0xFFFE */
	UINT16 next = FIRST_SEQUENCE;
	while (next != 0xFFFE)
	{
		const size_t batch = ((size_t)(0xFFFE - next) > 64) ? 64 : (size_t)(0xFFFE - next);
		for (size_t x = 0; x < batch; x++)
			CHECK(rdpudp_send(ctx.udp, (const BYTE*)".", 1));
		CHECK(collect_data(&ctx, batch, 1000));
		next = (UINT16)(next + batch);
		CHECK(send_ack(&ctx, (UINT16)(next - 1)));
		CHECK(pump(&ctx));
	}

	/* 0xFFFE, 0xFFFF, 0x0000 and 0x0001 go out, the peer acknowledges up to 0x0000 */
	for (size_t x = 0; x < 4; x++)
		CHECK(rdpudp_send(ctx.udp, (const BYTE*)"w", 1));
	CHECK(collect_data(&ctx, 4, 1000));
	CHECK(send_ack(&ctx, 0x0000));
	CHECK(pump(&ctx));

	/* only 0x0001 is left to resend */
	Sleep(400);
	CHECK(pump(&ctx));
	CHECK(drain(&ctx, 20));
	CHECK(count_data(&ctx) == 1);
	const V3Packet* resent = first_data(&ctx);
	CHECK(resent && (resent->channelSeq == 0xFFFE - FIRST_SEQUENCE + 4));
	rc = TRUE;
fail:
	ctx_free(&ctx);
	return rc;
}

/* After a silence the peer may come back more than half the sequence space ahead, Windows used
 * 45000 numbers in a 25 s outage. Its AckOfAcks has to become the base then: taking its numbers
 * for old ones, the client would acknowledge one the peer never sent. */
static BOOL ack_of_acks_resyncs_after_a_silence(void)
{
	BOOL rc = FALSE;
	TestCtx ctx = WINPR_C_ARRAY_INIT;
	CHECK(ctx_connect(&ctx));
	CHECK(send_data(&ctx, FIRST_SEQUENCE, 1, "a"));
	CHECK(pump(&ctx));
	CHECK(drain(&ctx, 20));
	const V3Packet* ack = last_ack(&ctx);
	CHECK(ack && (ack->flags & V3_ACK) && (ack->ack == FIRST_SEQUENCE));

	/* two keepalive intervals without a datagram: no acknowledgement of the old position */
	Sleep(8500);
	CHECK(pump(&ctx));
	CHECK(drain(&ctx, 20));
	CHECK(last_ack(&ctx) == nullptr);

	/* a packet without AckOfAcks: still no acknowledgement, and nothing left due, or the
	 * tunnel thread would poll without waiting */
	const V3Out unannounced = { .dummy = TRUE,
		                        .hasData = TRUE,
		                        .dataSeq = FIRST_SEQUENCE + 1,
		                        .payload = (const BYTE*)"x",
		                        .payloadLength = 1 };
	CHECK(server_send_v3(&ctx, &unannounced));
	CHECK(pump(&ctx));
	CHECK(pump(&ctx));
	CHECK(rdpudp_get_timeout(ctx.udp) > 0);
	CHECK(drain(&ctx, 20));
	CHECK(last_ack(&ctx) == nullptr);

	const UINT16 ahead = (UINT16)(FIRST_SEQUENCE + 45000);
	const V3Out out = { .hasAoA = TRUE,
		                .aoa = ahead,
		                .hasData = TRUE,
		                .dataSeq = ahead,
		                .channelSeq = 2,
		                .payload = (const BYTE*)"b",
		                .payloadLength = 1 };
	CHECK(server_send_v3(&ctx, &out));
	CHECK(pump(&ctx));
	CHECK(delivered_is(&ctx, "ab"));
	CHECK(drain(&ctx, 20));
	ack = last_ack(&ctx);
	CHECK(ack && (ack->flags & V3_ACK) && (ack->ack == ahead));
	rc = TRUE;
fail:
	ctx_free(&ctx);
	return rc;
}

/* Through a 2 s outage Windows went on sending at 20000 packets/s and used 42500 sequence numbers,
 * more than half the space: its next packets look old to us. Acknowledging our own position then
 * names numbers it has not sent, and Windows ends the connection. Each such packet is
 * acknowledged on its own instead, and its chunk is kept. The numbers are those of the capture. */
static BOOL packets_past_a_wrap_are_acknowledged_on_their_own(void)
{
	BOOL rc = FALSE;
	TestCtx ctx = WINPR_C_ARRAY_INIT;
	CHECK(ctx_connect(&ctx));
	CHECK(send_data(&ctx, FIRST_SEQUENCE, 1, "a"));
	CHECK(pump(&ctx));
	CHECK(drain(&ctx, 20));

	/* 23006 below our position as serial arithmetic sees it, 42530 ahead in fact: a run of
	 * 100 such packets, 70 carrying chunks and 30 dummies */
	const UINT16 wrapped = (UINT16)(FIRST_SEQUENCE + 1 + 42530);
	const size_t total = 100;
	char expected[80] = "a";
	for (size_t x = 0; x < total; x++)
	{
		const UINT16 seq = (UINT16)(wrapped + x);
		if (x < 70)
		{
			const char text[2] = { (char)('A' + (x % 26)), '\0' };
			expected[x + 1] = text[0];
			CHECK(send_data_aoa(&ctx, seq, (UINT16)(2 + x), text, (UINT16)(wrapped - 6976)));
		}
		else
		{
			const V3Out dummy = { .dummy = TRUE,
				                  .hasData = TRUE,
				                  .dataSeq = seq,
				                  .channelSeq = 0,
				                  .payload = (const BYTE*)"x",
				                  .payloadLength = 1 };
			CHECK(server_send_v3(&ctx, &dummy));
		}
		if ((x % 10) == 9)
			CHECK(pump(&ctx));
	}
	CHECK(pump(&ctx));
	CHECK(delivered_is(&ctx, expected));

	/* the ACK vectors report exactly the run, nothing names our old position */
	CHECK(drain(&ctx, 50));
	BOOL reported[100] = WINPR_C_ARRAY_INIT;
	size_t vectors = 0;
	for (size_t x = 0; x < ctx.seenCount; x++)
	{
		const V3Packet* p = &ctx.seen[x];
		CHECK(!(p->flags & V3_ACK) || (p->ack != FIRST_SEQUENCE));
		if (!(p->flags & V3_ACKVEC))
			continue;
		vectors++;
		size_t pos = (UINT16)(p->vecBase - wrapped);
		for (size_t y = 0; y < p->vecLength; y++)
		{
			/* run-length entries of received packets only */
			CHECK((p->vec[y] & 0xC0) == 0xC0);
			for (size_t z = 0; z < (p->vec[y] & 0x3F); z++)
			{
				CHECK(pos < total);
				reported[pos++] = TRUE;
			}
		}
	}
	for (size_t x = 0; x < total; x++)
		CHECK(reported[x]);
	/* batched like any acknowledgement, not one per packet */
	CHECK(vectors < total / 4);
	rc = TRUE;
fail:
	ctx_free(&ctx);
	return rc;
}

/* An ACK that rode on our data before a jump of the peer's numbers is not repeated after it,
 * where it would name a number the peer did not send. */
static BOOL piggybacked_ack_is_not_repeated_after_a_jump(void)
{
	BOOL rc = FALSE;
	TestCtx ctx = WINPR_C_ARRAY_INIT;
	CHECK(ctx_connect(&ctx));
	/* the peer lets our acknowledgements wait 200 ms, so our data carries the ACK */
	const V3Out first = { .hasDelayAck = TRUE,
		                  .maxDelayedAcks = 8,
		                  .delayedAckTimeout = 200,
		                  .hasData = TRUE,
		                  .dataSeq = FIRST_SEQUENCE,
		                  .channelSeq = 1,
		                  .payload = (const BYTE*)"a",
		                  .payloadLength = 1 };
	CHECK(server_send_v3(&ctx, &first));
	CHECK(pump(&ctx));
	CHECK(rdpudp_send(ctx.udp, (const BYTE*)"x", 1));
	CHECK(drain(&ctx, 20));
	const V3Packet* sent = first_data(&ctx);
	CHECK(sent && (sent->flags & V3_ACK) && (sent->ack == FIRST_SEQUENCE));
	CHECK(send_ack(&ctx, sent->dataSeq));

	/* the peer's numbers jump past half the space */
	const UINT16 wrapped = (UINT16)(FIRST_SEQUENCE + 1 + 42530);
	for (size_t x = 0; x < 10; x++)
		CHECK(send_data_aoa(&ctx, (UINT16)(wrapped + x), (UINT16)(2 + x), "b",
		                    (UINT16)(wrapped - 6976)));
	CHECK(pump(&ctx));
	Sleep(250);
	CHECK(pump(&ctx));
	CHECK(drain(&ctx, 20));

	BOOL vector = FALSE;
	for (size_t x = 0; x < ctx.seenCount; x++)
	{
		const V3Packet* p = &ctx.seen[x];
		CHECK(!(p->flags & V3_ACK) || (p->ack != FIRST_SEQUENCE));
		if (p->flags & V3_ACKVEC)
			vector = TRUE;
	}
	CHECK(vector);
	rc = TRUE;
fail:
	ctx_free(&ctx);
	return rc;
}

/* ---------------------------------------------------------------------------------------- */

/* [MS-RDPEUDP] 2.2.2.7 / [RFC4340] 11.4.2: version 1/2 ACK vectors run descending from
 * snSourceAck (newest) down to ackVectorStart (oldest). Verify both encoding of a receive gap
 * and decoding of a peer ACK vector with a missing sequence. */
static BOOL v1_ack_vector_is_descending_from_source_ack(void)
{
	BOOL rc = FALSE;
	TestCtx ctx = WINPR_C_ARRAY_INIT;
	BYTE wire[256] = WINPR_C_ARRAY_INIT;
	CHECK(ctx_connect_v2(&ctx));
	g_serverTime = GetTickCount64() * 1000000ULL;
	rdpudp_set_clock(ctx.udp, server_clock, nullptr);
	/* Drain the initial handshake ACK */
	while (server_recv(&ctx, wire, sizeof(wire), 0) > 0)
		;

	/* Receive 0x1001, drop 0x1002, receive 0x1003 and 0x1004 */
	CHECK(inject_v1_data(&ctx, 0x1001, (const BYTE*)"a", 1));
	while (server_recv(&ctx, wire, sizeof(wire), 0) > 0)
		;
	CHECK(inject_v1_data(&ctx, 0x1003, (const BYTE*)"c", 1));
	while (server_recv(&ctx, wire, sizeof(wire), 0) > 0)
		;
	CHECK(inject_v1_data(&ctx, 0x1004, (const BYTE*)"d", 1));

	const size_t len = server_recv(&ctx, wire, sizeof(wire), 200);
	CHECK(len >= 16);
	{
		wStream sbuf = WINPR_C_ARRAY_INIT;
		wStream* s = Stream_StaticConstInit(&sbuf, wire, len);
		CHECK(Stream_Get_UINT32_BE(s) == 0x1004u); /* snSourceAck */
		(void)Stream_Get_UINT16_BE(s);
		const UINT16 flags = Stream_Get_UINT16_BE(s);
		CHECK((flags & FLAG_ACK) != 0);
		CHECK(Stream_Get_UINT16_BE(s) == 3u); /* uAckVectorSize */
		/* Descending from 0x1004: [0x1004..0x1003 RECEIVED (0x01)],
		 * [0x1002 NOT_YET_RECEIVED (0xC0)], [0x1001 RECEIVED (0x00)] */
		CHECK(Stream_Get_UINT8(s) == 0x01u);
		CHECK(Stream_Get_UINT8(s) == 0xC0u);
		CHECK(Stream_Get_UINT8(s) == 0x00u);
	}

	/* Verify decoding: send 3 client packets (seq0, seq0+1, seq0+2) and ACK seq0 & seq0+2 while
	 * marking seq0+1 as NOT_YET_RECEIVED in descending order from seq0+2. */
	const UINT32 seq0 = rdpudp_get_initial_sequence(ctx.udp) + 1u;
	CHECK(rdpudp_send(ctx.udp, (const BYTE*)"1", 1));
	CHECK(rdpudp_send(ctx.udp, (const BYTE*)"2", 1));
	CHECK(rdpudp_send(ctx.udp, (const BYTE*)"3", 1));
	while (server_recv(&ctx, wire, sizeof(wire), 0) > 0)
		;

	BYTE ackPkt[16] = WINPR_C_ARRAY_INIT;
	wStream abuf = WINPR_C_ARRAY_INIT;
	wStream* as = Stream_StaticInit(&abuf, ackPkt, sizeof(ackPkt));
	Stream_Write_UINT32_BE(as, seq0 + 2u); /* snSourceAck */
	Stream_Write_UINT16_BE(as, 64);        /* uReceiveWindowSize */
	Stream_Write_UINT16_BE(as, FLAG_ACK);
	Stream_Write_UINT16_BE(as, 3); /* uAckVectorSize */
	Stream_Write_UINT8(as, 0x00);  /* seq0+2 RECEIVED */
	Stream_Write_UINT8(as, 0xC0);  /* seq0+1 NOT_YET_RECEIVED */
	Stream_Write_UINT8(as, 0x00);  /* seq0   RECEIVED */
	Stream_Zero(as, 3);            /* pad (2 + 3) to DWORD boundary */
	CHECK(rdpudp_receive(ctx.udp, ackPkt, Stream_GetPosition(as)));

	/* Advance past v2 RTO (500 ms): only seq0+1 should be retransmitted */
	g_serverTime += 600ULL * 1000000ULL;
	CHECK(rdpudp_check(ctx.udp));
	const size_t rlen = server_recv(&ctx, wire, sizeof(wire), 200);
	CHECK(rlen >= 20);
	{
		wStream sbuf = WINPR_C_ARRAY_INIT;
		wStream* s = Stream_StaticConstInit(&sbuf, wire, rlen);
		Stream_Seek(s, 6);
		const UINT16 flags = Stream_Get_UINT16_BE(s);
		CHECK((flags & FLAG_DATA) != 0);
		if (flags & FLAG_ACK)
		{
			const UINT16 vecSize = Stream_Get_UINT16_BE(s);
			const size_t pad = (4u - ((2u + vecSize) % 4u)) % 4u;
			Stream_Seek(s, vecSize + pad);
		}
		if (flags & 0x0100u) /* RDPUDP_FLAG_ACK_OF_ACKS */
			Stream_Seek(s, 4);
		(void)Stream_Get_UINT32_BE(s); /* snCoded */
		const UINT32 snSourceStart = Stream_Get_UINT32_BE(s);
		CHECK(snSourceStart == seq0 + 1u);
	}
	/* No other packet should have been retransmitted */
	CHECK(server_recv(&ctx, wire, sizeof(wire), 0) == 0);

	rc = TRUE;
fail:
	ctx_free(&ctx);
	return rc;
}

/* Extracts snSourceStart from a v1/v2 DATA datagram; returns FALSE if not a DATA packet. */
static BOOL parse_v1_data_seq(const BYTE* wire, size_t len, UINT32* outSeq)
{
	if (len < 16u)
		return FALSE;
	wStream sbuf = WINPR_C_ARRAY_INIT;
	wStream* s = Stream_StaticConstInit(&sbuf, wire, len);
	Stream_Seek(s, 6);
	const UINT16 flags = Stream_Get_UINT16_BE(s);
	if (!(flags & FLAG_DATA))
		return FALSE;
	if (flags & FLAG_ACK)
	{
		if (Stream_GetRemainingLength(s) < 2u)
			return FALSE;
		const UINT16 vecSize = Stream_Get_UINT16_BE(s);
		const size_t pad = (4u - ((2u + vecSize) % 4u)) % 4u;
		if (!Stream_SafeSeek(s, vecSize + pad))
			return FALSE;
	}
	if ((flags & 0x0100u) && !Stream_SafeSeek(s, 4)) /* RDPUDP_FLAG_ACK_OF_ACKS */
		return FALSE;
	if (Stream_GetRemainingLength(s) < 8u)
		return FALSE;
	(void)Stream_Get_UINT32_BE(s); /* snCoded */
	*outSeq = Stream_Get_UINT32_BE(s);
	return TRUE;
}

static BOOL inject_v1_ack(TestCtx* ctx, UINT32 snSourceAck, UINT16 window, UINT16 flags,
                          const BYTE* vec, size_t vecLen)
{
	BYTE ackPkt[64] = WINPR_C_ARRAY_INIT;
	wStream abuf = WINPR_C_ARRAY_INIT;
	wStream* as = Stream_StaticInit(&abuf, ackPkt, sizeof(ackPkt));
	Stream_Write_UINT32_BE(as, snSourceAck);
	Stream_Write_UINT16_BE(as, window);
	Stream_Write_UINT16_BE(as, flags);
	Stream_Write_UINT16_BE(as, WINPR_ASSERTING_INT_CAST(UINT16, vecLen));
	if (vecLen > 0)
		Stream_Write(as, vec, vecLen);
	const size_t pad = (4u - ((2u + vecLen) % 4u)) % 4u;
	Stream_Zero(as, pad);
	if (flags & FLAG_DATA)
	{
		Stream_Write_UINT32_BE(as, 0x1001u); /* snCoded */
		Stream_Write_UINT32_BE(as, 0x1001u); /* snSourceStart */
		Stream_Write_UINT8(as, 'z');
	}
	return rdpudp_receive(ctx->udp, ackPkt, Stream_GetPosition(as));
}

/* [MS-RDPEUDP] 3.1.5.2.1: selective ACKs for later packets must not let a v1/v2 sender drive
 * nextSource past sendBase + peerWindow, and a zero peer window must stop new transmissions. */
static BOOL v1_sender_bounds_span_to_peer_window(void)
{
	BOOL rc = FALSE;
	TestCtx ctx = WINPR_C_ARRAY_INIT;
	BYTE wire[256] = WINPR_C_ARRAY_INIT;
	CHECK(ctx_connect_v2(&ctx));
	g_serverTime = GetTickCount64() * 1000000ULL;
	rdpudp_set_clock(ctx.udp, server_clock, nullptr);
	while (server_recv(&ctx, wire, sizeof(wire), 0) > 0)
		;

	const UINT32 seq0 = rdpudp_get_initial_sequence(ctx.udp) + 1u;
	/* Advertise a 16-packet peer window via an empty ACK */
	CHECK(inject_v1_ack(&ctx, seq0 - 1u, 16, FLAG_ACK, nullptr, 0));
	CHECK(rdpudp_get_send_window(ctx.udp) == 16u);

	/* Send 16 packets (seq0 .. seq0+15) */
	for (size_t i = 0; i < 16u; i++)
		CHECK(rdpudp_send(ctx.udp, (const BYTE*)"x", 1));
	size_t sentCount = 0;
	while (server_recv(&ctx, wire, sizeof(wire), 0) > 0)
		sentCount++;
	CHECK(sentCount == 16u);

	/* Selectively ACK seq0+1..seq0+15 while leaving seq0 missing. inFlight drops to 1,
	 * but nextSource - sendBase is already 16 (== peerWindow), so new packets must queue. */
	const BYTE selVec[2] = { 0x0Eu, 0xC0u }; /* 15 RECEIVED, 1 NOT_YET_RECEIVED */
	CHECK(inject_v1_ack(&ctx, seq0 + 15u, 16, FLAG_ACK, selVec, sizeof(selVec)));
	for (size_t i = 0; i < 4u; i++)
		CHECK(rdpudp_send(ctx.udp, (const BYTE*)"y", 1));
	CHECK(server_recv(&ctx, wire, sizeof(wire), 0) == 0);
	CHECK(rdpudp_get_send_backlog(ctx.udp) == 4u);

	/* A zero window must clamp send window to 0 as well */
	CHECK(inject_v1_ack(&ctx, seq0 + 15u, 0, FLAG_ACK, selVec, sizeof(selVec)));
	CHECK(rdpudp_get_send_window(ctx.udp) == 0u);

	/* Once seq0 is acknowledged and the window opens, queued packets drain */
	const BYTE allVec[1] = { 0x0Fu }; /* 16 RECEIVED (seq0..seq0+15) */
	CHECK(inject_v1_ack(&ctx, seq0 + 15u, 64, FLAG_ACK, allVec, sizeof(allVec)));
	size_t drained = 0;
	size_t n = 0;
	while ((n = server_recv(&ctx, wire, sizeof(wire), 0)) > 0)
	{
		UINT32 seq = 0;
		if (parse_v1_data_seq(wire, n, &seq))
		{
			CHECK(seq == seq0 + 16u + (UINT32)drained);
			drained++;
		}
	}
	CHECK(drained == 4u);
	CHECK(rdpudp_get_send_backlog(ctx.udp) == 0u);

	rc = TRUE;
fail:
	ctx_free(&ctx);
	return rc;
}

/* When a peer's v1/v2 ACK vector marks an in-flight packet NOT_YET_RECEIVED with at least three
 * later packets received, the client fast-retransmits it once before the RTO expires. */
static BOOL v1_fast_retransmits_missing_packet_from_ack_vector(void)
{
	BOOL rc = FALSE;
	TestCtx ctx = WINPR_C_ARRAY_INIT;
	BYTE wire[256] = WINPR_C_ARRAY_INIT;
	CHECK(ctx_connect_v2(&ctx));
	g_serverTime = GetTickCount64() * 1000000ULL;
	rdpudp_set_clock(ctx.udp, server_clock, nullptr);
	while (server_recv(&ctx, wire, sizeof(wire), 0) > 0)
		;

	const UINT32 seq0 = rdpudp_get_initial_sequence(ctx.udp) + 1u;
	for (size_t i = 0; i < 4u; i++)
		CHECK(rdpudp_send(ctx.udp, (const BYTE*)"m", 1));
	while (server_recv(&ctx, wire, sizeof(wire), 0) > 0)
		;

	/* Advance 50 ms (well below the 300 ms / 500 ms RTO) and report seq0 missing behind 3 ACKs */
	g_serverTime += 50ULL * 1000000ULL;
	const BYTE gapVec[2] = { 0x02u, 0xC0u }; /* seq0+3..seq0+1 RECEIVED, seq0 NOT_YET_RECEIVED */
	CHECK(inject_v1_ack(&ctx, seq0 + 3u, 64, FLAG_ACK, gapVec, sizeof(gapVec)));

	const size_t rlen = server_recv(&ctx, wire, sizeof(wire), 200);
	UINT32 seq = 0;
	CHECK(parse_v1_data_seq(wire, rlen, &seq));
	CHECK(seq == seq0);

	/* A second report does not trigger another fast retransmit; normal RTO takes over */
	g_serverTime += 50ULL * 1000000ULL;
	CHECK(inject_v1_ack(&ctx, seq0 + 3u, 64, FLAG_ACK, gapVec, sizeof(gapVec)));
	CHECK(server_recv(&ctx, wire, sizeof(wire), 0) == 0);

	rc = TRUE;
fail:
	ctx_free(&ctx);
	return rc;
}

/* On a non-truncated standalone v1/v2 ACK, any in-flight packet strictly older than the lowest
 * sequence covered by the ACK vector has already been received by the peer and is acknowledged
 * cumulatively; a piggybacked DATA+ACK does not make that assumption. */
static BOOL v1_standalone_ack_cumulatively_acknowledges_below_vector_start(void)
{
	BOOL rc = FALSE;
	TestCtx ctx = WINPR_C_ARRAY_INIT;
	BYTE wire[256] = WINPR_C_ARRAY_INIT;
	CHECK(ctx_connect_v2(&ctx));
	g_serverTime = GetTickCount64() * 1000000ULL;
	rdpudp_set_clock(ctx.udp, server_clock, nullptr);
	while (server_recv(&ctx, wire, sizeof(wire), 0) > 0)
		;

	const UINT32 seq0 = rdpudp_get_initial_sequence(ctx.udp) + 1u;
	for (size_t i = 0; i < 4u; i++)
		CHECK(rdpudp_send(ctx.udp, (const BYTE*)"p", 1));
	while (server_recv(&ctx, wire, sizeof(wire), 0) > 0)
		;

	/* Piggybacked DATA+ACK covering only seq0+3..seq0+2 must NOT cumulatively ACK seq0..seq0+1 */
	const BYTE shortVec[1] = { 0x01u }; /* seq0+3, seq0+2 RECEIVED */
	CHECK(inject_v1_ack(&ctx, seq0 + 3u, 64, FLAG_ACK | FLAG_DATA, shortVec, sizeof(shortVec)));
	while (server_recv(&ctx, wire, sizeof(wire), 0) > 0)
		;
	g_serverTime += 600ULL * 1000000ULL;
	CHECK(rdpudp_check(ctx.udp));
	size_t retxCount = 0;
	size_t n = 0;
	while ((n = server_recv(&ctx, wire, sizeof(wire), 0)) > 0)
	{
		UINT32 seq = 0;
		if (parse_v1_data_seq(wire, n, &seq))
		{
			CHECK((seq == seq0) || (seq == seq0 + 1u));
			retxCount++;
		}
	}
	CHECK(retxCount == 2u);

	/* Standalone ACK covering only seq0+3..seq0+2 cumulatively acknowledges seq0..seq0+1 */
	CHECK(inject_v1_ack(&ctx, seq0 + 3u, 64, FLAG_ACK, shortVec, sizeof(shortVec)));
	while (server_recv(&ctx, wire, sizeof(wire), 0) > 0)
		;
	g_serverTime += 1500ULL * 1000000ULL;
	CHECK(rdpudp_check(ctx.udp));
	CHECK(server_recv(&ctx, wire, sizeof(wire), 0) == 0);
	CHECK(rdpudp_get_state(ctx.udp) == RDPUDP_STATE_ESTABLISHED);

	rc = TRUE;
fail:
	ctx_free(&ctx);
	return rc;
}

typedef struct
{
	const char* name;
	BOOL (*fn)(void);
} TestCase;

static const TestCase cases[] = {
	{ "syn_offers_version_3_with_the_cookie_hash", syn_offers_version_3_with_the_cookie_hash },
	{ "syn_offers_version_2_without_a_cookie_hash", syn_offers_version_2_without_a_cookie_hash },
	{ "dummy_packets_are_acknowledged_but_not_delivered",
	  dummy_packets_are_acknowledged_but_not_delivered },
	{ "retransmission_is_reordered_back_into_the_stream",
	  retransmission_is_reordered_back_into_the_stream },
	{ "chunks_behind_a_gap_are_bounded_in_total_bytes",
	  chunks_behind_a_gap_are_bounded_in_total_bytes },
	{ "v2_chunks_behind_a_gap_are_bounded_in_total_bytes",
	  v2_chunks_behind_a_gap_are_bounded_in_total_bytes },
	{ "v1_ack_vector_is_descending_from_source_ack", v1_ack_vector_is_descending_from_source_ack },
	{ "v1_sender_bounds_span_to_peer_window", v1_sender_bounds_span_to_peer_window },
	{ "v1_fast_retransmits_missing_packet_from_ack_vector",
	  v1_fast_retransmits_missing_packet_from_ack_vector },
	{ "v1_standalone_ack_cumulatively_acknowledges_below_vector_start",
	  v1_standalone_ack_cumulatively_acknowledges_below_vector_start },
	{ "ack_of_acks_advances_the_window_without_touching_the_stream",
	  ack_of_acks_advances_the_window_without_touching_the_stream },
	{ "ack_of_acks_on_its_own_is_answered", ack_of_acks_on_its_own_is_answered },
	{ "ack_of_acks_past_its_own_packet_keeps_the_chunk",
	  ack_of_acks_past_its_own_packet_keeps_the_chunk },
	{ "ack_of_acks_past_its_own_packet_gets_no_ack_vector",
	  ack_of_acks_past_its_own_packet_gets_no_ack_vector },
	{ "ack_of_acks_far_past_its_own_packet_keeps_the_chunk",
	  ack_of_acks_far_past_its_own_packet_keeps_the_chunk },
	{ "server_backs_off_once_for_many_timeouts", server_backs_off_once_for_many_timeouts },
	{ "client_resends_at_least_every_two_seconds", client_resends_at_least_every_two_seconds },
	{ "client_keeps_its_sequence_numbers_within_half_the_space",
	  client_keeps_its_sequence_numbers_within_half_the_space },
	{ "client_resends_its_oldest_datagram_first_at_the_limit",
	  client_resends_its_oldest_datagram_first_at_the_limit },
	{ "server_limits_buffered_chunks_until_verified",
	  server_limits_buffered_chunks_until_verified },
	{ "server_ends_a_silent_connection", server_ends_a_silent_connection },
	{ "server_waits_for_the_fourth_keepalive", server_waits_for_the_fourth_keepalive },
	{ "server_takes_no_data_while_held", server_takes_no_data_while_held },
	{ "server_takes_a_lasting_delay_step_as_the_new_base",
	  server_takes_a_lasting_delay_step_as_the_new_base },
	{ "server_keeps_cutting_for_its_own_queue", server_keeps_cutting_for_its_own_queue },
	{ "server_follows_the_base_delay_down", server_follows_the_base_delay_down },
	{ "server_keepalive_after_a_silence_is_an_ack_of_acks",
	  server_keepalive_after_a_silence_is_an_ack_of_acks },
	{ "idle_tunnel_survives_lost_wake_ups", idle_tunnel_survives_lost_wake_ups },
	{ "idle_tunnel_survives_a_lost_server_keepalive",
	  idle_tunnel_survives_a_lost_server_keepalive },
	{ "idle_tunnel_survives_a_lost_client_keepalive",
	  idle_tunnel_survives_a_lost_client_keepalive },
	{ "server_keeps_its_window_when_acks_were_lost_in_a_silence",
	  server_keeps_its_window_when_acks_were_lost_in_a_silence },
	{ "server_refuses_a_short_syn", server_refuses_a_short_syn },
	{ "server_follows_large_ack_of_acks_jumps", server_follows_large_ack_of_acks_jumps },
	{ "server_does_not_find_a_skipped_slot_a_wrap_later",
	  server_does_not_find_a_skipped_slot_a_wrap_later },
	{ "server_repeats_ack_of_acks_until_the_first_ack",
	  server_repeats_ack_of_acks_until_the_first_ack },
	{ "server_ignores_an_ack_past_what_it_sent", server_ignores_an_ack_past_what_it_sent },
	{ "server_samples_the_rtt_from_the_handshake", server_samples_the_rtt_from_the_handshake },
	{ "server_drops_an_oversized_chunk", server_drops_an_oversized_chunk },
	{ "server_takes_its_base_from_an_ackofacks", server_takes_its_base_from_an_ackofacks },
	{ "server_keeps_what_lies_below_a_behind_report",
	  server_keeps_what_lies_below_a_behind_report },
	{ "server_does_not_report_a_packet_behind_its_window",
	  server_does_not_report_a_packet_behind_its_window },
	{ "late_packet_behind_the_window_fills_the_hole",
	  late_packet_behind_the_window_fills_the_hole },
	{ "retransmitted_packets_are_acknowledged_again",
	  retransmitted_packets_are_acknowledged_again },
	{ "ack_vector_is_not_lost_to_outgoing_data", ack_vector_is_not_lost_to_outgoing_data },
	{ "retransmitted_channel_data_is_not_delivered_twice",
	  retransmitted_channel_data_is_not_delivered_twice },
	{ "gap_produces_an_ack_vector_rather_than_a_cumulative_ack",
	  gap_produces_an_ack_vector_rather_than_a_cumulative_ack },
	{ "ack_advertises_the_largest_window", ack_advertises_the_largest_window },
	{ "channel_sequence_wraps_past_zero", channel_sequence_wraps_past_zero },
	{ "real_server_ack_with_delayed_acks_and_data", real_server_ack_with_delayed_acks_and_data },
	{ "ack_of_acks_reports_the_oldest_unacknowledged_packet",
	  ack_of_acks_reports_the_oldest_unacknowledged_packet },
	{ "acknowledgements_survive_sequence_wraparound",
	  acknowledgements_survive_sequence_wraparound },
	{ "ack_of_acks_resyncs_after_a_silence", ack_of_acks_resyncs_after_a_silence },
	{ "packets_past_a_wrap_are_acknowledged_on_their_own",
	  packets_past_a_wrap_are_acknowledged_on_their_own },
	{ "piggybacked_ack_is_not_repeated_after_a_jump",
	  piggybacked_ack_is_not_repeated_after_a_jump },
};

int TestRdpUdp(int argc, char* argv[])
{
	WINPR_UNUSED(argc);
	WINPR_UNUSED(argv);

	WSADATA wsaData = WINPR_C_ARRAY_INIT;
	if (WSAStartup(MAKEWORD(2, 2), &wsaData) != 0)
		return -1;

	int rc = 0;
	for (size_t x = 0; x < ARRAYSIZE(cases); x++)
	{
		const BOOL ok = cases[x].fn();
		(void)printf("%s %s\n", ok ? "ok    " : "FAILED", cases[x].name);
		if (!ok)
			rc = -1;
	}

	WSACleanup();
	return rc;
}
