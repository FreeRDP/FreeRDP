/* ICE agent and TURN client against a fake Azure Virtual Desktop host and a fake TURN server, on
 * the loopback interface. The test plays the controlling host: it checks, nominates and sends
 * data, and answers the agent's TURN requests the way the gateway's relays do (300, 401, then
 * success). */

#include <stdio.h>
#include <string.h>

#include <winpr/crt.h>
#include <winpr/json.h>
#include <winpr/ssl.h>
#include <winpr/stream.h>
#include <winpr/synch.h>
#include <winpr/sysinfo.h>
#include <winpr/winsock.h>

#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>

#include "../stun.h"
#include "../ice.h"

#define HOST_UFRAG "HostUfrag123"
#define HOST_PASSWORD "hostPasswordhostPasswordhostPasswordhostPas="
#define TURN_USER "turnuser"
#define TURN_PASSWORD "turnpassword"
#define TURN_REALM "rtcmedia"
#define TURN_NONCE "0123456789abcdef"

#define FAIL(...)                                             \
	do                                                        \
	{                                                         \
		(void)fprintf(stderr, "%s:%d: ", __func__, __LINE__); \
		(void)fprintf(stderr, __VA_ARGS__);                   \
		(void)fprintf(stderr, "\n");                          \
		goto fail;                                            \
	} while (0)

typedef struct
{
	BYTE data[2048];
	size_t length;
	UINT32 count;
} Delivered;

static BOOL deliver(void* custom, BYTE* data, size_t length)
{
	Delivered* d = custom;
	if (length > sizeof(d->data))
		return FALSE;
	memcpy(d->data, data, length);
	d->length = length;
	d->count++;
	return TRUE;
}

static SOCKET open_socket(struct sockaddr_in* addr)
{
	SOCKET s = _socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
	if (s == INVALID_SOCKET)
		return s;
	memset(addr, 0, sizeof(*addr));
	addr->sin_family = AF_INET;
	addr->sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	int length = (int)sizeof(*addr);
	u_long nonBlocking = 1;
	if ((_bind(s, (const struct sockaddr*)addr, (int)sizeof(*addr)) != 0) ||
	    (_getsockname(s, (struct sockaddr*)addr, &length) != 0) ||
	    (_ioctlsocket(s, FIONBIO, &nonBlocking) != 0))
	{
		closesocket(s);
		return INVALID_SOCKET;
	}
	return s;
}

static BOOL same_addr(const struct sockaddr_in* a, const struct sockaddr_in* b)
{
	return (a->sin_port == b->sin_port) && (a->sin_addr.s_addr == b->sin_addr.s_addr);
}

/* Runs the agent until sock gets a datagram, or 7 s pass (longer than the agent's retry
 * delays). */
static size_t pump(rdpIce* ice, Delivered* d, SOCKET sock, BYTE* buffer, size_t size,
                   struct sockaddr_in* from)
{
	const UINT64 end = GetTickCount64() + 7000;
	while (GetTickCount64() < end)
	{
		if (!ice_check(ice, deliver, d))
			return 0;
		int fromLength = (int)sizeof(*from);
		const int rc =
		    _recvfrom(sock, (char*)buffer, (int)size, 0, (struct sockaddr*)from, &fromLength);
		if (rc > 0)
			return (size_t)rc;
		Sleep(2);
	}
	return 0;
}

/* Runs the agent until sock gets a STUN message of type (or, for type 0, ChannelData). Other
 * datagrams, e.g. retransmitted checks, are skipped: many of them when the test runs slowly,
 * under valgrind for one. */
static size_t expect(rdpIce* ice, Delivered* d, SOCKET sock, UINT16 type, BYTE* buffer, size_t size,
                     struct sockaddr_in* from, rdpStunMessage* msg)
{
	for (size_t i = 0; i < 1024; i++)
	{
		const size_t length = pump(ice, d, sock, buffer, size, from);
		if (length == 0)
			return 0;
		if (type == 0)
		{
			if ((buffer[0] & 0xC0) == 0x40)
				return length;
			continue;
		}
		if (stun_parse(msg, buffer, length) && (msg->type == type))
			return length;
	}
	return 0;
}

/* Runs the agent until sock gets a Send indication carrying data: the agent's own checks and
 * answers go in Send indications too. */
static BOOL expect_send_indication(rdpIce* ice, Delivered* d, SOCKET sock, const char* data,
                                   BYTE* buffer, size_t size)
{
	struct sockaddr_in from = WINPR_C_ARRAY_INIT;
	rdpStunMessage msg = WINPR_C_ARRAY_INIT;
	const size_t length = strlen(data);
	for (size_t i = 0; i < 256; i++)
	{
		if (!expect(ice, d, sock, TURN_SEND_INDICATION, buffer, size, &from, &msg))
			return FALSE;
		UINT16 innerLength = 0;
		const BYTE* inner = stun_find_attr(&msg, STUN_ATTR_DATA, &innerLength);
		if (inner && (innerLength == length) && (memcmp(inner, data, length) == 0))
			return TRUE;
	}
	return FALSE;
}

static void send_to(SOCKET sock, const struct sockaddr_in* to, const BYTE* data, size_t length)
{
	(void)_sendto(sock, (const char*)data, (int)length, 0, (const struct sockaddr*)to,
	              (int)sizeof(*to));
}

/* The host's check: USERNAME "agent:host", keyed with the agent's password, unless sign is
 * FALSE. extra, if not 0, is one more attribute. */
static size_t host_check_ex(rdpIce* ice, BYTE* buffer, size_t size, BYTE tid[STUN_TID_LENGTH],
                            BOOL nominate, BOOL wrongKey, UINT32 priority, UINT16 extra, BOOL sign)
{
	wStream sbuffer = { 0 };
	wStream* s = Stream_StaticInit(&sbuffer, buffer, size);
	char username[64] = { 0 };
	(void)_snprintf(username, sizeof(username), "%s:%s", ice_get_local_ufrag(ice), HOST_UFRAG);
	const char* key = wrongKey ? "wrong" : ice_get_local_password(ice);
	if (!stun_new_tid(tid) || !stun_write_header(s, STUN_BINDING_REQUEST, tid) ||
	    !stun_write_attr(s, STUN_ATTR_USERNAME, username, strlen(username)) ||
	    !stun_write_attr_u32(s, STUN_ATTR_PRIORITY, priority) ||
	    !stun_write_attr_u64(s, STUN_ATTR_ICE_CONTROLLING, 42))
		return 0;
	if (nominate && !stun_write_attr(s, STUN_ATTR_USE_CANDIDATE, nullptr, 0))
		return 0;
	if ((extra != 0) && !stun_write_attr_u32(s, extra, 0))
		return 0;
	if (sign && !stun_write_integrity(s, (const BYTE*)key, strlen(key)))
		return 0;
	if (!stun_write_fingerprint(s))
		return 0;
	return Stream_GetPosition(s);
}

static size_t host_check_priority(rdpIce* ice, BYTE* buffer, size_t size, BYTE tid[STUN_TID_LENGTH],
                                  BOOL nominate, BOOL wrongKey, UINT32 priority)
{
	return host_check_ex(ice, buffer, size, tid, nominate, wrongKey, priority, 0, TRUE);
}

/* Sends a check that the agent has to refuse with code: unsigned for 400 and 401, signed with
 * the agent's password and listing unknown otherwise. It must not nominate. */
static BOOL expect_check_error(rdpIce* ice, Delivered* d, SOCKET host,
                               const struct sockaddr_in* agentAddr, BOOL wrongKey, UINT16 extra,
                               BOOL sign, UINT16 code, UINT16 unknown)
{
	BYTE buffer[2048] = { 0 };
	BYTE tid[STUN_TID_LENGTH] = { 0 };
	struct sockaddr_in from = { 0 };
	rdpStunMessage msg = { 0 };
	size_t length =
	    host_check_ex(ice, buffer, sizeof(buffer), tid, TRUE, wrongKey, 0x6EFFFEFF, extra, sign);
	if (!length)
		return FALSE;
	send_to(host, agentAddr, buffer, length);
	for (size_t i = 0; i < 64; i++)
	{
		length = expect(ice, d, host, STUN_BINDING_ERROR, buffer, sizeof(buffer), &from, &msg);
		if (!length)
			return FALSE;
		if (memcmp(msg.tid, tid, sizeof(tid)) == 0)
			break;
	}
	UINT16 got = 0;
	if (!stun_get_error_code(&msg, &got) || (got != code) || !stun_check_fingerprint(&msg))
		return FALSE;
	const char* password = ice_get_local_password(ice);
	UINT16 attrLength = 0;
	const BOOL signedAnswer = stun_find_attr(&msg, STUN_ATTR_MESSAGE_INTEGRITY, &attrLength) &&
	                          stun_check_integrity(&msg, (const BYTE*)password, strlen(password));
	if (signedAnswer != ((code != 400) && (code != 401)))
		return FALSE;
	if (unknown != 0)
	{
		const BYTE* list = stun_find_attr(&msg, STUN_ATTR_UNKNOWN_ATTRIBUTES, &attrLength);
		if (!list || (attrLength != 2) || (((list[0] << 8) | list[1]) != unknown))
			return FALSE;
	}
	return !ice_is_nominated(ice);
}

static size_t host_check(rdpIce* ice, BYTE* buffer, size_t size, BYTE tid[STUN_TID_LENGTH],
                         BOOL nominate, BOOL wrongKey)
{
	return host_check_priority(ice, buffer, size, tid, nominate, wrongKey, 0x6EFFFEFF);
}

/* Runs the agent until sock gets data, skipping STUN */
static BOOL expect_data(rdpIce* ice, Delivered* d, SOCKET sock, const char* data)
{
	BYTE buffer[2048] = { 0 };
	struct sockaddr_in from = { 0 };
	const size_t length = strlen(data);
	for (size_t i = 0; i < 64; i++)
	{
		const size_t got = pump(ice, d, sock, buffer, sizeof(buffer), &from);
		if (!got)
			return FALSE;
		if ((got == length) && (memcmp(buffer, data, length) == 0))
			return TRUE;
	}
	return FALSE;
}

/* The answer to one of the agent's checks, keyed with the host's password. */
static size_t host_answer(const rdpStunMessage* check, const struct sockaddr_in* mapped,
                          BYTE* buffer, size_t size)
{
	wStream sbuffer = { 0 };
	wStream* s = Stream_StaticInit(&sbuffer, buffer, size);
	if (!stun_write_header(s, STUN_BINDING_SUCCESS, check->tid) ||
	    !stun_write_xor_address(s, STUN_ATTR_XOR_MAPPED_ADDRESS, (const struct sockaddr*)mapped) ||
	    !stun_write_integrity(s, (const BYTE*)HOST_PASSWORD, strlen(HOST_PASSWORD)) ||
	    !stun_write_fingerprint(s))
		return 0;
	return Stream_GetPosition(s);
}

static BOOL check_is_ours(const rdpIce* ice, const rdpStunMessage* msg)
{
	char expected[64] = { 0 };
	(void)_snprintf(expected, sizeof(expected), "%s:%s", HOST_UFRAG, ice_get_local_ufrag(ice));
	UINT16 length = 0;
	const BYTE* username = stun_find_attr(msg, STUN_ATTR_USERNAME, &length);
	return username && (length == strlen(expected)) && (memcmp(username, expected, length) == 0) &&
	       stun_find_attr(msg, STUN_ATTR_ICE_CONTROLLED, &length) &&
	       stun_check_integrity(msg, (const BYTE*)HOST_PASSWORD, strlen(HOST_PASSWORD)) &&
	       stun_check_fingerprint(msg);
}

static char* remote_description(const struct sockaddr_in* host)
{
	char* json = nullptr;
	size_t length = 0;
	(void)winpr_asprintf(
	    &json, &length,
	    "{\"PacingMs\":\"10\",\"Full\":\"1\",\"Version\":\"1\",\"Candidates\":{\"count\":\"2\","
	    "\"0\":{\"transportAddress\":\"[fe80::1]:5000\",\"ipv6\":\"1\",\"type\":\"0\","
	    "\"priority\":\"2130705919\",\"transport\":\"udp\"},"
	    "\"1\":{\"transportAddress\":\"127.0.0.1:%u\",\"baseAddress\":\"127.0.0.1:%u\","
	    "\"ipv6\":\"0\",\"type\":\"0\",\"priority\":\"2130706175\",\"transport\":\"udp\"}},"
	    "\"Username\":\"" HOST_UFRAG "\",\"Password\":\"" HOST_PASSWORD "\","
	    "\"StunTimeoutMs\":\"100\",\"StunRetryCount\":\"3\"}",
	    ntohs(host->sin_port), ntohs(host->sin_port));
	return json;
}

/* Our description: the right credentials, and count candidates of which the first is type 0. */
static BOOL check_description(const rdpIce* ice, const char* json, size_t length, UINT32 count,
                              const char* relayed)
{
	WINPR_JSON* root = WINPR_JSON_ParseWithLength(json, length);
	BOOL rc = FALSE;
	if (!root)
		FAIL("our description does not parse: %s", json);

	WINPR_JSON* item = WINPR_JSON_GetObjectItemCaseSensitive(root, "Username");
	if (!item || (strcmp(WINPR_JSON_GetStringValue(item), ice_get_local_ufrag(ice)) != 0))
		FAIL("Username");
	item = WINPR_JSON_GetObjectItemCaseSensitive(root, "Password");
	/* the host's form: 32 bytes in base64 */
	static const char base64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
	const char* password = ice_get_local_password(ice);
	if (!item || (strcmp(WINPR_JSON_GetStringValue(item), password) != 0) ||
	    (strlen(password) != 44) || (strspn(password, base64) != 43) || (password[43] != '='))
		FAIL("Password");

	WINPR_JSON* candidates = WINPR_JSON_GetObjectItemCaseSensitive(root, "Candidates");
	item = WINPR_JSON_GetObjectItemCaseSensitive(candidates, "count");
	char countstr[16] = { 0 };
	(void)_snprintf(countstr, sizeof(countstr), "%" PRIu32, count);
	if (!item || (strcmp(WINPR_JSON_GetStringValue(item), countstr) != 0))
		FAIL("count %s, expected %s", item ? WINPR_JSON_GetStringValue(item) : "-", countstr);

	WINPR_JSON* host = WINPR_JSON_GetObjectItemCaseSensitive(candidates, "0");
	item = WINPR_JSON_GetObjectItemCaseSensitive(host, "type");
	if (!item || (strcmp(WINPR_JSON_GetStringValue(item), "0") != 0))
		FAIL("first candidate is not a host candidate");
	item = WINPR_JSON_GetObjectItemCaseSensitive(host, "priority");
	if (!item || (strcmp(WINPR_JSON_GetStringValue(item), "2130706175") != 0))
		FAIL("host priority");

	if (relayed)
	{
		WINPR_JSON* relay = WINPR_JSON_GetObjectItemCaseSensitive(candidates, "1");
		item = WINPR_JSON_GetObjectItemCaseSensitive(relay, "type");
		if (!item || (strcmp(WINPR_JSON_GetStringValue(item), "3") != 0))
			FAIL("second candidate is not relayed");
		item = WINPR_JSON_GetObjectItemCaseSensitive(relay, "transportAddress");
		if (!item || (strcmp(WINPR_JSON_GetStringValue(item), relayed) != 0))
			FAIL("relayed address %s", item ? WINPR_JSON_GetStringValue(item) : "-");
		item = WINPR_JSON_GetObjectItemCaseSensitive(relay, "priority");
		if (!item || (strcmp(WINPR_JSON_GetStringValue(item), "16776959") != 0))
			FAIL("relay priority");
		WINPR_JSON* srflx = WINPR_JSON_GetObjectItemCaseSensitive(candidates, "2");
		item = WINPR_JSON_GetObjectItemCaseSensitive(srflx, "type");
		if (!item || (strcmp(WINPR_JSON_GetStringValue(item), "1") != 0))
			FAIL("third candidate is not server-reflexive");
	}
	rc = TRUE;
fail:
	WINPR_JSON_Delete(root);
	return rc;
}

static const char* wait_description(rdpIce* ice, Delivered* d, size_t* length)
{
	const UINT64 end = GetTickCount64() + 2000;
	while (GetTickCount64() < end)
	{
		if (!ice_check(ice, deliver, d))
			return nullptr;
		const char* description = ice_get_local_description(ice, length);
		if (description)
			return description;
		Sleep(2);
	}
	return nullptr;
}

/* Host and agent on one network: checks both ways, nomination, data both ways. */
static BOOL test_direct(void)
{
	BOOL rc = FALSE;
	rdpIce* ice = nullptr;
	char* remote = nullptr;
	Delivered d = { 0 };
	BYTE buffer[2048] = { 0 };
	struct sockaddr_in hostAddr = { 0 };
	struct sockaddr_in strangerAddr = { 0 };
	struct sockaddr_in betterAddr = { 0 };
	struct sockaddr_in from = { 0 };
	rdpStunMessage msg = { 0 };
	SOCKET host = open_socket(&hostAddr);
	SOCKET stranger = open_socket(&strangerAddr);
	SOCKET better = open_socket(&betterAddr);
	if ((host == INVALID_SOCKET) || (stranger == INVALID_SOCKET) || (better == INVALID_SOCKET))
		FAIL("sockets");

	remote = remote_description(&hostAddr);
	ice = ice_new(WLog_Get("test.ice"), nullptr, remote, strlen(remote));
	if (!ice || !ice_start(ice))
		FAIL("ice_new/ice_start");

	size_t length = 0;
	const char* description = wait_description(ice, &d, &length);
	if (!description || !check_description(ice, description, length, 1, nullptr))
		FAIL("description");

	/* the agent checks the host's IPv4 candidate */
	length = expect(ice, &d, host, STUN_BINDING_REQUEST, buffer, sizeof(buffer), &from, &msg);
	if (!length || !check_is_ours(ice, &msg))
		FAIL("no valid check from the agent");
	const struct sockaddr_in agentAddr = from;
	length = host_answer(&msg, &agentAddr, buffer, sizeof(buffer));
	send_to(host, &agentAddr, buffer, length);

	/* RFC 8489 9.1.3, 6.3.1: checks that are refused, and do not nominate */
	BYTE tid[STUN_TID_LENGTH] = { 0 };
	if (!expect_check_error(ice, &d, host, &agentAddr, TRUE, 0, TRUE, 401, 0))
		FAIL("no 401 to a check with the wrong key");
	if (!expect_check_error(ice, &d, host, &agentAddr, FALSE, 0, FALSE, 400, 0))
		FAIL("no 400 to a check without MESSAGE-INTEGRITY");
	if (!expect_check_error(ice, &d, host, &agentAddr, FALSE, 0x7F01, TRUE, 420, 0x7F01))
		FAIL("no 420 to a check with an unknown attribute");
	if (!expect_check_error(ice, &d, host, &agentAddr, TRUE, 0x7F01, TRUE, 401, 0))
		FAIL("an unknown attribute was looked at before the credentials");

	/* the host nominates */
	length = host_check(ice, buffer, sizeof(buffer), tid, TRUE, FALSE);
	send_to(host, &agentAddr, buffer, length);
	for (size_t i = 0; i < 64; i++)
	{
		length = expect(ice, &d, host, STUN_BINDING_SUCCESS, buffer, sizeof(buffer), &from, &msg);
		if (!length || (memcmp(msg.tid, tid, sizeof(tid)) == 0))
			break;
	}
	if (!length)
		FAIL("no answer to the host's check");
	const char* password = ice_get_local_password(ice);
	struct sockaddr_storage mapped = { 0 };
	size_t mappedLength = 0;
	if (!stun_check_integrity(&msg, (const BYTE*)password, strlen(password)) ||
	    !stun_check_fingerprint(&msg) ||
	    !stun_get_address(&msg, STUN_ATTR_XOR_MAPPED_ADDRESS, &mapped, &mappedLength) ||
	    !same_addr((const struct sockaddr_in*)&mapped, &hostAddr))
		FAIL("bad answer to the host's check");
	if (!ice_is_nominated(ice))
		FAIL("not nominated");

	/* data both ways on the pair; not from anyone else */
	if (!ice_send(ice, (const BYTE*)"to host", 7))
		FAIL("ice_send");
	BOOL got = FALSE;
	for (size_t i = 0; (i < 64) && !got; i++)
	{
		length = pump(ice, &d, host, buffer, sizeof(buffer), &from);
		if (!length)
			break;
		got = (length == 7) && (memcmp(buffer, "to host", 7) == 0);
	}
	if (!got)
		FAIL("data did not reach the host");
	send_to(stranger, &agentAddr, (const BYTE*)"stranger", 8);
	send_to(host, &agentAddr, (const BYTE*)"from host", 9);
	for (size_t i = 0; (i < 200) && (d.count == 0); i++)
	{
		if (!ice_check(ice, deliver, &d))
			FAIL("ice_check");
		Sleep(2);
	}
	if ((d.count != 1) || (d.length != 9) || (memcmp(d.data, "from host", 9) != 0))
		FAIL("delivered %" PRIu32 " datagrams", d.count);

	/* RFC 8445 8.1.1: another nomination counts only with a higher pair priority. The
	 * stranger becomes a peer-reflexive peer with the PRIORITY of its check. */
	length = host_check_priority(ice, buffer, sizeof(buffer), tid, TRUE, FALSE, 0x6EFFFEFF);
	send_to(stranger, &agentAddr, buffer, length);
	if (!ice_send(ice, (const BYTE*)"still host", 10) || !expect_data(ice, &d, host, "still host"))
		FAIL("a lower-priority nomination took the pair");
	length = host_check_priority(ice, buffer, sizeof(buffer), tid, TRUE, FALSE, 0x7F00FFFF);
	send_to(better, &agentAddr, buffer, length);
	for (size_t i = 0; i < 20; i++)
	{
		if (!ice_check(ice, deliver, &d))
			FAIL("ice_check");
		Sleep(2);
	}
	if (!ice_send(ice, (const BYTE*)"moved", 5) || !expect_data(ice, &d, better, "moved"))
		FAIL("a higher-priority nomination did not take the pair");

	rc = TRUE;
fail:
	ice_free(ice);
	free(remote);
	if (host != INVALID_SOCKET)
		closesocket(host);
	if (stranger != INVALID_SOCKET)
		closesocket(stranger);
	if (better != INVALID_SOCKET)
		closesocket(better);
	return rc;
}

static BOOL write_plain_address(wStream* s, UINT16 type, const struct sockaddr_in* addr)
{
	BYTE value[8] = { 0, 1 };
	memcpy(&value[2], &addr->sin_port, 2);
	memcpy(&value[4], &addr->sin_addr, 4);
	return stun_write_attr(s, type, value, sizeof(value));
}

/* The way the gateway's relays answer: 300 from the anycast address, 401, then success. */
/* lost: the relay ends with 437 to a Refresh; else the usual end, with the agent freed */
static BOOL test_turn(BOOL lost)
{
	BOOL rc = FALSE;
	rdpIce* ice = nullptr;
	char* remote = nullptr;
	char* servers = nullptr;
	Delivered d = { 0 };
	BYTE buffer[2048] = { 0 };
	BYTE reply[2048] = { 0 };
	BYTE key[TURN_LONG_TERM_KEY_LENGTH] = { 0 };
	struct sockaddr_in hostAddr = { 0 };
	struct sockaddr_in anycastAddr = { 0 };
	struct sockaddr_in relayAddr = { 0 };
	struct sockaddr_in from = { 0 };
	rdpStunMessage msg = { 0 };
	wStream sbuffer = { 0 };
	wStream* s = nullptr;
	size_t length = 0;
	SOCKET host = open_socket(&hostAddr);
	SOCKET anycast = open_socket(&anycastAddr);
	SOCKET relay = open_socket(&relayAddr);
	if ((host == INVALID_SOCKET) || (anycast == INVALID_SOCKET) || (relay == INVALID_SOCKET))
		FAIL("sockets");
	if (!stun_long_term_key(TURN_USER, TURN_REALM, TURN_PASSWORD, key))
		FAIL("key");

	remote = remote_description(&hostAddr);
	size_t serversLength = 0;
	(void)winpr_asprintf(&servers, &serversLength,
	                     "{\"stunServers\":[],\"turnServers\":[{\"url\":{\"secure\":false,"
	                     "\"host\":\"127.0.0.1\",\"port\":%u,\"transport\":null},"
	                     "\"username\":\"" TURN_USER "\",\"password\":\"" TURN_PASSWORD "\","
	                     "\"realm\":\"" TURN_REALM "\",\"expiresOn\":\"2026-12-05T00:00:00Z\"}]}",
	                     ntohs(anycastAddr.sin_port));
	ice = ice_new(WLog_Get("test.ice"), servers, remote, strlen(remote));
	if (!ice || !ice_start(ice))
		FAIL("ice_new/ice_start");

	/* anycast: 300 Try Alternate */
	length = expect(ice, &d, anycast, TURN_ALLOCATE_REQUEST, buffer, sizeof(buffer), &from, &msg);
	if (!length || stun_find_attr(&msg, STUN_ATTR_USERNAME, &(UINT16){ 0 }))
		FAIL("no first Allocate");
	const struct sockaddr_in agentAddr = from;
	s = Stream_StaticInit(&sbuffer, reply, sizeof(reply));
	BYTE code300[4] = { 0, 0, 3, 0 };
	if (!stun_write_header(s, TURN_ALLOCATE_ERROR, msg.tid) ||
	    !stun_write_attr(s, STUN_ATTR_ERROR_CODE, code300, sizeof(code300)) ||
	    !write_plain_address(s, STUN_ATTR_ALTERNATE_SERVER, &relayAddr) || !stun_write_end(s))
		FAIL("300");
	send_to(anycast, &agentAddr, reply, Stream_GetPosition(s));

	/* relay: 401 with realm and nonce */
	length = expect(ice, &d, relay, TURN_ALLOCATE_REQUEST, buffer, sizeof(buffer), &from, &msg);
	if (!length || stun_find_attr(&msg, STUN_ATTR_USERNAME, &(UINT16){ 0 }))
		FAIL("no Allocate at the alternate server");
	s = Stream_StaticInit(&sbuffer, reply, sizeof(reply));
	BYTE code401[4] = { 0, 0, 4, 1 };
	if (!stun_write_header(s, TURN_ALLOCATE_ERROR, msg.tid) ||
	    !stun_write_attr(s, STUN_ATTR_ERROR_CODE, code401, sizeof(code401)) ||
	    !stun_write_attr(s, STUN_ATTR_REALM, TURN_REALM, strlen(TURN_REALM)) ||
	    !stun_write_attr(s, STUN_ATTR_NONCE, TURN_NONCE, strlen(TURN_NONCE)) || !stun_write_end(s))
		FAIL("401");
	send_to(relay, &agentAddr, reply, Stream_GetPosition(s));

	/* the authenticated Allocate */
	length = expect(ice, &d, relay, TURN_ALLOCATE_REQUEST, buffer, sizeof(buffer), &from, &msg);
	UINT16 userLength = 0;
	const BYTE* user = stun_find_attr(&msg, STUN_ATTR_USERNAME, &userLength);
	if (!length || !user || (userLength != strlen(TURN_USER)) ||
	    !stun_check_integrity(&msg, key, sizeof(key)) || !stun_check_fingerprint(&msg))
		FAIL("no authenticated Allocate");
	struct sockaddr_in relayed = relayAddr;
	relayed.sin_port = htons(40000);
	s = Stream_StaticInit(&sbuffer, reply, sizeof(reply));
	if (!stun_write_header(s, TURN_ALLOCATE_SUCCESS, msg.tid) ||
	    !stun_write_xor_address(s, STUN_ATTR_XOR_RELAYED_ADDRESS, (struct sockaddr*)&relayed) ||
	    !stun_write_xor_address(s, STUN_ATTR_XOR_MAPPED_ADDRESS, (struct sockaddr*)&agentAddr) ||
	    !stun_write_attr_u32(s, STUN_ATTR_LIFETIME, 120) ||
	    !stun_write_integrity(s, key, sizeof(key)) || !stun_write_fingerprint(s))
		FAIL("Allocate success");
	send_to(relay, &agentAddr, reply, Stream_GetPosition(s));

	const char* description = wait_description(ice, &d, &length);
	if (!description || !check_description(ice, description, length, 3, "127.0.0.1:40000"))
		FAIL("description");

	/* a permission for the host's candidate */
	length =
	    expect(ice, &d, relay, TURN_CREATE_PERMISSION_REQUEST, buffer, sizeof(buffer), &from, &msg);
	struct sockaddr_storage peer = { 0 };
	size_t peerLength = 0;
	if (!length || !stun_check_integrity(&msg, key, sizeof(key)) ||
	    !stun_get_address(&msg, STUN_ATTR_XOR_PEER_ADDRESS, &peer, &peerLength) ||
	    !same_addr((const struct sockaddr_in*)&peer, &hostAddr))
		FAIL("no CreatePermission for the host");
	s = Stream_StaticInit(&sbuffer, reply, sizeof(reply));
	if (!stun_write_header(s, TURN_CREATE_PERMISSION_SUCCESS, msg.tid) ||
	    !stun_write_integrity(s, key, sizeof(key)) || !stun_write_fingerprint(s))
		FAIL("permission success");
	send_to(relay, &agentAddr, reply, Stream_GetPosition(s));

	/* then the agent's check through the relay, in a Send indication */
	length = expect(ice, &d, relay, TURN_SEND_INDICATION, buffer, sizeof(buffer), &from, &msg);
	UINT16 innerLength = 0;
	const BYTE* inner = stun_find_attr(&msg, STUN_ATTR_DATA, &innerLength);
	rdpStunMessage check = { 0 };
	if (!length || !inner || !stun_parse(&check, inner, innerLength) || !check_is_ours(ice, &check))
		FAIL("no check through the relay");

	/* the host's check comes in from a new port of its address, as from a symmetric NAT */
	struct sockaddr_in hostNat = hostAddr;
	hostNat.sin_port = htons(55555);
	BYTE checkBuffer[512] = { 0 };
	BYTE tid[STUN_TID_LENGTH] = { 0 };
	const size_t checkLength = host_check(ice, checkBuffer, sizeof(checkBuffer), tid, TRUE, FALSE);
	s = Stream_StaticInit(&sbuffer, reply, sizeof(reply));
	BYTE dataTid[STUN_TID_LENGTH] = { 0 };
	if (!checkLength || !stun_new_tid(dataTid) ||
	    !stun_write_header(s, TURN_DATA_INDICATION, dataTid) ||
	    !stun_write_xor_address(s, STUN_ATTR_XOR_PEER_ADDRESS, (struct sockaddr*)&hostNat) ||
	    !stun_write_attr(s, STUN_ATTR_DATA, checkBuffer, checkLength) || !stun_write_end(s))
		FAIL("Data indication");
	send_to(relay, &agentAddr, reply, Stream_GetPosition(s));

	/* answered through the relay, to the address it came from */
	BOOL answered = FALSE;
	for (size_t i = 0; (i < 32) && !answered; i++)
	{
		length = expect(ice, &d, relay, TURN_SEND_INDICATION, buffer, sizeof(buffer), &from, &msg);
		if (!length)
			break;
		inner = stun_find_attr(&msg, STUN_ATTR_DATA, &innerLength);
		answered = inner && stun_parse(&check, inner, innerLength) &&
		           (check.type == STUN_BINDING_SUCCESS) &&
		           (memcmp(check.tid, tid, sizeof(tid)) == 0) &&
		           stun_get_address(&msg, STUN_ATTR_XOR_PEER_ADDRESS, &peer, &peerLength) &&
		           same_addr((const struct sockaddr_in*)&peer, &hostNat);
	}
	if (!answered || !ice_is_nominated(ice))
		FAIL("the relayed check was not answered or did not nominate");

	/* the nominated pair gets a channel */
	length = expect(ice, &d, relay, TURN_CHANNEL_BIND_REQUEST, buffer, sizeof(buffer), &from, &msg);
	UINT32 channel = 0;
	if (!length || !stun_check_integrity(&msg, key, sizeof(key)) ||
	    !stun_get_attr_u32(&msg, STUN_ATTR_CHANNEL_NUMBER, &channel) ||
	    ((channel >> 16) != TURN_CHANNEL_MIN) ||
	    !stun_get_address(&msg, STUN_ATTR_XOR_PEER_ADDRESS, &peer, &peerLength) ||
	    !same_addr((const struct sockaddr_in*)&peer, &hostNat))
		FAIL("no ChannelBind for the nominated pair");
	BYTE bindTid[STUN_TID_LENGTH] = { 0 };
	memcpy(bindTid, msg.tid, sizeof(bindTid));

	/* until it is bound, data goes in Send indications */
	if (!ice_send(ice, (const BYTE*)"early", 5))
		FAIL("ice_send");
	if (!expect_send_indication(ice, &d, relay, "early", buffer, sizeof(buffer)))
		FAIL("data before the channel");

	/* the nominated peer was only learned from the host's check: it gets its own permission,
	 * refreshed apart from the channel */
	BOOL permitted = FALSE;
	for (size_t i = 0; (i < 32) && !permitted; i++)
	{
		length = expect(ice, &d, relay, TURN_CREATE_PERMISSION_REQUEST, buffer, sizeof(buffer),
		                &from, &msg);
		if (!length)
			break;
		permitted = stun_get_address(&msg, STUN_ATTR_XOR_PEER_ADDRESS, &peer, &peerLength) &&
		            same_addr((const struct sockaddr_in*)&peer, &hostNat);
	}
	if (!permitted)
		FAIL("no CreatePermission for the nominated peer");

	/* a failed ChannelBind: data goes on in Send indications ... */
	s = Stream_StaticInit(&sbuffer, reply, sizeof(reply));
	BYTE code500[4] = { 0, 0, 5, 0 };
	if (!stun_write_header(s, TURN_CHANNEL_BIND_ERROR, bindTid) ||
	    !stun_write_attr(s, STUN_ATTR_ERROR_CODE, code500, sizeof(code500)) ||
	    !stun_write_integrity(s, key, sizeof(key)) || !stun_write_fingerprint(s))
		FAIL("bind error");
	send_to(relay, &agentAddr, reply, Stream_GetPosition(s));
	/* time, not a number of rounds: the agent must have read the error before the send */
	for (const UINT64 end = GetTickCount64() + 200; GetTickCount64() < end;)
	{
		if (!ice_check(ice, deliver, &d))
			FAIL("ice_check");
		Sleep(2);
	}
	if (!ice_send(ice, (const BYTE*)"later", 5))
		FAIL("ice_send");
	if (!expect_send_indication(ice, &d, relay, "later", buffer, sizeof(buffer)))
		FAIL("no Send indication after the failed ChannelBind");

	/* ... and the same channel number is asked for again */
	length = expect(ice, &d, relay, TURN_CHANNEL_BIND_REQUEST, buffer, sizeof(buffer), &from, &msg);
	if (!length || !stun_get_attr_u32(&msg, STUN_ATTR_CHANNEL_NUMBER, &channel) ||
	    ((channel >> 16) != TURN_CHANNEL_MIN))
		FAIL("no second ChannelBind with the same number");
	s = Stream_StaticInit(&sbuffer, reply, sizeof(reply));
	if (!stun_write_header(s, TURN_CHANNEL_BIND_SUCCESS, msg.tid) ||
	    !stun_write_integrity(s, key, sizeof(key)) || !stun_write_fingerprint(s))
		FAIL("bind success");
	send_to(relay, &agentAddr, reply, Stream_GetPosition(s));

	/* now ChannelData both ways */
	for (size_t i = 0; i < 20; i++)
	{
		if (!ice_check(ice, deliver, &d))
			FAIL("ice_check");
		Sleep(2);
	}
	if (!ice_send(ice, (const BYTE*)"payload", 7))
		FAIL("ice_send");
	length = expect(ice, &d, relay, 0, buffer, sizeof(buffer), &from, &msg);
	if ((length != 4 + 8) || (buffer[0] != 0x40) || (buffer[1] != 0x00) || (buffer[3] != 7) ||
	    (memcmp(&buffer[4], "payload", 7) != 0))
		FAIL("no ChannelData");

	const BYTE channelData[] = { 0x40, 0x00, 0x00, 0x09, 'f', 'r', 'o', 'm',
		                         ' ',  'h',  'o',  's',  't', 0,   0,   0 };
	send_to(relay, &agentAddr, channelData, sizeof(channelData));
	for (size_t i = 0; (i < 200) && (d.count == 0); i++)
	{
		if (!ice_check(ice, deliver, &d))
			FAIL("ice_check");
		Sleep(2);
	}
	if ((d.count != 1) || (d.length != 9) || (memcmp(d.data, "from host", 9) != 0))
		FAIL("ChannelData not delivered");

	if (lost)
	{
		/* RFC 8656 5: 437 to a Refresh, the allocation is gone. The nominated pair runs
		 * through it: ICE fails. */
		ice_expire_timers(ice);
		length = expect(ice, &d, relay, TURN_REFRESH_REQUEST, buffer, sizeof(buffer), &from, &msg);
		if (!length)
			FAIL("no Refresh");
		BYTE code437[4] = { 0, 0, 4, 37 };
		s = Stream_StaticInit(&sbuffer, reply, sizeof(reply));
		if (!stun_write_header(s, TURN_REFRESH_ERROR, msg.tid) ||
		    !stun_write_attr(s, STUN_ATTR_ERROR_CODE, code437, sizeof(code437)) ||
		    !stun_write_fingerprint(s))
			FAIL("437");
		send_to(relay, &agentAddr, reply, Stream_GetPosition(s));
		BOOL failed = FALSE;
		for (const UINT64 end = GetTickCount64() + 2000; !failed && (GetTickCount64() < end);)
		{
			failed = !ice_check(ice, deliver, &d);
			Sleep(2);
		}
		if (!failed)
			FAIL("ICE went on after the relay lost the allocation");
		rc = TRUE;
		goto fail;
	}

	/* An error with a wrong MESSAGE-INTEGRITY is ignored once authenticated (RFC 8489 9.2.5):
	 * the Refresh is sent again, RTO 500 ms later (RFC 8489 6.2.1). */
	ice_expire_timers(ice);
	length = expect(ice, &d, relay, TURN_REFRESH_REQUEST, buffer, sizeof(buffer), &from, &msg);
	if (!length)
		FAIL("no Refresh");
	const UINT64 firstSend = GetTickCount64();
	BYTE refreshTid[STUN_TID_LENGTH] = { 0 };
	memcpy(refreshTid, msg.tid, sizeof(refreshTid));
	BYTE code400[4] = { 0, 0, 4, 0 };
	s = Stream_StaticInit(&sbuffer, reply, sizeof(reply));
	if (!stun_write_header(s, TURN_REFRESH_ERROR, refreshTid) ||
	    !stun_write_attr(s, STUN_ATTR_ERROR_CODE, code400, sizeof(code400)) ||
	    !stun_write_integrity(s, (const BYTE*)"wrong", 5) || !stun_write_fingerprint(s))
		FAIL("400");
	send_to(relay, &agentAddr, reply, Stream_GetPosition(s));
	BOOL resent = FALSE;
	for (size_t i = 0; (i < 64) && !resent; i++)
	{
		length = expect(ice, &d, relay, TURN_REFRESH_REQUEST, buffer, sizeof(buffer), &from, &msg);
		if (!length)
			break;
		resent = (memcmp(msg.tid, refreshTid, sizeof(refreshTid)) == 0);
	}
	const UINT64 waited = GetTickCount64() - firstSend;
	if (!resent || (waited < 400))
		FAIL("400 with a wrong key: Refresh resent %d after %" PRIu64 " ms", resent, waited);

	/* An unsigned error, as the gateway's relays send them, ends the transaction: no resend
	 * (the next would come 1 s later), and the next Refresh is a new one. */
	s = Stream_StaticInit(&sbuffer, reply, sizeof(reply));
	if (!stun_write_header(s, TURN_REFRESH_ERROR, refreshTid) ||
	    !stun_write_attr(s, STUN_ATTR_ERROR_CODE, code400, sizeof(code400)) ||
	    !stun_write_fingerprint(s))
		FAIL("unsigned 400");
	send_to(relay, &agentAddr, reply, Stream_GetPosition(s));
	for (const UINT64 end = GetTickCount64() + 1500; GetTickCount64() < end;)
	{
		if (!ice_check(ice, deliver, &d))
			FAIL("ice_check");
		int fromLength = (int)sizeof(from);
		const int got = _recvfrom(relay, (char*)buffer, (int)sizeof(buffer), 0,
		                          (struct sockaddr*)&from, &fromLength);
		if ((got > 0) && stun_parse(&msg, buffer, (size_t)got) &&
		    (msg.type == TURN_REFRESH_REQUEST) &&
		    (memcmp(msg.tid, refreshTid, sizeof(refreshTid)) == 0))
			FAIL("an unsigned 400 was ignored: the Refresh was resent");
		Sleep(2);
	}
	ice_expire_timers(ice);
	length = expect(ice, &d, relay, TURN_REFRESH_REQUEST, buffer, sizeof(buffer), &from, &msg);
	if (!length || (memcmp(msg.tid, refreshTid, sizeof(refreshTid)) == 0))
		FAIL("no new Refresh after the unsigned 400");
	memcpy(refreshTid, msg.tid, sizeof(refreshTid));
	s = Stream_StaticInit(&sbuffer, reply, sizeof(reply));
	if (!stun_write_header(s, TURN_REFRESH_SUCCESS, refreshTid) ||
	    !stun_write_attr_u32(s, STUN_ATTR_LIFETIME, 600) ||
	    !stun_write_integrity(s, key, sizeof(key)) || !stun_write_fingerprint(s))
		FAIL("refresh success");
	send_to(relay, &agentAddr, reply, Stream_GetPosition(s));
	/* read before the timers are forced again, or the answer sets the next refresh */
	for (const UINT64 end = GetTickCount64() + 200; GetTickCount64() < end;)
	{
		if (!ice_check(ice, deliver, &d))
			FAIL("ice_check");
		Sleep(2);
	}

	/* the refreshes: the allocation is kept (LIFETIME not 0), the channel and the nominated
	 * peer's permission are renewed, and data still flows */
	ice_expire_timers(ice);
	length = expect(ice, &d, relay, TURN_REFRESH_REQUEST, buffer, sizeof(buffer), &from, &msg);
	UINT32 lifetime = 0;
	if (!length || !stun_check_integrity(&msg, key, sizeof(key)) ||
	    !stun_get_attr_u32(&msg, STUN_ATTR_LIFETIME, &lifetime) || (lifetime == 0))
		FAIL("Refresh asks for LIFETIME %" PRIu32, lifetime);
	s = Stream_StaticInit(&sbuffer, reply, sizeof(reply));
	if (!stun_write_header(s, TURN_REFRESH_SUCCESS, msg.tid) ||
	    !stun_write_attr_u32(s, STUN_ATTR_LIFETIME, lifetime) ||
	    !stun_write_integrity(s, key, sizeof(key)) || !stun_write_fingerprint(s))
		FAIL("refresh success");
	send_to(relay, &agentAddr, reply, Stream_GetPosition(s));

	BOOL rebound = FALSE;
	permitted = FALSE;
	for (size_t i = 0; (i < 64) && (!rebound || !permitted); i++)
	{
		length = pump(ice, &d, relay, buffer, sizeof(buffer), &from);
		if (!length)
			break;
		if (!stun_parse(&msg, buffer, length) ||
		    !stun_get_address(&msg, STUN_ATTR_XOR_PEER_ADDRESS, &peer, &peerLength) ||
		    !same_addr((const struct sockaddr_in*)&peer, &hostNat))
			continue;
		if (msg.type == TURN_CHANNEL_BIND_REQUEST)
			rebound = stun_get_attr_u32(&msg, STUN_ATTR_CHANNEL_NUMBER, &channel) &&
			          ((channel >> 16) == TURN_CHANNEL_MIN);
		else if (msg.type == TURN_CREATE_PERMISSION_REQUEST)
			permitted = TRUE;
		else
			continue;
		s = Stream_StaticInit(&sbuffer, reply, sizeof(reply));
		if (!stun_write_header(s, msg.type | STUN_CLASS_SUCCESS, msg.tid) ||
		    !stun_write_integrity(s, key, sizeof(key)) || !stun_write_fingerprint(s))
			FAIL("refresh answers");
		send_to(relay, &agentAddr, reply, Stream_GetPosition(s));
	}
	if (!rebound || !permitted)
		FAIL("channel refreshed %d, permission refreshed %d", rebound, permitted);

	if (!ice_send(ice, (const BYTE*)"payload", 7))
		FAIL("ice_send");
	BOOL gotData = FALSE;
	for (size_t i = 0; (i < 32) && !gotData; i++)
	{
		length = pump(ice, &d, relay, buffer, sizeof(buffer), &from);
		if (!length)
			break;
		gotData =
		    (length == 4 + 8) && (buffer[0] == 0x40) && (memcmp(&buffer[4], "payload", 7) == 0);
	}
	if (!gotData)
		FAIL("no ChannelData after the refreshes");

	/* freeing the agent frees the allocation */
	ice_free(ice);
	ice = nullptr;
	int fromLength = (int)sizeof(from);
	BOOL freed = FALSE;
	for (size_t i = 0; (i < 64) && !freed; i++)
	{
		const int n = _recvfrom(relay, (char*)buffer, (int)sizeof(buffer), 0,
		                        (struct sockaddr*)&from, &fromLength);
		if (n <= 0)
			break;
		UINT32 lifetime = 1;
		freed = stun_parse(&msg, buffer, (size_t)n) && (msg.type == TURN_REFRESH_REQUEST) &&
		        stun_get_attr_u32(&msg, STUN_ATTR_LIFETIME, &lifetime) && (lifetime == 0);
	}
	if (!freed)
		FAIL("no Refresh with LIFETIME 0");

	rc = TRUE;
fail:
	ice_free(ice);
	free(remote);
	free(servers);
	if (host != INVALID_SOCKET)
		closesocket(host);
	if (anycast != INVALID_SOCKET)
		closesocket(anycast);
	if (relay != INVALID_SOCKET)
		closesocket(relay);
	return rc;
}

/* Two relays, as the gateway hands out. Relay A is reached through a 300 that carries REALM
 * and NONCE: the agent authenticates at the alternate server at once. Relay B's 401 has no
 * REALM: the realm from the gateway's list, which arrives quoted, is used. The host nominates
 * through relay A; once the timers are forced, relay B is freed (LIFETIME 0) and relay A kept. */
static BOOL alloc_success(SOCKET sock, const struct sockaddr_in* to, const rdpStunMessage* msg,
                          const struct sockaddr_in* relayed, const BYTE* key, BYTE* reply,
                          size_t size)
{
	wStream sbuffer = { 0 };
	wStream* s = Stream_StaticInit(&sbuffer, reply, size);
	if (!stun_write_header(s, TURN_ALLOCATE_SUCCESS, msg->tid) ||
	    !stun_write_xor_address(s, STUN_ATTR_XOR_RELAYED_ADDRESS,
	                            (const struct sockaddr*)relayed) ||
	    !stun_write_xor_address(s, STUN_ATTR_XOR_MAPPED_ADDRESS, (const struct sockaddr*)to) ||
	    !stun_write_attr_u32(s, STUN_ATTR_LIFETIME, 600) ||
	    !stun_write_integrity(s, key, TURN_LONG_TERM_KEY_LENGTH) || !stun_write_fingerprint(s))
		return FALSE;
	send_to(sock, to, reply, Stream_GetPosition(s));
	return TRUE;
}

/* the next Allocate on sock that carries USERNAME, skipping retransmitted unauthenticated ones */
static size_t expect_auth_allocate(rdpIce* ice, Delivered* d, SOCKET sock, BYTE* buffer,
                                   size_t size, struct sockaddr_in* from, rdpStunMessage* msg)
{
	for (size_t i = 0; i < 32; i++)
	{
		const size_t length = expect(ice, d, sock, TURN_ALLOCATE_REQUEST, buffer, size, from, msg);
		if (!length)
			return 0;
		if (stun_find_attr(msg, STUN_ATTR_USERNAME, &(UINT16){ 0 }))
			return length;
	}
	return 0;
}

static BOOL test_two_relays(void)
{
	BOOL rc = FALSE;
	rdpIce* ice = nullptr;
	char* remote = nullptr;
	char* servers = nullptr;
	Delivered d = { 0 };
	BYTE buffer[2048] = { 0 };
	BYTE reply[2048] = { 0 };
	BYTE key[TURN_LONG_TERM_KEY_LENGTH] = { 0 };
	struct sockaddr_in hostAddr = { 0 };
	struct sockaddr_in anycastAddr = { 0 };
	struct sockaddr_in relayAAddr = { 0 };
	struct sockaddr_in relayBAddr = { 0 };
	struct sockaddr_in from = { 0 };
	rdpStunMessage msg = { 0 };
	wStream sbuffer = { 0 };
	wStream* s = nullptr;
	size_t length = 0;
	SOCKET host = open_socket(&hostAddr);
	SOCKET anycast = open_socket(&anycastAddr);
	SOCKET relayA = open_socket(&relayAAddr);
	SOCKET relayB = open_socket(&relayBAddr);
	if ((host == INVALID_SOCKET) || (anycast == INVALID_SOCKET) || (relayA == INVALID_SOCKET) ||
	    (relayB == INVALID_SOCKET))
		FAIL("sockets");
	if (!stun_long_term_key(TURN_USER, TURN_REALM, TURN_PASSWORD, key))
		FAIL("key");

	remote = remote_description(&hostAddr);
	size_t serversLength = 0;
	(void)winpr_asprintf(
	    &servers, &serversLength,
	    "{\"turnServers\":["
	    "{\"url\":{\"secure\":false,\"host\":\"127.0.0.1\",\"port\":%u,\"transport\":null},"
	    "\"username\":\"" TURN_USER "\",\"password\":\"" TURN_PASSWORD "\","
	    "\"realm\":\"\\\"" TURN_REALM "\\\"\"},"
	    "{\"url\":{\"secure\":false,\"host\":\"127.0.0.1\",\"port\":%u,\"transport\":null},"
	    "\"username\":\"" TURN_USER "\",\"password\":\"" TURN_PASSWORD "\","
	    "\"realm\":\"\\\"" TURN_REALM "\\\"\"}]}",
	    ntohs(anycastAddr.sin_port), ntohs(relayBAddr.sin_port));
	ice = ice_new(WLog_Get("test.ice"), servers, remote, strlen(remote));
	if (!ice || !ice_start(ice))
		FAIL("ice_new/ice_start");

	/* relay A: a 300 with REALM and NONCE, then straight to an authenticated Allocate */
	length = expect(ice, &d, anycast, TURN_ALLOCATE_REQUEST, buffer, sizeof(buffer), &from, &msg);
	if (!length)
		FAIL("no Allocate at the anycast server");
	const struct sockaddr_in agentAddr = from;
	s = Stream_StaticInit(&sbuffer, reply, sizeof(reply));
	if (!stun_write_header(s, TURN_ALLOCATE_ERROR, msg.tid) ||
	    !stun_write_error_code(s, 300, "Try Alternate") ||
	    !write_plain_address(s, STUN_ATTR_ALTERNATE_SERVER, &relayAAddr) ||
	    !stun_write_attr(s, STUN_ATTR_REALM, TURN_REALM, strlen(TURN_REALM)) ||
	    !stun_write_attr(s, STUN_ATTR_NONCE, TURN_NONCE, strlen(TURN_NONCE)) || !stun_write_end(s))
		FAIL("300");
	send_to(anycast, &agentAddr, reply, Stream_GetPosition(s));
	length = expect(ice, &d, relayA, TURN_ALLOCATE_REQUEST, buffer, sizeof(buffer), &from, &msg);
	if (!length || !stun_find_attr(&msg, STUN_ATTR_USERNAME, &(UINT16){ 0 }) ||
	    !stun_check_integrity(&msg, key, sizeof(key)))
		FAIL("the first Allocate at the alternate server is not authenticated");
	struct sockaddr_in relayedA = relayAAddr;
	relayedA.sin_port = htons(40000);
	if (!alloc_success(relayA, &agentAddr, &msg, &relayedA, key, reply, sizeof(reply)))
		FAIL("Allocate success A");

	/* relay B: a 401 without REALM; the key needs the gateway's realm without its quotes */
	length = expect(ice, &d, relayB, TURN_ALLOCATE_REQUEST, buffer, sizeof(buffer), &from, &msg);
	if (!length)
		FAIL("no Allocate at relay B");
	s = Stream_StaticInit(&sbuffer, reply, sizeof(reply));
	if (!stun_write_header(s, TURN_ALLOCATE_ERROR, msg.tid) ||
	    !stun_write_error_code(s, 401, "Unauthorized") ||
	    !stun_write_attr(s, STUN_ATTR_NONCE, TURN_NONCE, strlen(TURN_NONCE)) || !stun_write_end(s))
		FAIL("401");
	send_to(relayB, &agentAddr, reply, Stream_GetPosition(s));
	length = expect_auth_allocate(ice, &d, relayB, buffer, sizeof(buffer), &from, &msg);
	if (!length || !stun_check_integrity(&msg, key, sizeof(key)))
		FAIL("relay B: no Allocate keyed with the unquoted realm");
	struct sockaddr_in relayedB = relayBAddr;
	relayedB.sin_port = htons(40001);
	if (!alloc_success(relayB, &agentAddr, &msg, &relayedB, key, reply, sizeof(reply)))
		FAIL("Allocate success B");

	if (!wait_description(ice, &d, &length))
		FAIL("description");

	/* the host nominates through relay A, from its NAT */
	struct sockaddr_in hostNat = hostAddr;
	hostNat.sin_port = htons(55556);
	BYTE checkBuffer[512] = { 0 };
	BYTE tid[STUN_TID_LENGTH] = { 0 };
	const size_t checkLength = host_check(ice, checkBuffer, sizeof(checkBuffer), tid, TRUE, FALSE);
	BYTE dataTid[STUN_TID_LENGTH] = { 0 };
	s = Stream_StaticInit(&sbuffer, reply, sizeof(reply));
	if (!checkLength || !stun_new_tid(dataTid) ||
	    !stun_write_header(s, TURN_DATA_INDICATION, dataTid) ||
	    !stun_write_xor_address(s, STUN_ATTR_XOR_PEER_ADDRESS, (struct sockaddr*)&hostNat) ||
	    !stun_write_attr(s, STUN_ATTR_DATA, checkBuffer, checkLength) || !stun_write_end(s))
		FAIL("Data indication");
	send_to(relayA, &agentAddr, reply, Stream_GetPosition(s));
	for (const UINT64 end = GetTickCount64() + 2000;
	     !ice_is_nominated(ice) && (GetTickCount64() < end);)
	{
		if (!ice_check(ice, deliver, &d))
			FAIL("ice_check");
		Sleep(2);
	}
	if (!ice_is_nominated(ice))
		FAIL("not nominated through relay A");

	/* relay B is freed, relay A is not */
	ice_expire_timers(ice);
	BOOL freed = FALSE;
	for (size_t i = 0; (i < 16) && !freed; i++)
	{
		length = expect(ice, &d, relayB, TURN_REFRESH_REQUEST, buffer, sizeof(buffer), &from, &msg);
		if (!length)
			break;
		UINT32 lifetime = 1;
		freed = stun_get_attr_u32(&msg, STUN_ATTR_LIFETIME, &lifetime) && (lifetime == 0) &&
		        stun_check_integrity(&msg, key, sizeof(key));
	}
	if (!freed)
		FAIL("relay B, not on the nominated pair, was not freed");
	for (const UINT64 end = GetTickCount64() + 300; GetTickCount64() < end;)
	{
		if (!ice_check(ice, deliver, &d))
			FAIL("ice_check");
		int fromLength = (int)sizeof(from);
		const int got = _recvfrom(relayA, (char*)buffer, (int)sizeof(buffer), 0,
		                          (struct sockaddr*)&from, &fromLength);
		UINT32 lifetime = 1;
		if ((got > 0) && stun_parse(&msg, buffer, (size_t)got) &&
		    (msg.type == TURN_REFRESH_REQUEST) &&
		    stun_get_attr_u32(&msg, STUN_ATTR_LIFETIME, &lifetime) && (lifetime == 0))
			FAIL("relay A, on the nominated pair, was freed");
		Sleep(2);
	}
	if (!ice_send(ice, (const BYTE*)"after trim", 10) ||
	    !expect_send_indication(ice, &d, relayA, "after trim", buffer, sizeof(buffer)))
		FAIL("no data through relay A after relay B was freed");

	rc = TRUE;
fail:
	ice_free(ice);
	free(remote);
	free(servers);
	if (host != INVALID_SOCKET)
		closesocket(host);
	if (anycast != INVALID_SOCKET)
		closesocket(anycast);
	if (relayA != INVALID_SOCKET)
		closesocket(relayA);
	if (relayB != INVALID_SOCKET)
		closesocket(relayB);
	return rc;
}

/* RFC 7065: relays that are not plain UDP are skipped. RFC 8489 6.3.3: an Allocate success
 * with an unknown comprehension-required attribute fails the relay. */
static BOOL test_turn_refused(void)
{
	BOOL rc = FALSE;
	rdpIce* ice = nullptr;
	char* remote = nullptr;
	char* servers = nullptr;
	Delivered d = { 0 };
	BYTE buffer[2048] = { 0 };
	BYTE reply[2048] = { 0 };
	BYTE key[TURN_LONG_TERM_KEY_LENGTH] = { 0 };
	struct sockaddr_in hostAddr = { 0 };
	struct sockaddr_in tcpAddr = { 0 };
	struct sockaddr_in relayAddr = { 0 };
	struct sockaddr_in from = { 0 };
	rdpStunMessage msg = { 0 };
	wStream sbuffer = { 0 };
	wStream* s = nullptr;
	size_t length = 0;
	SOCKET host = open_socket(&hostAddr);
	SOCKET tcp = open_socket(&tcpAddr);
	SOCKET relay = open_socket(&relayAddr);
	if ((host == INVALID_SOCKET) || (tcp == INVALID_SOCKET) || (relay == INVALID_SOCKET))
		FAIL("sockets");
	if (!stun_long_term_key(TURN_USER, TURN_REALM, TURN_PASSWORD, key))
		FAIL("key");

	remote = remote_description(&hostAddr);
	size_t serversLength = 0;
	const unsigned tcpPort = ntohs(tcpAddr.sin_port);
	(void)winpr_asprintf(
	    &servers, &serversLength,
	    "{\"turnServers\":["
	    "{\"url\":{\"secure\":false,\"host\":\"127.0.0.1\",\"port\":%u,\"transport\":\"tcp\"},"
	    "\"username\":\"" TURN_USER "\",\"password\":\"" TURN_PASSWORD "\"},"
	    "{\"url\":{\"secure\":true,\"host\":\"127.0.0.1\",\"port\":%u,\"transport\":null},"
	    "\"username\":\"" TURN_USER "\",\"password\":\"" TURN_PASSWORD "\"},"
	    "{\"url\":\"turn:127.0.0.1:%u?transport=tcp\","
	    "\"username\":\"" TURN_USER "\",\"password\":\"" TURN_PASSWORD "\"},"
	    "{\"url\":\"turn:127.0.0.1:%u?transport=udp\","
	    "\"username\":\"" TURN_USER "\",\"password\":\"" TURN_PASSWORD "\","
	    "\"realm\":\"" TURN_REALM "\"}]}",
	    tcpPort, tcpPort, tcpPort, ntohs(relayAddr.sin_port));
	ice = ice_new(WLog_Get("test.ice"), servers, remote, strlen(remote));
	if (!ice || !ice_start(ice))
		FAIL("ice_new/ice_start");

	length = expect(ice, &d, relay, TURN_ALLOCATE_REQUEST, buffer, sizeof(buffer), &from, &msg);
	if (!length)
		FAIL("no Allocate at the UDP relay");
	const struct sockaddr_in agentAddr = from;
	s = Stream_StaticInit(&sbuffer, reply, sizeof(reply));
	if (!stun_write_header(s, TURN_ALLOCATE_ERROR, msg.tid) ||
	    !stun_write_error_code(s, 401, "Unauthorized") ||
	    !stun_write_attr(s, STUN_ATTR_REALM, TURN_REALM, strlen(TURN_REALM)) ||
	    !stun_write_attr(s, STUN_ATTR_NONCE, TURN_NONCE, strlen(TURN_NONCE)) || !stun_write_end(s))
		FAIL("401");
	send_to(relay, &agentAddr, reply, Stream_GetPosition(s));

	length = expect(ice, &d, relay, TURN_ALLOCATE_REQUEST, buffer, sizeof(buffer), &from, &msg);
	if (!length || !stun_check_integrity(&msg, key, sizeof(key)))
		FAIL("no authenticated Allocate");
	struct sockaddr_in relayed = relayAddr;
	relayed.sin_port = htons(40000);
	s = Stream_StaticInit(&sbuffer, reply, sizeof(reply));
	if (!stun_write_header(s, TURN_ALLOCATE_SUCCESS, msg.tid) ||
	    !stun_write_xor_address(s, STUN_ATTR_XOR_RELAYED_ADDRESS, (struct sockaddr*)&relayed) ||
	    !stun_write_xor_address(s, STUN_ATTR_XOR_MAPPED_ADDRESS, (struct sockaddr*)&agentAddr) ||
	    !stun_write_attr_u32(s, 0x7F02, 0) || !stun_write_integrity(s, key, sizeof(key)) ||
	    !stun_write_fingerprint(s))
		FAIL("Allocate success");
	send_to(relay, &agentAddr, reply, Stream_GetPosition(s));

	/* only the host candidate: the relay failed */
	const char* description = wait_description(ice, &d, &length);
	if (!description || !check_description(ice, description, length, 1, nullptr))
		FAIL("description");

	int fromLength = (int)sizeof(from);
	if (_recvfrom(tcp, (char*)buffer, (int)sizeof(buffer), 0, (struct sockaddr*)&from,
	              &fromLength) > 0)
		FAIL("a relay that is not plain UDP was used");

	rc = TRUE;
fail:
	ice_free(ice);
	free(remote);
	free(servers);
	if (host != INVALID_SOCKET)
		closesocket(host);
	if (tcp != INVALID_SOCKET)
		closesocket(tcp);
	if (relay != INVALID_SOCKET)
		closesocket(relay);
	return rc;
}

int TestIce(int argc, char* argv[])
{
	WINPR_UNUSED(argc);
	WINPR_UNUSED(argv);

	if (!winpr_InitializeSSL(WINPR_SSL_INIT_DEFAULT))
		return -1;
	/* the host's candidates are JSON */
	WINPR_JSON* probe = WINPR_JSON_Parse("{}");
	if (!probe)
	{
		(void)fprintf(stderr, "built without JSON, skipped\n");
		return 0;
	}
	WINPR_JSON_Delete(probe);
	if (!test_direct())
		return -1;
	if (!test_turn(FALSE))
		return -1;
	if (!test_turn(TRUE))
		return -1;
	if (!test_turn_refused())
		return -1;
	if (!test_two_relays())
		return -1;
	return 0;
}
