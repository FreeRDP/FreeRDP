/**
 * FreeRDP: A Remote Desktop Protocol Implementation
 * STUN (RFC 8489) and TURN (RFC 8656) message encoding, for ICE (RFC 8445)
 *
 * Copyright 2026 FreeRDP contributors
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

/*
 * Only what an ICE agent with a TURN client needs. Messages are written into a wStream that
 * holds the one message from offset 0. No I/O here.
 */

#include <freerdp/config.h>

#include <string.h>

#include <winpr/assert.h>
#include <winpr/crypto.h>
#include <winpr/string.h>

#if !defined(_WIN32)
#include <sys/socket.h>
#include <netinet/in.h>
#endif

#include "stun.h"

#define STUN_FINGERPRINT_XOR 0x5354554Eu

static UINT16 read_be16(const BYTE* p)
{
	return (UINT16)((p[0] << 8) | p[1]);
}

static UINT32 read_be32(const BYTE* p)
{
	return ((UINT32)p[0] << 24) | ((UINT32)p[1] << 16) | ((UINT32)p[2] << 8) | (UINT32)p[3];
}

static void write_be16(BYTE* p, UINT16 v)
{
	p[0] = (BYTE)(v >> 8);
	p[1] = (BYTE)(v & 0xFF);
}

UINT32 stun_crc32(const BYTE* data, size_t length)
{
	WINPR_ASSERT(data || (length == 0));

	UINT32 crc = 0xFFFFFFFFu;
	for (size_t i = 0; i < length; i++)
	{
		crc ^= data[i];
		for (int bit = 0; bit < 8; bit++)
			crc = (crc >> 1) ^ (0xEDB88320u & (0u - (crc & 1u)));
	}
	return ~crc;
}

BOOL stun_new_tid(BYTE tid[STUN_TID_LENGTH])
{
	WINPR_ASSERT(tid);
	return winpr_RAND(tid, STUN_TID_LENGTH) >= 0;
}

BOOL stun_long_term_key(const char* username, const char* realm, const char* password,
                        BYTE key[TURN_LONG_TERM_KEY_LENGTH])
{
	WINPR_ASSERT(username);
	WINPR_ASSERT(realm);
	WINPR_ASSERT(password);
	WINPR_ASSERT(key);

	char* input = nullptr;
	size_t length = 0;
	if (winpr_asprintf(&input, &length, "%s:%s:%s", username, realm, password) < 0)
		return FALSE;
	const BOOL rc = winpr_Digest(WINPR_MD_MD5, input, length, key, TURN_LONG_TERM_KEY_LENGTH);
	memset(input, 0, length);
	free(input);
	return rc;
}

/* ---- writing ---------------------------------------------------------------------------- */

BOOL stun_write_header(wStream* s, UINT16 type, const BYTE tid[STUN_TID_LENGTH])
{
	WINPR_ASSERT(s);
	WINPR_ASSERT(tid);

	if (Stream_GetPosition(s) != 0)
		return FALSE;
	if (!Stream_EnsureRemainingCapacity(s, STUN_HEADER_LENGTH))
		return FALSE;
	Stream_Write_UINT16_BE(s, type);
	Stream_Write_UINT16_BE(s, 0); /* length, set at the end */
	Stream_Write_UINT32_BE(s, STUN_MAGIC_COOKIE);
	Stream_Write(s, tid, STUN_TID_LENGTH);
	return TRUE;
}

BOOL stun_write_attr(wStream* s, UINT16 type, const void* value, size_t length)
{
	WINPR_ASSERT(s);
	WINPR_ASSERT(value || (length == 0));

	if (length > UINT16_MAX - 3)
		return FALSE;
	const size_t padded = (length + 3) & ~(size_t)3;
	if (!Stream_EnsureRemainingCapacity(s, 4 + padded))
		return FALSE;
	Stream_Write_UINT16_BE(s, type);
	Stream_Write_UINT16_BE(s, (UINT16)length);
	Stream_Write(s, value, length);
	Stream_Zero(s, padded - length);
	return TRUE;
}

BOOL stun_write_attr_u32(wStream* s, UINT16 type, UINT32 value)
{
	BYTE v[4] = { (BYTE)(value >> 24), (BYTE)(value >> 16), (BYTE)(value >> 8), (BYTE)value };
	return stun_write_attr(s, type, v, sizeof(v));
}

BOOL stun_write_attr_u64(wStream* s, UINT16 type, UINT64 value)
{
	BYTE v[8] = WINPR_C_ARRAY_INIT;
	for (size_t i = 0; i < sizeof(v); i++)
		v[i] = (BYTE)(value >> (56 - 8 * i));
	return stun_write_attr(s, type, v, sizeof(v));
}

BOOL stun_write_xor_address(wStream* s, UINT16 type, const struct sockaddr* addr)
{
	WINPR_ASSERT(s);
	WINPR_ASSERT(addr);

	if (Stream_GetPosition(s) < STUN_HEADER_LENGTH)
		return FALSE;
	const BYTE* header = Stream_Buffer(s);
	BYTE value[20] = WINPR_C_ARRAY_INIT;
	size_t length = 0;

	if (addr->sa_family == AF_INET)
	{
		const struct sockaddr_in* in = (const struct sockaddr_in*)addr;
		const BYTE* port = (const BYTE*)&in->sin_port; /* network order */
		const BYTE* ip = (const BYTE*)&in->sin_addr;
		value[1] = 0x01;
		value[2] = port[0] ^ header[4];
		value[3] = port[1] ^ header[5];
		for (size_t i = 0; i < 4; i++)
			value[4 + i] = ip[i] ^ header[4 + i];
		length = 8;
	}
	else if (addr->sa_family == AF_INET6)
	{
		const struct sockaddr_in6* in6 = (const struct sockaddr_in6*)addr;
		const BYTE* port = (const BYTE*)&in6->sin6_port;
		const BYTE* ip = (const BYTE*)&in6->sin6_addr;
		value[1] = 0x02;
		value[2] = port[0] ^ header[4];
		value[3] = port[1] ^ header[5];
		for (size_t i = 0; i < 16; i++)
			value[4 + i] = ip[i] ^ header[4 + i]; /* magic cookie, then transaction id */
		length = 20;
	}
	else
		return FALSE;

	return stun_write_attr(s, type, value, length);
}

static BOOL stun_set_length(wStream* s, size_t bodyLength)
{
	if ((bodyLength > UINT16_MAX) || (Stream_GetPosition(s) < STUN_HEADER_LENGTH))
		return FALSE;
	write_be16(Stream_Buffer(s) + 2, (UINT16)bodyLength);
	return TRUE;
}

static BOOL stun_hmac(const BYTE* key, size_t keyLength, const BYTE* header, const BYTE* body,
                      size_t bodyLength, BYTE out[STUN_INTEGRITY_LENGTH])
{
	BOOL rc = FALSE;
	WINPR_HMAC_CTX* hmac = winpr_HMAC_New();
	if (!hmac)
		return FALSE;
	if (winpr_HMAC_Init(hmac, WINPR_MD_SHA1, key, keyLength) &&
	    winpr_HMAC_Update(hmac, header, STUN_HEADER_LENGTH) &&
	    winpr_HMAC_Update(hmac, body, bodyLength) &&
	    winpr_HMAC_Final(hmac, out, STUN_INTEGRITY_LENGTH))
		rc = TRUE;
	winpr_HMAC_Free(hmac);
	return rc;
}

BOOL stun_write_integrity(wStream* s, const BYTE* key, size_t keyLength)
{
	WINPR_ASSERT(s);
	WINPR_ASSERT(key);

	const size_t pos = Stream_GetPosition(s);
	/* the length covers MESSAGE-INTEGRITY itself, not what follows it */
	if (!stun_set_length(s, pos - STUN_HEADER_LENGTH + 4 + STUN_INTEGRITY_LENGTH))
		return FALSE;

	BYTE mac[STUN_INTEGRITY_LENGTH] = WINPR_C_ARRAY_INIT;
	const BYTE* buffer = Stream_Buffer(s);
	if (!stun_hmac(key, keyLength, buffer, buffer + STUN_HEADER_LENGTH, pos - STUN_HEADER_LENGTH,
	               mac))
		return FALSE;
	return stun_write_attr(s, STUN_ATTR_MESSAGE_INTEGRITY, mac, sizeof(mac));
}

BOOL stun_write_fingerprint(wStream* s)
{
	WINPR_ASSERT(s);

	const size_t pos = Stream_GetPosition(s);
	if (!stun_set_length(s, pos - STUN_HEADER_LENGTH + 8))
		return FALSE;
	const UINT32 crc = stun_crc32(Stream_Buffer(s), pos) ^ STUN_FINGERPRINT_XOR;
	return stun_write_attr_u32(s, STUN_ATTR_FINGERPRINT, crc);
}

BOOL stun_write_end(wStream* s)
{
	WINPR_ASSERT(s);
	return stun_set_length(s, Stream_GetPosition(s) - STUN_HEADER_LENGTH);
}

BOOL turn_write_channel_data(wStream* s, UINT16 channel, const BYTE* data, size_t length)
{
	WINPR_ASSERT(s);
	WINPR_ASSERT(data || (length == 0));

	if ((channel < TURN_CHANNEL_MIN) || (channel > TURN_CHANNEL_MAX) || (length > UINT16_MAX))
		return FALSE;
	const size_t padded = (length + 3) & ~(size_t)3;
	if (!Stream_EnsureRemainingCapacity(s, TURN_CHANNEL_DATA_HEADER + padded))
		return FALSE;
	Stream_Write_UINT16_BE(s, channel);
	Stream_Write_UINT16_BE(s, (UINT16)length);
	Stream_Write(s, data, length);
	Stream_Zero(s, padded - length);
	return TRUE;
}

BOOL stun_write_error_code(wStream* s, UINT16 code, const char* reason)
{
	WINPR_ASSERT(s);
	WINPR_ASSERT(reason);

	BYTE value[4 + 128] = WINPR_C_ARRAY_INIT;
	const size_t reasonLength = strnlen(reason, sizeof(value) - 4);
	if ((code < 300) || (code > 699))
		return FALSE;
	value[2] = (BYTE)(code / 100);
	value[3] = (BYTE)(code % 100);
	memcpy(&value[4], reason, reasonLength);
	return stun_write_attr(s, STUN_ATTR_ERROR_CODE, value, 4 + reasonLength);
}

BOOL stun_write_unknown_attrs(wStream* s, const UINT16* types, size_t count)
{
	WINPR_ASSERT(s);
	WINPR_ASSERT(types || (count == 0));

	BYTE value[2 * 32] = WINPR_C_ARRAY_INIT;
	if (count > ARRAYSIZE(value) / 2)
		count = ARRAYSIZE(value) / 2;
	for (size_t i = 0; i < count; i++)
		write_be16(&value[2 * i], types[i]);
	return stun_write_attr(s, STUN_ATTR_UNKNOWN_ATTRIBUTES, value, 2 * count);
}

/* ---- reading ---------------------------------------------------------------------------- */

BOOL stun_is_message(const BYTE* data, size_t length)
{
	if (!data || (length < STUN_HEADER_LENGTH))
		return FALSE;
	if ((data[0] & 0xC0) != 0)
		return FALSE;
	if (read_be32(data + 4) != STUN_MAGIC_COOKIE)
		return FALSE;
	const UINT16 bodyLength = read_be16(data + 2);
	return ((bodyLength % 4) == 0) && (STUN_HEADER_LENGTH + (size_t)bodyLength <= length);
}

BOOL turn_read_channel_data(const BYTE* data, size_t length, UINT16* channel, const BYTE** payload,
                            size_t* payloadLength)
{
	WINPR_ASSERT(channel);
	WINPR_ASSERT(payload);
	WINPR_ASSERT(payloadLength);

	if (!data || (length < TURN_CHANNEL_DATA_HEADER))
		return FALSE;
	const UINT16 ch = read_be16(data);
	if ((ch < TURN_CHANNEL_MIN) || (ch > TURN_CHANNEL_MAX))
		return FALSE;
	const UINT16 len = read_be16(data + 2);
	if ((size_t)len > length - TURN_CHANNEL_DATA_HEADER)
		return FALSE;
	*channel = ch;
	*payload = data + TURN_CHANNEL_DATA_HEADER;
	*payloadLength = len;
	return TRUE;
}

BOOL stun_parse(rdpStunMessage* msg, const BYTE* data, size_t length)
{
	WINPR_ASSERT(msg);

	if (!stun_is_message(data, length))
		return FALSE;

	const size_t total = STUN_HEADER_LENGTH + read_be16(data + 2);
	for (size_t pos = STUN_HEADER_LENGTH; pos < total;)
	{
		if (total - pos < 4)
			return FALSE;
		const size_t attrLength = read_be16(data + pos + 2);
		const size_t padded = (attrLength + 3) & ~(size_t)3;
		if (padded > total - pos - 4)
			return FALSE;
		pos += 4 + padded;
	}

	msg->type = read_be16(data);
	memcpy(msg->tid, data + 8, STUN_TID_LENGTH);
	msg->data = data;
	msg->length = total;
	return TRUE;
}

/* Offset of the attribute header, 0 if not found. */
static size_t stun_find_attr_offset(const rdpStunMessage* msg, UINT16 type)
{
	WINPR_ASSERT(msg);
	WINPR_ASSERT(msg->data);

	const BYTE* data = msg->data;
	BOOL afterIntegrity = FALSE;
	for (size_t pos = STUN_HEADER_LENGTH; pos + 4 <= msg->length;)
	{
		const UINT16 attrType = read_be16(data + pos);
		const size_t attrLength = read_be16(data + pos + 2);
		if (attrType == type)
		{
			if (!afterIntegrity || (type == STUN_ATTR_FINGERPRINT))
				return pos;
		}
		if (attrType == STUN_ATTR_MESSAGE_INTEGRITY)
			afterIntegrity = TRUE;
		pos += 4 + ((attrLength + 3) & ~(size_t)3);
	}
	return 0;
}

const BYTE* stun_find_attr(const rdpStunMessage* msg, UINT16 type, UINT16* length)
{
	WINPR_ASSERT(length);
	const size_t pos = stun_find_attr_offset(msg, type);
	if (pos == 0)
		return nullptr;
	*length = read_be16(msg->data + pos + 2);
	return msg->data + pos + 4;
}

BOOL stun_get_attr_u32(const rdpStunMessage* msg, UINT16 type, UINT32* value)
{
	WINPR_ASSERT(value);
	UINT16 length = 0;
	const BYTE* p = stun_find_attr(msg, type, &length);
	if (!p || (length != 4))
		return FALSE;
	*value = read_be32(p);
	return TRUE;
}

BOOL stun_get_address(const rdpStunMessage* msg, UINT16 type, struct sockaddr_storage* addr,
                      size_t* addrLength)
{
	WINPR_ASSERT(msg);
	WINPR_ASSERT(addr);
	WINPR_ASSERT(addrLength);

	UINT16 length = 0;
	const BYTE* p = stun_find_attr(msg, type, &length);
	if (!p || (length < 8))
		return FALSE;

	const BOOL xored = (type != STUN_ATTR_MAPPED_ADDRESS) && (type != STUN_ATTR_ALTERNATE_SERVER);
	BYTE mask[16] = WINPR_C_ARRAY_INIT;
	if (xored)
	{
		memcpy(mask, msg->data + 4, 4);
		memcpy(mask + 4, msg->tid, STUN_TID_LENGTH);
	}

	memset(addr, 0, sizeof(*addr));
	if ((p[1] == 0x01) && (length == 8))
	{
		struct sockaddr_in* in = (struct sockaddr_in*)addr;
		BYTE* port = (BYTE*)&in->sin_port;
		BYTE* ip = (BYTE*)&in->sin_addr;
		in->sin_family = AF_INET;
		port[0] = p[2] ^ mask[0];
		port[1] = p[3] ^ mask[1];
		for (size_t i = 0; i < 4; i++)
			ip[i] = p[4 + i] ^ mask[i];
		*addrLength = sizeof(*in);
		return TRUE;
	}
	if ((p[1] == 0x02) && (length == 20))
	{
		struct sockaddr_in6* in6 = (struct sockaddr_in6*)addr;
		BYTE* port = (BYTE*)&in6->sin6_port;
		BYTE* ip = (BYTE*)&in6->sin6_addr;
		in6->sin6_family = AF_INET6;
		port[0] = p[2] ^ mask[0];
		port[1] = p[3] ^ mask[1];
		for (size_t i = 0; i < 16; i++)
			ip[i] = p[4 + i] ^ mask[i];
		*addrLength = sizeof(*in6);
		return TRUE;
	}
	return FALSE;
}

BOOL stun_get_error_code(const rdpStunMessage* msg, UINT16* code)
{
	WINPR_ASSERT(code);
	UINT16 length = 0;
	const BYTE* p = stun_find_attr(msg, STUN_ATTR_ERROR_CODE, &length);
	if (!p || (length < 4))
		return FALSE;
	const BYTE cls = p[2] & 0x07;
	if ((cls < 3) || (cls > 6) || (p[3] > 99))
		return FALSE;
	*code = (UINT16)(cls * 100 + p[3]);
	return TRUE;
}

WINPR_ATTR_NODISCARD
static BOOL stun_attr_known(UINT16 type)
{
	static const UINT16 known[] = {
		STUN_ATTR_MAPPED_ADDRESS,
		STUN_ATTR_USERNAME,
		STUN_ATTR_MESSAGE_INTEGRITY,
		STUN_ATTR_ERROR_CODE,
		STUN_ATTR_UNKNOWN_ATTRIBUTES,
		STUN_ATTR_CHANNEL_NUMBER,
		STUN_ATTR_LIFETIME,
		STUN_ATTR_XOR_PEER_ADDRESS,
		STUN_ATTR_DATA,
		STUN_ATTR_REALM,
		STUN_ATTR_NONCE,
		STUN_ATTR_XOR_RELAYED_ADDRESS,
		STUN_ATTR_REQUESTED_TRANSPORT,
		STUN_ATTR_XOR_MAPPED_ADDRESS,
		STUN_ATTR_PRIORITY,
		STUN_ATTR_USE_CANDIDATE,
	};
	for (size_t i = 0; i < ARRAYSIZE(known); i++)
	{
		if (known[i] == type)
			return TRUE;
	}
	return FALSE;
}

size_t stun_unknown_attrs(const rdpStunMessage* msg, UINT16* types, size_t max)
{
	WINPR_ASSERT(msg);
	WINPR_ASSERT(msg->data);
	WINPR_ASSERT(types || (max == 0));

	const BYTE* data = msg->data;
	size_t count = 0;
	for (size_t pos = STUN_HEADER_LENGTH; pos + 4 <= msg->length;)
	{
		const UINT16 attrType = read_be16(data + pos);
		const size_t attrLength = read_be16(data + pos + 2);
		if (attrType == STUN_ATTR_MESSAGE_INTEGRITY)
			break;
		pos += 4 + ((attrLength + 3) & ~(size_t)3);
		if ((attrType >= 0x8000) || stun_attr_known(attrType))
			continue;

		BOOL seen = FALSE;
		for (size_t i = 0; (i < count) && (i < max); i++)
			seen = seen || (types[i] == attrType);
		if (seen)
			continue;
		if (count < max)
			types[count] = attrType;
		count++;
	}
	return count;
}

BOOL stun_check_integrity(const rdpStunMessage* msg, const BYTE* key, size_t keyLength)
{
	WINPR_ASSERT(msg);
	WINPR_ASSERT(key);

	const size_t pos = stun_find_attr_offset(msg, STUN_ATTR_MESSAGE_INTEGRITY);
	if ((pos == 0) || (read_be16(msg->data + pos + 2) != STUN_INTEGRITY_LENGTH))
		return FALSE;

	/* The HMAC covers the message up to MESSAGE-INTEGRITY, with the header length counting
	 * up to and including MESSAGE-INTEGRITY. */
	BYTE header[STUN_HEADER_LENGTH] = WINPR_C_ARRAY_INIT;
	memcpy(header, msg->data, sizeof(header));
	write_be16(header + 2, (UINT16)(pos - STUN_HEADER_LENGTH + 4 + STUN_INTEGRITY_LENGTH));

	BYTE mac[STUN_INTEGRITY_LENGTH] = WINPR_C_ARRAY_INIT;
	if (!stun_hmac(key, keyLength, header, msg->data + STUN_HEADER_LENGTH, pos - STUN_HEADER_LENGTH,
	               mac))
		return FALSE;

	BYTE diff = 0;
	for (size_t i = 0; i < sizeof(mac); i++)
		diff |= mac[i] ^ msg->data[pos + 4 + i];
	return diff == 0;
}

BOOL stun_check_fingerprint(const rdpStunMessage* msg)
{
	WINPR_ASSERT(msg);

	/* FINGERPRINT has to be the last attribute */
	if (msg->length < STUN_HEADER_LENGTH + 8)
		return FALSE;
	const size_t pos = msg->length - 8;
	if ((read_be16(msg->data + pos) != STUN_ATTR_FINGERPRINT) ||
	    (read_be16(msg->data + pos + 2) != 4))
		return FALSE;
	const UINT32 crc = stun_crc32(msg->data, pos) ^ STUN_FINGERPRINT_XOR;
	return crc == read_be32(msg->data + pos + 4);
}
