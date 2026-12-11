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

#ifndef FREERDP_LIB_CORE_STUN_H
#define FREERDP_LIB_CORE_STUN_H

#include <winpr/wtypes.h>
#include <winpr/stream.h>
#include <winpr/winsock.h>

#include <freerdp/api.h>

#define STUN_HEADER_LENGTH 20
#define STUN_MAGIC_COOKIE 0x2112A442u
#define STUN_TID_LENGTH 12

/* Message types: method | class */
#define STUN_BINDING_REQUEST 0x0001
#define STUN_BINDING_INDICATION 0x0011
#define STUN_BINDING_SUCCESS 0x0101
#define STUN_BINDING_ERROR 0x0111
#define TURN_ALLOCATE_REQUEST 0x0003
#define TURN_ALLOCATE_SUCCESS 0x0103
#define TURN_ALLOCATE_ERROR 0x0113
#define TURN_REFRESH_REQUEST 0x0004
#define TURN_REFRESH_SUCCESS 0x0104
#define TURN_REFRESH_ERROR 0x0114
#define TURN_SEND_INDICATION 0x0016
#define TURN_DATA_INDICATION 0x0017
#define TURN_CREATE_PERMISSION_REQUEST 0x0008
#define TURN_CREATE_PERMISSION_SUCCESS 0x0108
#define TURN_CREATE_PERMISSION_ERROR 0x0118
#define TURN_CHANNEL_BIND_REQUEST 0x0009
#define TURN_CHANNEL_BIND_SUCCESS 0x0109
#define TURN_CHANNEL_BIND_ERROR 0x0119

#define STUN_CLASS_MASK 0x0110
#define STUN_CLASS_REQUEST 0x0000
#define STUN_CLASS_INDICATION 0x0010
#define STUN_CLASS_SUCCESS 0x0100
#define STUN_CLASS_ERROR 0x0110

/* Attributes */
#define STUN_ATTR_MAPPED_ADDRESS 0x0001
#define STUN_ATTR_USERNAME 0x0006
#define STUN_ATTR_MESSAGE_INTEGRITY 0x0008
#define STUN_ATTR_ERROR_CODE 0x0009
#define STUN_ATTR_UNKNOWN_ATTRIBUTES 0x000A
#define STUN_ATTR_CHANNEL_NUMBER 0x000C
#define STUN_ATTR_LIFETIME 0x000D
#define STUN_ATTR_XOR_PEER_ADDRESS 0x0012
#define STUN_ATTR_DATA 0x0013
#define STUN_ATTR_REALM 0x0014
#define STUN_ATTR_NONCE 0x0015
#define STUN_ATTR_XOR_RELAYED_ADDRESS 0x0016
#define STUN_ATTR_REQUESTED_TRANSPORT 0x0019
#define STUN_ATTR_XOR_MAPPED_ADDRESS 0x0020
#define STUN_ATTR_PRIORITY 0x0024
#define STUN_ATTR_USE_CANDIDATE 0x0025
#define STUN_ATTR_PASSWORD_ALGORITHMS 0x8002
#define STUN_ATTR_SOFTWARE 0x8022
#define STUN_ATTR_ALTERNATE_SERVER 0x8023
#define STUN_ATTR_FINGERPRINT 0x8028
#define STUN_ATTR_ICE_CONTROLLED 0x8029
#define STUN_ATTR_ICE_CONTROLLING 0x802A

#define STUN_INTEGRITY_LENGTH 20     /* HMAC-SHA1 */
#define TURN_LONG_TERM_KEY_LENGTH 16 /* MD5 */

/* TURN ChannelData (RFC 8656 12.4): 4 byte header, channel numbers 0x4000-0x4FFF */
#define TURN_CHANNEL_DATA_HEADER 4
#define TURN_CHANNEL_MIN 0x4000
#define TURN_CHANNEL_MAX 0x4FFF

/** A received message. Attribute pointers refer into the buffer passed to stun_parse(). */
typedef struct
{
	UINT16 type;
	BYTE tid[STUN_TID_LENGTH];
	const BYTE* data; /* the whole message */
	size_t length;    /* header + attributes */
} rdpStunMessage;

/* ---- writing ---------------------------------------------------------------------------- */

/** Starts a message. The length field is set by stun_write_end() / the integrity helpers. */
WINPR_ATTR_NODISCARD
FREERDP_LOCAL BOOL stun_write_header(wStream* s, UINT16 type, const BYTE tid[STUN_TID_LENGTH]);

/** Appends an attribute, zero padded to a multiple of 4. */
WINPR_ATTR_NODISCARD
FREERDP_LOCAL BOOL stun_write_attr(wStream* s, UINT16 type, const void* value, size_t length);

WINPR_ATTR_NODISCARD
FREERDP_LOCAL BOOL stun_write_attr_u32(wStream* s, UINT16 type, UINT32 value);

WINPR_ATTR_NODISCARD
FREERDP_LOCAL BOOL stun_write_attr_u64(wStream* s, UINT16 type, UINT64 value);

/** Appends an XOR-*-ADDRESS attribute; the transaction id comes from the header in s. */
WINPR_ATTR_NODISCARD
FREERDP_LOCAL BOOL stun_write_xor_address(wStream* s, UINT16 type, const struct sockaddr* addr);

/** Appends ERROR-CODE (RFC 8489 14.8) for code 300..699 with a reason phrase. */
WINPR_ATTR_NODISCARD
FREERDP_LOCAL BOOL stun_write_error_code(wStream* s, UINT16 code, const char* reason);

/** Appends UNKNOWN-ATTRIBUTES (RFC 8489 14.9) listing count attribute types. */
WINPR_ATTR_NODISCARD
FREERDP_LOCAL BOOL stun_write_unknown_attrs(wStream* s, const UINT16* types, size_t count);

/** Appends MESSAGE-INTEGRITY (HMAC-SHA1 over the message so far, RFC 8489 14.5). */
WINPR_ATTR_NODISCARD
FREERDP_LOCAL BOOL stun_write_integrity(wStream* s, const BYTE* key, size_t keyLength);

/** Appends FINGERPRINT (CRC-32 ^ 0x5354554E). Must be the last attribute. */
WINPR_ATTR_NODISCARD
FREERDP_LOCAL BOOL stun_write_fingerprint(wStream* s);

/** Sets the header length field from the stream position. */
WINPR_ATTR_NODISCARD
FREERDP_LOCAL BOOL stun_write_end(wStream* s);

/** Frames data as TURN ChannelData, padded to 4 bytes as required over UDP-less transports
 *  (padding is allowed over UDP too). */
WINPR_ATTR_NODISCARD
FREERDP_LOCAL BOOL turn_write_channel_data(wStream* s, UINT16 channel, const BYTE* data,
                                           size_t length);

/* ---- reading ---------------------------------------------------------------------------- */

/** TRUE if data looks like a STUN message: top two bits 0, magic cookie, length fits. */
WINPR_ATTR_NODISCARD
FREERDP_LOCAL BOOL stun_is_message(const BYTE* data, size_t length);

/** TRUE if data is TURN ChannelData; channel and payload are returned. */
WINPR_ATTR_NODISCARD
FREERDP_LOCAL BOOL turn_read_channel_data(const BYTE* data, size_t length, UINT16* channel,
                                          const BYTE** payload, size_t* payloadLength);

/** Parses the header and checks that the attributes are well framed. */
WINPR_ATTR_NODISCARD
FREERDP_LOCAL BOOL stun_parse(rdpStunMessage* msg, const BYTE* data, size_t length);

/** Finds the first attribute of a type before MESSAGE-INTEGRITY (later ones are ignored, except
 *  MESSAGE-INTEGRITY and FINGERPRINT themselves). */
WINPR_ATTR_NODISCARD
FREERDP_LOCAL const BYTE* stun_find_attr(const rdpStunMessage* msg, UINT16 type, UINT16* length);

WINPR_ATTR_NODISCARD
FREERDP_LOCAL BOOL stun_get_attr_u32(const rdpStunMessage* msg, UINT16 type, UINT32* value);

/** Reads an XOR-*-ADDRESS (or, for STUN_ATTR_MAPPED_ADDRESS / ALTERNATE_SERVER, a plain address).
 */
WINPR_ATTR_NODISCARD
FREERDP_LOCAL BOOL stun_get_address(const rdpStunMessage* msg, UINT16 type,
                                    struct sockaddr_storage* addr, size_t* addrLength);

/** ERROR-CODE as class * 100 + number, e.g. 401. FALSE if absent or out of range: the class
 *  is 3 to 6, the number below 100 (RFC 8489 14.8). */
WINPR_ATTR_NODISCARD
FREERDP_LOCAL BOOL stun_get_error_code(const rdpStunMessage* msg, UINT16* code);

/** RFC 8489 6.3: the comprehension-required attributes (types 0x0000-0x7FFF) this code does
 *  not know, each type once, at most max of them stored in types. Returns how many there are.
 *  Attributes after MESSAGE-INTEGRITY are not looked at, as they are ignored. */
WINPR_ATTR_NODISCARD
FREERDP_LOCAL size_t stun_unknown_attrs(const rdpStunMessage* msg, UINT16* types, size_t max);

/** Checks MESSAGE-INTEGRITY with key. FALSE if absent or wrong. */
WINPR_ATTR_NODISCARD
FREERDP_LOCAL BOOL stun_check_integrity(const rdpStunMessage* msg, const BYTE* key,
                                        size_t keyLength);

/** Checks FINGERPRINT. FALSE if absent or wrong. */
WINPR_ATTR_NODISCARD
FREERDP_LOCAL BOOL stun_check_fingerprint(const rdpStunMessage* msg);

/* ---- helpers ---------------------------------------------------------------------------- */

/** TURN long-term credential key: MD5(username ":" realm ":" password), RFC 8489 9.2.2. */
WINPR_ATTR_NODISCARD
FREERDP_LOCAL BOOL stun_long_term_key(const char* username, const char* realm, const char* password,
                                      BYTE key[TURN_LONG_TERM_KEY_LENGTH]);

/** A random transaction id. */
WINPR_ATTR_NODISCARD
FREERDP_LOCAL BOOL stun_new_tid(BYTE tid[STUN_TID_LENGTH]);

/** CRC-32 (ISO-HDLC, as zlib), exposed for the test. */
FREERDP_LOCAL UINT32 stun_crc32(const BYTE* data, size_t length);

#endif /* FREERDP_LIB_CORE_STUN_H */
