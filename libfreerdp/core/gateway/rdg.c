/**
 * FreeRDP: A Remote Desktop Protocol Implementation
 * Remote Desktop Gateway (RDG)
 *
 * Copyright 2015 Denis Vincent <dvincent@devolutions.net>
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

#include <stdint.h>

#include <freerdp/config.h>

#include "../settings.h"

#include <winpr/assert.h>
#include <winpr/cast.h>

#include <winpr/crt.h>
#include <winpr/synch.h>
#include <winpr/sysinfo.h>
#include <winpr/print.h>
#include <winpr/stream.h>
#include <winpr/winsock.h>
#include <winpr/cred.h>

#if !defined(_WIN32)
#include <netdb.h>
#include <netinet/in.h>
#include <sys/socket.h>
#endif

#include <freerdp/log.h>
#include <freerdp/error.h>
#include <freerdp/utils/ringbuffer.h>
#include <freerdp/utils/smartcardlogon.h>

#include "rdg_private.h"
#include "websocket.h"
#include "../credssp_auth.h"
#include "../proxy.h"
#include "../rdp.h"
#include "../../crypto/opensslcompat.h"
#include "rpc_fault.h"
#include "../utils.h"

#define TAG FREERDP_TAG("core.gateway.rdg")

#define AUTH_PKG NEGO_SSP_NAME

/* Bound incremental allocations for control packet payloads as they arrive. */
#define RDG_CONTROL_PACKET_BUFFER_INCREMENT 1024

/* HTTP channel response fields present flags. */
#define HTTP_CHANNEL_RESPONSE_FIELD_CHANNELID 0x1
#define HTTP_CHANNEL_RESPONSE_FIELD_AUTHNCOOKIE 0x2
#define HTTP_CHANNEL_RESPONSE_FIELD_UDPPORT 0x4

/* HTTP extended auth. */
#define HTTP_EXTENDED_AUTH_NONE 0x0
#define HTTP_EXTENDED_AUTH_SC 0x1         /* Smart card authentication. */
#define HTTP_EXTENDED_AUTH_PAA 0x02       /* Pluggable authentication. */
#define HTTP_EXTENDED_AUTH_SSPI_NTLM 0x04 /* NTLM extended authentication. */
#define HTTP_EXTENDED_AUTH_BEARER 0x08    /* HTTP Bearer authentication. */

/* HTTP packet types. */
typedef enum
{
	PKT_TYPE_HANDSHAKE_REQUEST = 0x1,
	PKT_TYPE_HANDSHAKE_RESPONSE = 0x2,
	PKT_TYPE_EXTENDED_AUTH_MSG = 0x3,
	PKT_TYPE_TUNNEL_CREATE = 0x4,
	PKT_TYPE_TUNNEL_RESPONSE = 0x5,
	PKT_TYPE_TUNNEL_AUTH = 0x6,
	PKT_TYPE_TUNNEL_AUTH_RESPONSE = 0x7,
	PKT_TYPE_CHANNEL_CREATE = 0x8,
	PKT_TYPE_CHANNEL_RESPONSE = 0x9,
	PKT_TYPE_DATA = 0xA,
	PKT_TYPE_SERVICE_MESSAGE = 0xB,
	PKT_TYPE_REAUTH_MESSAGE = 0xC,
	PKT_TYPE_KEEPALIVE = 0xD,
	PKT_TYPE_CLOSE_CHANNEL = 0x10,
	PKT_TYPE_CLOSE_CHANNEL_RESPONSE = 0x11
} RdgPktType;

/* HTTP tunnel auth fields present flags. */
// #define HTTP_TUNNEL_AUTH_FIELD_SOH 0x1

/* HTTP tunnel auth response fields present flags. */
#define HTTP_TUNNEL_AUTH_RESPONSE_FIELD_REDIR_FLAGS 0x1
#define HTTP_TUNNEL_AUTH_RESPONSE_FIELD_IDLE_TIMEOUT 0x2
#define HTTP_TUNNEL_AUTH_RESPONSE_FIELD_SOH_RESPONSE 0x4

/* HTTP tunnel packet fields present flags. */
#define HTTP_TUNNEL_PACKET_FIELD_PAA_COOKIE 0x1
// #define HTTP_TUNNEL_PACKET_FIELD_REAUTH 0x2

/* HTTP tunnel response fields present flags. */
#define HTTP_TUNNEL_RESPONSE_FIELD_TUNNEL_ID 0x1
#define HTTP_TUNNEL_RESPONSE_FIELD_CAPS 0x2
#define HTTP_TUNNEL_RESPONSE_FIELD_SOH_REQ 0x4
#define HTTP_TUNNEL_RESPONSE_FIELD_CONSENT_MSG 0x10

/* HTTP capability type enumeration. */
#define HTTP_CAPABILITY_TYPE_QUAR_SOH 0x1
#define HTTP_CAPABILITY_IDLE_TIMEOUT 0x2
#define HTTP_CAPABILITY_MESSAGING_CONSENT_SIGN 0x4
#define HTTP_CAPABILITY_MESSAGING_SERVICE_MSG 0x8
#define HTTP_CAPABILITY_REAUTH 0x10
#define HTTP_CAPABILITY_UDP_TRANSPORT 0x20

static const char RDG_METHOD_OUT_DATA[] = "RDG_OUT_DATA";
/* RFC 6455 4.1 requires GET for a websocket upgrade, some HTTP proxies reject anything else */
static const char RDG_METHOD_WEBSOCKET[] = "GET";

#pragma pack(push, 1)

typedef struct rdg_packet_header
{
	UINT16 type;
	UINT16 reserved;
	UINT32 packetLength;
} RdgPacketHeader;

#pragma pack(pop)

typedef struct
{
	UINT32 code;
	const char* name;
} t_flag_mapping;

static const t_flag_mapping tunnel_response_fields_present[] = {
	{ HTTP_TUNNEL_RESPONSE_FIELD_TUNNEL_ID, "HTTP_TUNNEL_RESPONSE_FIELD_TUNNEL_ID" },
	{ HTTP_TUNNEL_RESPONSE_FIELD_CAPS, "HTTP_TUNNEL_RESPONSE_FIELD_CAPS" },
	{ HTTP_TUNNEL_RESPONSE_FIELD_SOH_REQ, "HTTP_TUNNEL_RESPONSE_FIELD_SOH_REQ" },
	{ HTTP_TUNNEL_RESPONSE_FIELD_CONSENT_MSG, "HTTP_TUNNEL_RESPONSE_FIELD_CONSENT_MSG" }
};

static const t_flag_mapping channel_response_fields_present[] = {
	{ HTTP_CHANNEL_RESPONSE_FIELD_CHANNELID, "HTTP_CHANNEL_RESPONSE_FIELD_CHANNELID" },
	{ HTTP_CHANNEL_RESPONSE_FIELD_AUTHNCOOKIE, "HTTP_CHANNEL_RESPONSE_FIELD_AUTHNCOOKIE" },
	{ HTTP_CHANNEL_RESPONSE_FIELD_UDPPORT, "HTTP_CHANNEL_RESPONSE_FIELD_UDPPORT" }
};

static const t_flag_mapping tunnel_authorization_response_fields_present[] = {
	{ HTTP_TUNNEL_AUTH_RESPONSE_FIELD_REDIR_FLAGS, "HTTP_TUNNEL_AUTH_RESPONSE_FIELD_REDIR_FLAGS" },
	{ HTTP_TUNNEL_AUTH_RESPONSE_FIELD_IDLE_TIMEOUT,
	  "HTTP_TUNNEL_AUTH_RESPONSE_FIELD_IDLE_TIMEOUT" },
	{ HTTP_TUNNEL_AUTH_RESPONSE_FIELD_SOH_RESPONSE,
	  "HTTP_TUNNEL_AUTH_RESPONSE_FIELD_SOH_RESPONSE" }
};

static const t_flag_mapping extended_auth[] = {
	{ HTTP_EXTENDED_AUTH_NONE, "HTTP_EXTENDED_AUTH_NONE" },
	{ HTTP_EXTENDED_AUTH_SC, "HTTP_EXTENDED_AUTH_SC" },
	{ HTTP_EXTENDED_AUTH_PAA, "HTTP_EXTENDED_AUTH_PAA" },
	{ HTTP_EXTENDED_AUTH_SSPI_NTLM, "HTTP_EXTENDED_AUTH_SSPI_NTLM" },
	{ HTTP_EXTENDED_AUTH_BEARER, "HTTP_EXTENDED_AUTH_BEARER" }
};

static const t_flag_mapping capabilities_enum[] = {
	{ HTTP_CAPABILITY_TYPE_QUAR_SOH, "HTTP_CAPABILITY_TYPE_QUAR_SOH" },
	{ HTTP_CAPABILITY_IDLE_TIMEOUT, "HTTP_CAPABILITY_IDLE_TIMEOUT" },
	{ HTTP_CAPABILITY_MESSAGING_CONSENT_SIGN, "HTTP_CAPABILITY_MESSAGING_CONSENT_SIGN" },
	{ HTTP_CAPABILITY_MESSAGING_SERVICE_MSG, "HTTP_CAPABILITY_MESSAGING_SERVICE_MSG" },
	{ HTTP_CAPABILITY_REAUTH, "HTTP_CAPABILITY_REAUTH" },
	{ HTTP_CAPABILITY_UDP_TRANSPORT, "HTTP_CAPABILITY_UDP_TRANSPORT" }
};

WINPR_ATTR_NODISCARD
static const char* rdg_pkt_type_to_string(int type)
{
#define ENTRY(x) \
	case x:      \
		return #x

	switch (type)
	{
		ENTRY(PKT_TYPE_HANDSHAKE_REQUEST);
		ENTRY(PKT_TYPE_HANDSHAKE_RESPONSE);
		ENTRY(PKT_TYPE_EXTENDED_AUTH_MSG);
		ENTRY(PKT_TYPE_TUNNEL_CREATE);
		ENTRY(PKT_TYPE_TUNNEL_RESPONSE);
		ENTRY(PKT_TYPE_TUNNEL_AUTH);
		ENTRY(PKT_TYPE_TUNNEL_AUTH_RESPONSE);
		ENTRY(PKT_TYPE_CHANNEL_CREATE);
		ENTRY(PKT_TYPE_CHANNEL_RESPONSE);
		ENTRY(PKT_TYPE_DATA);
		ENTRY(PKT_TYPE_SERVICE_MESSAGE);
		ENTRY(PKT_TYPE_REAUTH_MESSAGE);
		ENTRY(PKT_TYPE_KEEPALIVE);
		ENTRY(PKT_TYPE_CLOSE_CHANNEL);
		ENTRY(PKT_TYPE_CLOSE_CHANNEL_RESPONSE);
		default:
			return "PKT_TYPE_UNKNOWN";
	}
#undef ENTRY
}

WINPR_ATTR_NODISCARD
static const char* flags_to_string(UINT32 flags, const t_flag_mapping* map, size_t elements,
                                   char* buffer, size_t size)
{
	char fields[12] = WINPR_C_ARRAY_INIT;

	/* the caller owns the buffer and may pass it more than once, so clear it first */
	if (size > 0)
		buffer[0] = '\0';

	for (size_t x = 0; x < elements; x++)
	{
		const t_flag_mapping* cur = &map[x];

		if ((cur->code & flags) != 0)
			winpr_str_append(cur->name, buffer, size, "|");
	}

	(void)sprintf_s(fields, ARRAYSIZE(fields), " [%04" PRIx32 "]", flags);
	winpr_str_append(fields, buffer, size, nullptr);
	return buffer;
}

WINPR_ATTR_NODISCARD
static const char* channel_response_fields_present_to_string(UINT16 fieldsPresent, char* buffer,
                                                             size_t size)
{
	return flags_to_string(fieldsPresent, channel_response_fields_present,
	                       ARRAYSIZE(channel_response_fields_present), buffer, size);
}

WINPR_ATTR_NODISCARD
static const char* tunnel_response_fields_present_to_string(UINT16 fieldsPresent, char* buffer,
                                                            size_t size)
{
	return flags_to_string(fieldsPresent, tunnel_response_fields_present,
	                       ARRAYSIZE(tunnel_response_fields_present), buffer, size);
}

WINPR_ATTR_NODISCARD
static const char* tunnel_authorization_response_fields_present_to_string(UINT16 fieldsPresent,
                                                                          char* buffer, size_t size)
{
	return flags_to_string(fieldsPresent, tunnel_authorization_response_fields_present,
	                       ARRAYSIZE(tunnel_authorization_response_fields_present), buffer, size);
}

WINPR_ATTR_NODISCARD
static const char* extended_auth_to_string(UINT16 auth, char* buffer, size_t size)
{
	if (auth == HTTP_EXTENDED_AUTH_NONE)
		return "HTTP_EXTENDED_AUTH_NONE [0x0000]";

	return flags_to_string(auth, extended_auth, ARRAYSIZE(extended_auth), buffer, size);
}

WINPR_ATTR_NODISCARD
static const char* capabilities_enum_to_string(UINT32 capabilities, char* buffer, size_t size)
{
	return flags_to_string(capabilities, capabilities_enum, ARRAYSIZE(capabilities_enum), buffer,
	                       size);
}

WINPR_ATTR_NODISCARD
static BOOL rdg_read_http_unicode_string(wLog* log, wStream* s, const WCHAR** string,
                                         UINT16* lengthInBytes)
{
	UINT16 strLenBytes = 0;
	size_t rem = Stream_GetRemainingLength(s);

	/* Read length of the string */
	if (!Stream_CheckAndLogRequiredLengthWLog(log, s, 4))
	{
		WLog_Print(log, WLOG_ERROR, "Could not read stream length, only have %" PRIuz " bytes",
		           rem);
		return FALSE;
	}
	Stream_Read_UINT16(s, strLenBytes);

	/* Remember position of our string */
	const WCHAR* str = Stream_ConstPointer(s);

	/* seek past the string - if this fails something is wrong */
	if (!Stream_SafeSeek(s, strLenBytes))
	{
		WLog_Print(log, WLOG_ERROR,
		           "Could not read stream data, only have %" PRIuz " bytes, expected %" PRIu16,
		           rem - 4, strLenBytes);
		return FALSE;
	}

	/* return the string data (if wanted) */
	if (string)
		*string = str;
	if (lengthInBytes)
		*lengthInBytes = strLenBytes;

	return TRUE;
}

WINPR_ATTR_NODISCARD
static BOOL rdg_redirect_continue(rdpRdg* rdg)
{
	if (freerdp_shall_disconnect_context(rdg->context))
	{
		freerdp_set_last_error_if_not(rdg->context, FREERDP_ERROR_CONNECT_CANCELLED);
		return FALSE;
	}
	if (GetTickCount64() >= rdg->redirectDeadline)
	{
		WLog_Print(rdg->log, WLOG_ERROR, "[RDG-REUSE] Gateway response timeout expired");
		freerdp_set_last_error_if_not(rdg->context, FREERDP_ERROR_CONNECT_TRANSPORT_FAILED);
		return FALSE;
	}
	return TRUE;
}

static void rdg_redirect_wait(rdpRdg* rdg, BIO* bio, BOOL writing)
{
	const UINT64 now = GetTickCount64();
	if (now >= rdg->redirectDeadline)
		return;
	const long timeout = (long)MIN(50, rdg->redirectDeadline - now);
	const long rc = (BIO_should_read(bio) || (!BIO_should_write(bio) && !writing))
	                    ? BIO_wait_read(bio, timeout)
	                    : BIO_wait_write(bio, timeout);
	/* Readiness is advisory. Retry the I/O and check the shared deadline again. */
	WINPR_UNUSED(rc);
}

WINPR_ATTR_NODISCARD
static BOOL rdg_redirect_flush(rdpRdg* rdg, BIO* bio)
{
	while (rdg_redirect_continue(rdg))
	{
		const int rc = BIO_flush(bio);
		if ((rc <= 0) && !BIO_should_retry(bio))
			return FALSE;

		/* The buffered socket can accept a whole write without sending it, and the
		 * TLS BIO can report a successful flush while bytes are still queued. */
		if ((rc > 0) && (BIO_wpending(bio) == 0) && (BIO_write_blocked(bio) <= 0))
			return TRUE;
		if ((BIO_wpending(bio) > 0) && (BIO_write_blocked(bio) <= 0) && !BIO_should_retry(bio))
			return FALSE;
		rdg_redirect_wait(rdg, bio, TRUE);
	}
	return FALSE;
}

WINPR_ATTR_NODISCARD
static BOOL rdg_redirect_write(rdpRdg* rdg, BIO* bio, const BYTE* data, size_t length)
{
	size_t offset = 0;
	while (offset < length)
	{
		if (!rdg_redirect_continue(rdg))
			return FALSE;
		const int rc = BIO_write(bio, data + offset, (int)(length - offset));
		if (rc <= 0)
		{
			if (!BIO_should_retry(bio))
				return FALSE;
			rdg_redirect_wait(rdg, bio, TRUE);
			continue;
		}
		offset += (size_t)rc;
	}
	return rdg_redirect_flush(rdg, bio);
}

WINPR_ATTR_NODISCARD
static BOOL rdg_write_chunked(rdpRdg* rdg, wStream* sPacket)
{
	size_t len = 0;
	BOOL status = FALSE;
	BIO* bio = rdg->tlsIn->bio;
	wStream* sChunk = nullptr;
	char chunkSize[11];
	(void)sprintf_s(chunkSize, sizeof(chunkSize), "%" PRIXz "\r\n", Stream_Length(sPacket));
	sChunk =
	    Stream_New(nullptr, strnlen(chunkSize, sizeof(chunkSize)) + Stream_Length(sPacket) + 2);

	if (!sChunk)
		return FALSE;

	Stream_Write(sChunk, chunkSize, strnlen(chunkSize, sizeof(chunkSize)));
	Stream_Write(sChunk, Stream_Buffer(sPacket), Stream_Length(sPacket));
	Stream_Write(sChunk, "\r\n", 2);
	Stream_SealLength(sChunk);
	len = Stream_Length(sChunk);

	if (len > INT_MAX)
	{
		Stream_Free(sChunk, TRUE);
		return FALSE;
	}

	ERR_clear_error();
	if (rdg->redirectDeadline)
	{
		EnterCriticalSection(&rdg->writeSection);
		status = rdg_redirect_write(rdg, bio, Stream_Buffer(sChunk), len);
		LeaveCriticalSection(&rdg->writeSection);
	}
	else
		status = BIO_write(bio, Stream_Buffer(sChunk), (int)len) == (int)len;
	Stream_Free(sChunk, TRUE);

	return status;
}

WINPR_ATTR_NODISCARD
static BOOL rdg_write_websocket(rdpRdg* rdg, wStream* sPacket)
{
	BIO* bio = rdg->tlsOut->bio;
	websocket_context* websocket = rdg->transferEncoding.websocket;

	if (!rdg->redirectDeadline)
		return websocket_context_write_wstream(websocket, bio, sPacket, WebsocketBinaryOpcode);

	/* While a redirected channel is replaced, writes are bounded by the phase deadline and
	 * cancellation, like the chunked HTTP writes. websocket_context_write_wstream waits for
	 * a blocked socket without either. */
	wStream* frame = websocket_context_frame_new(websocket, sPacket, WebsocketBinaryOpcode);
	if (!frame)
		return FALSE;

	EnterCriticalSection(&rdg->writeSection);
	const BOOL status = rdg_redirect_write(rdg, bio, Stream_Buffer(frame), Stream_Length(frame));
	LeaveCriticalSection(&rdg->writeSection);
	Stream_Free(frame, TRUE);
	return status;
}

WINPR_ATTR_NODISCARD
static BOOL rdg_write_packet(rdpRdg* rdg, wStream* sPacket)
{
	if (rdg->transferEncoding.isWebsocketTransport)
		return rdg_write_websocket(rdg, sPacket);

	return rdg_write_chunked(rdg, sPacket);
}

WINPR_ATTR_NODISCARD
static int rdg_socket_read(BIO* bio, rdpContext* context, BYTE* pBuffer, size_t size,
                           rdg_http_encoding_context* encodingContext)
{
	WINPR_ASSERT(encodingContext != nullptr);
	if (size > INT32_MAX)
	{
		/* fatal, callers must not take a stale retry flag for a blocked read */
		BIO_clear_flags(bio, BIO_FLAGS_SHOULD_RETRY);
		return -1;
	}

	if (encodingContext->isWebsocketTransport)
		return websocket_context_read(encodingContext->websocket, bio, pBuffer, size);

	switch (encodingContext->httpTransferEncoding)
	{
		case TransferEncodingIdentity:
			ERR_clear_error();
			return BIO_read(bio, pBuffer, (int)size);
		case TransferEncodingChunked:
			return http_chuncked_read(bio, context, pBuffer, size, &encodingContext->chunked);
		default:
			WLog_ERR(TAG, "Unknown HTTP transfer encoding %u, aborting",
			         encodingContext->httpTransferEncoding);
			BIO_clear_flags(bio, BIO_FLAGS_SHOULD_RETRY);
			return -1;
	}
}

WINPR_ATTR_NODISCARD
static BOOL rdg_shall_abort(rdpRdg* rdg)
{
	WINPR_ASSERT(rdg);
	return freerdp_shall_disconnect_context(rdg->context);
}

WINPR_ATTR_NODISCARD
static BOOL rdg_read_all_until(rdpContext* context, rdpTls* tls, wStream* s, size_t size,
                               rdg_http_encoding_context* transferEncoding, UINT64 deadline)
{
	size_t readCount = 0;

	if (!Stream_EnsureRemainingCapacity(s, size))
		return FALSE;

	BYTE* pBuffer = Stream_Pointer(s);
	while (readCount < size)
	{
		if (freerdp_shall_disconnect_context(context) || (deadline && GetTickCount64() >= deadline))
			return FALSE;

		int status =
		    rdg_socket_read(tls->bio, tls->context, pBuffer, size - readCount, transferEncoding);
		if (status <= 0)
		{
			if (!BIO_should_retry(tls->bio))
				return FALSE;

			long wait = 50;
			if (deadline)
			{
				const UINT64 now = GetTickCount64();
				if (now >= deadline)
					return FALSE;
				wait = (long)MIN(50, deadline - now);
			}
			const long rc = BIO_should_write(tls->bio) ? BIO_wait_write(tls->bio, wait)
			                                           : BIO_wait_read(tls->bio, wait);
			WINPR_UNUSED(rc);
			continue;
		}

		readCount += WINPR_ASSERTING_INT_CAST(uint32_t, status);
		pBuffer += WINPR_ASSERTING_INT_CAST(uint32_t, status);
	}

	return TRUE;
}

WINPR_ATTR_NODISCARD
static BOOL rdg_read_all(rdpContext* context, rdpTls* tls, wStream* s, size_t size,
                         rdg_http_encoding_context* transferEncoding)
{
	return rdg_read_all_until(context, tls, s, size, transferEncoding, 0);
}

WINPR_ATTR_MALLOC(Stream_Free, 1)
static wStream* rdg_receive_packet_until(rdpRdg* rdg, UINT64 deadline)
{
	const size_t header = sizeof(RdgPacketHeader);
	size_t packetLength = 0;
	wStream* s = Stream_New(nullptr, 1024);

	if (!s)
		return nullptr;

	if (!rdg_read_all_until(rdg->context, rdg->tlsOut, s, header, &rdg->transferEncoding, deadline))
		goto fail;

	Stream_Seek(s, 4);
	Stream_Read_UINT32(s, packetLength);

	if ((packetLength > INT_MAX) || (packetLength < header))
		goto fail;

	const size_t requestBlockSize = 4096;
	for (size_t offset = header; offset < packetLength; offset += requestBlockSize)
	{
		size_t block = requestBlockSize;
		if (offset + block > packetLength)
			block = packetLength - offset;

		if (!rdg_read_all_until(rdg->context, rdg->tlsOut, s, block, &rdg->transferEncoding,
		                        deadline))
			goto fail;

		if (!Stream_SafeSeek(s, block))
			goto fail;
	}

	if (!Stream_SetLength(s, packetLength))
		goto fail;
	return s;

fail:
	Stream_Free(s, TRUE);
	return nullptr;
}

WINPR_ATTR_NODISCARD
static BOOL rdg_send_handshake(rdpRdg* rdg)
{
	BOOL status = FALSE;
	wStream* s = Stream_New(nullptr, 14);

	if (!s)
		return FALSE;

	Stream_Write_UINT16(s, PKT_TYPE_HANDSHAKE_REQUEST); /* Type (2 bytes) */
	Stream_Write_UINT16(s, 0);                          /* Reserved (2 bytes) */
	Stream_Write_UINT32(s, 14);                         /* PacketLength (4 bytes) */
	Stream_Write_UINT8(s, 1);                           /* VersionMajor (1 byte) */
	Stream_Write_UINT8(s, 0);                           /* VersionMinor (1 byte) */
	Stream_Write_UINT16(s, 0);                          /* ClientVersion (2 bytes), must be 0 */
	Stream_Write_UINT16(s, rdg->extAuth);               /* ExtendedAuthentication (2 bytes) */
	Stream_SealLength(s);
	status = rdg_write_packet(rdg, s);
	Stream_Free(s, TRUE);

	if (status)
	{
		rdg->state = RDG_CLIENT_STATE_HANDSHAKE;
	}

	return status;
}

WINPR_ATTR_NODISCARD
static BOOL rdg_send_extauth_sspi(rdpRdg* rdg)
{
	wStream* s = nullptr;
	BOOL status = 0;
	UINT32 packetSize = 8 + 4 + 2;

	WINPR_ASSERT(rdg);

	const SecBuffer* authToken = credssp_auth_get_output_buffer(rdg->auth);
	if (!authToken)
		return FALSE;
	packetSize += authToken->cbBuffer;

	s = Stream_New(nullptr, packetSize);

	if (!s)
		return FALSE;

	Stream_Write_UINT16(s, PKT_TYPE_EXTENDED_AUTH_MSG); /* Type (2 bytes) */
	Stream_Write_UINT16(s, 0);                          /* Reserved (2 bytes) */
	Stream_Write_UINT32(s, packetSize);                 /* PacketLength (4 bytes) */
	Stream_Write_UINT32(s, ERROR_SUCCESS);              /* Error code */
	Stream_Write_UINT16(s, (UINT16)authToken->cbBuffer);
	Stream_Write(s, authToken->pvBuffer, authToken->cbBuffer);

	Stream_SealLength(s);
	status = rdg_write_packet(rdg, s);
	Stream_Free(s, TRUE);

	return status;
}

WINPR_ATTR_NODISCARD
static BOOL rdg_send_tunnel_request(rdpRdg* rdg)
{
	wStream* s = nullptr;
	BOOL status = FALSE;
	UINT32 packetSize = 16;
	UINT16 fieldsPresent = 0;
	WCHAR* PAACookie = nullptr;
	size_t PAACookieLen = 0;
	UINT32 capabilities = HTTP_CAPABILITY_TYPE_QUAR_SOH | HTTP_CAPABILITY_MESSAGING_CONSENT_SIGN |
	                      HTTP_CAPABILITY_MESSAGING_SERVICE_MSG;

#if defined(WITH_RDPEUDP)
	if (freerdp_settings_get_bool(rdg->context->settings, FreeRDP_SupportMultitransport) &&
	    freerdp_settings_get_bool(rdg->context->settings, FreeRDP_SupportMultitransportUdp) &&
	    freerdp_settings_get_bool(rdg->context->settings, FreeRDP_GatewayUdpTransport) &&
	    (freerdp_settings_get_uint32(rdg->context->settings, FreeRDP_ProxyType) == PROXY_TYPE_NONE))
	{
		capabilities |= HTTP_CAPABILITY_UDP_TRANSPORT;
	}
#endif

	if (rdg->extAuth == HTTP_EXTENDED_AUTH_PAA)
	{
		PAACookie =
		    ConvertUtf8ToWCharAlloc(rdg->context->settings->GatewayAccessToken, &PAACookieLen);

		if (!PAACookie || (PAACookieLen > UINT16_MAX / sizeof(WCHAR)))
			goto fail;

		PAACookieLen += 1; /* include \0 */
		packetSize += 2 + (UINT32)(PAACookieLen) * sizeof(WCHAR);
		fieldsPresent = HTTP_TUNNEL_PACKET_FIELD_PAA_COOKIE;
	}

	s = Stream_New(nullptr, packetSize);

	if (!s)
		goto fail;

	Stream_Write_UINT16(s, PKT_TYPE_TUNNEL_CREATE); /* Type (2 bytes) */
	Stream_Write_UINT16(s, 0);                      /* Reserved (2 bytes) */
	Stream_Write_UINT32(s, packetSize);             /* PacketLength (4 bytes) */
	Stream_Write_UINT32(s, capabilities);           /* CapabilityFlags (4 bytes) */
	Stream_Write_UINT16(s, fieldsPresent);          /* FieldsPresent (2 bytes) */
	Stream_Write_UINT16(s, 0);                      /* Reserved (2 bytes), must be 0 */

	if (PAACookie)
	{
		Stream_Write_UINT16(s, (UINT16)PAACookieLen * sizeof(WCHAR)); /* PAA cookie string length */
		if (!Stream_Write_UTF16_String(s, PAACookie, PAACookieLen))
			goto fail;
	}

	Stream_SealLength(s);
	status = rdg_write_packet(rdg, s);

fail:
	Stream_Free(s, TRUE);
	winpr_znfree(PAACookie, PAACookie ? PAACookieLen * sizeof(WCHAR) : 0);

	if (status)
	{
		rdg->state = RDG_CLIENT_STATE_TUNNEL_CREATE;
	}

	return status;
}

WINPR_ATTR_NODISCARD
static BOOL rdg_send_tunnel_authorization(rdpRdg* rdg)
{
	wStream* s = nullptr;
	BOOL status = FALSE;
	WINPR_ASSERT(rdg);
	size_t clientNameLen = 0;
	WCHAR* clientName = freerdp_settings_get_string_as_utf16(
	    rdg->context->settings, FreeRDP_ClientHostname, &clientNameLen);

	clientNameLen++; // length including terminating '\0'

	const size_t packetSize = 12ull + clientNameLen * sizeof(WCHAR);
	if (!clientName || (clientNameLen >= UINT16_MAX / sizeof(WCHAR)) || (packetSize > UINT32_MAX))
		goto fail;

	s = Stream_New(nullptr, packetSize);

	if (!s)
		goto fail;

	Stream_Write_UINT16(s, PKT_TYPE_TUNNEL_AUTH);                  /* Type (2 bytes) */
	Stream_Write_UINT16(s, 0);                                     /* Reserved (2 bytes) */
	Stream_Write_UINT32(s, (UINT32)packetSize);                    /* PacketLength (4 bytes) */
	Stream_Write_UINT16(s, 0);                                     /* FieldsPresent (2 bytes) */
	Stream_Write_UINT16(s, (UINT16)clientNameLen * sizeof(WCHAR)); /* Client name string length */
	if (!Stream_Write_UTF16_String(s, clientName, clientNameLen))
		goto fail;
	Stream_SealLength(s);
	status = rdg_write_packet(rdg, s);

fail:
	Stream_Free(s, TRUE);
	free(clientName);

	if (status)
		rdg->state = RDG_CLIENT_STATE_TUNNEL_AUTHORIZE;

	return status;
}

WINPR_ATTR_NODISCARD
static BOOL rdg_send_channel_create(rdpRdg* rdg)
{
	wStream* s = nullptr;
	BOOL status = FALSE;
	WCHAR* serverName = nullptr;
	size_t serverNameLen = 0;

	WINPR_ASSERT(rdg);
	serverName = freerdp_settings_get_string_as_utf16(rdg->context->settings,
	                                                  FreeRDP_ServerHostname, &serverNameLen);

	serverNameLen++; // length including terminating '\0'
	const size_t packetSize = 16ull + serverNameLen * sizeof(WCHAR);
	if (!serverName || (serverNameLen >= UINT16_MAX / sizeof(WCHAR)) || (packetSize > UINT32_MAX))
		goto fail;

	s = Stream_New(nullptr, packetSize);

	if (!s)
		goto fail;

	Stream_Write_UINT16(s, PKT_TYPE_CHANNEL_CREATE); /* Type (2 bytes) */
	Stream_Write_UINT16(s, 0);                       /* Reserved (2 bytes) */
	Stream_Write_UINT32(s, (UINT32)packetSize);      /* PacketLength (4 bytes) */
	Stream_Write_UINT8(s, 1);                        /* Number of resources. (1 byte) */
	Stream_Write_UINT8(s, 0);                        /* Number of alternative resources (1 byte) */
	Stream_Write_UINT16(s,
	                    (UINT16)rdg->context->settings->ServerPort); /* Resource port (2 bytes) */
	Stream_Write_UINT16(s, 3);                                       /* Protocol number (2 bytes) */
	Stream_Write_UINT16(s, (UINT16)serverNameLen * sizeof(WCHAR));
	if (!Stream_Write_UTF16_String(s, serverName, serverNameLen))
		goto fail;

	Stream_SealLength(s);
	status = rdg_write_packet(rdg, s);
fail:
	free(serverName);
	Stream_Free(s, TRUE);

	if (status)
		rdg->state = RDG_CLIENT_STATE_CHANNEL_CREATE;

	return status;
}

WINPR_ATTR_NODISCARD
static BOOL rdg_set_auth_header(rdpCredsspAuth* auth, HttpRequest* request)
{
	const SecBuffer* authToken = credssp_auth_get_output_buffer(auth);
	char* base64AuthToken = nullptr;

	if (authToken)
	{
		if (authToken->cbBuffer > INT_MAX)
			return FALSE;

		base64AuthToken = crypto_base64_encode(authToken->pvBuffer, authToken->cbBuffer);
	}

	if (base64AuthToken)
	{
		BOOL rc = http_request_set_auth_scheme(request, credssp_auth_pkg_name(auth)) &&
		          http_request_set_auth_param(request, base64AuthToken);
		free(base64AuthToken);

		if (!rc)
			return FALSE;
	}

	return TRUE;
}

WINPR_ATTR_MALLOC(Stream_Free, 1)
static wStream* rdg_build_http_request(rdpRdg* rdg, const char* method,
                                       TRANSFER_ENCODING transferEncoding)
{
	wStream* s = nullptr;
	HttpRequest* request = nullptr;
	const char* uri = nullptr;

	if (!rdg || !method)
		return nullptr;

	uri = http_context_get_uri(rdg->http);
	request = http_request_new();

	if (!request)
		return nullptr;

	if (!http_request_set_method(request, method) || !http_request_set_uri(request, uri))
		goto out;

	if (rdg->auth)
	{
		if (!rdg_set_auth_header(rdg->auth, request))
			goto out;
	}

	else if (rdg->extAuth == HTTP_EXTENDED_AUTH_BEARER)
	{
		if (!http_request_set_auth_scheme(request, "Bearer"))
			goto out;
		if (!http_request_set_auth_param(request, rdg->context->settings->GatewayHttpExtAuthBearer))
			goto out;
	}

	if (!http_request_set_transfer_encoding(request, transferEncoding))
		goto out;

	s = http_request_write(rdg->http, request);
out:
	http_request_free(request);

	if (s)
		Stream_SealLength(s);

	return s;
}

WINPR_ATTR_NODISCARD
static BOOL rdg_recv_auth_token(wLog* log, rdpCredsspAuth* auth, HttpResponse* response,
                                BOOL* pHaveToken)
{
	size_t len = 0;
	size_t authTokenLength = 0;
	BYTE* authTokenData = nullptr;
	SecBuffer authToken = WINPR_C_ARRAY_INIT;
	int rc = 0;

	WINPR_ASSERT(pHaveToken);
	*pHaveToken = FALSE;

	if (!auth || !response)
		return FALSE;

	const UINT16 StatusCode = http_response_get_status_code(response);
	switch (StatusCode)
	{
		case HTTP_STATUS_DENIED:
		case HTTP_STATUS_OK:
		case HTTP_STATUS_SWITCH_PROTOCOLS:
			break;
		default:
			http_response_log_error_status(log, WLOG_WARN, response);
			return FALSE;
	}

	const char* token64 = http_response_get_auth_token(response, credssp_auth_pkg_name(auth));
	if (!token64)
	{
		/* Not an error in itself: the server may complete the authentication without returning
		 * a final token. The caller decides what that means from the HTTP status. */
		return TRUE;
	}

	*pHaveToken = TRUE;

	len = strlen(token64);

	crypto_base64_decode(token64, len, &authTokenData, &authTokenLength);

	if (authTokenLength && authTokenData && (authTokenLength <= UINT32_MAX))
	{
		authToken.pvBuffer = authTokenData;
		authToken.cbBuffer = (UINT32)authTokenLength;
		credssp_auth_take_input_buffer(auth, &authToken);
	}
	else
		free(authTokenData);

	rc = credssp_auth_authenticate(auth);
	return (rc >= 0);
}

WINPR_ATTR_NODISCARD
static BOOL rdg_skip_seed_payload(rdpContext* context, rdpTls* tls, size_t lastResponseLength,
                                  rdg_http_encoding_context* transferEncoding)
{
	/* Per [MS-TSGU] 3.3.5.1 step 4, after final OK response RDG server sends
	 * random "seed" payload of limited size. In practice it's 10 bytes.
	 */
	const size_t size = 10;
	if (lastResponseLength < size)
	{
		wStream* s = Stream_New(nullptr, size);
		if (!s)
			return FALSE;
		const BOOL rc = rdg_read_all(context, tls, s, size - lastResponseLength, transferEncoding);
		Stream_Free(s, TRUE);
		return rc;
	}

	return TRUE;
}

WINPR_ATTR_NODISCARD
static BOOL rdg_process_handshake_response(rdpRdg* rdg, wStream* s)
{
	UINT32 errorCode = 0;
	UINT16 serverVersion = 0;
	UINT16 extendedAuth = 0;
	BYTE verMajor = 0;
	BYTE verMinor = 0;
	const char* error = nullptr;
	char buffer[256] = WINPR_C_ARRAY_INIT;
	WLog_Print(rdg->log, WLOG_DEBUG, "Handshake response received");

	if (rdg->state != RDG_CLIENT_STATE_HANDSHAKE)
	{
		return FALSE;
	}

	if (!Stream_CheckAndLogRequiredLengthWLog(rdg->log, s, 10))
		return FALSE;

	Stream_Read_UINT32(s, errorCode);
	Stream_Read_UINT8(s, verMajor);
	Stream_Read_UINT8(s, verMinor);
	Stream_Read_UINT16(s, serverVersion);
	Stream_Read_UINT16(s, extendedAuth);
	error = rpc_error_to_string(errorCode);
	WLog_Print(rdg->log, WLOG_DEBUG,
	           "errorCode=%s, verMajor=%" PRId8 ", verMinor=%" PRId8 ", serverVersion=%" PRId16
	           ", extendedAuth=%s",
	           error, verMajor, verMinor, serverVersion,
	           extended_auth_to_string(extendedAuth, buffer, sizeof(buffer)));

	if (FAILED((HRESULT)errorCode))
	{
		WLog_Print(rdg->log, WLOG_ERROR, "Handshake error %s", error);
		freerdp_set_last_error_log(rdg->context, errorCode);
		return FALSE;
	}

	if (rdg->extAuth == HTTP_EXTENDED_AUTH_SSPI_NTLM)
		return rdg_send_extauth_sspi(rdg);

	return rdg_send_tunnel_request(rdg);
}

WINPR_ATTR_NODISCARD
static BOOL rdg_process_tunnel_response_optional(rdpRdg* rdg, wStream* s, UINT16 fieldsPresent)
{
	if (fieldsPresent & HTTP_TUNNEL_RESPONSE_FIELD_TUNNEL_ID)
	{
		/* Seek over tunnelId (4 bytes) */
		if (!Stream_SafeSeek(s, 4))
		{
			WLog_Print(rdg->log, WLOG_ERROR, "Short tunnelId, got %" PRIuz ", expected 4",
			           Stream_GetRemainingLength(s));
			return FALSE;
		}
	}

	if (fieldsPresent & HTTP_TUNNEL_RESPONSE_FIELD_CAPS)
	{
		UINT32 caps = 0;
		char buffer[256] = WINPR_C_ARRAY_INIT;
		if (!Stream_CheckAndLogRequiredLengthWLog(rdg->log, s, 4))
			return FALSE;

		Stream_Read_UINT32(s, caps);
		rdg->udpSupported = (caps & HTTP_CAPABILITY_UDP_TRANSPORT) != 0;
		WLog_Print(rdg->log, WLOG_DEBUG, "capabilities=%s",
		           capabilities_enum_to_string(caps, buffer, sizeof(buffer)));
	}

	if (fieldsPresent & HTTP_TUNNEL_RESPONSE_FIELD_SOH_REQ)
	{
		/* Seek over nonce (20 bytes) */
		if (!Stream_SafeSeek(s, 20))
		{
			WLog_Print(rdg->log, WLOG_ERROR, "Short nonce, got %" PRIuz ", expected 20",
			           Stream_GetRemainingLength(s));
			return FALSE;
		}

		/* Read serverCert */
		if (!rdg_read_http_unicode_string(rdg->log, s, nullptr, nullptr))
		{
			WLog_Print(rdg->log, WLOG_ERROR, "Failed to read server certificate");
			return FALSE;
		}
	}

	if (fieldsPresent & HTTP_TUNNEL_RESPONSE_FIELD_CONSENT_MSG)
	{
		const WCHAR* msg = nullptr;
		UINT16 msgLenBytes = 0;
		rdpContext* context = rdg->context;

		WINPR_ASSERT(context);
		WINPR_ASSERT(context->instance);

		/* Read message string and invoke callback */
		if (!rdg_read_http_unicode_string(rdg->log, s, &msg, &msgLenBytes))
		{
			WLog_Print(rdg->log, WLOG_ERROR, "Failed to read consent message");
			return FALSE;
		}

		return IFCALLRESULT(TRUE, context->instance->PresentGatewayMessage, context->instance,
		                    GATEWAY_MESSAGE_CONSENT, TRUE, TRUE, msgLenBytes, msg);
	}

	return TRUE;
}

WINPR_ATTR_NODISCARD
static BOOL rdg_process_tunnel_response(rdpRdg* rdg, wStream* s)
{
	UINT16 serverVersion = 0;
	UINT16 fieldsPresent = 0;
	UINT32 errorCode = 0;
	const char* error = nullptr;
	char buffer[256] = WINPR_C_ARRAY_INIT;
	WLog_Print(rdg->log, WLOG_DEBUG, "Tunnel response received");

	if (rdg->state != RDG_CLIENT_STATE_TUNNEL_CREATE)
	{
		return FALSE;
	}

	if (!Stream_CheckAndLogRequiredLengthWLog(rdg->log, s, 10))
		return FALSE;

	Stream_Read_UINT16(s, serverVersion);
	Stream_Read_UINT32(s, errorCode);
	Stream_Read_UINT16(s, fieldsPresent);
	Stream_Seek_UINT16(s); /* reserved */
	error = rpc_error_to_string(errorCode);
	WLog_Print(rdg->log, WLOG_DEBUG, "serverVersion=%" PRId16 ", errorCode=%s, fieldsPresent=%s",
	           serverVersion, error,
	           tunnel_response_fields_present_to_string(fieldsPresent, buffer, sizeof(buffer)));

	if (FAILED((HRESULT)errorCode))
	{
		WLog_Print(rdg->log, WLOG_ERROR, "Tunnel creation error %s", error);
		freerdp_set_last_error_log(rdg->context, errorCode);
		return FALSE;
	}

	if (!rdg_process_tunnel_response_optional(rdg, s, fieldsPresent))
		return FALSE;

	return rdg_send_tunnel_authorization(rdg);
}

WINPR_ATTR_NODISCARD
static BOOL rdg_process_tunnel_authorization_response(rdpRdg* rdg, wStream* s)
{
	UINT32 errorCode = 0;
	UINT16 fieldsPresent = 0;
	const char* error = nullptr;
	char buffer[256] = WINPR_C_ARRAY_INIT;
	WLog_Print(rdg->log, WLOG_DEBUG, "Tunnel authorization received");

	if (rdg->state != RDG_CLIENT_STATE_TUNNEL_AUTHORIZE)
	{
		return FALSE;
	}

	if (!Stream_CheckAndLogRequiredLengthWLog(rdg->log, s, 8))
		return FALSE;

	Stream_Read_UINT32(s, errorCode);
	Stream_Read_UINT16(s, fieldsPresent);
	Stream_Seek_UINT16(s); /* reserved */
	error = rpc_error_to_string(errorCode);
	WLog_Print(rdg->log, WLOG_DEBUG, "errorCode=%s, fieldsPresent=%s", error,
	           tunnel_authorization_response_fields_present_to_string(fieldsPresent, buffer,
	                                                                  sizeof(buffer)));

	/* [MS-TSGU] 3.7.5.2.7 */
	if (errorCode != S_OK && errorCode != E_PROXY_QUARANTINE_ACCESSDENIED)
	{
		WLog_Print(rdg->log, WLOG_ERROR, "Tunnel authorization error %s", error);
		freerdp_set_last_error_log(rdg->context, errorCode);
		return FALSE;
	}

	if (fieldsPresent & HTTP_TUNNEL_AUTH_RESPONSE_FIELD_REDIR_FLAGS)
	{
		UINT32 redirFlags = 0;
		if (!Stream_CheckAndLogRequiredLengthWLog(rdg->log, s, 4))
			return FALSE;
		Stream_Read_UINT32(s, redirFlags);

		rdpContext* context = rdg->context;
		if (!utils_apply_gateway_policy(rdg->log, context, redirFlags, "RDG"))
			return FALSE;
	}

	if (fieldsPresent & HTTP_TUNNEL_AUTH_RESPONSE_FIELD_IDLE_TIMEOUT)
	{
		UINT32 idleTimeout = 0;
		if (!Stream_CheckAndLogRequiredLengthWLog(rdg->log, s, 4))
			return FALSE;
		Stream_Read_UINT32(s, idleTimeout);
		WLog_Print(rdg->log, WLOG_DEBUG, "[IDLE_TIMEOUT] idleTimeout=%" PRIu32 ": TODO: unused",
		           idleTimeout);
	}

	if (fieldsPresent & HTTP_TUNNEL_AUTH_RESPONSE_FIELD_SOH_RESPONSE)
	{
		UINT16 cbLen = 0;
		if (!Stream_CheckAndLogRequiredLengthWLog(rdg->log, s, 2))
			return FALSE;
		Stream_Read_UINT16(s, cbLen);

		WLog_Print(rdg->log, WLOG_DEBUG, "[SOH_RESPONSE] cbLen=%" PRIu16 ": TODO: unused", cbLen);
		if (!Stream_CheckAndLogRequiredLengthWLog(rdg->log, s, cbLen))
			return FALSE;
		Stream_Seek(s, cbLen);
	}

	return rdg_send_channel_create(rdg);
}

WINPR_ATTR_NODISCARD
static BOOL rdg_process_extauth_sspi(rdpRdg* rdg, wStream* s)
{
	INT32 errorCode = 0;
	UINT16 authBlobLen = 0;
	SecBuffer authToken = WINPR_C_ARRAY_INIT;
	BYTE* authTokenData = nullptr;

	WINPR_ASSERT(rdg);

	if (rdg->state != RDG_CLIENT_STATE_HANDSHAKE)
	{
		return FALSE;
	}

	/* rdpRdg::auth only exists for (and until the end of) the SSPI_NTLM exchange */
	if ((rdg->extAuth != HTTP_EXTENDED_AUTH_SSPI_NTLM) || !rdg->auth)
	{
		char buffer[256] = WINPR_C_ARRAY_INIT;
		WLog_Print(rdg->log, WLOG_ERROR, "EXTAUTH_SSPI_NTLM but rdpRdg::extAuth=%s",
		           extended_auth_to_string(rdg->extAuth, buffer, sizeof(buffer)));
		return FALSE;
	}

	if (!Stream_CheckAndLogRequiredLengthWLog(rdg->log, s, 6))
		return FALSE;

	Stream_Read_INT32(s, errorCode);
	Stream_Read_UINT16(s, authBlobLen);

	if (errorCode != ERROR_SUCCESS)
	{
		WLog_Print(rdg->log, WLOG_ERROR, "EXTAUTH_SSPI_NTLM failed with error %s [0x%08X]",
		           GetSecurityStatusString(errorCode), WINPR_CXX_COMPAT_CAST(UINT32, errorCode));
		return FALSE;
	}

	if (authBlobLen == 0)
	{
		if (credssp_auth_is_complete(rdg->auth))
		{
			credssp_auth_free(rdg->auth);
			rdg->auth = nullptr;
			return rdg_send_tunnel_request(rdg);
		}
		return FALSE;
	}

	if (!Stream_CheckAndLogRequiredLengthWLog(rdg->log, s, authBlobLen))
		return FALSE;

	authTokenData = malloc(authBlobLen);
	if (authTokenData == nullptr)
		return FALSE;
	Stream_Read(s, authTokenData, authBlobLen);

	authToken.pvBuffer = authTokenData;
	authToken.cbBuffer = authBlobLen;

	credssp_auth_take_input_buffer(rdg->auth, &authToken);

	if (credssp_auth_authenticate(rdg->auth) < 0)
		return FALSE;

	if (credssp_auth_have_output_token(rdg->auth))
		return rdg_send_extauth_sspi(rdg);

	return FALSE;
}

static void rdg_clear_udp_channel_info(rdpRdg* rdg)
{
	WINPR_ASSERT(rdg);
	winpr_znfree(rdg->udpAuthnCookie, rdg->udpAuthnCookieLength);
	rdg->udpAuthnCookie = nullptr;
	rdg->udpAuthnCookieLength = 0;
	rdg->udpPort = 0;
}

WINPR_ATTR_NODISCARD
static BOOL rdg_process_channel_response_optional(rdpRdg* rdg, wStream* s, UINT16 fieldsPresent)
{
	rdg_clear_udp_channel_info(rdg);

	if ((fieldsPresent & HTTP_CHANNEL_RESPONSE_FIELD_CHANNELID) != 0)
	{
		if (!Stream_CheckAndLogRequiredLengthWLog(rdg->log, s, 4))
			return FALSE;
		const UINT32 channelId = Stream_Get_UINT32(s);
		WLog_Print(rdg->log, WLOG_DEBUG, "Got channelId=%" PRIu32, channelId);
	}
	if ((fieldsPresent & HTTP_CHANNEL_RESPONSE_FIELD_UDPPORT) != 0)
	{
		if (!Stream_CheckAndLogRequiredLengthWLog(rdg->log, s, 2))
			return FALSE;
		rdg->udpPort = Stream_Get_UINT16(s);
		WLog_Print(rdg->log, WLOG_DEBUG, "Got RDG UDP port=%" PRIu16, rdg->udpPort);
	}
	if ((fieldsPresent & HTTP_CHANNEL_RESPONSE_FIELD_AUTHNCOOKIE) != 0)
	{
		if (!Stream_CheckAndLogRequiredLengthWLog(rdg->log, s, 2))
			return FALSE;
		const UINT16 blobLen = Stream_Get_UINT16(s);
		if (!Stream_CheckAndLogRequiredLengthWLog(rdg->log, s, blobLen))
			return FALSE;
		WLog_Print(rdg->log, WLOG_DEBUG, "Got RDG UDP authnCookie (%" PRIu16 " bytes)", blobLen);
		if (blobLen > 0)
		{
			rdg->udpAuthnCookie = malloc(blobLen);
			if (!rdg->udpAuthnCookie)
				return FALSE;
			Stream_Read(s, rdg->udpAuthnCookie, blobLen);
			rdg->udpAuthnCookieLength = blobLen;
		}
	}

	return TRUE;
}

WINPR_ATTR_NODISCARD
static BOOL rdg_process_channel_response(rdpRdg* rdg, wStream* s)
{
	UINT16 fieldsPresent = 0;
	UINT32 errorCode = 0;
	const char* error = nullptr;
	char buffer[256] = WINPR_C_ARRAY_INIT;
	WLog_Print(rdg->log, WLOG_DEBUG, "Channel response received");

	if (rdg->state != RDG_CLIENT_STATE_CHANNEL_CREATE)
	{
		return FALSE;
	}

	if (!Stream_CheckAndLogRequiredLengthWLog(rdg->log, s, 8))
		return FALSE;

	Stream_Read_UINT32(s, errorCode);
	Stream_Read_UINT16(s, fieldsPresent);
	Stream_Seek_UINT16(s); /* reserved */
	error = rpc_error_to_string(errorCode);
	WLog_Print(rdg->log, WLOG_DEBUG, "channel response errorCode=%s, fieldsPresent=%s", error,
	           channel_response_fields_present_to_string(fieldsPresent, buffer, sizeof(buffer)));

	if (errorCode != S_OK)
	{
		WLog_Print(
		    rdg->log, WLOG_ERROR, "channel response errorCode=%s, fieldsPresent=%s", error,
		    channel_response_fields_present_to_string(fieldsPresent, buffer, sizeof(buffer)));
		freerdp_set_last_error_log(rdg->context, errorCode);
		return FALSE;
	}

	if (!rdg_process_channel_response_optional(rdg, s, fieldsPresent))
		return FALSE;

	rdg->channelClosed = FALSE;
	rdg->closeResponsePending = FALSE;
	rdg->state = RDG_CLIENT_STATE_OPENED;
	return TRUE;
}

WINPR_ATTR_NODISCARD
static BOOL rdg_process_packet(rdpRdg* rdg, wStream* s)
{
	BOOL status = TRUE;
	UINT16 type = 0;
	UINT32 packetLength = 0;
	Stream_ResetPosition(s);

	if (!Stream_CheckAndLogRequiredLengthWLog(rdg->log, s, 8))
		return FALSE;

	Stream_Read_UINT16(s, type);
	Stream_Seek_UINT16(s); /* reserved */
	Stream_Read_UINT32(s, packetLength);

	if (Stream_Length(s) < packetLength)
	{
		WLog_Print(rdg->log, WLOG_ERROR, "Short packet %" PRIuz ", expected %" PRIu32,
		           Stream_Length(s), packetLength);
		return FALSE;
	}

	switch (type)
	{
		case PKT_TYPE_HANDSHAKE_RESPONSE:
			status = rdg_process_handshake_response(rdg, s);
			break;

		case PKT_TYPE_TUNNEL_RESPONSE:
			status = rdg_process_tunnel_response(rdg, s);
			break;

		case PKT_TYPE_TUNNEL_AUTH_RESPONSE:
			status = rdg_process_tunnel_authorization_response(rdg, s);
			break;

		case PKT_TYPE_CHANNEL_RESPONSE:
			status = rdg_process_channel_response(rdg, s);
			break;

		case PKT_TYPE_DATA:
			WLog_Print(rdg->log, WLOG_ERROR, "Unexpected packet type DATA");
			status = FALSE;
			break;

		case PKT_TYPE_EXTENDED_AUTH_MSG:
			status = rdg_process_extauth_sspi(rdg, s);
			break;

		default:
			WLog_Print(rdg->log, WLOG_ERROR, "PKG TYPE 0x%x not implemented", type);
			status = FALSE;
			break;
	}

	if (status)
	{
		const size_t rem = Stream_GetRemainingLength(s);
		if (rem > 0)
			WLog_Print(rdg->log, WLOG_WARN, "[%s] unparsed data detected: %" PRIuz " bytes",
			           rdg_pkt_type_to_string(type), rem);
	}
	return status;
}

DWORD rdg_get_event_handles(rdpRdg* rdg, HANDLE* events, DWORD count)
{
	DWORD nCount = 0;
	WINPR_ASSERT(rdg != nullptr);

	if (rdg->tlsOut && rdg->tlsOut->bio)
	{
		if (events && (nCount < count))
		{
			BIO_get_event(rdg->tlsOut->bio, &events[nCount]);
			nCount++;
		}
		else
			return 0;
	}

	/* We just need the read event handle even in non-websocket mode. */

	return nCount;
}

WINPR_ATTR_NODISCARD
static BOOL rdg_get_gateway_credentials(rdpContext* context, rdp_auth_reason reason)
{
	freerdp* instance = context->instance;

	auth_status rc = utils_authenticate_gateway(instance, reason);
	switch (rc)
	{
		case AUTH_SUCCESS:
		case AUTH_SKIP:
			return TRUE;
		case AUTH_CANCELLED:
			freerdp_set_last_error_log(instance->context, FREERDP_ERROR_CONNECT_CANCELLED);
			return FALSE;
		case AUTH_NO_CREDENTIALS:
			WLog_INFO(TAG, "No credentials provided - using nullptr identity");
			return TRUE;
		case AUTH_FAILED:
		default:
			return FALSE;
	}
}

WINPR_ATTR_NODISCARD
static BOOL rdg_auth_init(rdpRdg* rdg, rdpTls* tls, TCHAR* authPkg)
{
	rdpContext* context = rdg->context;
	rdpSettings* settings = context->settings;
	SEC_WINNT_AUTH_IDENTITY identity = WINPR_C_ARRAY_INIT;
	int rc = 0;

	rdg->auth = credssp_auth_new(context);
	if (!rdg->auth)
		return FALSE;

	if (!credssp_auth_init(rdg->auth, authPkg, tls->Bindings))
		return FALSE;

	BOOL doSCLogon = freerdp_settings_get_bool(settings, FreeRDP_SmartcardLogon);
	if (doSCLogon)
	{
		if (!smartcard_getCert(context, &rdg->smartcard, TRUE))
			return FALSE;

		if (!rdg_get_gateway_credentials(context, AUTH_SMARTCARD_PIN))
			return FALSE;
	}
	else
	{
		if (!rdg_get_gateway_credentials(context, GW_AUTH_RDG))
			return FALSE;

		/* Auth callback might changed logon to smartcard so check again */
		doSCLogon = freerdp_settings_get_bool(settings, FreeRDP_SmartcardLogon);
		if (doSCLogon && !smartcard_getCert(context, &rdg->smartcard, TRUE))
			return FALSE;
	}

	SEC_WINNT_AUTH_IDENTITY* identityArg = &identity;
	if (doSCLogon)
	{
		if (!identity_set_from_smartcard_hash(&identity, settings, FreeRDP_GatewayUsername,
		                                      FreeRDP_GatewayDomain, FreeRDP_GatewayPassword,
		                                      rdg->smartcard->sha1Hash,
		                                      sizeof(rdg->smartcard->sha1Hash)))
			return FALSE;
	}
	else
	{
		if (!identity_set_from_settings(&identity, settings, FreeRDP_GatewayUsername,
		                                FreeRDP_GatewayDomain, FreeRDP_GatewayPassword))
			return FALSE;

		if (!settings->GatewayUsername)
			identityArg = nullptr;
	}

	if (!credssp_auth_setup_client(rdg->auth, "HTTP", settings->GatewayHostname, identityArg,
	                               rdg->smartcard ? rdg->smartcard->pkinitArgs : nullptr))
	{
		sspi_FreeAuthIdentity(&identity);
		return FALSE;
	}
	sspi_FreeAuthIdentity(&identity);

	credssp_auth_set_flags(rdg->auth, ISC_REQ_CONFIDENTIALITY | ISC_REQ_MUTUAL_AUTH);

	rc = credssp_auth_authenticate(rdg->auth);
	return (rc >= 0);
}

WINPR_ATTR_NODISCARD
static BOOL rdg_send_http_request(rdpRdg* rdg, rdpTls* tls, const char* method,
                                  TRANSFER_ENCODING transferEncoding)
{
	int status = -1;
	wStream* s = rdg_build_http_request(rdg, method, transferEncoding);

	if (!s)
		return FALSE;

	const size_t sz = Stream_Length(s);
	status = freerdp_tls_write_all(tls, Stream_Buffer(s), sz);

	Stream_Free(s, TRUE);
	return (status >= 0);
}

WINPR_ATTR_NODISCARD
static BOOL rdg_tls_connect(rdpRdg* rdg, rdpTls* tls, const char* peerAddress, UINT32 timeout)
{
	WINPR_ASSERT(rdg);
	WINPR_ASSERT(rdg->context);
	WINPR_ASSERT(tls);
	rdpSettings* settings = rdg->context->settings;

	const char* peerHostname = freerdp_settings_get_string(settings, FreeRDP_GatewayHostname);
	const UINT32 peerPort = freerdp_settings_get_uint32(settings, FreeRDP_GatewayPort);
	if (peerPort > UINT16_MAX)
		return FALSE;

	tls->hostname = peerHostname;
	tls->port = WINPR_ASSERTING_INT_CAST(UINT16, peerPort);
	tls->isGatewayTransport = TRUE;
	return utils_tls_connect(rdg->context, tls, rdg->log, peerAddress ? peerAddress : peerHostname,
	                         tls->port, TRUE, timeout);
}

WINPR_ATTR_NODISCARD
static BOOL rdg_establish_data_connection(rdpRdg* rdg, rdpTls* tls, const char* method,
                                          const char* peerAddress, UINT32 timeout,
                                          BOOL* rpcFallback, UINT16* httpStatus)
{
	char buffer[64] = WINPR_C_ARRAY_INIT;
	HttpResponse* response = nullptr;
	const BOOL isWebsocketMethod = (strcmp(method, RDG_METHOD_WEBSOCKET) == 0);

	WINPR_ASSERT(httpStatus);
	*httpStatus = 0;
	if (!rdg_tls_connect(rdg, tls, peerAddress, timeout))
		return FALSE;

	WINPR_ASSERT(rpcFallback);
	if (rdg->context->settings->GatewayHttpExtAuthBearer && rdg->extAuth == HTTP_EXTENDED_AUTH_NONE)
		rdg->extAuth = HTTP_EXTENDED_AUTH_BEARER;
	if (rdg->extAuth == HTTP_EXTENDED_AUTH_NONE)
	{
		if (!rdg_auth_init(rdg, tls, AUTH_PKG))
			return FALSE;

		if (!rdg_send_http_request(rdg, tls, method, TransferEncodingIdentity))
			return FALSE;

		response = http_response_recv(tls, TRUE);
		/* MS RD Gateway seems to just terminate the tls connection without
		 * sending an answer if it is not happy with the http request */
		if (!response)
		{
			WLog_Print(rdg->log, WLOG_INFO, "RD Gateway HTTP transport broken.");
			*rpcFallback = TRUE;
			return FALSE;
		}

		(void)http_response_extract_cookies(response, rdg->http);

		const UINT16 StatusCode = http_response_get_status_code(response);
		*httpStatus = StatusCode;
		switch (StatusCode)
		{
			case HTTP_STATUS_GONE:
			case HTTP_STATUS_FORBIDDEN:
			case HTTP_STATUS_NOT_FOUND:
			{
				WLog_Print(rdg->log, WLOG_INFO, "RD Gateway does not support HTTP transport.");
				http_response_log_error_status(rdg->log, WLOG_DEBUG, response);
				*rpcFallback = TRUE;

				http_response_free(response);
				return FALSE;
			}
			case HTTP_STATUS_OK:
				break;

			case HTTP_STATUS_DENIED:
				http_response_log_error_status(rdg->log, WLOG_DEBUG, response);
				break;

			default:
				http_response_log_error_status(rdg->log, WLOG_WARN, response);
				break;
		}

		while (!credssp_auth_is_complete(rdg->auth))
		{
			BOOL haveToken = FALSE;

			if (!rdg_recv_auth_token(rdg->log, rdg->auth, response, &haveToken))
			{
				http_response_free(response);
				return FALSE;
			}

			if (!haveToken)
			{
				/* The server answered without an authentication token, so there is nothing left
				 * to negotiate. If it still refuses the request the status handling below reports
				 * that; otherwise the authentication succeeded as far as the transport is
				 * concerned, and the security context freed just below is not needed any more.
				 *
				 * MS RD Gateway takes this path when it answers the last authentication request
				 * with the WebSocket upgrade: an HTTP 101 response carries no WWW-Authenticate
				 * header, so a mechanism still waiting for a final token, such as Kerberos waiting
				 * for the AP_REP, never reports SEC_E_OK. */
				WLog_Print(rdg->log, WLOG_DEBUG,
				           "No authentication token in the response, ending the exchange");
				break;
			}

			if (credssp_auth_have_output_token(rdg->auth))
			{
				http_response_free(response);

				if (!rdg_send_http_request(rdg, tls, method, TransferEncodingIdentity))
					return FALSE;

				response = http_response_recv(tls, TRUE);
				if (!response)
				{
					WLog_Print(rdg->log, WLOG_INFO, "RD Gateway HTTP transport broken.");
					*rpcFallback = TRUE;
					return FALSE;
				}
				*httpStatus = http_response_get_status_code(response);
				(void)http_response_extract_cookies(response, rdg->http);
			}
			else
				break; /* nothing more to send: do not re-parse the same response */
		}
		credssp_auth_free(rdg->auth);
		rdg->auth = nullptr;
	}
	else
	{
		credssp_auth_free(rdg->auth);
		rdg->auth = nullptr;

		if (!rdg_send_http_request(rdg, tls, method, TransferEncodingIdentity))
			return FALSE;

		response = http_response_recv(tls, TRUE);

		if (!response)
		{
			WLog_Print(rdg->log, WLOG_INFO, "RD Gateway HTTP transport broken.");
			*rpcFallback = TRUE;
			return FALSE;
		}
		(void)http_response_extract_cookies(response, rdg->http);
	}

	const UINT16 statusCode = http_response_get_status_code(response);
	*httpStatus = statusCode;
	const size_t bodyLength = http_response_get_body_length(response);
	const TRANSFER_ENCODING encoding = http_response_get_transfer_encoding(response);
	const BOOL isWebsocket = http_response_is_websocket(rdg->http, response);

	WLog_Print(rdg->log, WLOG_DEBUG, "%s authorization result: %s", method,
	           freerdp_http_status_string_format(statusCode, buffer, ARRAYSIZE(buffer)));

	switch (statusCode)
	{
		case HTTP_STATUS_OK:
			if (isWebsocketMethod)
			{
				/* GET is only usable as a websocket upgrade, there is no OUT channel to carry on */
				http_response_free(response);
				return FALSE;
			}
			/* old rdg endpoint without websocket support, don't request websocket for RDG_IN_DATA
			 */
			http_context_enable_websocket_upgrade(rdg->http, FALSE);
			http_response_free(response);
			break;
		case HTTP_STATUS_DENIED:
			freerdp_set_last_error_log(rdg->context, FREERDP_ERROR_CONNECT_ACCESS_DENIED);
			http_response_free(response);
			return FALSE;
		case HTTP_STATUS_SWITCH_PROTOCOLS:
			http_response_free(response);
			if (!isWebsocket)
			{
				/*
				 * webserver is broken, a fallback may be possible here
				 * but only if already tested with oppurtonistic upgrade
				 */
				if (!isWebsocketMethod && http_context_is_websocket_upgrade_enabled(rdg->http))
				{
					long fd = BIO_get_fd(tls->bio, nullptr);
					if (fd >= 0)
						closesocket((SOCKET)fd);
					http_context_enable_websocket_upgrade(rdg->http, FALSE);
					return rdg_establish_data_connection(rdg, tls, method, peerAddress, timeout,
					                                     rpcFallback, httpStatus);
				}
				return FALSE;
			}

			rdg->transferEncoding.isWebsocketTransport = TRUE;
			if (!websocket_context_reset(rdg->transferEncoding.websocket))
				return FALSE;

			if (rdg->extAuth == HTTP_EXTENDED_AUTH_SSPI_NTLM)
			{
				/* create a new auth context for SSPI_NTLM. This must be done after the last
				 * rdg_send_http_request */
				if (!rdg_auth_init(rdg, tls, NTLM_SSP_NAME))
					return FALSE;
			}
			return TRUE;
		default:
			http_response_log_error_status(rdg->log, WLOG_WARN, response);
			http_response_free(response);
			return FALSE;
	}

	if (strcmp(method, RDG_METHOD_OUT_DATA) == 0)
	{
		if (encoding == TransferEncodingChunked)
		{
			rdg->transferEncoding.httpTransferEncoding = TransferEncodingChunked;
			rdg->transferEncoding.chunked.nextOffset = 0;
			rdg->transferEncoding.chunked.headerFooterPos = 0;
			rdg->transferEncoding.chunked.state = ChunkStateLenghHeader;
		}
		if (!rdg_skip_seed_payload(rdg->context, tls, bodyLength, &rdg->transferEncoding))
		{
			return FALSE;
		}
	}
	else
	{
		if (!rdg_send_http_request(rdg, tls, method, TransferEncodingChunked))
			return FALSE;

		if (rdg->extAuth == HTTP_EXTENDED_AUTH_SSPI_NTLM)
		{
			/* create a new auth context for SSPI_NTLM. This must be done after the last
			 * rdg_send_http_request (RDG_IN_DATA is always after RDG_OUT_DATA) */
			if (!rdg_auth_init(rdg, tls, NTLM_SSP_NAME))
				return FALSE;
		}
	}

	return TRUE;
}

WINPR_ATTR_NODISCARD
static BOOL rdg_tunnel_connect(rdpRdg* rdg)
{
	if (!rdg_send_handshake(rdg))
		return FALSE;

	while (rdg->state < RDG_CLIENT_STATE_OPENED)
	{
		BOOL status = FALSE;
		wStream* s = rdg_receive_packet_until(rdg, 0);

		if (s)
		{
			status = rdg_process_packet(rdg, s);
			Stream_Free(s, TRUE);
		}

		if (!status)
		{
			WINPR_ASSERT(rdg);
			WINPR_ASSERT(rdg->context);
			WINPR_ASSERT(rdg->context->rdp);
			transport_set_layer(rdg->context->rdp->transport, TRANSPORT_LAYER_CLOSED);
			return FALSE;
		}
	}

	return TRUE;
}

/* RFC 9110: 405 rejects the method for this resource, 501 does not recognize the method at all.
 * Anything else, including no HTTP answer at all, is not a reason to try another method. */
static BOOL rdg_is_method_rejected(UINT16 httpStatus)
{
	return (httpStatus == HTTP_STATUS_BAD_METHOD) || (httpStatus == HTTP_STATUS_NOT_SUPPORTED);
}

WINPR_ATTR_NODISCARD
static BOOL rdg_establish_out_connection(rdpRdg* rdg, DWORD timeout, BOOL* rpcFallback)
{
	WINPR_ASSERT(rdg);
	WINPR_ASSERT(rdg->context);
	rdpRdp* rdp = rdg->context->rdp;
	WINPR_ASSERT(rdp);
	UINT16 httpStatus = 0;

	/* Reconnecting: the method that worked before is known, do not probe the other one. A gateway
	 * that is restarting fails both, and the second request could stall until the proxy in front
	 * of it times out. */
	if (rdp->rdgOutMethod)
		return rdg_establish_data_connection(rdg, rdg->tlsOut, rdp->rdgOutMethod, nullptr, timeout,
		                                     rpcFallback, &httpStatus);

	if (rdg_establish_data_connection(rdg, rdg->tlsOut, RDG_METHOD_OUT_DATA, nullptr, timeout,
	                                  rpcFallback, &httpStatus))
	{
		rdp->rdgOutMethod = RDG_METHOD_OUT_DATA;
		return TRUE;
	}

	/* Only retry if the method itself was rejected. A gateway that is down or restarting answers
	 * with a 5xx or not at all, and would only make the GET request wait for a proxy timeout. */
	if (!rdg_is_method_rejected(httpStatus) ||
	    !http_context_is_websocket_upgrade_enabled(rdg->http) || rdg_shall_abort(rdg))
		return FALSE;

	WLog_Print(rdg->log, WLOG_INFO,
	           "%s request rejected, retrying the websocket upgrade with a %s request",
	           RDG_METHOD_OUT_DATA, RDG_METHOD_WEBSOCKET);

	credssp_auth_free(rdg->auth);
	rdg->auth = nullptr;

	/* rpcFallback stays as decided by the RDG_OUT_DATA answer, GET is not part of [MS-TSGU] */
	BOOL ignored = FALSE;
	if (!rdg_establish_data_connection(rdg, rdg->tlsOut, RDG_METHOD_WEBSOCKET, nullptr, timeout,
	                                   &ignored, &httpStatus))
		return FALSE;

	rdp->rdgOutMethod = RDG_METHOD_WEBSOCKET;
	*rpcFallback = FALSE;
	return TRUE;
}

BOOL rdg_connect(rdpRdg* rdg, DWORD timeout, BOOL* rpcFallback)
{
	BOOL status = 0;
	SOCKET outConnSocket = 0;
	char* peerAddress = nullptr;
	BOOL rpcFallbackLocal = FALSE;
	UINT16 httpStatus = 0;

	WINPR_ASSERT(rdg != nullptr);
	freerdp_set_last_error(rdg->context, ERROR_SUCCESS);
	status = rdg_establish_out_connection(rdg, timeout, &rpcFallbackLocal);

	if (status)
	{
		if (rdg->transferEncoding.isWebsocketTransport)
		{
			WLog_Print(rdg->log, WLOG_DEBUG, "Upgraded to websocket. RDG_IN_DATA not required");
		}
		else
		{
			/* Establish IN connection with the same peer/server as OUT connection,
			 * even when server hostname resolves to different IP addresses.
			 */
			BIO_get_socket(rdg->tlsOut->underlying, &outConnSocket);
			peerAddress = freerdp_tcp_get_peer_address(outConnSocket);
			status = rdg_establish_data_connection(rdg, rdg->tlsIn, "RDG_IN_DATA", peerAddress,
			                                       timeout, &rpcFallbackLocal, &httpStatus);
			free(peerAddress);
		}
	}

	if (rpcFallback)
		*rpcFallback = rpcFallbackLocal;

	if (!status)
	{
		WINPR_ASSERT(rdg);
		WINPR_ASSERT(rdg->context);
		WINPR_ASSERT(rdg->context->rdp);
		if (rpcFallbackLocal)
		{
			http_context_enable_websocket_upgrade(rdg->http, FALSE);
			credssp_auth_free(rdg->auth);
			rdg->auth = nullptr;
		}

		transport_set_layer(rdg->context->rdp->transport, TRANSPORT_LAYER_CLOSED);
		return FALSE;
	}

	status = rdg_tunnel_connect(rdg);

	return (status);
}

WINPR_ATTR_NODISCARD
static int rdg_write_websocket_data_packet(rdpRdg* rdg, const BYTE* buf, int isize)
{
	WINPR_ASSERT(rdg);
	if (isize < 0)
		return -1;

	const size_t payloadSize = (size_t)isize + 10;
	union
	{
		UINT32 u32;
		UINT8 u8[4];
	} maskingKey;

	wStream* sWS =
	    websocket_context_packet_new(payloadSize, WebsocketBinaryOpcode, &maskingKey.u32);
	if (!sWS)
		return -1;

	Stream_Write_UINT16(
	    sWS, WINPR_ASSERTING_INT_CAST(
	             uint16_t, PKT_TYPE_DATA ^ (maskingKey.u8[0] | maskingKey.u8[1] << 8))); /* Type */
	Stream_Write_UINT16(
	    sWS, WINPR_ASSERTING_INT_CAST(
	             uint16_t, 0 ^ (maskingKey.u8[2] | maskingKey.u8[3] << 8))); /* Reserved */
	Stream_Write_UINT32(
	    sWS, WINPR_ASSERTING_INT_CAST(uint32_t, payloadSize ^ maskingKey.u32)); /* Packet length */
	Stream_Write_UINT16(
	    sWS, WINPR_ASSERTING_INT_CAST(
	             uint16_t, isize ^ (maskingKey.u8[0] | maskingKey.u8[1] << 8))); /* Data size */

	/* masking key is now off by 2 bytes. fix that */
	maskingKey.u32 = (maskingKey.u32 & 0xffff) << 16 | (maskingKey.u32 >> 16);

	WINPR_ASSERT(rdg->tlsOut);
	wStream sPacket = WINPR_C_ARRAY_INIT;
	Stream_StaticConstInit(&sPacket, buf, (size_t)isize);
	if (!websocket_context_mask_and_send(rdg->tlsOut->bio, sWS, &sPacket, maskingKey.u32))
		return -1;

	return isize;
}

WINPR_ATTR_NODISCARD
static int rdg_write_chunked_data_packet(rdpRdg* rdg, const BYTE* buf, int isize)
{
	int status = 0;
	size_t len = 0;
	wStream* sChunk = nullptr;

	if (isize > UINT16_MAX)
		return -1;

	const size_t size = (size_t)isize;
	if (size < 1)
		return 0;

	const size_t packetSize = size + 10;
	char chunkSize[11] = WINPR_C_ARRAY_INIT;
	(void)sprintf_s(chunkSize, sizeof(chunkSize), "%" PRIxz "\r\n", packetSize);
	sChunk = Stream_New(nullptr, strnlen(chunkSize, sizeof(chunkSize)) + packetSize + 2);

	if (!sChunk)
		return -1;

	Stream_Write(sChunk, chunkSize, strnlen(chunkSize, sizeof(chunkSize)));
	Stream_Write_UINT16(sChunk, PKT_TYPE_DATA);      /* Type */
	Stream_Write_UINT16(sChunk, 0);                  /* Reserved */
	Stream_Write_UINT32(sChunk, (UINT32)packetSize); /* Packet length */
	Stream_Write_UINT16(sChunk, (UINT16)size);       /* Data size */
	Stream_Write(sChunk, buf, size);                 /* Data */
	Stream_Write(sChunk, "\r\n", 2);
	Stream_SealLength(sChunk);
	len = Stream_Length(sChunk);

	status = freerdp_tls_write_all(rdg->tlsIn, Stream_Buffer(sChunk), len);
	Stream_Free(sChunk, TRUE);

	if (status < 0)
		return -1;

	return (int)size;
}

WINPR_ATTR_NODISCARD
static int rdg_write_data_packet(rdpRdg* rdg, const BYTE* buf, int isize)
{
	WINPR_ASSERT(rdg);
	if (rdg->transferEncoding.isWebsocketTransport)
		return rdg_write_websocket_data_packet(rdg, buf, isize);
	else
		return rdg_write_chunked_data_packet(rdg, buf, isize);
}

WINPR_ATTR_NODISCARD
static BOOL rdg_process_close_packet(rdpRdg* rdg, wStream* s)
{
	BOOL status = FALSE;
	wStream* sClose = nullptr;
	UINT32 errorCode = 0;
	UINT32 packetSize = 12;

	/* Read error code */
	if (!Stream_CheckAndLogRequiredLengthWLog(rdg->log, s, 4))
		return FALSE;
	Stream_Read_UINT32(s, errorCode);

	if (errorCode != 0)
		freerdp_set_last_error_log(rdg->context, errorCode);

	sClose = Stream_New(nullptr, packetSize);
	if (!sClose)
		return FALSE;

	Stream_Write_UINT16(sClose, PKT_TYPE_CLOSE_CHANNEL_RESPONSE); /* Type */
	Stream_Write_UINT16(sClose, 0);                               /* Reserved */
	Stream_Write_UINT32(sClose, packetSize);                      /* Packet length */
	Stream_Write_UINT32(sClose, 0);                               /* Status code */
	Stream_SealLength(sClose);
	status = rdg_write_packet(rdg, sClose);
	Stream_Free(sClose, TRUE);

	if (status && (errorCode == 0))
		rdg->channelClosed = TRUE;
	return status;
}

WINPR_ATTR_NODISCARD
static BOOL rdg_process_keep_alive_packet(rdpRdg* rdg)
{
	BOOL status = FALSE;
	size_t packetSize = 8;

	/* A write never blocks, what the socket does not accept is queued without limit. Do not
	 * queue one more answer for every keep alive received while the gateway has not read the
	 * previous output, what is already pending keeps the connection alive. */
	BIO* bio = rdg->transferEncoding.isWebsocketTransport ? rdg->tlsOut->bio : rdg->tlsIn->bio;
	(void)BIO_flush(bio);
	if (BIO_wpending(bio) > 0)
		return TRUE;

	wStream* sKeepAlive = Stream_New(nullptr, packetSize);

	if (!sKeepAlive)
		return FALSE;

	Stream_Write_UINT16(sKeepAlive, PKT_TYPE_KEEPALIVE); /* Type */
	Stream_Write_UINT16(sKeepAlive, 0);                  /* Reserved */
	Stream_Write_UINT32(sKeepAlive, (UINT32)packetSize); /* Packet length */
	Stream_SealLength(sKeepAlive);
	status = rdg_write_packet(rdg, sKeepAlive);
	Stream_Free(sKeepAlive, TRUE);

	return status;
}

WINPR_ATTR_NODISCARD
static BOOL rdg_process_service_message(rdpRdg* rdg, wStream* s)
{
	const WCHAR* msg = nullptr;
	UINT16 msgLenBytes = 0;
	rdpContext* context = rdg->context;
	WINPR_ASSERT(context);
	WINPR_ASSERT(context->instance);

	/* Read message string */
	if (!rdg_read_http_unicode_string(rdg->log, s, &msg, &msgLenBytes))
	{
		WLog_Print(rdg->log, WLOG_ERROR, "Failed to read string");
		return FALSE;
	}

	return IFCALLRESULT(TRUE, context->instance->PresentGatewayMessage, context->instance,
	                    GATEWAY_MESSAGE_SERVICE, TRUE, FALSE, msgLenBytes, msg);
}

WINPR_ATTR_NODISCARD
static BOOL rdg_process_unknown_packet(rdpRdg* rdg, int type)
{
	WINPR_UNUSED(rdg);
	WINPR_UNUSED(type);
	WLog_Print(rdg->log, WLOG_WARN, "Unknown Control Packet received: %" PRIX32,
	           WINPR_CXX_COMPAT_CAST(UINT32, type));
	return TRUE;
}

WINPR_ATTR_NODISCARD
static BOOL rdg_control_packet_payload_size_valid(int type, size_t payloadSize)
{
	switch (type)
	{
		case PKT_TYPE_KEEPALIVE:
			return payloadSize == 0;
		case PKT_TYPE_CLOSE_CHANNEL:
		case PKT_TYPE_CLOSE_CHANNEL_RESPONSE:
			return payloadSize == 4;
		case PKT_TYPE_REAUTH_MESSAGE:
			return payloadSize == 8;
		case PKT_TYPE_SERVICE_MESSAGE:
			/* cbMessageLen is a UINT16 followed by that many message bytes. */
			return (payloadSize >= sizeof(UINT16)) && (payloadSize <= sizeof(UINT16) + UINT16_MAX);
		default:
			/* Unknown packets are tolerated for forward compatibility. Their payload is
			 * discarded in bounded chunks below instead of being allocated. */
			return TRUE;
	}
}

/* Returns -1 on failure, 0 if the packet did not arrive completely yet (call again once there is
 * more to read) and 1 if the packet was processed. */
WINPR_ATTR_NODISCARD
static int rdg_process_control_packet(rdpRdg* rdg, int type, size_t packetLength)
{
	wStream* s = nullptr;
	int status = 0;

	if (packetLength < sizeof(RdgPacketHeader))
		return -1;

	const size_t payloadSize = packetLength - sizeof(RdgPacketHeader);

	/* Validate the fixed-size control packet shapes before allocating anything. In particular
	 * KEEPALIVE packets have no payload at all, despite what a malicious gateway may claim. */
	if (!rdg_control_packet_payload_size_valid(type, payloadSize))
	{
		WLog_Print(rdg->log, WLOG_ERROR,
		           "invalid control packet type %" PRIX32 " or payload size %" PRIuz,
		           WINPR_CXX_COMPAT_CAST(UINT32, type), payloadSize);
		return -1;
	}

	// NOLINTNEXTLINE(bugprone-sizeof-expression)
	WINPR_ASSERT(sizeof(RdgPacketHeader) < INT_MAX);

	const BOOL payloadIgnored =
	    (type != PKT_TYPE_CLOSE_CHANNEL) && (type != PKT_TYPE_SERVICE_MESSAGE);
	if (payloadSize && payloadIgnored)
	{
		/* Reauthentication, close responses and unknown packets are currently ignored once
		 * their framing has been consumed. Do not allocate attacker-controlled payload sizes
		 * for them; discard the payload in bounded chunks while keeping the non-blocking
		 * reassembly semantics of this callback. */
		while (rdg->nextControlPayloadDiscardCount < payloadSize)
		{
			BYTE discard[RDG_CONTROL_PACKET_BUFFER_INCREMENT] = WINPR_C_ARRAY_INIT;
			const size_t remaining = payloadSize - rdg->nextControlPayloadDiscardCount;
			const size_t readSize = (remaining < sizeof(discard)) ? remaining : sizeof(discard);

			if (rdg_shall_abort(rdg))
				return -1;

			status = rdg_socket_read(rdg->tlsOut->bio, rdg->context, discard, readSize,
			                         &rdg->transferEncoding);
			if (status <= 0)
			{
				if (!BIO_should_retry(rdg->tlsOut->bio))
					return -1;

				return 0;
			}

			if ((size_t)status > readSize)
				return -1;
			rdg->nextControlPayloadDiscardCount += (size_t)status;
		}
		rdg->nextControlPayloadDiscardCount = 0;
	}
	else if (payloadSize)
	{
		if (payloadSize > INT_MAX)
			return -1;

		/* This runs below a BIO read callback with the lock of the RDP session's TLS layer held, so
		 * never wait for the rest of the payload here: keep what has arrived in rdg (released in
		 * rdg_free if the packet never completes) and go on with the next read. The declared packet
		 * length is only an upper bound for the fixed initial allocation; grow as payload bytes
		 * actually arrive instead of trusting it up front. */
		if (!rdg->nextControlPayload)
		{
			const size_t initialSize = (payloadSize < RDG_CONTROL_PACKET_BUFFER_INCREMENT)
			                               ? payloadSize
			                               : RDG_CONTROL_PACKET_BUFFER_INCREMENT;
			rdg->nextControlPayload = Stream_New(nullptr, initialSize);
		}

		s = rdg->nextControlPayload;
		if (!s)
			return -1;

		while (Stream_GetPosition(s) < payloadSize)
		{
			if (rdg_shall_abort(rdg))
				return -1;

			if (Stream_GetRemainingCapacity(s) == 0)
			{
				const size_t remaining = payloadSize - Stream_GetPosition(s);
				const size_t increment = (remaining < RDG_CONTROL_PACKET_BUFFER_INCREMENT)
				                             ? remaining
				                             : RDG_CONTROL_PACKET_BUFFER_INCREMENT;
				if (!Stream_EnsureRemainingCapacity(s, increment))
					return -1;
			}

			const size_t remaining = payloadSize - Stream_GetPosition(s);
			const size_t remainingCapacity = Stream_GetRemainingCapacity(s);
			const size_t readSize = (remaining < remainingCapacity) ? remaining : remainingCapacity;

			status = rdg_socket_read(rdg->tlsOut->bio, rdg->context, Stream_Pointer(s), readSize,
			                         &rdg->transferEncoding);

			if (status <= 0)
			{
				if (!BIO_should_retry(rdg->tlsOut->bio))
					return -1;

				return 0;
			}

			if (!Stream_SafeSeek(s, (size_t)status))
				return -1;
		}

		rdg->nextControlPayload = nullptr;
		Stream_SealLength(s);
		Stream_ResetPosition(s);
	}

	switch (type)
	{
		case PKT_TYPE_CLOSE_CHANNEL:
			if (!s)
			{
				WLog_Print(rdg->log, WLOG_ERROR,
				           "PKT_TYPE_CLOSE_CHANNEL requires payload but none was sent");
				return -1;
			}
			EnterCriticalSection(&rdg->writeSection);
			status = rdg_process_close_packet(rdg, s);
			LeaveCriticalSection(&rdg->writeSection);
			break;

		case PKT_TYPE_KEEPALIVE:
			EnterCriticalSection(&rdg->writeSection);
			status = rdg_process_keep_alive_packet(rdg);
			LeaveCriticalSection(&rdg->writeSection);
			break;

		case PKT_TYPE_SERVICE_MESSAGE:
			if (!s)
			{
				WLog_Print(rdg->log, WLOG_ERROR,
				           "PKT_TYPE_SERVICE_MESSAGE requires payload but none was sent");
				return -1;
			}
			status = rdg_process_service_message(rdg, s);
			break;

		case PKT_TYPE_REAUTH_MESSAGE:
		default:
			status = rdg_process_unknown_packet(rdg, type);
			break;
	}

	Stream_Free(s, TRUE);
	return status ? 1 : -1;
}

WINPR_ATTR_NODISCARD
static int rdg_read_data_packet(rdpRdg* rdg, BYTE* buffer, size_t size)
{
	RdgPacketHeader header = WINPR_C_ARRAY_INIT;
	size_t readSize = 0;
	int status = 0;

	if (!rdg->packetRemainingCount)
	{
		// NOLINTNEXTLINE(bugprone-sizeof-expression)
		WINPR_ASSERT(sizeof(RdgPacketHeader) < INT_MAX);

		while (rdg->nextHeaderLengthRead < sizeof(RdgPacketHeader))
		{
			if (rdg_shall_abort(rdg))
				return -1;

			status = rdg_socket_read(
			    rdg->tlsOut->bio, rdg->context, &rdg->nextHeader[rdg->nextHeaderLengthRead],
			    sizeof(RdgPacketHeader) - rdg->nextHeaderLengthRead, &rdg->transferEncoding);

			if (status <= 0)
			{
				/* If a retry reason was given pass that on as no data read to the upper layers.
				 * Everything else is an error or the end of the stream: bio_rdp_tls_read
				 * returns 0 without a retry reason after the peer sent a TLS close_notify.
				 */
				if (BIO_should_retry(rdg->tlsOut->bio))
					return 0;
				return -1;
			}

			if ((size_t)status > sizeof(RdgPacketHeader) - rdg->nextHeaderLengthRead)
				return -1;
			rdg->nextHeaderLengthRead += (size_t)status;
		}

		WINPR_STATIC_ASSERT(sizeof(RdgPacketHeader) == sizeof(rdg->nextHeader));
		if (rdg->nextHeaderLengthRead == sizeof(RdgPacketHeader))
			memcpy(&header, rdg->nextHeader, sizeof(header));

		if (header.type != PKT_TYPE_DATA)
		{
			status = rdg_process_control_packet(rdg, header.type, header.packetLength);

			/* the header is still needed as long as the packet is incomplete */
			if (status <= 0)
				return status;

			rdg->nextHeaderLengthRead = 0;
			return 0;
		}

		while (rdg->nextDataLengthRead < sizeof(rdg->nextDataLength))
		{
			if (rdg_shall_abort(rdg))
				return -1;
			status = rdg_socket_read(
			    rdg->tlsOut->bio, rdg->context, &rdg->nextDataLength[rdg->nextDataLengthRead],
			    sizeof(rdg->nextDataLength) - rdg->nextDataLengthRead, &rdg->transferEncoding);

			if (status <= 0)
			{
				if (!BIO_should_retry(rdg->tlsOut->bio))
					return -1;

				/* header and partial length stay in rdg for the next read */
				return 0;
			}

			if ((size_t)status > sizeof(rdg->nextDataLength) - rdg->nextDataLengthRead)
				return -1;
			rdg->nextDataLengthRead += (size_t)status;
		}

		WINPR_STATIC_ASSERT(sizeof(rdg->packetRemainingCount) == sizeof(rdg->nextDataLength));
		memcpy(&rdg->packetRemainingCount, rdg->nextDataLength, sizeof(rdg->nextDataLength));
		rdg->nextDataLengthRead = 0;
		rdg->nextHeaderLengthRead = 0;
	}

	readSize = (rdg->packetRemainingCount < size) ? rdg->packetRemainingCount : size;
	status =
	    rdg_socket_read(rdg->tlsOut->bio, rdg->context, buffer, readSize, &rdg->transferEncoding);

	if (status <= 0)
	{
		if (!BIO_should_retry(rdg->tlsOut->bio))
			return -1;

		return 0;
	}

	rdg->packetRemainingCount -= WINPR_ASSERTING_INT_CAST(UINT16, status);
	return status;
}

WINPR_ATTR_NODISCARD
static int rdg_bio_write(BIO* bio, const char* buf, int num)
{
	int status = 0;
	rdpRdg* rdg = (rdpRdg*)BIO_get_data(bio);
	if (num < 0)
		return num;
	if (rdg->channelClosed || rdg->closeResponsePending)
		return -1;

	BIO_clear_flags(bio, BIO_FLAGS_WRITE);
	EnterCriticalSection(&rdg->writeSection);
	status = rdg_write_data_packet(rdg, (const BYTE*)buf, num);
	LeaveCriticalSection(&rdg->writeSection);

	if (status < 0)
	{
		BIO_clear_flags(bio, BIO_FLAGS_SHOULD_RETRY);
		return -1;
	}
	else if (status < num)
	{
		BIO_set_flags(bio, BIO_FLAGS_WRITE);
		WSASetLastError(WSAEWOULDBLOCK);
	}

	return status;
}

WINPR_ATTR_NODISCARD
static int rdg_bio_read(BIO* bio, char* buf, int size)
{
	int status = 0;
	rdpRdg* rdg = (rdpRdg*)BIO_get_data(bio);
	if (size < 0)
		return size;
	status = rdg_read_data_packet(rdg, (BYTE*)buf, (size_t)size);

	if (status < 0)
	{
		BIO_clear_retry_flags(bio);
		return -1;
	}
	else if (status == 0)
	{
		BIO_set_retry_read(bio);
		WSASetLastError(WSAEWOULDBLOCK);
		return -1;
	}
	else
	{
		BIO_set_flags(bio, BIO_FLAGS_READ);
	}

	return status;
}

WINPR_ATTR_NODISCARD
static int rdg_bio_puts(BIO* bio, const char* str)
{
	WINPR_UNUSED(bio);
	WINPR_UNUSED(str);
	return -2;
}

WINPR_ATTR_NODISCARD
// NOLINTNEXTLINE(readability-non-const-parameter)
static int rdg_bio_gets(BIO* bio, char* str, int size)
{
	WINPR_UNUSED(bio);
	WINPR_UNUSED(str);
	WINPR_UNUSED(size);
	return -2;
}

WINPR_ATTR_NODISCARD
static long rdg_bio_ctrl(BIO* in_bio, int cmd, long arg1, void* arg2)
{
	long status = -1;
	rdpRdg* rdg = (rdpRdg*)BIO_get_data(in_bio);
	rdpTls* tlsOut = rdg->tlsOut;
	rdpTls* tlsIn = rdg->tlsIn;

	if (cmd == BIO_CTRL_FLUSH)
	{
		(void)BIO_flush(tlsOut->bio);
		if (!rdg->transferEncoding.isWebsocketTransport)
			(void)BIO_flush(tlsIn->bio);
		status = 1;
	}
	else if (cmd == BIO_C_SET_NONBLOCK)
	{
		status = 1;
	}
	else if (cmd == BIO_C_READ_BLOCKED)
	{
		BIO* cbio = tlsOut->bio;
		status = BIO_read_blocked(cbio);
	}
	else if (cmd == BIO_C_WRITE_BLOCKED)
	{
		BIO* cbio = tlsIn->bio;

		if (rdg->transferEncoding.isWebsocketTransport)
			cbio = tlsOut->bio;

		status = BIO_write_blocked(cbio);
	}
	else if (cmd == BIO_C_WAIT_READ)
	{
		int timeout = (int)arg1;
		BIO* cbio = tlsOut->bio;

		if (BIO_read_blocked(cbio))
			return BIO_wait_read(cbio, timeout);
		else if (BIO_write_blocked(cbio))
			return BIO_wait_write(cbio, timeout);
		else
			status = 1;
	}
	else if (cmd == BIO_C_WAIT_WRITE)
	{
		int timeout = (int)arg1;
		BIO* cbio = tlsIn->bio;

		if (rdg->transferEncoding.isWebsocketTransport)
			cbio = tlsOut->bio;

		if (BIO_write_blocked(cbio))
			status = BIO_wait_write(cbio, timeout);
		else if (BIO_read_blocked(cbio))
			status = BIO_wait_read(cbio, timeout);
		else
			status = 1;
	}
	else if (cmd == BIO_C_GET_EVENT || cmd == BIO_C_GET_FD)
	{
		/*
		 * A note about BIO_C_GET_FD:
		 * Even if two FDs are part of RDG, only one FD can be returned here.
		 *
		 * In FreeRDP, BIO FDs are only used for polling, so it is safe to use the outgoing FD only
		 *
		 * See issue #3602
		 */
		status = BIO_ctrl(tlsOut->bio, cmd, arg1, arg2);
	}
#if OPENSSL_VERSION_NUMBER >= 0x30000000L
	else if (cmd == BIO_CTRL_GET_KTLS_SEND)
	{
		/* Even though BIO_get_ktls_send says that returning negative values is valid
		 * openssl internal sources are full of if(!BIO_get_ktls_send && ) stuff. This has some
		 * nasty sideeffects. return 0 as proper no KTLS offloading flag
		 */
		status = 0;
	}
	else if (cmd == BIO_CTRL_GET_KTLS_RECV)
	{
		/* Even though BIO_get_ktls_recv says that returning negative values is valid
		 * there is no reason to trust  trust negative values are implemented right everywhere
		 */
		status = 0;
	}
#endif
	return status;
}

WINPR_ATTR_NODISCARD
static int rdg_bio_new(BIO* bio)
{
	BIO_set_init(bio, 1);
	BIO_set_flags(bio, BIO_FLAGS_SHOULD_RETRY);
	return 1;
}

WINPR_ATTR_NODISCARD
static int rdg_bio_free(BIO* bio)
{
	WINPR_UNUSED(bio);
	return 1;
}

WINPR_ATTR_NODISCARD
static BIO_METHOD* BIO_s_rdg(void)
{
	static BIO_METHOD* bio_methods = nullptr;

	if (bio_methods == nullptr)
	{
		if (!(bio_methods = BIO_meth_new(BIO_TYPE_TSG, "RDGateway")))
			return nullptr;

		BIO_meth_set_write(bio_methods, rdg_bio_write);
		BIO_meth_set_read(bio_methods, rdg_bio_read);
		BIO_meth_set_puts(bio_methods, rdg_bio_puts);
		BIO_meth_set_gets(bio_methods, rdg_bio_gets);
		BIO_meth_set_ctrl(bio_methods, rdg_bio_ctrl);
		BIO_meth_set_create(bio_methods, rdg_bio_new);
		BIO_meth_set_destroy(bio_methods, rdg_bio_free);
	}

	return bio_methods;
}

rdpRdg* rdg_new(rdpContext* context)
{
	if (!context)
		return nullptr;

	rdpRdg* rdg = (rdpRdg*)calloc(1, sizeof(rdpRdg));
	if (!rdg)
		return nullptr;

	rdg->log = WLog_Get(TAG);
	rdg->state = RDG_CLIENT_STATE_INITIAL;
	rdg->context = context;
	rdpSettings* settings = rdg->context->settings;
	rdg->extAuth = (settings->GatewayHttpExtAuthSspiNtlm ? HTTP_EXTENDED_AUTH_SSPI_NTLM
	                                                     : HTTP_EXTENDED_AUTH_NONE);

	if (settings->GatewayAccessToken)
		rdg->extAuth = HTTP_EXTENDED_AUTH_PAA;

	rdg->tlsOut = freerdp_tls_new(rdg->context);

	if (!rdg->tlsOut)
		goto rdg_alloc_error;

	rdg->tlsIn = freerdp_tls_new(rdg->context);

	if (!rdg->tlsIn)
		goto rdg_alloc_error;

	rdg->http = http_context_new();

	if (!rdg->http)
		goto rdg_alloc_error;

	GUID guid = WINPR_C_ARRAY_INIT;
	if (UuidFromStringA((RPC_CSTR)settings->CorrelationId, &guid) != RPC_S_OK)
		goto rdg_alloc_error;

	{
		wStream gbuf = WINPR_C_ARRAY_INIT;
		wStream* gs = Stream_StaticInit(&gbuf, rdg->correlationId, sizeof(rdg->correlationId));
		if (!gs)
			goto rdg_alloc_error;
		Stream_Write_UINT32(gs, guid.Data1);
		Stream_Write_UINT16(gs, guid.Data2);
		Stream_Write_UINT16(gs, guid.Data3);
		Stream_Write(gs, guid.Data4, sizeof(guid.Data4));
		rdg->hasCorrelationId = TRUE;
	}

	if (!http_context_set_uri(rdg->http, "/remoteDesktopGateway/") ||
	    !http_context_set_accept(rdg->http, "*/*") ||
	    !http_context_set_cache_control(rdg->http, "no-cache") ||
	    !http_context_set_pragma(rdg->http, "no-cache") ||
	    !http_context_set_connection(rdg->http, "Keep-Alive") ||
	    !http_context_set_user_agent(rdg->http, "MS-RDGateway/1.0") ||
	    !http_context_set_host(rdg->http, rdg->context->settings->GatewayHostname) ||
	    !http_context_set_rdg_connection_id(rdg->http) ||
	    !http_context_set_rdg_correlation_id(rdg->http, &guid) ||
	    !http_context_enable_websocket_upgrade(
	        rdg->http,
	        freerdp_settings_get_bool(rdg->context->settings, FreeRDP_GatewayHttpUseWebsockets)))
	{
		goto rdg_alloc_error;
	}

	if (rdg->extAuth != HTTP_EXTENDED_AUTH_NONE)
	{
		switch (rdg->extAuth)
		{
			case HTTP_EXTENDED_AUTH_PAA:
				if (!http_context_set_rdg_auth_scheme(rdg->http, "PAA"))
					goto rdg_alloc_error;

				break;

			case HTTP_EXTENDED_AUTH_SSPI_NTLM:
				if (!http_context_set_rdg_auth_scheme(rdg->http, "SSPI_NTLM"))
					goto rdg_alloc_error;

				break;

			default:
				WLog_Print(rdg->log, WLOG_DEBUG,
				           "RDG extended authentication method %d not supported", rdg->extAuth);
		}
	}

	rdg->frontBio = BIO_new(BIO_s_rdg());

	if (!rdg->frontBio)
		goto rdg_alloc_error;

	BIO_set_data(rdg->frontBio, rdg);
	InitializeCriticalSection(&rdg->writeSection);

	rdg->transferEncoding.httpTransferEncoding = TransferEncodingIdentity;
	rdg->transferEncoding.isWebsocketTransport = FALSE;

	rdg->transferEncoding.websocket = websocket_context_new();
	if (!rdg->transferEncoding.websocket)
		goto rdg_alloc_error;

	return rdg;
rdg_alloc_error:
	WINPR_PRAGMA_DIAG_PUSH
	WINPR_PRAGMA_DIAG_IGNORED_MISMATCHED_DEALLOC
	rdg_free(rdg);
	WINPR_PRAGMA_DIAG_POP
	return nullptr;
}

void rdg_free(rdpRdg* rdg)
{
	if (!rdg)
		return;

	freerdp_tls_free(rdg->tlsOut);
	freerdp_tls_free(rdg->tlsIn);
	http_context_free(rdg->http);
	credssp_auth_free(rdg->auth);

	if (!rdg->attached)
		BIO_free_all(rdg->frontBio);

	DeleteCriticalSection(&rdg->writeSection);

	smartcardCertInfo_Free(rdg->smartcard);

	websocket_context_free(rdg->transferEncoding.websocket);
	Stream_Free(rdg->nextControlPayload, TRUE);
	rdg_clear_udp_channel_info(rdg);

	free(rdg);
}

BOOL rdg_detach_for_redirect(rdpRdg* rdg)
{
	if (!rdg)
		return FALSE;

	/* The tunnel must be between packets: a partially read header, control payload or data
	 * length cannot be resumed once the channel is replaced. An unread data payload is fine, it
	 * is old channel data and is discarded by rdg_reopen_channel. A partially read websocket
	 * frame is fine too, the websocket context carries on with it. But nothing can be sent once
	 * a websocket close frame went out. */
	const BOOL websocketClosing = rdg->transferEncoding.isWebsocketTransport &&
	                              websocket_context_is_closing(rdg->transferEncoding.websocket);
	if (!rdg->attached || !rdg->frontBio || websocketClosing ||
	    (rdg->state != RDG_CLIENT_STATE_OPENED) || rdg->nextHeaderLengthRead ||
	    rdg->nextControlPayload || rdg->nextControlPayloadDiscardCount || rdg->nextDataLengthRead ||
	    rdg->closeResponsePending)
	{
		WLog_Print(rdg->log, WLOG_INFO,
		           "[RDG-REUSE] Cannot detach tunnel: attached=%d frontBioPresent=%d websocket=%d "
		           "websocketClosing=%d "
		           "state=%d expectedState=%d remainingPayloadBytes=%u bufferedHeaderBytes=%zu "
		           "bufferedControlPayload=%d discardedControlBytes=%zu "
		           "bufferedDataLengthBytes=%zu closeResponsePending=%d",
		           (int)rdg->attached, rdg->frontBio != nullptr,
		           (int)rdg->transferEncoding.isWebsocketTransport, (int)websocketClosing,
		           (int)rdg->state, (int)RDG_CLIENT_STATE_OPENED,
		           (unsigned int)rdg->packetRemainingCount, rdg->nextHeaderLengthRead,
		           rdg->nextControlPayload != nullptr, rdg->nextControlPayloadDiscardCount,
		           rdg->nextDataLengthRead, (int)rdg->closeResponsePending);
		return FALSE;
	}

	/* The old transport still owns this BIO, possibly under session TLS.
	 * Its destruction does not own or free rdg, or the two outer HTTPS streams. */
	rdg->frontBio = nullptr;
	rdg->attached = FALSE;
	return TRUE;
}

WINPR_ATTR_NODISCARD
static BOOL rdg_send_redirect_close(rdpRdg* rdg)
{
	BYTE buf[12] = WINPR_C_ARRAY_INIT;
	const UINT32 bsize = sizeof(buf);
	wStream s = WINPR_C_ARRAY_INIT;
	Stream_StaticInit(&s, buf, sizeof(buf));
	Stream_Write_UINT16(&s, PKT_TYPE_CLOSE_CHANNEL);
	Stream_Write_UINT16(&s, 0);
	Stream_Write_UINT32(&s, bsize);
	Stream_Write_UINT32(&s, 0);
	Stream_SealLength(&s);
	return rdg_write_packet(rdg, &s);
}

WINPR_ATTR_NODISCARD
static BOOL rdg_discard_redirect_payload(rdpRdg* rdg)
{
	if (!rdg->packetRemainingCount)
		return TRUE;

	WLog_Print(rdg->log, WLOG_INFO, "[RDG-REUSE] Discarding %u unread bytes from the old channel",
	           (unsigned int)rdg->packetRemainingCount);
	BYTE buffer[1024];
	wStream discard = WINPR_C_ARRAY_INIT;
	Stream_StaticInit(&discard, buffer, sizeof(buffer));
	while (rdg->packetRemainingCount)
	{
		const UINT16 count = (UINT16)MIN(sizeof(buffer), rdg->packetRemainingCount);
		if (!rdg_read_all_until(rdg->context, rdg->tlsOut, &discard, count, &rdg->transferEncoding,
		                        rdg->redirectDeadline))
			return FALSE;
		rdg->packetRemainingCount -= count;
	}
	return TRUE;
}

WINPR_ATTR_NODISCARD
static BOOL rdg_wait_for_redirect_channel(rdpRdg* rdg, BOOL closing, UINT64 deadline)
{
	while (rdg_redirect_continue(rdg))
	{
		wStream* s = rdg_receive_packet_until(rdg, deadline);
		if (!s)
			return FALSE;
		if (!rdg_redirect_continue(rdg))
		{
			Stream_Free(s, TRUE);
			return FALSE;
		}

		UINT16 type = 0;
		UINT32 code = 0;
		BOOL done = FALSE;
		BOOL ok = TRUE;
		Stream_ResetPosition(s);
		Stream_Read_UINT16(s, type);
		Stream_Seek(s, 6);
		switch (type)
		{
			case PKT_TYPE_CLOSE_CHANNEL_RESPONSE:
				ok = closing && rdg->closeResponsePending &&
				     Stream_CheckAndLogRequiredLengthWLog(rdg->log, s, 4);
				if (ok)
				{
					Stream_Read_UINT32(s, code);
					ok = (code == 0);
					if (!ok)
						freerdp_set_last_error_log(rdg->context, code);
					else
					{
						rdg->closeResponsePending = FALSE;
						rdg->channelClosed = TRUE;
					}
					done = TRUE;
				}
				break;
			case PKT_TYPE_CLOSE_CHANNEL:
				/* A simultaneous server close must be acknowledged, but does not
				 * consume the outstanding response to our own close request. */
				ok = rdg_process_close_packet(rdg, s) && rdg->channelClosed;
				if (!closing)
					ok = FALSE;
				break;
			case PKT_TYPE_CHANNEL_RESPONSE:
				ok = !closing && rdg_process_channel_response(rdg, s);
				done = TRUE;
				break;
			case PKT_TYPE_KEEPALIVE:
				ok = rdg_process_keep_alive_packet(rdg);
				break;
			case PKT_TYPE_SERVICE_MESSAGE:
				ok = rdg_process_service_message(rdg, s);
				break;
			case PKT_TYPE_DATA:
				/* As required by MS-TSGU 3.7.5.4, discard data for the closing channel. */
				ok = closing;
				break;
			default:
				ok = FALSE;
				break;
		}

		WLog_Print(rdg->log, WLOG_DEBUG, "[RDG-REUSE] %s: %s (ok=%d, code=0x%08" PRIx32 ")",
		           closing ? "close" : "open", rdg_pkt_type_to_string(type), ok, code);
		Stream_Free(s, TRUE);
		if (!ok || done)
			return ok;
	}
	return FALSE;
}

BOOL rdg_reopen_channel(rdpRdg* rdg)
{
	BOOL status = FALSE;
	WINPR_ASSERT(rdg);
	WINPR_ASSERT(!rdg->frontBio && !rdg->attached);
	const UINT32 timeout =
	    freerdp_settings_get_uint32(rdg->context->settings, FreeRDP_GatewayResponseTimeout);
	if (timeout == 0)
	{
		WLog_Print(rdg->log, WLOG_ERROR, "[RDG-REUSE] GatewayResponseTimeout must be positive");
		goto out;
	}

	/* A fresh session TLS BIO will be built over the new channel. Keep the
	 * authorized gateway tunnel (and HTTP framing state) intact. */
	WLog_Print(rdg->log, WLOG_INFO, "[RDG-REUSE] Reusing authorized HTTP gateway tunnel");
	rdg->redirectDeadline = GetTickCount64() + timeout;
	if (!rdg_redirect_continue(rdg))
		goto out;
	if (!rdg->channelClosed)
	{
		rdg->closeResponsePending = TRUE;
		if (!rdg_send_redirect_close(rdg))
		{
			WLog_Print(rdg->log, WLOG_ERROR, "[RDG-REUSE] Failed to write/drain close request");
			goto out;
		}
	}

	/* The RDP redirect may end inside a gateway DATA packet. Its unread payload is
	 * old channel data, not a new header. Drain it within the close phase budget. */
	if (!rdg_discard_redirect_payload(rdg))
	{
		const BOOL timely = rdg_redirect_continue(rdg);
		WLog_Print(rdg->log, WLOG_ERROR, "[RDG-REUSE] Old channel payload drain failed: %s",
		           timely ? "read error or disconnect" : "timeout or cancellation");
		goto out;
	}
	if (rdg->closeResponsePending)
	{
		if (!rdg_wait_for_redirect_channel(rdg, TRUE, rdg->redirectDeadline))
		{
			const BOOL timely = rdg_redirect_continue(rdg);
			WLog_Print(rdg->log, WLOG_ERROR, "[RDG-REUSE] Close response failed: %s",
			           timely ? "disconnect or unexpected packet" : "timeout or cancellation");
			goto out;
		}
	}

	/* Each phase uses the configured gateway response budget, including writes.
	 * TcpConnectTimeout applies only to creating TCP sockets, not these responses. */
	rdg_clear_udp_channel_info(rdg);
	rdg->redirectDeadline = GetTickCount64() + timeout;
	if (!rdg_send_channel_create(rdg))
	{
		WLog_Print(rdg->log, WLOG_ERROR,
		           "[RDG-REUSE] Failed to write/drain channel create request");
		goto out;
	}
	if (!rdg_wait_for_redirect_channel(rdg, FALSE, rdg->redirectDeadline))
	{
		const BOOL timely = rdg_redirect_continue(rdg);
		WLog_Print(rdg->log, WLOG_ERROR, "[RDG-REUSE] Channel response failed: %s",
		           timely ? "gateway result, disconnect or unexpected packet"
		                  : "timeout or cancellation");
		goto out;
	}

	rdg->frontBio = BIO_new(BIO_s_rdg());
	if (!rdg->frontBio)
		goto out;
	BIO_set_data(rdg->frontBio, rdg);
	WLog_Print(rdg->log, WLOG_INFO, "[RDG-REUSE] Opened redirected channel");
	status = TRUE;
out:
	rdg->redirectDeadline = 0;
	if (!status)
		freerdp_set_last_error_if_not(rdg->context, FREERDP_ERROR_CONNECT_TRANSPORT_FAILED);
	return status;
}

BIO* rdg_get_front_bio_and_take_ownership(rdpRdg* rdg)
{
	if (!rdg)
		return nullptr;

	rdg->attached = TRUE;
	return rdg->frontBio;
}

WINPR_ATTR_NODISCARD
static BOOL rdg_resolve_udp_address(rdpRdg* rdg, UINT16 udpPort, struct sockaddr_storage* address,
                                    size_t* length)
{
	WINPR_ASSERT(rdg);
	WINPR_ASSERT(address);
	WINPR_ASSERT(length);

	int sockfd = -1;
	if (rdg->tlsOut && rdg->tlsOut->underlying &&
	    (BIO_get_fd(rdg->tlsOut->underlying, &sockfd) >= 0) && (sockfd >= 0))
	{
		socklen_t len = WINPR_ASSERTING_INT_CAST(socklen_t, sizeof(*address));
		if (getpeername(sockfd, (struct sockaddr*)address, &len) == 0)
		{
			if (address->ss_family == AF_INET)
			{
				struct sockaddr_in* in4 = (struct sockaddr_in*)address;
				in4->sin_port = htons(udpPort);
				*length = sizeof(*in4);
				return TRUE;
			}
			if (address->ss_family == AF_INET6)
			{
				struct sockaddr_in6* in6 = (struct sockaddr_in6*)address;
				in6->sin6_port = htons(udpPort);
				*length = sizeof(*in6);
				return TRUE;
			}
		}
	}

	const char* hostname =
	    freerdp_settings_get_string(rdg->context->settings, FreeRDP_GatewayHostname);
	if (!hostname)
		return FALSE;

	char portStr[16] = WINPR_C_ARRAY_INIT;
	(void)_snprintf(portStr, sizeof(portStr), "%" PRIu16, udpPort);

	struct addrinfo hints = WINPR_C_ARRAY_INIT;
	hints.ai_family = AF_UNSPEC;
	hints.ai_socktype = SOCK_DGRAM;
	struct addrinfo* result = nullptr;
	if ((getaddrinfo(hostname, portStr, &hints, &result) != 0) || !result)
		return FALSE;

	BOOL rc = FALSE;
	if (result->ai_addrlen <= sizeof(*address))
	{
		memcpy(address, result->ai_addr, result->ai_addrlen);
		*length = result->ai_addrlen;
		rc = TRUE;
	}
	freeaddrinfo(result);
	return rc;
}

BOOL rdg_get_udp_info(rdpRdg* rdg, rdpGatewayUdpInfo* info)
{
	WINPR_ASSERT(info);
	const rdpGatewayUdpInfo empty = WINPR_C_ARRAY_INIT;
	*info = empty;

	if (!rdg || !rdg->context || !rdg->context->settings)
		return FALSE;
	if ((rdg->state != RDG_CLIENT_STATE_OPENED) || !rdg->udpSupported || (rdg->udpPort == 0) ||
	    !rdg->udpAuthnCookie || (rdg->udpAuthnCookieLength == 0))
		return FALSE;
	if (!rdg->tlsOut || !rdg->tlsOut->PublicKey || (rdg->tlsOut->PublicKeyLength == 0))
		return FALSE;

	if (!rdg_resolve_udp_address(rdg, rdg->udpPort, &info->address, &info->addressLength))
	{
		WLog_Print(rdg->log, WLOG_WARN, "unable to determine RD Gateway UDP address");
		return FALSE;
	}

	const rdpSettings* settings = rdg->context->settings;
	info->udpPort = rdg->udpPort;
	info->targetPort =
	    WINPR_ASSERTING_INT_CAST(UINT16, freerdp_settings_get_uint32(settings, FreeRDP_ServerPort));
	info->gatewayHostname = freerdp_settings_get_string(settings, FreeRDP_GatewayHostname);
	info->gatewayPublicKey = rdg->tlsOut->PublicKey;
	info->gatewayPublicKeyLength = rdg->tlsOut->PublicKeyLength;
	info->authnCookie = rdg->udpAuthnCookie;
	info->authnCookieLength = rdg->udpAuthnCookieLength;
	info->tlsSecLevel = freerdp_settings_get_uint32(settings, FreeRDP_TlsSecLevel);
	info->hasCorrelationId = rdg->hasCorrelationId;
	if (rdg->hasCorrelationId)
		memcpy(info->correlationId, rdg->correlationId, sizeof(info->correlationId));
	return TRUE;
}
