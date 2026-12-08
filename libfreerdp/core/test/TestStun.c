#include <stdio.h>
#include <string.h>

#include <winpr/crt.h>
#include <winpr/stream.h>
#include <winpr/winsock.h>

#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>

#include "../stun.h"

/* RFC 5769 test vectors */
static const char* shortTermPassword = "VOkJxbRl1RmTxUk/WvJxBt";

static const BYTE sampleRequest[] = {
	0x00, 0x01, 0x00, 0x58, 0x21, 0x12, 0xa4, 0x42, 0xb7, 0xe7, 0xa7, 0x01, 0xbc, 0x34, 0xd6, 0x86,
	0xfa, 0x87, 0xdf, 0xae, 0x80, 0x22, 0x00, 0x10, 0x53, 0x54, 0x55, 0x4e, 0x20, 0x74, 0x65, 0x73,
	0x74, 0x20, 0x63, 0x6c, 0x69, 0x65, 0x6e, 0x74, 0x00, 0x24, 0x00, 0x04, 0x6e, 0x00, 0x01, 0xff,
	0x80, 0x29, 0x00, 0x08, 0x93, 0x2f, 0xf9, 0xb1, 0x51, 0x26, 0x3b, 0x36, 0x00, 0x06, 0x00, 0x09,
	0x65, 0x76, 0x74, 0x6a, 0x3a, 0x68, 0x36, 0x76, 0x59, 0x20, 0x20, 0x20, 0x00, 0x08, 0x00, 0x14,
	0x9a, 0xea, 0xa7, 0x0c, 0xbf, 0xd8, 0xcb, 0x56, 0x78, 0x1e, 0xf2, 0xb5, 0xb2, 0xd3, 0xf2, 0x49,
	0xc1, 0xb5, 0x71, 0xa2, 0x80, 0x28, 0x00, 0x04, 0xe5, 0x7a, 0x3b, 0xcf
};

static const BYTE sampleResponseV4[] = {
	0x01, 0x01, 0x00, 0x3c, 0x21, 0x12, 0xa4, 0x42, 0xb7, 0xe7, 0xa7, 0x01, 0xbc, 0x34, 0xd6, 0x86,
	0xfa, 0x87, 0xdf, 0xae, 0x80, 0x22, 0x00, 0x0b, 0x74, 0x65, 0x73, 0x74, 0x20, 0x76, 0x65, 0x63,
	0x74, 0x6f, 0x72, 0x20, 0x00, 0x20, 0x00, 0x08, 0x00, 0x01, 0xa1, 0x47, 0xe1, 0x12, 0xa6, 0x43,
	0x00, 0x08, 0x00, 0x14, 0x2b, 0x91, 0xf5, 0x99, 0xfd, 0x9e, 0x90, 0xc3, 0x8c, 0x74, 0x89, 0xf9,
	0x2a, 0xf9, 0xba, 0x53, 0xf0, 0x6b, 0xe7, 0xd7, 0x80, 0x28, 0x00, 0x04, 0xc0, 0x7d, 0x4c, 0x96
};

static const BYTE sampleResponseV6[] = {
	0x01, 0x01, 0x00, 0x48, 0x21, 0x12, 0xa4, 0x42, 0xb7, 0xe7, 0xa7, 0x01, 0xbc, 0x34, 0xd6, 0x86,
	0xfa, 0x87, 0xdf, 0xae, 0x80, 0x22, 0x00, 0x0b, 0x74, 0x65, 0x73, 0x74, 0x20, 0x76, 0x65, 0x63,
	0x74, 0x6f, 0x72, 0x20, 0x00, 0x20, 0x00, 0x14, 0x00, 0x02, 0xa1, 0x47, 0x01, 0x13, 0xa9, 0xfa,
	0xa5, 0xd3, 0xf1, 0x79, 0xbc, 0x25, 0xf4, 0xb5, 0xbe, 0xd2, 0xb9, 0xd9, 0x00, 0x08, 0x00, 0x14,
	0xa3, 0x82, 0x95, 0x4e, 0x4b, 0xe6, 0x7b, 0xf1, 0x17, 0x84, 0xc9, 0x7c, 0x82, 0x92, 0xc2, 0x75,
	0xbf, 0xe3, 0xed, 0x41, 0x80, 0x28, 0x00, 0x04, 0xc8, 0xfb, 0x0b, 0x4c
};

static const BYTE sampleLongTerm[] = {
	0x00, 0x01, 0x00, 0x60, 0x21, 0x12, 0xa4, 0x42, 0x78, 0xad, 0x34, 0x33, 0xc6, 0xad, 0x72,
	0xc0, 0x29, 0xda, 0x41, 0x2e, 0x00, 0x06, 0x00, 0x12, 0xe3, 0x83, 0x9e, 0xe3, 0x83, 0x88,
	0xe3, 0x83, 0xaa, 0xe3, 0x83, 0x83, 0xe3, 0x82, 0xaf, 0xe3, 0x82, 0xb9, 0x00, 0x00, 0x00,
	0x15, 0x00, 0x1c, 0x66, 0x2f, 0x2f, 0x34, 0x39, 0x39, 0x6b, 0x39, 0x35, 0x34, 0x64, 0x36,
	0x4f, 0x4c, 0x33, 0x34, 0x6f, 0x4c, 0x39, 0x46, 0x53, 0x54, 0x76, 0x79, 0x36, 0x34, 0x73,
	0x41, 0x00, 0x14, 0x00, 0x0b, 0x65, 0x78, 0x61, 0x6d, 0x70, 0x6c, 0x65, 0x2e, 0x6f, 0x72,
	0x67, 0x00, 0x00, 0x08, 0x00, 0x14, 0xf6, 0x70, 0x24, 0x65, 0x6d, 0xd6, 0x4a, 0x3e, 0x02,
	0xb8, 0xe0, 0x71, 0x2e, 0x85, 0xc9, 0xa2, 0x8c, 0xa8, 0x96, 0x66
};

/* U+30DE U+30C8 U+30EA U+30C3 U+30AF U+30B9 in UTF-8; the password after SASLprep */
static const char ltUsername[] =
    "\xe3\x83\x9e\xe3\x83\x88\xe3\x83\xaa\xe3\x83\x83\xe3\x82\xaf\xe3\x82\xb9";
static const char ltPassword[] = "TheMatrIX";
static const char ltRealm[] = "example.org";
static const char ltNonce[] = "f//499k954d6OL34oL9FSTvy64sA";

#define CHECK(cond)                                                          \
	do                                                                       \
	{                                                                        \
		if (!(cond))                                                         \
		{                                                                    \
			(void)fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #cond); \
			return FALSE;                                                    \
		}                                                                    \
	} while (0)

static BOOL test_request(void)
{
	rdpStunMessage msg = WINPR_C_ARRAY_INIT;
	CHECK(stun_is_message(sampleRequest, sizeof(sampleRequest)));
	CHECK(stun_parse(&msg, sampleRequest, sizeof(sampleRequest)));
	CHECK(msg.type == STUN_BINDING_REQUEST);
	CHECK(stun_check_fingerprint(&msg));
	CHECK(stun_check_integrity(&msg, (const BYTE*)shortTermPassword, strlen(shortTermPassword)));
	CHECK(!stun_check_integrity(&msg, (const BYTE*)"wrong", 5));

	UINT16 length = 0;
	const BYTE* user = stun_find_attr(&msg, STUN_ATTR_USERNAME, &length);
	CHECK(user && (length == 9) && (memcmp(user, "evtj:h6vY", 9) == 0));

	UINT32 priority = 0;
	CHECK(stun_get_attr_u32(&msg, STUN_ATTR_PRIORITY, &priority));
	CHECK(priority == 0x6e0001ff);

	const BYTE* controlled = stun_find_attr(&msg, STUN_ATTR_ICE_CONTROLLED, &length);
	CHECK(controlled && (length == 8) && (controlled[0] == 0x93) && (controlled[7] == 0x36));

	/* a changed byte breaks both checks */
	BYTE copy[sizeof(sampleRequest)] = WINPR_C_ARRAY_INIT;
	memcpy(copy, sampleRequest, sizeof(copy));
	copy[30] ^= 0x01;
	CHECK(stun_parse(&msg, copy, sizeof(copy)));
	CHECK(!stun_check_fingerprint(&msg));
	CHECK(!stun_check_integrity(&msg, (const BYTE*)shortTermPassword, strlen(shortTermPassword)));
	return TRUE;
}

static BOOL test_response_v4(void)
{
	rdpStunMessage msg = WINPR_C_ARRAY_INIT;
	CHECK(stun_parse(&msg, sampleResponseV4, sizeof(sampleResponseV4)));
	CHECK(msg.type == STUN_BINDING_SUCCESS);
	CHECK(stun_check_fingerprint(&msg));
	CHECK(stun_check_integrity(&msg, (const BYTE*)shortTermPassword, strlen(shortTermPassword)));

	struct sockaddr_storage addr = WINPR_C_ARRAY_INIT;
	size_t addrLength = 0;
	CHECK(stun_get_address(&msg, STUN_ATTR_XOR_MAPPED_ADDRESS, &addr, &addrLength));
	const struct sockaddr_in* in = (const struct sockaddr_in*)&addr;
	CHECK(in->sin_family == AF_INET);
	CHECK(ntohs(in->sin_port) == 32853);
	CHECK(ntohl(in->sin_addr.s_addr) == 0xC0000201); /* 192.0.2.1 */

	/* write the same attribute and compare */
	wStream* s = Stream_New(nullptr, 64);
	CHECK(s);
	BOOL ok = stun_write_header(s, STUN_BINDING_SUCCESS, msg.tid) &&
	          stun_write_xor_address(s, STUN_ATTR_XOR_MAPPED_ADDRESS, (struct sockaddr*)&addr);
	ok = ok && (Stream_GetPosition(s) == STUN_HEADER_LENGTH + 12) &&
	     (memcmp(Stream_Buffer(s) + STUN_HEADER_LENGTH, sampleResponseV4 + 36, 12) == 0);
	Stream_Free(s, TRUE);
	CHECK(ok);
	return TRUE;
}

static BOOL test_response_v6(void)
{
	rdpStunMessage msg = WINPR_C_ARRAY_INIT;
	CHECK(stun_parse(&msg, sampleResponseV6, sizeof(sampleResponseV6)));
	CHECK(stun_check_fingerprint(&msg));
	CHECK(stun_check_integrity(&msg, (const BYTE*)shortTermPassword, strlen(shortTermPassword)));

	struct sockaddr_storage addr = WINPR_C_ARRAY_INIT;
	size_t addrLength = 0;
	CHECK(stun_get_address(&msg, STUN_ATTR_XOR_MAPPED_ADDRESS, &addr, &addrLength));
	const struct sockaddr_in6* in6 = (const struct sockaddr_in6*)&addr;
	CHECK(in6->sin6_family == AF_INET6);
	CHECK(ntohs(in6->sin6_port) == 32853);
	struct in6_addr expected = WINPR_C_ARRAY_INIT;
	CHECK(inet_pton(AF_INET6, "2001:db8:1234:5678:11:2233:4455:6677", &expected) == 1);
	CHECK(memcmp(&in6->sin6_addr, &expected, sizeof(expected)) == 0);

	wStream* s = Stream_New(nullptr, 64);
	CHECK(s);
	BOOL ok = stun_write_header(s, STUN_BINDING_SUCCESS, msg.tid) &&
	          stun_write_xor_address(s, STUN_ATTR_XOR_MAPPED_ADDRESS, (struct sockaddr*)&addr);
	ok = ok && (Stream_GetPosition(s) == STUN_HEADER_LENGTH + 24) &&
	     (memcmp(Stream_Buffer(s) + STUN_HEADER_LENGTH, sampleResponseV6 + 36, 24) == 0);
	Stream_Free(s, TRUE);
	CHECK(ok);
	return TRUE;
}

static BOOL test_long_term(void)
{
	BYTE key[TURN_LONG_TERM_KEY_LENGTH] = WINPR_C_ARRAY_INIT;
	CHECK(stun_long_term_key(ltUsername, ltRealm, ltPassword, key));

	rdpStunMessage msg = WINPR_C_ARRAY_INIT;
	CHECK(stun_parse(&msg, sampleLongTerm, sizeof(sampleLongTerm)));
	CHECK(stun_check_integrity(&msg, key, sizeof(key)));
	CHECK(!stun_check_fingerprint(&msg)); /* the sample has none */

	UINT16 length = 0;
	const BYTE* realm = stun_find_attr(&msg, STUN_ATTR_REALM, &length);
	CHECK(realm && (length == strlen(ltRealm)));

	/* the writer produces the sample byte for byte (zero padding, as in the sample) */
	wStream* s = Stream_New(nullptr, 128);
	CHECK(s);
	BOOL ok = stun_write_header(s, STUN_BINDING_REQUEST, msg.tid) &&
	          stun_write_attr(s, STUN_ATTR_USERNAME, ltUsername, strlen(ltUsername)) &&
	          stun_write_attr(s, STUN_ATTR_NONCE, ltNonce, strlen(ltNonce)) &&
	          stun_write_attr(s, STUN_ATTR_REALM, ltRealm, strlen(ltRealm)) &&
	          stun_write_integrity(s, key, sizeof(key));
	ok = ok && (Stream_GetPosition(s) == sizeof(sampleLongTerm)) &&
	     (memcmp(Stream_Buffer(s), sampleLongTerm, sizeof(sampleLongTerm)) == 0);
	Stream_Free(s, TRUE);
	CHECK(ok);
	return TRUE;
}

static BOOL test_roundtrip(void)
{
	BYTE tid[STUN_TID_LENGTH] = WINPR_C_ARRAY_INIT;
	CHECK(stun_new_tid(tid));

	struct sockaddr_in peer = WINPR_C_ARRAY_INIT;
	peer.sin_family = AF_INET;
	peer.sin_port = htons(3478);
	peer.sin_addr.s_addr = htonl(0x33051C0D);

	wStream* s = Stream_New(nullptr, 16);
	CHECK(s);
	BOOL ok = stun_write_header(s, TURN_CREATE_PERMISSION_REQUEST, tid) &&
	          stun_write_xor_address(s, STUN_ATTR_XOR_PEER_ADDRESS, (struct sockaddr*)&peer) &&
	          stun_write_attr_u64(s, STUN_ATTR_ICE_CONTROLLED, 0x0102030405060708ull) &&
	          stun_write_attr(s, STUN_ATTR_USE_CANDIDATE, nullptr, 0) &&
	          stun_write_integrity(s, (const BYTE*)"key", 3) && stun_write_fingerprint(s);

	rdpStunMessage msg = WINPR_C_ARRAY_INIT;
	struct sockaddr_storage addr = WINPR_C_ARRAY_INIT;
	size_t addrLength = 0;
	UINT16 length = 0;
	ok = ok && stun_parse(&msg, Stream_Buffer(s), Stream_GetPosition(s)) &&
	     (msg.type == TURN_CREATE_PERMISSION_REQUEST) && (memcmp(msg.tid, tid, sizeof(tid)) == 0) &&
	     stun_check_integrity(&msg, (const BYTE*)"key", 3) && stun_check_fingerprint(&msg) &&
	     stun_get_address(&msg, STUN_ATTR_XOR_PEER_ADDRESS, &addr, &addrLength) &&
	     (memcmp(&((struct sockaddr_in*)&addr)->sin_addr, &peer.sin_addr, 4) == 0) &&
	     (((struct sockaddr_in*)&addr)->sin_port == peer.sin_port) &&
	     stun_find_attr(&msg, STUN_ATTR_USE_CANDIDATE, &length) && (length == 0);
	Stream_Free(s, TRUE);
	CHECK(ok);

	/* an error response */
	s = Stream_New(nullptr, 64);
	CHECK(s);
	const BYTE error[] = { 0, 0, 4, 1, 'U', 'n', 'a', 'u', 't', 'h' };
	UINT16 code = 0;
	ok = stun_write_header(s, TURN_ALLOCATE_ERROR, tid) &&
	     stun_write_attr(s, STUN_ATTR_ERROR_CODE, error, sizeof(error)) && stun_write_end(s) &&
	     stun_parse(&msg, Stream_Buffer(s), Stream_GetPosition(s)) &&
	     stun_get_error_code(&msg, &code) && (code == 401);
	Stream_Free(s, TRUE);
	CHECK(ok);

	/* ChannelData */
	const BYTE payload[] = { 1, 2, 3, 4, 5 };
	s = Stream_New(nullptr, 4);
	CHECK(s);
	UINT16 channel = 0;
	const BYTE* data = nullptr;
	size_t dataLength = 0;
	ok = turn_write_channel_data(s, 0x4000, payload, sizeof(payload)) &&
	     (Stream_GetPosition(s) == 12) && !stun_is_message(Stream_Buffer(s), 12) &&
	     turn_read_channel_data(Stream_Buffer(s), Stream_GetPosition(s), &channel, &data,
	                            &dataLength) &&
	     (channel == 0x4000) && (dataLength == sizeof(payload)) &&
	     (memcmp(data, payload, sizeof(payload)) == 0) &&
	     !turn_write_channel_data(s, 0x3FFF, payload, 1);
	Stream_Free(s, TRUE);
	CHECK(ok);

	/* malformed input */
	CHECK(!stun_parse(&msg, sampleRequest, sizeof(sampleRequest) - 1));
	BYTE bad[sizeof(sampleRequest)] = WINPR_C_ARRAY_INIT;
	memcpy(bad, sampleRequest, sizeof(bad));
	bad[23] = 0xFF; /* SOFTWARE length runs past the end */
	CHECK(!stun_parse(&msg, bad, sizeof(bad)));
	return TRUE;
}

/* RFC 8489 6.3, 14.8, 14.9 */
static BOOL test_errors(void)
{
	BYTE tid[STUN_TID_LENGTH] = WINPR_C_ARRAY_INIT;
	CHECK(stun_new_tid(tid));
	rdpStunMessage msg = WINPR_C_ARRAY_INIT;
	UINT16 code = 0;
	UINT16 length = 0;

	/* the writers round-trip */
	wStream* s = Stream_New(nullptr, 64);
	CHECK(s);
	const UINT16 types[] = { 0x7F01, 0x0030 };
	BOOL ok = stun_write_header(s, STUN_BINDING_ERROR, tid) &&
	          stun_write_error_code(s, 420, "Unknown Attribute") &&
	          stun_write_unknown_attrs(s, types, ARRAYSIZE(types)) && stun_write_end(s) &&
	          stun_parse(&msg, Stream_Buffer(s), Stream_GetPosition(s)) &&
	          stun_get_error_code(&msg, &code) && (code == 420);
	const BYTE* list = ok ? stun_find_attr(&msg, STUN_ATTR_UNKNOWN_ATTRIBUTES, &length) : nullptr;
	ok = ok && list && (length == 4) && (list[0] == 0x7F) && (list[1] == 0x01) &&
	     (list[2] == 0x00) && (list[3] == 0x30) && !stun_write_error_code(s, 299, "x") &&
	     !stun_write_error_code(s, 700, "x");
	Stream_Free(s, TRUE);
	CHECK(ok);

	/* ERROR-CODE out of range */
	const BYTE codes[][4] = { { 0, 0, 2, 0 }, { 0, 0, 7, 0 }, { 0, 0, 4, 100 } };
	for (size_t i = 0; i < ARRAYSIZE(codes); i++)
	{
		s = Stream_New(nullptr, 32);
		CHECK(s);
		ok = stun_write_header(s, TURN_ALLOCATE_ERROR, tid) &&
		     stun_write_attr(s, STUN_ATTR_ERROR_CODE, codes[i], 4) && stun_write_end(s) &&
		     stun_parse(&msg, Stream_Buffer(s), Stream_GetPosition(s)) &&
		     !stun_get_error_code(&msg, &code);
		Stream_Free(s, TRUE);
		CHECK(ok);
	}

	/* the RFC 5769 request knows all it needs: SOFTWARE, ICE-CONTROLLED are optional */
	UINT16 unknown[4] = WINPR_C_ARRAY_INIT;
	CHECK(stun_parse(&msg, sampleRequest, sizeof(sampleRequest)));
	CHECK(stun_unknown_attrs(&msg, unknown, ARRAYSIZE(unknown)) == 0);

	/* required ones are listed once each; optional ones and those after MESSAGE-INTEGRITY
	 * are not */
	s = Stream_New(nullptr, 64);
	CHECK(s);
	ok = stun_write_header(s, STUN_BINDING_REQUEST, tid) && stun_write_attr_u32(s, 0x7F01, 1) &&
	     stun_write_attr_u32(s, 0xC001, 1) && stun_write_attr_u32(s, 0x0030, 1) &&
	     stun_write_attr_u32(s, 0x7F01, 2) && stun_write_attr_u32(s, STUN_ATTR_PRIORITY, 1) &&
	     stun_write_integrity(s, (const BYTE*)"key", 3) && stun_write_attr_u32(s, 0x0031, 1) &&
	     stun_write_end(s) && stun_parse(&msg, Stream_Buffer(s), Stream_GetPosition(s)) &&
	     (stun_unknown_attrs(&msg, unknown, ARRAYSIZE(unknown)) == 2) && (unknown[0] == 0x7F01) &&
	     (unknown[1] == 0x0030) && (stun_unknown_attrs(&msg, unknown, 1) == 2);
	Stream_Free(s, TRUE);
	CHECK(ok);
	return TRUE;
}

int TestStun(int argc, char* argv[])
{
	WINPR_UNUSED(argc);
	WINPR_UNUSED(argv);

	/* "123456789" -> 0xCBF43926 */
	if (stun_crc32((const BYTE*)"123456789", 9) != 0xCBF43926)
		return -1;
	if (!test_request())
		return -1;
	if (!test_response_v4())
		return -1;
	if (!test_response_v6())
		return -1;
	if (!test_long_term())
		return -1;
	if (!test_roundtrip())
		return -1;
	if (!test_errors())
		return -1;
	return 0;
}
