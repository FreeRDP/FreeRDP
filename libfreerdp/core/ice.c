/**
 * FreeRDP: A Remote Desktop Protocol Implementation
 * ICE (RFC 8445, controlled agent) with a TURN client (RFC 8656), for the Azure Virtual Desktop
 * UDP transport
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
 * What the Azure Virtual Desktop host expects, as seen from Microsoft's clients:
 *
 * - The host sends its candidates as JSON on the "conctrl" channel (PDU 0x15): "Username" and
 *   "Password" (ICE short-term credentials), "Candidates" (host, server-reflexive and relayed,
 *   all values strings), "PacingMs", "StunTimeoutMs", "StunRetryCount".
 * - The client gathers a host candidate, a server-reflexive one and a relayed one per TURN
 *   server of the gateway's iceServersConfig, and answers with the same JSON shape
 *   (ice_get_local_description()).
 * - The host is the controlling agent. It nominates a pair with USE-CANDIDATE, usually our relay
 *   and its NAT address, as its NAT maps every destination to a new port. The client then sends
 *   the RDP-UDP SYN on that pair, through the TURN channel.
 *
 * Only IPv4 and UDP. Checks use the host's pacing and retransmission values.
 */

#include <freerdp/config.h>

#include <stdio.h>
#include <string.h>

#include <winpr/assert.h>
#include <winpr/cast.h>
#include <winpr/crypto.h>
#include <winpr/json.h>
#include <winpr/stream.h>
#include <winpr/string.h>
#include <winpr/sysinfo.h>

#include <freerdp/crypto/crypto.h>

#ifndef _WIN32
#include <netdb.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#endif

#include "stun.h"
#include "ice.h"

#define ICE_MAX_TURN 2
#define ICE_BASES (1 + ICE_MAX_TURN) /* 0: our socket directly, 1 + i: relayed by TURN i */
#define ICE_MAX_PEERS 24
/* TURN transactions last up to 39.5 s when unanswered, the host's checks about 27 s */
#define ICE_MAX_TX 128
/* Room for the longest request: USERNAME, REALM and NONCE at their maximum (RFC 8489 14.3, 14.9,
 * 14.10) take about 2.1 KB. Datagrams are at most 1232 bytes of RDP-UDP plus 36 for a Send
 * indication. */
#define ICE_DATAGRAM 4096
/* RFC 8489 14.3: USERNAME is less than 513 bytes; the same bound for the TURN password */
#define ICE_MAX_CREDENTIAL 512
/* RFC 8489 14.9, 14.10: REALM and NONCE are less than 128 characters, up to 763 bytes */
#define STUN_MAX_REALM 763
#define STUN_MAX_NONCE 763
#define ICE_UFRAG_LENGTH 12
/* 32 random bytes in base64, 44 characters: the host's own password has this form, and the host
 * refused every check keyed with a 32-character ice-char password (live, 2026-12-08), although
 * RFC 8839 5.4 allows it and has no "=" in ice-char. */
#define ICE_PASSWORD_BYTES 32

#define ICE_GATHER_TIMEOUT_MS 3000
/* From the start, with gathering and the trip of our candidates over conctrl. Windows App gives
 * ICE and the RDP-UDP SYN 8 s ("Using connection timeout value 8"); the host nominates within
 * about 2 s. The session stays on TCP meanwhile. */
#define ICE_NOMINATION_TIMEOUT_MS 10000
/* Checks start at the host's StunTimeoutMs and double, 8 sends, as Windows App does (100 ms to
 * 12.8 s, a pair fails after about 25.5 s). The host's StunRetryCount does not match its own
 * client and only raises the count. */
#define ICE_CHECK_MAX_SENDS 8
/* Windows App drops every relay but the nominated pair's about 25 s after the nomination; until
 * then a later nomination with a higher priority may still use them (RFC 8445 8.1.1). */
#define ICE_TRIM_RELAYS_MS 30000
/* RFC 8489 6.2.1: RTO 500 ms, doubled after each send, Rc 7 sends, then Rm 16 RTOs: a
 * transaction fails after 39.5 s without an answer */
#define TURN_RTO_MS 500
#define TURN_MAX_SENDS 7
#define TURN_LAST_WAIT_RTOS 16
#define TURN_MAX_REDIRECTS 3
#define TURN_LIFETIME 600
/* Permissions last 300 s and channel bindings 600 s (RFC 8656). A permission is refreshed with
 * its own CreatePermission, also for a peer with a channel: a refresh that comes late, or a
 * ChannelBind the relay does not answer, stops the relay forwarding at the 300 s mark. */
#define TURN_PERMISSION_REFRESH_MS 120000
#define TURN_CHANNEL_REFRESH_MS 240000
#define TURN_MAX_REFRESH_MS 120000 /* allocation refresh, at most this far apart */
#define TURN_REBIND_MS 5000        /* a new channel after a failed ChannelBind */

/* RFC 8445 5.1.2.1 type preferences */
#define ICE_TYPE_HOST 126
#define ICE_TYPE_PRFLX 110
#define ICE_TYPE_SRFLX 100
#define ICE_TYPE_RELAY 0

/* The candidate types of the JSON */
#define ICE_JSON_HOST "0"
#define ICE_JSON_SRFLX "1"
#define ICE_JSON_RELAY "3"

typedef enum
{
	TURN_STATE_IDLE,
	TURN_STATE_ALLOCATING,
	TURN_STATE_READY,
	TURN_STATE_FAILED
} TURN_STATE;

typedef struct
{
	char* host;
	UINT16 port;
	char* username;
	char* password;
	char* realmHint;

	struct sockaddr_in server; /* after any 300 Try Alternate */
	TURN_STATE state;
	UINT32 redirects;

	char realm[STUN_MAX_REALM + 1];
	BYTE nonce[STUN_MAX_NONCE];
	size_t nonceLength;
	BYTE key[TURN_LONG_TERM_KEY_LENGTH];
	BOOL haveKey;
	BOOL featuresSeen; /* RFC 8489 9.2: the nonce cookie was logged */

	struct sockaddr_in relayed;
	struct sockaddr_in mapped;
	UINT32 lifetime;
	UINT64 refreshDue;
	UINT64 expires; /* the allocation's end, as of the last answered Allocate or Refresh */
	UINT16 nextChannel;
} iceTurn;

typedef struct
{
	struct sockaddr_in addr;
	UINT32 priority;
	BOOL candidate; /* from the host's list, not learned from one of its checks */
	BOOL queued[ICE_BASES];
	BOOL checked[ICE_BASES]; /* our check got an answer */
	BOOL heard[ICE_BASES];   /* its check came in */

	/* per TURN allocation */
	BOOL permission[ICE_MAX_TURN];
	BOOL permissionAsked[ICE_MAX_TURN];
	UINT64 permissionDue[ICE_MAX_TURN];
	UINT16 channel[ICE_MAX_TURN];
	BOOL channelBound[ICE_MAX_TURN];
	UINT64 channelDue[ICE_MAX_TURN];
} icePeer;

typedef enum
{
	ICE_TX_ALLOCATE,
	ICE_TX_REFRESH,
	ICE_TX_PERMISSION,
	ICE_TX_CHANNEL_BIND,
	ICE_TX_CHECK
} ICE_TX_KIND;

typedef struct
{
	BOOL used;
	ICE_TX_KIND kind;
	BYTE tid[STUN_TID_LENGTH];
	size_t turn; /* TURN requests */
	size_t base; /* checks */
	size_t peer;
	UINT32 lifetime; /* Refresh */
	UINT32 sends;
	UINT32 maxSends;
	UINT32 rto;
	UINT64 due;
	UINT32 authRetries;
} iceTx;

typedef struct
{
	size_t base;
	size_t peer;
} icePair;

struct rdp_ice
{
	wLog* log;
	SOCKET sockfd;
	struct sockaddr_in local;

	char ufrag[ICE_UFRAG_LENGTH + 1];
	char* password;
	char* remoteUfrag;
	char* remotePassword;
	UINT32 pacingMs;
	UINT32 stunTimeoutMs;
	UINT32 stunRetryCount;
	UINT64 tieBreaker;

	iceTurn turn[ICE_MAX_TURN];
	size_t turnCount;
	icePeer peers[ICE_MAX_PEERS];
	size_t peerCount;
	iceTx tx[ICE_MAX_TX];

	icePair queue[ICE_BASES * ICE_MAX_PEERS];
	size_t queueHead;
	size_t queueCount;
	UINT64 nextCheck;

	UINT64 started;
	UINT64 gatherDeadline;
	BOOL gathered;
	char* description;
	size_t descriptionLength;

	BOOL nominated;
	UINT64 nominatedAt;
	BOOL relaysTrimmed;
	size_t selectedBase;
	size_t selectedPeer;
	BOOL hostChecksSeen;
	UINT64 rebindDue; /* the nominated pair lost its channel; 0 if it has one */
	BOOL failed;
	UINT32 dropped;

	BYTE buffer[ICE_DATAGRAM];
};

WINPR_ATTR_NODISCARD
static UINT64 ice_now(void)
{
	return GetTickCount64();
}

static const char* ice_addr_str(const struct sockaddr_in* addr, char* buffer, size_t size)
{
	WINPR_ASSERT(addr);
	const BYTE* b = (const BYTE*)&addr->sin_addr;
	(void)_snprintf(buffer, size, "%u.%u.%u.%u:%u", b[0], b[1], b[2], b[3], ntohs(addr->sin_port));
	return buffer;
}

#define ADDR(a) ice_addr_str((a), (char[32]){ 0 }, 32)

WINPR_ATTR_NODISCARD
static BOOL ice_addr_equal(const struct sockaddr_in* a, const struct sockaddr_in* b)
{
	return (a->sin_family == b->sin_family) && (a->sin_port == b->sin_port) &&
	       (memcmp(&a->sin_addr, &b->sin_addr, sizeof(a->sin_addr)) == 0);
}

/* "a.b.c.d:port"; IPv6 ("[...]:port") is not supported */
WINPR_ATTR_NODISCARD
static BOOL ice_parse_address(const char* str, struct sockaddr_in* addr)
{
	unsigned b[4] = WINPR_C_ARRAY_INIT;
	unsigned port = 0;
	char tail = 0;
	if (!str || (sscanf(str, "%u.%u.%u.%u:%u%c", &b[0], &b[1], &b[2], &b[3], &port, &tail) != 5))
		return FALSE;
	if ((b[0] > 255) || (b[1] > 255) || (b[2] > 255) || (b[3] > 255) || (port == 0) ||
	    (port > UINT16_MAX))
		return FALSE;
	memset(addr, 0, sizeof(*addr));
	addr->sin_family = AF_INET;
	addr->sin_port = htons((UINT16)port);
	BYTE* p = (BYTE*)&addr->sin_addr;
	for (size_t i = 0; i < 4; i++)
		p[i] = (BYTE)b[i];
	return TRUE;
}

WINPR_ATTR_NODISCARD
static BOOL ice_from_storage(const struct sockaddr_storage* in, struct sockaddr_in* out)
{
	if (in->ss_family != AF_INET)
		return FALSE;
	memcpy(out, in, sizeof(*out));
	return TRUE;
}

WINPR_ATTR_NODISCARD
static UINT32 ice_priority(BYTE typePreference, UINT16 localPreference)
{
	/* RFC 8445 5.1.2.1, component 1 */
	return ((UINT32)typePreference << 24) | ((UINT32)localPreference << 8) | (256u - 1u);
}

WINPR_ATTR_NODISCARD
static UINT16 ice_local_preference(size_t base)
{
	return (UINT16)(65534 - ((base == 0) ? 0 : (base - 1)));
}

static void ice_free_string(char** str)
{
	if (*str)
	{
		memset(*str, 0, strlen(*str));
		free(*str);
		*str = nullptr;
	}
}

/* ---- configuration ---------------------------------------------------------------------- */

WINPR_ATTR_NODISCARD
static const char* ice_json_string(const WINPR_JSON* object, const char* key)
{
	WINPR_JSON* item = WINPR_JSON_GetObjectItemCaseSensitive(object, key);
	if (!item || !WINPR_JSON_IsString(item))
		return nullptr;
	return WINPR_JSON_GetStringValue(item);
}

WINPR_ATTR_NODISCARD
static UINT32 ice_json_uint(const WINPR_JSON* object, const char* key, UINT32 fallback)
{
	WINPR_JSON* item = WINPR_JSON_GetObjectItemCaseSensitive(object, key);
	if (item && WINPR_JSON_IsNumber(item))
	{
		const double value = WINPR_JSON_GetNumberValue(item);
		return ((value >= 0) && (value <= UINT32_MAX)) ? (UINT32)value : fallback;
	}
	const char* str = ice_json_string(object, key);
	if (!str || !*str)
		return fallback;
	char* end = nullptr;
	const unsigned long value = strtoul(str, &end, 10);
	return (end && (*end == '\0') && (value <= UINT32_MAX)) ? (UINT32)value : fallback;
}

/* "url" is {"secure": false, "host": ..., "port": ..., "transport": null}; also takes
 * "turn:host:port?transport=udp" (RFC 7065). Only UDP without TLS is implemented: a relay
 * reached over TCP or TLS would cost the whole Allocate retry time before it fails. */
WINPR_ATTR_NODISCARD
static BOOL ice_parse_turn_url(WINPR_JSON* url, iceTurn* turn)
{
	if (WINPR_JSON_IsObject(url))
	{
		WINPR_JSON* secure = WINPR_JSON_GetObjectItemCaseSensitive(url, "secure");
		WINPR_JSON* transport = WINPR_JSON_GetObjectItemCaseSensitive(url, "transport");
		if (secure && WINPR_JSON_IsTrue(secure))
			return FALSE;
		if (transport && !WINPR_JSON_IsNull(transport))
		{
			const char* name =
			    WINPR_JSON_IsString(transport) ? WINPR_JSON_GetStringValue(transport) : nullptr;
			if (!name || (_stricmp(name, "udp") != 0))
				return FALSE;
		}
		const char* host = ice_json_string(url, "host");
		if (!host || !*host)
			return FALSE;
		turn->host = _strdup(host);
		turn->port = (UINT16)ice_json_uint(url, "port", 3478);
		return turn->host != nullptr;
	}

	if (!WINPR_JSON_IsString(url))
		return FALSE;
	const char* str = WINPR_JSON_GetStringValue(url);
	if (!str)
		return FALSE;
	if (_strnicmp(str, "turn:", 5) == 0)
		str += 5;
	else if (_strnicmp(str, "turns:", 6) == 0)
		return FALSE; /* TLS to the relay is not implemented */
	const char* query = strchr(str, '?');
	if (query && (_strnicmp(query + 1, "transport=", 10) == 0) &&
	    ((_strnicmp(query + 11, "udp", 3) != 0) || ((query[14] != '\0') && (query[14] != '&'))))
		return FALSE;
	const size_t length = strcspn(str, ":?");
	if (length == 0)
		return FALSE;
	UINT16 port = 3478;
	if (str[length] == ':')
	{
		char* end = nullptr;
		const unsigned long value = strtoul(&str[length + 1], &end, 10);
		if ((value == 0) || (value > UINT16_MAX) || !end || ((*end != '\0') && (*end != '?')))
			return FALSE;
		port = (UINT16)value;
	}
	turn->host = strndup(str, length);
	turn->port = port;
	return turn->host != nullptr;
}

WINPR_ATTR_NODISCARD
static BOOL ice_parse_servers(rdpIce* ice, const char* config)
{
	if (!config)
		return TRUE;

	WINPR_JSON* root = WINPR_JSON_Parse(config);
	if (!root)
	{
		WLog_Print(ice->log, WLOG_WARN, "iceServersConfig does not parse, no TURN");
		return TRUE;
	}

	WINPR_JSON* servers = WINPR_JSON_GetObjectItemCaseSensitive(root, "turnServers");
	const size_t count = WINPR_JSON_IsArray(servers) ? WINPR_JSON_GetArraySize(servers) : 0;
	for (size_t i = 0; (i < count) && (ice->turnCount < ICE_MAX_TURN); i++)
	{
		WINPR_JSON* entry = WINPR_JSON_GetArrayItem(servers, i);
		iceTurn* turn = &ice->turn[ice->turnCount];
		const char* username = ice_json_string(entry, "username");
		const char* password = ice_json_string(entry, "password");
		const char* realm = ice_json_string(entry, "realm");
		if (!username || !password || (strlen(username) > ICE_MAX_CREDENTIAL) ||
		    (strlen(password) > ICE_MAX_CREDENTIAL) ||
		    (realm && (strlen(realm) > ICE_MAX_CREDENTIAL)) ||
		    !ice_parse_turn_url(WINPR_JSON_GetObjectItemCaseSensitive(entry, "url"), turn))
		{
			free(turn->host);
			turn->host = nullptr;
			WLog_Print(ice->log, WLOG_WARN, "TURN server %" PRIuz " not usable, skipped", i);
			continue;
		}
		turn->username = _strdup(username);
		turn->password = _strdup(password);
		/* the gateway sends it as "\"rtcmedia\"", with the quotes in the value */
		if (realm)
		{
			const size_t realmLength = strlen(realm);
			if ((realmLength >= 2) && (realm[0] == '"') && (realm[realmLength - 1] == '"'))
				turn->realmHint = strndup(&realm[1], realmLength - 2);
			else
				turn->realmHint = _strdup(realm);
		}
		else
			turn->realmHint = nullptr;
		if (!turn->username || !turn->password || (realm && !turn->realmHint))
		{
			/* not counted yet, so ice_free would not see it */
			free(turn->host);
			turn->host = nullptr;
			ice_free_string(&turn->username);
			ice_free_string(&turn->password);
			free(turn->realmHint);
			turn->realmHint = nullptr;
			WINPR_JSON_Delete(root);
			return FALSE;
		}
		turn->nextChannel = TURN_CHANNEL_MIN;
		ice->turnCount++;
	}
	WINPR_JSON_Delete(root);
	WLog_Print(ice->log, WLOG_INFO, "%" PRIuz " TURN server(s) of %" PRIuz " usable",
	           ice->turnCount, count);
	return TRUE;
}

WINPR_ATTR_NODISCARD
static size_t ice_find_peer(const rdpIce* ice, const struct sockaddr_in* addr)
{
	for (size_t i = 0; i < ice->peerCount; i++)
	{
		if (ice_addr_equal(&ice->peers[i].addr, addr))
			return i;
	}
	return SIZE_MAX;
}

WINPR_ATTR_NODISCARD
static size_t ice_add_peer(rdpIce* ice, const struct sockaddr_in* addr, UINT32 priority,
                           BOOL candidate)
{
	const size_t found = ice_find_peer(ice, addr);
	if (found != SIZE_MAX)
		return found;
	if (ice->peerCount >= ICE_MAX_PEERS)
		return SIZE_MAX;
	icePeer* peer = &ice->peers[ice->peerCount];
	memset(peer, 0, sizeof(*peer));
	peer->addr = *addr;
	peer->priority = priority;
	peer->candidate = candidate;
	return ice->peerCount++;
}

WINPR_ATTR_NODISCARD
static BOOL ice_parse_remote(rdpIce* ice, const char* json, size_t length)
{
	WINPR_JSON* root = WINPR_JSON_ParseWithLength(json, length);
	if (!root)
	{
		WLog_Print(ice->log, WLOG_ERROR, "the host's candidates do not parse");
		return FALSE;
	}

	BOOL rc = FALSE;
	const char* ufrag = ice_json_string(root, "Username");
	const char* password = ice_json_string(root, "Password");
	if (!ufrag || !password || !*ufrag || !*password)
	{
		WLog_Print(ice->log, WLOG_ERROR, "the host's candidates have no ICE credentials");
		goto out;
	}
	ice->remoteUfrag = _strdup(ufrag);
	ice->remotePassword = _strdup(password);
	if (!ice->remoteUfrag || !ice->remotePassword)
		goto out;

	ice->pacingMs = ice_json_uint(root, "PacingMs", 50);
	ice->stunTimeoutMs = ice_json_uint(root, "StunTimeoutMs", 100);
	ice->stunRetryCount = ice_json_uint(root, "StunRetryCount", 3);
	if ((ice->pacingMs < 5) || (ice->pacingMs > 1000))
		ice->pacingMs = 50;
	if ((ice->stunTimeoutMs < 50) || (ice->stunTimeoutMs > 3000))
		ice->stunTimeoutMs = 100;
	if (ice->stunRetryCount > 8)
		ice->stunRetryCount = 3;

	WINPR_JSON* candidates = WINPR_JSON_GetObjectItemCaseSensitive(root, "Candidates");
	const UINT32 count = ice_json_uint(candidates, "count", 0);
	for (UINT32 i = 0; (i < count) && (i < 64); i++)
	{
		char key[16] = WINPR_C_ARRAY_INIT;
		(void)_snprintf(key, sizeof(key), "%" PRIu32, i);
		WINPR_JSON* c = WINPR_JSON_GetObjectItemCaseSensitive(candidates, key);
		if (!c)
			continue;
		const char* transport = ice_json_string(c, "transport");
		struct sockaddr_in addr = WINPR_C_ARRAY_INIT;
		if ((transport && (_stricmp(transport, "udp") != 0)) ||
		    !ice_parse_address(ice_json_string(c, "transportAddress"), &addr))
		{
			WLog_Print(ice->log, WLOG_DEBUG, "host candidate %" PRIu32 " skipped (not UDP/IPv4)",
			           i);
			continue;
		}
		const UINT32 priority = ice_json_uint(c, "priority", 0);
		if (ice_add_peer(ice, &addr, priority, TRUE) == SIZE_MAX)
			break;
		WLog_Print(ice->log, WLOG_INFO, "host candidate %" PRIu32 ": type %s, %s", i,
		           ice_json_string(c, "type") ? ice_json_string(c, "type") : "?", ADDR(&addr));
	}
	rc = TRUE;
out:
	WINPR_JSON_Delete(root);
	return rc;
}

/* ---- lifetime --------------------------------------------------------------------------- */

WINPR_ATTR_NODISCARD
static BOOL ice_new_credentials(rdpIce* ice)
{
	static const char alphabet[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789";
	BYTE random[ICE_UFRAG_LENGTH] = WINPR_C_ARRAY_INIT;
	if (winpr_RAND(random, sizeof(random)) < 0)
		return FALSE;
	for (size_t i = 0; i < ICE_UFRAG_LENGTH; i++)
		ice->ufrag[i] = alphabet[random[i] % (sizeof(alphabet) - 1)];
	ice->ufrag[ICE_UFRAG_LENGTH] = '\0';

	BYTE secret[ICE_PASSWORD_BYTES] = WINPR_C_ARRAY_INIT;
	if (winpr_RAND(secret, sizeof(secret)) < 0)
		return FALSE;
	ice->password = crypto_base64_encode(secret, sizeof(secret));
	memset(secret, 0, sizeof(secret));
	if (!ice->password)
		return FALSE;
	return winpr_RAND(&ice->tieBreaker, sizeof(ice->tieBreaker)) >= 0;
}

rdpIce* ice_new(wLog* log, const char* iceServers, const char* remote, size_t remoteLength)
{
	WINPR_ASSERT(log);
	WINPR_ASSERT(remote);

	rdpIce* ice = calloc(1, sizeof(rdpIce));
	if (!ice)
		return nullptr;
	ice->log = log;
	ice->sockfd = INVALID_SOCKET;

	if (!ice_new_credentials(ice) || !ice_parse_servers(ice, iceServers) ||
	    !ice_parse_remote(ice, remote, remoteLength))
	{
		ice_free(ice);
		return nullptr;
	}
	return ice;
}

/* ---- sending ---------------------------------------------------------------------------- */

static void ice_sendto(rdpIce* ice, const struct sockaddr_in* to, const BYTE* data, size_t length)
{
	const int rc = _sendto(ice->sockfd, (const char*)data, WINPR_ASSERTING_INT_CAST(int, length), 0,
	                       (const struct sockaddr*)to, (int)sizeof(*to));
	if (rc < 0)
		WLog_Print(ice->log, WLOG_DEBUG, "sendto %s failed with %d, counts as lost", ADDR(to),
		           WSAGetLastError());
}

/* The STUN writers grow a stream that runs out of room, onto the heap and away from the
 * caller's buffer, which is what gets sent. A message that does not fit the buffer is therefore
 * not sent, and the heap copy is freed. */
WINPR_ATTR_NODISCARD
static BOOL ice_stream_done(rdpIce* ice, wStream* s, const BYTE* buffer, BOOL built)
{
	WINPR_ASSERT(ice);
	WINPR_ASSERT(s);
	if (Stream_Buffer(s) == buffer)
		return built;
	WLog_Print(ice->log, WLOG_WARN, "a %" PRIuz " byte message does not fit a datagram, not sent",
	           Stream_GetPosition(s));
	Stream_Free(s, TRUE);
	return FALSE;
}

/* Sends to addr from a base: directly, or through TURN, as ChannelData on channel (0 for
 * none) or a Send indication. */
WINPR_ATTR_NODISCARD
static BOOL ice_send_to_addr_on_channel(rdpIce* ice, size_t base, const struct sockaddr_in* addr,
                                        UINT16 channel, const BYTE* data, size_t length)
{
	if (base == 0)
	{
		ice_sendto(ice, addr, data, length);
		return TRUE;
	}

	iceTurn* turn = &ice->turn[base - 1];
	if (turn->state != TURN_STATE_READY)
		return TRUE; /* lost */

	BYTE buffer[ICE_DATAGRAM] = WINPR_C_ARRAY_INIT;
	wStream sbuffer = WINPR_C_ARRAY_INIT;
	wStream* s = Stream_StaticInit(&sbuffer, buffer, sizeof(buffer));
	BOOL built = FALSE;
	if (channel != 0)
		built = turn_write_channel_data(s, channel, data, length);
	else
	{
		BYTE tid[STUN_TID_LENGTH] = WINPR_C_ARRAY_INIT;
		built =
		    stun_new_tid(tid) && stun_write_header(s, TURN_SEND_INDICATION, tid) &&
		    stun_write_xor_address(s, STUN_ATTR_XOR_PEER_ADDRESS, (const struct sockaddr*)addr) &&
		    stun_write_attr(s, STUN_ATTR_DATA, data, length) && stun_write_end(s);
	}
	if (!ice_stream_done(ice, s, buffer, built))
		return FALSE;
	ice_sendto(ice, &turn->server, buffer, Stream_GetPosition(s));
	return TRUE;
}

/* Sends to an address that is not among the peers, from a base: Send indications only */
WINPR_ATTR_NODISCARD
static BOOL ice_send_to_addr(rdpIce* ice, size_t base, const struct sockaddr_in* addr,
                             const BYTE* data, size_t length)
{
	return ice_send_to_addr_on_channel(ice, base, addr, 0, data, length);
}

/* Sends to a peer from a base: directly, or through TURN (ChannelData once a channel is
 * bound, a Send indication until then). */
WINPR_ATTR_NODISCARD
static BOOL ice_send_on_base(rdpIce* ice, size_t base, size_t peerIndex, const BYTE* data,
                             size_t length)
{
	WINPR_ASSERT(peerIndex < ice->peerCount);
	const icePeer* peer = &ice->peers[peerIndex];
	const UINT16 channel =
	    ((base > 0) && peer->channelBound[base - 1]) ? peer->channel[base - 1] : 0;
	return ice_send_to_addr_on_channel(ice, base, &peer->addr, channel, data, length);
}

/* RFC 8489 14.7: a FINGERPRINT, when there is one, has to match */
WINPR_ATTR_NODISCARD
static BOOL ice_fingerprint_ok(const rdpStunMessage* msg)
{
	UINT16 length = 0;
	if (!stun_find_attr(msg, STUN_ATTR_FINGERPRINT, &length))
		return TRUE;
	return stun_check_fingerprint(msg);
}

WINPR_ATTR_NODISCARD
static BOOL ice_write_turn_auth(wStream* s, const iceTurn* turn)
{
	if (!turn->haveKey)
		return TRUE;
	return stun_write_attr(s, STUN_ATTR_USERNAME, turn->username, strlen(turn->username)) &&
	       stun_write_attr(s, STUN_ATTR_REALM, turn->realm, strlen(turn->realm)) &&
	       stun_write_attr(s, STUN_ATTR_NONCE, turn->nonce, turn->nonceLength) &&
	       stun_write_integrity(s, turn->key, sizeof(turn->key));
}

WINPR_ATTR_NODISCARD
static BOOL ice_build_turn_request(rdpIce* ice, const iceTx* tx, wStream* s)
{
	iceTurn* turn = &ice->turn[tx->turn];
	const icePeer* peer = (tx->peer < ice->peerCount) ? &ice->peers[tx->peer] : nullptr;

	switch (tx->kind)
	{
		case ICE_TX_ALLOCATE:
			if (!stun_write_header(s, TURN_ALLOCATE_REQUEST, tx->tid) ||
			    !stun_write_attr_u32(s, STUN_ATTR_REQUESTED_TRANSPORT, 17u << 24) ||
			    !stun_write_attr_u32(s, STUN_ATTR_LIFETIME, TURN_LIFETIME))
				return FALSE;
			break;
		case ICE_TX_REFRESH:
			if (!stun_write_header(s, TURN_REFRESH_REQUEST, tx->tid) ||
			    !stun_write_attr_u32(s, STUN_ATTR_LIFETIME, tx->lifetime))
				return FALSE;
			break;
		case ICE_TX_PERMISSION:
			if (!peer || !stun_write_header(s, TURN_CREATE_PERMISSION_REQUEST, tx->tid) ||
			    !stun_write_xor_address(s, STUN_ATTR_XOR_PEER_ADDRESS,
			                            (const struct sockaddr*)&peer->addr))
				return FALSE;
			break;
		case ICE_TX_CHANNEL_BIND:
			if (!peer || !stun_write_header(s, TURN_CHANNEL_BIND_REQUEST, tx->tid) ||
			    !stun_write_attr_u32(s, STUN_ATTR_CHANNEL_NUMBER,
			                         (UINT32)peer->channel[tx->turn] << 16) ||
			    !stun_write_xor_address(s, STUN_ATTR_XOR_PEER_ADDRESS,
			                            (const struct sockaddr*)&peer->addr))
				return FALSE;
			break;
		case ICE_TX_CHECK:
		default:
			return FALSE;
	}
	return ice_write_turn_auth(s, turn) && stun_write_fingerprint(s);
}

/* RFC 8445 7.2.2: USERNAME "remote:local", keyed with the remote password */
WINPR_ATTR_NODISCARD
static BOOL ice_build_check(rdpIce* ice, const iceTx* tx, wStream* s)
{
	char username[160] = WINPR_C_ARRAY_INIT;
	(void)_snprintf(username, sizeof(username), "%s:%s", ice->remoteUfrag, ice->ufrag);
	return stun_write_header(s, STUN_BINDING_REQUEST, tx->tid) &&
	       stun_write_attr(s, STUN_ATTR_USERNAME, username, strlen(username)) &&
	       stun_write_attr_u32(s, STUN_ATTR_PRIORITY,
	                           ice_priority(ICE_TYPE_PRFLX, ice_local_preference(tx->base))) &&
	       stun_write_attr_u64(s, STUN_ATTR_ICE_CONTROLLED, ice->tieBreaker) &&
	       stun_write_integrity(s, (const BYTE*)ice->remotePassword, strlen(ice->remotePassword)) &&
	       stun_write_fingerprint(s);
}

WINPR_ATTR_NODISCARD
static BOOL ice_tx_send(rdpIce* ice, iceTx* tx)
{
	BYTE buffer[ICE_DATAGRAM] = WINPR_C_ARRAY_INIT;
	wStream sbuffer = WINPR_C_ARRAY_INIT;
	wStream* s = Stream_StaticInit(&sbuffer, buffer, sizeof(buffer));

	tx->sends++;
	/* RFC 8489 6.2.1: after the last send, Rm RTOs for the answer */
	const BOOL last = (tx->kind != ICE_TX_CHECK) && (tx->sends >= tx->maxSends);
	tx->due = ice_now() + (last ? (UINT64)TURN_RTO_MS * TURN_LAST_WAIT_RTOS : tx->rto);
	if (tx->kind == ICE_TX_CHECK)
	{
		if (!ice_stream_done(ice, s, buffer, ice_build_check(ice, tx, s)))
			return FALSE;
		return ice_send_on_base(ice, tx->base, tx->peer, buffer, Stream_GetPosition(s));
	}
	if (!ice_stream_done(ice, s, buffer, ice_build_turn_request(ice, tx, s)))
		return FALSE;
	ice_sendto(ice, &ice->turn[tx->turn].server, buffer, Stream_GetPosition(s));
	return TRUE;
}

WINPR_ATTR_NODISCARD
static iceTx* ice_tx_start(rdpIce* ice, ICE_TX_KIND kind, size_t turn, size_t base, size_t peer)
{
	for (size_t i = 0; i < ICE_MAX_TX; i++)
	{
		iceTx* tx = &ice->tx[i];
		if (tx->used)
			continue;
		memset(tx, 0, sizeof(*tx));
		if (!stun_new_tid(tx->tid))
			return nullptr;
		tx->used = TRUE;
		tx->kind = kind;
		tx->turn = turn;
		tx->base = base;
		tx->peer = peer;
		/* set before the first send: a Refresh with LIFETIME 0 frees the allocation */
		tx->lifetime = (kind == ICE_TX_REFRESH) ? TURN_LIFETIME : 0;
		if (kind == ICE_TX_CHECK)
		{
			tx->rto = ice->stunTimeoutMs;
			tx->maxSends = (1 + ice->stunRetryCount > ICE_CHECK_MAX_SENDS) ? 1 + ice->stunRetryCount
			                                                               : ICE_CHECK_MAX_SENDS;
		}
		else
		{
			tx->rto = TURN_RTO_MS;
			tx->maxSends = TURN_MAX_SENDS;
		}
		if (!ice_tx_send(ice, tx))
		{
			tx->used = FALSE;
			return nullptr;
		}
		return tx;
	}
	WLog_Print(ice->log, WLOG_WARN, "too many STUN transactions, one dropped");
	return nullptr;
}

/* A new transaction id for a request sent again with new credentials */
WINPR_ATTR_NODISCARD
static BOOL ice_tx_restart(rdpIce* ice, iceTx* tx)
{
	if (!stun_new_tid(tx->tid))
		return FALSE;
	tx->sends = 0;
	tx->rto = TURN_RTO_MS;
	return ice_tx_send(ice, tx);
}

WINPR_ATTR_NODISCARD
static iceTx* ice_tx_find(rdpIce* ice, const BYTE tid[STUN_TID_LENGTH])
{
	for (size_t i = 0; i < ICE_MAX_TX; i++)
	{
		iceTx* tx = &ice->tx[i];
		if (tx->used && (memcmp(tx->tid, tid, STUN_TID_LENGTH) == 0))
			return tx;
	}
	return nullptr;
}

/* ---- gathering -------------------------------------------------------------------------- */

WINPR_ATTR_NODISCARD
static BOOL ice_resolve(const char* host, UINT16 port, struct sockaddr_in* addr)
{
	struct addrinfo hints = WINPR_C_ARRAY_INIT;
	hints.ai_family = AF_INET;
	hints.ai_socktype = SOCK_DGRAM;
	struct addrinfo* result = nullptr;
	if ((getaddrinfo(host, nullptr, &hints, &result) != 0) || !result)
		return FALSE;
	BOOL rc = FALSE;
	if ((result->ai_family == AF_INET) && (result->ai_addrlen >= sizeof(*addr)))
	{
		memcpy(addr, result->ai_addr, sizeof(*addr));
		addr->sin_port = htons(port);
		rc = TRUE;
	}
	freeaddrinfo(result);
	return rc;
}

/* The address the system routes towards to from, for the host candidate. */
WINPR_ATTR_NODISCARD
static BOOL ice_route_address(const struct sockaddr_in* to, struct sockaddr_in* local)
{
	SOCKET probe = _socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
	if (probe == INVALID_SOCKET)
		return FALSE;
	BOOL rc = FALSE;
	int length = (int)sizeof(*local);
	if ((_connect(probe, (const struct sockaddr*)to, (int)sizeof(*to)) == 0) &&
	    (_getsockname(probe, (struct sockaddr*)local, &length) == 0) &&
	    (local->sin_family == AF_INET))
		rc = TRUE;
	closesocket(probe);
	return rc;
}

WINPR_ATTR_NODISCARD
static BOOL ice_turn_allocate(rdpIce* ice, size_t t)
{
	iceTurn* turn = &ice->turn[t];
	/* an allocation is identified by our address and the server's: one per server */
	for (size_t i = 0; i < ice->turnCount; i++)
	{
		const iceTurn* other = &ice->turn[i];
		if ((i != t) && (other->state != TURN_STATE_FAILED) && (other->state != TURN_STATE_IDLE) &&
		    ice_addr_equal(&other->server, &turn->server))
		{
			WLog_Print(ice->log, WLOG_INFO, "TURN %" PRIuz ": %s is already used by TURN %" PRIuz,
			           t, ADDR(&turn->server), i);
			turn->state = TURN_STATE_FAILED;
			return TRUE;
		}
	}
	turn->state = TURN_STATE_ALLOCATING;
	return ice_tx_start(ice, ICE_TX_ALLOCATE, t, 0, SIZE_MAX) != nullptr;
}

BOOL ice_start(rdpIce* ice)
{
	WINPR_ASSERT(ice);

	ice->started = ice_now();
	ice->gatherDeadline = ice->started + ICE_GATHER_TIMEOUT_MS;

	ice->sockfd = _socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
	if (ice->sockfd == INVALID_SOCKET)
	{
		WLog_Print(ice->log, WLOG_ERROR, "failed to create the UDP socket");
		return FALSE;
	}
	const UINT32 optval = 1024 * 1024;
	if (_setsockopt(ice->sockfd, SOL_SOCKET, SO_RCVBUF, (const char*)&optval,
	                WINPR_ASSERTING_INT_CAST(int, sizeof(optval))) != 0)
		WLog_Print(ice->log, WLOG_DEBUG, "setsockopt() SO_RCVBUF failed");

	struct sockaddr_in any = WINPR_C_ARRAY_INIT;
	any.sin_family = AF_INET;
	int length = (int)sizeof(ice->local);
	u_long nonBlocking = 1;
	if ((_bind(ice->sockfd, (const struct sockaddr*)&any, (int)sizeof(any)) != 0) ||
	    (_getsockname(ice->sockfd, (struct sockaddr*)&ice->local, &length) != 0) ||
	    (_ioctlsocket(ice->sockfd, FIONBIO, &nonBlocking) != 0))
	{
		WLog_Print(ice->log, WLOG_ERROR, "failed to set up the UDP socket");
		return FALSE;
	}

	for (size_t t = 0; t < ice->turnCount; t++)
	{
		iceTurn* turn = &ice->turn[t];
		if (!ice_resolve(turn->host, turn->port, &turn->server))
		{
			WLog_Print(ice->log, WLOG_WARN, "TURN %" PRIuz ": cannot resolve %s", t, turn->host);
			turn->state = TURN_STATE_FAILED;
		}
	}

	/* the host address: the one routed towards the first TURN server, else the host */
	const struct sockaddr_in* towards = nullptr;
	for (size_t t = 0; !towards && (t < ice->turnCount); t++)
	{
		if (ice->turn[t].state != TURN_STATE_FAILED)
			towards = &ice->turn[t].server;
	}
	for (size_t p = 0; !towards && (p < ice->peerCount); p++)
		towards = &ice->peers[p].addr;
	struct sockaddr_in route = WINPR_C_ARRAY_INIT;
	if (towards && ice_route_address(towards, &route))
		ice->local.sin_addr = route.sin_addr;
	WLog_Print(ice->log, WLOG_INFO, "ICE socket %s, ufrag %s", ADDR(&ice->local), ice->ufrag);

	for (size_t t = 0; t < ice->turnCount; t++)
	{
		if ((ice->turn[t].state == TURN_STATE_IDLE) && !ice_turn_allocate(ice, t))
			return FALSE;
	}
	return TRUE;
}

static void ice_queue_check(rdpIce* ice, size_t base, size_t peer)
{
	icePeer* p = &ice->peers[peer];
	if (p->queued[base] || !p->candidate)
		return;
	const size_t capacity = ARRAYSIZE(ice->queue);
	if (ice->queueCount >= capacity)
		return;
	p->queued[base] = TRUE;
	ice->queue[(ice->queueHead + ice->queueCount) % capacity] = (icePair){ base, peer };
	ice->queueCount++;
}

WINPR_ATTR_NODISCARD
static BOOL ice_request_permission(rdpIce* ice, size_t t, size_t peer)
{
	icePeer* p = &ice->peers[peer];
	if (p->permissionAsked[t])
		return TRUE;
	p->permissionAsked[t] = TRUE;
	return ice_tx_start(ice, ICE_TX_PERMISSION, t, 0, peer) != nullptr;
}

/* Asks for a channel, or refreshes it. Send indications carry the data until it is bound, so a
 * ChannelBind that cannot go out now (all transactions in use while the host's checks pour in)
 * is no failure: it is tried again later. */
static void ice_bind_channel(rdpIce* ice, size_t t, size_t peer)
{
	iceTurn* turn = &ice->turn[t];
	icePeer* p = &ice->peers[peer];
	if (p->channel[t] == 0)
	{
		if (turn->nextChannel > TURN_CHANNEL_MAX)
			return; /* Send indications still work */
		p->channel[t] = turn->nextChannel++;
	}
	if (ice_tx_start(ice, ICE_TX_CHANNEL_BIND, t, 0, peer))
		return;
	WLog_Print(ice->log, WLOG_DEBUG, "TURN %" PRIuz ": ChannelBind for %s not sent, retried later",
	           t, ADDR(&p->addr));
	if (ice->nominated && (ice->selectedBase == 1 + t) && (ice->selectedPeer == peer) &&
	    (ice->rebindDue == 0))
		ice->rebindDue = ice_now() + TURN_REBIND_MS;
}

WINPR_ATTR_NODISCARD
static BOOL ice_write_candidate(wStream* s, size_t index, const char* type,
                                const struct sockaddr_in* address, const struct sockaddr_in* base,
                                const struct sockaddr_in* server, UINT32 priority)
{
	char transportAddress[32] = WINPR_C_ARRAY_INIT;
	char baseAddress[32] = WINPR_C_ARRAY_INIT;
	char serverAddress[32] = WINPR_C_ARRAY_INIT;
	(void)ice_addr_str(address, transportAddress, sizeof(transportAddress));
	(void)ice_addr_str(base, baseAddress, sizeof(baseAddress));
	if (server)
		(void)ice_addr_str(server, serverAddress, sizeof(serverAddress));

	/* RFC 8445 5.1.1.3: same type, base and server give the same foundation */
	char seed[128] = WINPR_C_ARRAY_INIT;
	(void)_snprintf(seed, sizeof(seed), "%s|%s|%s", type, baseAddress, serverAddress);
	const UINT32 foundation = stun_crc32((const BYTE*)seed, strlen(seed));

	char entry[512] = WINPR_C_ARRAY_INIT;
	const int length = _snprintf(
	    entry, sizeof(entry),
	    "%s\"%" PRIuz "\":{\"transportAddress\":\"%s\",\"baseAddress\":\"%s\","
	    "\"serverAddress\":\"%s\",\"ipv6\":\"0\",\"type\":\"%s\",\"addressType\":\"3\","
	    "\"priority\":\"%" PRIu32 "\",\"foundation\":\"%" PRIu32 "\",\"transport\":\"udp\"%s}",
	    (index > 0) ? "," : "", index, transportAddress, baseAddress, serverAddress, type, priority,
	    foundation, (strcmp(type, ICE_JSON_RELAY) == 0) ? ",\"relayStandard\":\"0\"" : "");
	if ((length < 0) || ((size_t)length >= sizeof(entry)))
		return FALSE;
	if (!Stream_EnsureRemainingCapacity(s, (size_t)length))
		return FALSE;
	Stream_Write(s, entry, (size_t)length);
	return TRUE;
}

WINPR_ATTR_NODISCARD
static BOOL ice_write_text(wStream* s, const char* text)
{
	const size_t length = strlen(text);
	if (!Stream_EnsureRemainingCapacity(s, length))
		return FALSE;
	Stream_Write(s, text, length);
	return TRUE;
}

/* The shape Microsoft's clients send: host, relayed, then server-reflexive candidates. */
WINPR_ATTR_NODISCARD
static BOOL ice_build_description(rdpIce* ice)
{
	size_t count = 1;
	const struct sockaddr_in* srflx = nullptr;
	const struct sockaddr_in* srflxServer = nullptr;
	for (size_t t = 0; t < ice->turnCount; t++)
	{
		if (ice->turn[t].state != TURN_STATE_READY)
			continue;
		count++;
		if (!srflx)
		{
			srflx = &ice->turn[t].mapped;
			srflxServer = &ice->turn[t].server;
			count++;
		}
	}

	wStream* s = Stream_New(nullptr, 2048);
	if (!s)
		return FALSE;
	char header[96] = WINPR_C_ARRAY_INIT;
	(void)_snprintf(header, sizeof(header),
	                "{\"Full\":\"1\",\"PacingMs\":\"%" PRIu32
	                "\",\"Version\":\"1\",\"Candidates\":{\"count\":\"%" PRIuz "\",",
	                ice->pacingMs, count);
	BOOL rc = ice_write_text(s, header);

	size_t index = 0;
	rc = rc && ice_write_candidate(s, index++, ICE_JSON_HOST, &ice->local, &ice->local, nullptr,
	                               ice_priority(ICE_TYPE_HOST, ice_local_preference(0)));
	for (size_t t = 0; rc && (t < ice->turnCount); t++)
	{
		const iceTurn* turn = &ice->turn[t];
		if (turn->state != TURN_STATE_READY)
			continue;
		rc = ice_write_candidate(s, index++, ICE_JSON_RELAY, &turn->relayed, &ice->local,
		                         &turn->server,
		                         ice_priority(ICE_TYPE_RELAY, ice_local_preference(1 + t)));
	}
	if (rc && srflx)
		rc = ice_write_candidate(s, index++, ICE_JSON_SRFLX, srflx, &ice->local, srflxServer,
		                         ice_priority(ICE_TYPE_SRFLX, ice_local_preference(0)));

	rc = rc && ice_write_text(s, "},\"Username\":\"") && ice_write_text(s, ice->ufrag) &&
	     ice_write_text(s, "\",\"Password\":\"") && ice_write_text(s, ice->password) &&
	     ice_write_text(s, "\",\"StunTimeoutMs\":\"100\",\"StunRetryCount\":\"4\","
	                       "\"Smiles\":{\"useSmiles\":\"0\"}}");
	if (rc)
	{
		ice->descriptionLength = Stream_GetPosition(s);
		ice->description = calloc(ice->descriptionLength + 1, 1);
		rc = ice->description != nullptr;
		if (rc)
			memcpy(ice->description, Stream_Buffer(s), ice->descriptionLength);
	}
	memset(Stream_Buffer(s), 0, Stream_Capacity(s));
	Stream_Free(s, TRUE);
	if (rc)
		WLog_Print(ice->log, WLOG_INFO, "gathered %" PRIuz " candidate(s)%s", count,
		           srflx ? "" : ", no server-reflexive (no TURN allocation)");
	return rc;
}

WINPR_ATTR_NODISCARD
static BOOL ice_gather_done(rdpIce* ice)
{
	ice->gathered = TRUE;
	for (size_t t = 0; t < ice->turnCount; t++)
	{
		if (ice->turn[t].state == TURN_STATE_ALLOCATING)
		{
			WLog_Print(ice->log, WLOG_WARN, "TURN %" PRIuz ": no allocation in time", t);
			ice->turn[t].state = TURN_STATE_FAILED;
			/* it is not among our candidates: an answer that comes later is not wanted */
			for (size_t i = 0; i < ICE_MAX_TX; i++)
			{
				iceTx* tx = &ice->tx[i];
				if (tx->used && (tx->kind == ICE_TX_ALLOCATE) && (tx->turn == t))
					tx->used = FALSE;
			}
		}
	}
	if (!ice_build_description(ice))
		return FALSE;

	/* Our own checks: directly, and through every relay once the host's address is allowed */
	ice->nextCheck = ice_now();
	for (size_t p = 0; p < ice->peerCount; p++)
	{
		if (!ice->peers[p].candidate)
			continue;
		ice_queue_check(ice, 0, p);
		for (size_t t = 0; t < ice->turnCount; t++)
		{
			if ((ice->turn[t].state == TURN_STATE_READY) && !ice_request_permission(ice, t, p))
				return FALSE;
		}
	}
	return TRUE;
}

WINPR_ATTR_NODISCARD
static BOOL ice_check_gathering(rdpIce* ice)
{
	if (ice->gathered)
		return TRUE;
	BOOL pending = FALSE;
	for (size_t t = 0; t < ice->turnCount; t++)
		pending |= (ice->turn[t].state == TURN_STATE_ALLOCATING);
	if (pending && (ice_now() < ice->gatherDeadline))
		return TRUE;
	return ice_gather_done(ice);
}

WINPR_ATTR_NODISCARD
static UINT64 ice_refresh_interval(UINT32 lifetime)
{
	const UINT64 half = (UINT64)lifetime * 1000 / 2;
	return (half > TURN_MAX_REFRESH_MS) ? TURN_MAX_REFRESH_MS : half;
}

/* RFC 8656 5: the allocation is gone, after a 437 to a request other than Allocate or once its
 * lifetime ran out unrefreshed. Nothing goes through the relay any more: if the nominated pair
 * runs through it, ICE fails, and with it the tunnel, instead of RDP-UDP timing out on a dead
 * path. FALSE then. */
WINPR_ATTR_NODISCARD
static BOOL ice_turn_lost(rdpIce* ice, size_t t, const char* why)
{
	iceTurn* turn = &ice->turn[t];
	if (turn->state != TURN_STATE_READY)
		return TRUE;
	turn->state = TURN_STATE_FAILED;
	WLog_Print(ice->log, WLOG_WARN, "TURN %" PRIuz ": the allocation is gone: %s", t, why);
	for (size_t i = 0; i < ICE_MAX_TX; i++)
	{
		iceTx* tx = &ice->tx[i];
		if (tx->used && (tx->kind != ICE_TX_CHECK) && (tx->turn == t))
			tx->used = FALSE;
	}
	if (ice->nominated && (ice->selectedBase == 1 + t))
	{
		WLog_Print(ice->log, WLOG_ERROR, "TURN %" PRIuz ": the nominated pair ran through it", t);
		return FALSE;
	}
	return TRUE;
}

/* After the nomination has held for ICE_TRIM_RELAYS_MS, the relays the pair does not use are
 * freed (Refresh with LIFETIME 0) instead of being kept alive for the whole session. */
static void ice_trim_relays(rdpIce* ice)
{
	ice->relaysTrimmed = TRUE;
	for (size_t t = 0; t < ice->turnCount; t++)
	{
		iceTurn* turn = &ice->turn[t];
		if ((turn->state != TURN_STATE_READY) || (ice->selectedBase == 1 + t))
			continue;
		for (size_t i = 0; i < ICE_MAX_TX; i++)
		{
			iceTx* tx = &ice->tx[i];
			if (tx->used && (((tx->kind != ICE_TX_CHECK) && (tx->turn == t)) ||
			                 ((tx->kind == ICE_TX_CHECK) && (tx->base == 1 + t))))
				tx->used = FALSE;
		}
		for (size_t p = 0; p < ice->peerCount; p++)
		{
			ice->peers[p].permission[t] = FALSE;
			ice->peers[p].channelBound[t] = FALSE;
		}
		turn->state = TURN_STATE_FAILED;
		/* sent once, as at the end: nothing waits for the answer */
		iceTx tx = WINPR_C_ARRAY_INIT;
		tx.kind = ICE_TX_REFRESH;
		tx.turn = t;
		tx.lifetime = 0;
		tx.peer = SIZE_MAX;
		tx.rto = TURN_RTO_MS;
		tx.maxSends = TURN_MAX_SENDS;
		if (!stun_new_tid(tx.tid) || !ice_tx_send(ice, &tx))
			WLog_Print(ice->log, WLOG_DEBUG, "TURN %" PRIuz ": not freed", t);
		WLog_Print(ice->log, WLOG_INFO, "TURN %" PRIuz ": not on the nominated pair, freed", t);
	}
}

/* A ChannelBind failed: the channel may be gone at the relay. Data goes out in Send
 * indications, which only need the permission, and the nominated pair tries the same channel
 * number again later (a relay refuses another number for a peer that still has one). What still
 * comes on the channel is taken. */
static void ice_channel_lost(rdpIce* ice, size_t t, size_t peer)
{
	icePeer* p = &ice->peers[peer];
	p->channelBound[t] = FALSE;
	if (ice->nominated && (ice->selectedBase == 1 + t) && (ice->selectedPeer == peer))
	{
		WLog_Print(ice->log, WLOG_WARN,
		           "TURN %" PRIuz ": the nominated pair has no channel, using Send indications", t);
		ice->rebindDue = ice_now() + TURN_REBIND_MS;
	}
}

WINPR_ATTR_NODISCARD
static BOOL ice_tx_expired(rdpIce* ice, iceTx* tx);

/* RFC 8489 6.3.3, 6.3.4: a response with an unknown comprehension-required attribute ends the
 * transaction as if it had not been answered. */
WINPR_ATTR_NODISCARD
static BOOL ice_tx_failed(rdpIce* ice, iceTx* tx)
{
	tx->sends = tx->maxSends;
	return ice_tx_expired(ice, tx);
}

/* Logs the unknown comprehension-required attributes of msg, if there are any. */
WINPR_ATTR_NODISCARD
static BOOL ice_has_unknown_attrs(rdpIce* ice, const rdpStunMessage* msg, const char* what)
{
	UINT16 types[4] = WINPR_C_ARRAY_INIT;
	const size_t count = stun_unknown_attrs(msg, types, ARRAYSIZE(types));
	if (count == 0)
		return FALSE;
	char list[64] = WINPR_C_ARRAY_INIT;
	size_t used = 0;
	for (size_t i = 0; (i < count) && (i < ARRAYSIZE(types)); i++)
	{
		const int rc = _snprintf(&list[used], sizeof(list) - used, "%s0x%04" PRIx16,
		                         (i > 0) ? ", " : "", types[i]);
		if ((rc < 0) || ((size_t)rc >= sizeof(list) - used))
			break;
		used += (size_t)rc;
	}
	WLog_Print(ice->log, WLOG_WARN,
	           "%s 0x%04" PRIx16 " with %" PRIuz
	           " unknown comprehension-required attribute(s): %s%s",
	           what, msg->type, count, list, (count > ARRAYSIZE(types)) ? ", ..." : "");
	return TRUE;
}

/* ---- TURN responses --------------------------------------------------------------------- */

/* 401 and 438 carry the realm and nonce to (re)authenticate with. */
WINPR_ATTR_NODISCARD
static BOOL ice_turn_take_nonce(rdpIce* ice, iceTurn* turn, const rdpStunMessage* msg)
{
	UINT16 length = 0;
	const BYTE* nonce = stun_find_attr(msg, STUN_ATTR_NONCE, &length);
	if (!nonce || (length > sizeof(turn->nonce)))
	{
		WLog_Print(ice->log, WLOG_WARN, "TURN: %s NONCE", nonce ? "an over-long" : "no");
		return FALSE;
	}
	memcpy(turn->nonce, nonce, length);
	turn->nonceLength = length;

	/* RFC 8489 9.2: a nonce that starts with this cookie offers SHA-256 passwords or USERHASH.
	 * Answering as an RFC 5389 client works unless the relay insists; logged to find out
	 * whether the gateway's relays do. */
	static const char cookie[] = "obMatJos2";
	if (!turn->featuresSeen && (length >= sizeof(cookie) - 1) &&
	    (memcmp(nonce, cookie, sizeof(cookie) - 1) == 0))
	{
		UINT16 algorithmsLength = 0;
		turn->featuresSeen = TRUE;
		WLog_Print(ice->log, WLOG_INFO,
		           "TURN: the relay offers RFC 8489 security features%s, answered as RFC 5389",
		           stun_find_attr(msg, STUN_ATTR_PASSWORD_ALGORITHMS, &algorithmsLength)
		               ? " with PASSWORD-ALGORITHMS"
		               : "");
	}

	const BYTE* realm = stun_find_attr(msg, STUN_ATTR_REALM, &length);
	if (realm && (length >= sizeof(turn->realm)))
	{
		/* keeping the old one would only compute the wrong key, again and again */
		WLog_Print(ice->log, WLOG_WARN, "TURN: an over-long REALM of %" PRIu16 " bytes", length);
		return FALSE;
	}
	if (realm)
	{
		memcpy(turn->realm, realm, length);
		turn->realm[length] = '\0';
	}
	else if (!turn->realm[0] && turn->realmHint)
		(void)_snprintf(turn->realm, sizeof(turn->realm), "%s", turn->realmHint);

	turn->haveKey = stun_long_term_key(turn->username, turn->realm, turn->password, turn->key);
	if (!turn->haveKey)
		WLog_Print(ice->log, WLOG_ERROR, "TURN: cannot compute the long-term key");
	return turn->haveKey;
}

WINPR_ATTR_NODISCARD
static BOOL ice_turn_error(rdpIce* ice, iceTx* tx, const rdpStunMessage* msg, UINT16 code)
{
	iceTurn* turn = &ice->turn[tx->turn];

	if ((code == 300) && (tx->kind == ICE_TX_ALLOCATE))
	{
		struct sockaddr_storage alt = WINPR_C_ARRAY_INIT;
		size_t altLength = 0;
		struct sockaddr_in alternate = WINPR_C_ARRAY_INIT;
		tx->used = FALSE;
		if ((turn->redirects++ >= TURN_MAX_REDIRECTS) ||
		    !stun_get_address(msg, STUN_ATTR_ALTERNATE_SERVER, &alt, &altLength) ||
		    !ice_from_storage(&alt, &alternate))
		{
			WLog_Print(ice->log, WLOG_WARN, "TURN %" PRIuz ": unusable 300 Try Alternate",
			           tx->turn);
			turn->state = TURN_STATE_FAILED;
			return TRUE;
		}
		WLog_Print(ice->log, WLOG_INFO, "TURN %" PRIuz ": %s redirects to %s", tx->turn,
		           ADDR(&turn->server), ADDR(&alternate));
		turn->server = alternate;
		turn->haveKey = FALSE;
		/* the gateway's anycast relays send REALM and NONCE with the 300: authenticate at the
		 * alternate server right away, as Windows App does, and skip its 401 */
		UINT16 nonceLength = 0;
		if (stun_find_attr(msg, STUN_ATTR_NONCE, &nonceLength) &&
		    ice_turn_take_nonce(ice, turn, msg))
			WLog_Print(ice->log, WLOG_DEBUG,
			           "TURN %" PRIuz ": the 300 carries a nonce, authenticating at once",
			           tx->turn);
		return ice_turn_allocate(ice, tx->turn);
	}

	/* RFC 8489 9.2.5: a 401 is retried once, with the new nonce and realm; a stale nonce (438)
	 * may come again */
	if (((code == 401) && (tx->authRetries == 0)) || ((code == 438) && (tx->authRetries < 2)))
	{
		if (!ice_turn_take_nonce(ice, turn, msg))
		{
			tx->used = FALSE;
			if (tx->kind == ICE_TX_ALLOCATE)
				turn->state = TURN_STATE_FAILED;
			return TRUE;
		}
		tx->authRetries++;
		return ice_tx_restart(ice, tx);
	}

	tx->used = FALSE;
	if ((code == 437) && (tx->kind != ICE_TX_ALLOCATE))
		return ice_turn_lost(ice, tx->turn, "437 Allocation Mismatch");
	switch (tx->kind)
	{
		case ICE_TX_ALLOCATE:
			WLog_Print(ice->log, WLOG_WARN, "TURN %" PRIuz ": Allocate failed with %" PRIu16,
			           tx->turn, code);
			turn->state = TURN_STATE_FAILED;
			break;
		case ICE_TX_PERMISSION:
			/* e.g. 403 for the host's private address */
			WLog_Print(ice->log, WLOG_DEBUG,
			           "TURN %" PRIuz ": CreatePermission for %s failed with %" PRIu16, tx->turn,
			           ADDR(&ice->peers[tx->peer].addr), code);
			break;
		case ICE_TX_CHANNEL_BIND:
			WLog_Print(ice->log, WLOG_WARN,
			           "TURN %" PRIuz ": ChannelBind for %s failed with %" PRIu16, tx->turn,
			           ADDR(&ice->peers[tx->peer].addr), code);
			ice_channel_lost(ice, tx->turn, tx->peer);
			break;
		case ICE_TX_REFRESH:
		default:
			/* tried again; the lifetime decides when it is gone */
			WLog_Print(ice->log, WLOG_WARN, "TURN %" PRIuz ": Refresh failed with %" PRIu16,
			           tx->turn, code);
			turn->refreshDue = ice_now() + 10000;
			break;
	}
	return TRUE;
}

WINPR_ATTR_NODISCARD
static BOOL ice_turn_response(rdpIce* ice, iceTx* tx, const rdpStunMessage* msg)
{
	iceTurn* turn = &ice->turn[tx->turn];
	const UINT16 cls = msg->type & STUN_CLASS_MASK;

	if (cls == STUN_CLASS_ERROR)
	{
		UINT16 code = 0;
		if (!stun_get_error_code(msg, &code))
		{
			/* RFC 8489 6.3.4: without a valid ERROR-CODE the transaction has failed */
			WLog_Print(ice->log, WLOG_WARN, "TURN %" PRIuz ": error response without ERROR-CODE",
			           tx->turn);
			return ice_tx_failed(ice, tx);
		}
		/* RFC 8489 9.2.5: once authenticated, an error without a valid MESSAGE-INTEGRITY is
		 * discarded and the request retransmitted. The gateway's relays send errors unsigned,
		 * 403 to a CreatePermission for one (live, 2026-12-08), so only an error that carries
		 * a wrong MESSAGE-INTEGRITY is discarded. */
		UINT16 integrityLength = 0;
		if (turn->haveKey && stun_find_attr(msg, STUN_ATTR_MESSAGE_INTEGRITY, &integrityLength) &&
		    !stun_check_integrity(msg, turn->key, sizeof(turn->key)))
		{
			WLog_Print(ice->log, WLOG_WARN,
			           "TURN %" PRIuz ": error %" PRIu16 " with a wrong MESSAGE-INTEGRITY, "
			           "ignored",
			           tx->turn, code);
			return TRUE;
		}
		if (ice_has_unknown_attrs(ice, msg, "TURN error response"))
			return ice_tx_failed(ice, tx);
		return ice_turn_error(ice, tx, msg, code);
	}
	if (cls != STUN_CLASS_SUCCESS)
		return TRUE;
	if (turn->haveKey && !stun_check_integrity(msg, turn->key, sizeof(turn->key)))
	{
		WLog_Print(ice->log, WLOG_WARN, "TURN %" PRIuz ": response with a bad MESSAGE-INTEGRITY",
		           tx->turn);
		return TRUE;
	}
	if (ice_has_unknown_attrs(ice, msg, "TURN response"))
		return ice_tx_failed(ice, tx);

	tx->used = FALSE;
	const UINT64 now = ice_now();
	switch (tx->kind)
	{
		case ICE_TX_ALLOCATE:
		{
			if (turn->state != TURN_STATE_ALLOCATING)
			{
				WLog_Print(ice->log, WLOG_DEBUG, "TURN %" PRIuz ": a late allocation, not used",
				           tx->turn);
				return TRUE;
			}
			struct sockaddr_storage relayed = WINPR_C_ARRAY_INIT;
			struct sockaddr_storage mapped = WINPR_C_ARRAY_INIT;
			size_t length = 0;
			if (!stun_get_address(msg, STUN_ATTR_XOR_RELAYED_ADDRESS, &relayed, &length) ||
			    !ice_from_storage(&relayed, &turn->relayed) ||
			    !stun_get_address(msg, STUN_ATTR_XOR_MAPPED_ADDRESS, &mapped, &length) ||
			    !ice_from_storage(&mapped, &turn->mapped))
			{
				WLog_Print(ice->log, WLOG_WARN, "TURN %" PRIuz ": allocation without addresses",
				           tx->turn);
				turn->state = TURN_STATE_FAILED;
				return TRUE;
			}
			if (!stun_get_attr_u32(msg, STUN_ATTR_LIFETIME, &turn->lifetime))
				turn->lifetime = TURN_LIFETIME;
			if (turn->lifetime < 60)
				turn->lifetime = 60;
			turn->refreshDue = now + ice_refresh_interval(turn->lifetime);
			turn->expires = now + 1000ull * turn->lifetime;
			turn->state = TURN_STATE_READY;
			WLog_Print(ice->log, WLOG_INFO,
			           "TURN %" PRIuz ": relayed %s, mapped %s, lifetime %" PRIu32 " s", tx->turn,
			           ADDR(&turn->relayed), ADDR(&turn->mapped), turn->lifetime);
			return TRUE;
		}
		case ICE_TX_REFRESH:
			if (!stun_get_attr_u32(msg, STUN_ATTR_LIFETIME, &turn->lifetime))
				turn->lifetime = TURN_LIFETIME;
			if (turn->lifetime == 0)
			{
				WLog_Print(ice->log, WLOG_ERROR, "TURN %" PRIuz ": the relay freed the allocation",
				           tx->turn);
				turn->state = TURN_STATE_FAILED;
				return TRUE;
			}
			turn->refreshDue =
			    now + ice_refresh_interval((turn->lifetime < 60) ? 60 : turn->lifetime);
			turn->expires = now + 1000ull * turn->lifetime;
			WLog_Print(ice->log, WLOG_DEBUG,
			           "TURN %" PRIuz ": allocation refreshed, lifetime %" PRIu32 " s", tx->turn,
			           turn->lifetime);
			return TRUE;
		case ICE_TX_PERMISSION:
		{
			icePeer* peer = &ice->peers[tx->peer];
			const BOOL first = !peer->permission[tx->turn];
			peer->permission[tx->turn] = TRUE;
			peer->permissionDue[tx->turn] = now + TURN_PERMISSION_REFRESH_MS;
			WLog_Print(ice->log, WLOG_DEBUG, "TURN %" PRIuz ": permission for %s%s", tx->turn,
			           ADDR(&peer->addr), first ? "" : " refreshed");
			if (first)
				ice_queue_check(ice, 1 + tx->turn, tx->peer);
			return TRUE;
		}
		case ICE_TX_CHANNEL_BIND:
		{
			icePeer* peer = &ice->peers[tx->peer];
			WLog_Print(ice->log, peer->channelBound[tx->turn] ? WLOG_DEBUG : WLOG_INFO,
			           "TURN %" PRIuz ": channel 0x%04" PRIx16 " %s to %s", tx->turn,
			           peer->channel[tx->turn],
			           peer->channelBound[tx->turn] ? "still bound" : "bound", ADDR(&peer->addr));
			peer->channelBound[tx->turn] = TRUE;
			if (ice->nominated && (ice->selectedBase == 1 + tx->turn) &&
			    (ice->selectedPeer == tx->peer))
				ice->rebindDue = 0;
			peer->channelDue[tx->turn] = now + TURN_CHANNEL_REFRESH_MS;
			/* a channel binding installs the permission too */
			peer->permission[tx->turn] = TRUE;
			peer->permissionDue[tx->turn] = now + TURN_PERMISSION_REFRESH_MS;
			return TRUE;
		}
		case ICE_TX_CHECK:
		default:
			return TRUE;
	}
}

/* ---- connectivity checks ---------------------------------------------------------------- */

/* RFC 8445 6.1.2.3. The host controls: G is the priority of its candidate, D of ours. */
WINPR_ATTR_NODISCARD
static UINT64 ice_pair_priority(const rdpIce* ice, size_t base, size_t peer)
{
	const UINT64 g = ice->peers[peer].priority;
	const UINT64 d =
	    ice_priority((base == 0) ? ICE_TYPE_HOST : ICE_TYPE_RELAY, ice_local_preference(base));
	const UINT64 lo = (g < d) ? g : d;
	const UINT64 hi = (g < d) ? d : g;
	return (lo << 32) + 2 * hi + ((g > d) ? 1 : 0);
}

WINPR_ATTR_NODISCARD
static BOOL ice_nominate(rdpIce* ice, size_t base, size_t peer)
{
	const char* how = "nominated";
	if ((base > 0) && (ice->turn[base - 1].state != TURN_STATE_READY))
	{
		WLog_Print(ice->log, WLOG_DEBUG, "a nomination through a freed relay, ignored");
		return TRUE;
	}
	if (ice->nominated)
	{
		if ((ice->selectedBase == base) && (ice->selectedPeer == peer))
			return TRUE;
		/* RFC 8445 8.1.1: of several nominated pairs, the one with the highest priority */
		if (ice_pair_priority(ice, base, peer) <=
		    ice_pair_priority(ice, ice->selectedBase, ice->selectedPeer))
		{
			WLog_Print(ice->log, WLOG_INFO,
			           "the host also nominates %s via base %" PRIuz
			           ", keeping the pair with the higher priority",
			           ADDR(&ice->peers[peer].addr), base);
			return TRUE;
		}
		how = "nominated a pair with a higher priority";
	}

	ice->nominated = TRUE;
	ice->nominatedAt = ice_now();
	ice->selectedBase = base;
	ice->selectedPeer = peer;
	ice->rebindDue = 0;
	WLog_Print(ice->log, WLOG_INFO, "the host %s: %s <-> %s, %" PRIu64 " ms after the start", how,
	           (base == 0) ? ADDR(&ice->local) : ADDR(&ice->turn[base - 1].relayed),
	           ADDR(&ice->peers[peer].addr), ice_now() - ice->started);
	if (base == 0)
		return TRUE;
	/* ChannelData costs 4 bytes per datagram instead of 36 for a Send indication */
	const size_t t = base - 1;
	if (!ice->peers[peer].channelBound[t])
		ice_bind_channel(ice, t, peer);
	return TRUE;
}

/* An error response to a check. 400 and 401 go unsigned, others are signed with our password
 * (RFC 8489 9.1.3, 9.1.4). It goes back the way the check came, peer or not. */
WINPR_ATTR_NODISCARD
static BOOL ice_answer_check_error(rdpIce* ice, size_t base, const struct sockaddr_in* from,
                                   const rdpStunMessage* msg, UINT16 code, const char* reason,
                                   const UINT16* unknown, size_t unknownCount)
{
	BYTE buffer[512] = WINPR_C_ARRAY_INIT;
	wStream sbuffer = WINPR_C_ARRAY_INIT;
	wStream* s = Stream_StaticInit(&sbuffer, buffer, sizeof(buffer));
	const BOOL sign = (code != 400) && (code != 401);
	if (!stun_write_header(s, STUN_BINDING_ERROR, msg->tid) ||
	    !stun_write_error_code(s, code, reason) ||
	    ((unknownCount > 0) && !stun_write_unknown_attrs(s, unknown, unknownCount)) ||
	    (sign && !stun_write_integrity(s, (const BYTE*)ice->password, strlen(ice->password))) ||
	    !stun_write_fingerprint(s))
		return FALSE;
	return ice_send_to_addr(ice, base, from, buffer, Stream_GetPosition(s));
}

WINPR_ATTR_NODISCARD
static BOOL ice_answer_check(rdpIce* ice, size_t base, const struct sockaddr_in* from,
                             const rdpStunMessage* msg)
{
	/* RFC 8445 7.3: USERNAME "local:remote", keyed with our password. RFC 8489 9.1.3: 400
	 * without USERNAME or MESSAGE-INTEGRITY, 401 for the wrong ones; neither is signed. */
	UINT16 length = 0;
	const BYTE* username = stun_find_attr(msg, STUN_ATTR_USERNAME, &length);
	const size_t ufragLength = strlen(ice->ufrag);
	if (!username || !stun_find_attr(msg, STUN_ATTR_MESSAGE_INTEGRITY, &(UINT16){ 0 }))
	{
		ice->dropped++;
		WLog_Print(ice->log, WLOG_DEBUG, "check from %s without credentials", ADDR(from));
		return ice_answer_check_error(ice, base, from, msg, 400, "Bad Request", nullptr, 0);
	}
	if ((length <= ufragLength) || (memcmp(username, ice->ufrag, ufragLength) != 0) ||
	    (username[ufragLength] != ':') ||
	    !stun_check_integrity(msg, (const BYTE*)ice->password, strlen(ice->password)))
	{
		ice->dropped++;
		WLog_Print(ice->log, WLOG_DEBUG, "check from %s with wrong credentials", ADDR(from));
		return ice_answer_check_error(ice, base, from, msg, 401, "Unauthorized", nullptr, 0);
	}

	/* RFC 8489 6.3.1: after authentication, 420 for unknown comprehension-required attributes */
	if (ice_has_unknown_attrs(ice, msg, "check from the host"))
	{
		UINT16 unknown[16] = WINPR_C_ARRAY_INIT;
		const size_t count = stun_unknown_attrs(msg, unknown, ARRAYSIZE(unknown));
		return ice_answer_check_error(ice, base, from, msg, 420, "Unknown Attribute", unknown,
		                              (count < ARRAYSIZE(unknown)) ? count : ARRAYSIZE(unknown));
	}

	UINT32 priority = 0;
	if (!stun_get_attr_u32(msg, STUN_ATTR_PRIORITY, &priority))
		priority = 0;

	BYTE buffer[ICE_DATAGRAM] = WINPR_C_ARRAY_INIT;
	wStream sbuffer = WINPR_C_ARRAY_INIT;
	wStream* s = Stream_StaticInit(&sbuffer, buffer, sizeof(buffer));
	if (!stun_write_header(s, STUN_BINDING_SUCCESS, msg->tid) ||
	    !stun_write_xor_address(s, STUN_ATTR_XOR_MAPPED_ADDRESS, (const struct sockaddr*)from) ||
	    !stun_write_integrity(s, (const BYTE*)ice->password, strlen(ice->password)) ||
	    !stun_write_fingerprint(s))
		return FALSE;

	const size_t peer = ice_add_peer(ice, from, priority, FALSE);
	if (peer == SIZE_MAX)
	{
		/* No room to remember it, for one after the host's NAT moved on to another port, but
		 * the host still wants its answer (consent, RFC 7675). It cannot be nominated. */
		if (ice->dropped++ == 0)
			WLog_Print(ice->log, WLOG_WARN, "no room for the peer %s, its checks only answered",
			           ADDR(from));
		return ice_send_to_addr(ice, base, from, buffer, Stream_GetPosition(s));
	}
	icePeer* p = &ice->peers[peer];
	if (base > 0)
		p->permission[base - 1] = TRUE; /* it came through, so the relay lets it */
	if (!p->heard[base])
		WLog_Print(ice->log, WLOG_INFO, "check from the host: %s via %s", ADDR(from),
		           (base == 0) ? "our socket" : "our relay");
	p->heard[base] = TRUE;
	ice->hostChecksSeen = TRUE;

	if (!ice_send_on_base(ice, base, peer, buffer, Stream_GetPosition(s)))
		return FALSE;

	if (stun_find_attr(msg, STUN_ATTR_USE_CANDIDATE, &length))
		return ice_nominate(ice, base, peer);
	return TRUE;
}

static void ice_check_response(rdpIce* ice, size_t base, const struct sockaddr_in* from,
                               const rdpStunMessage* msg)
{
	iceTx* tx = ice_tx_find(ice, msg->tid);
	if (!tx || (tx->kind != ICE_TX_CHECK))
		return;
	icePeer* peer = &ice->peers[tx->peer];

	/* RFC 8489 9.1.4: a response that fails MESSAGE-INTEGRITY is discarded, the check goes on */
	if (!stun_check_integrity(msg, (const BYTE*)ice->remotePassword, strlen(ice->remotePassword)))
	{
		WLog_Print(ice->log, WLOG_WARN, "answer to our check from %s fails MESSAGE-INTEGRITY",
		           ADDR(from));
		return;
	}
	tx->used = FALSE;
	if (ice_has_unknown_attrs(ice, msg, "answer to our check"))
		return; /* RFC 8489 6.3.3: the check failed */

	if ((msg->type & STUN_CLASS_MASK) == STUN_CLASS_ERROR)
	{
		UINT16 code = 0;
		if (!stun_get_error_code(msg, &code))
			code = 0;
		WLog_Print(ice->log, WLOG_INFO, "our check to %s was refused with %" PRIu16,
		           ADDR(&peer->addr), code);
		return;
	}
	/* RFC 8445 7.2.5.2.1: the answer comes from where the check went, on the same base */
	if ((base != tx->base) || !ice_addr_equal(from, &peer->addr))
	{
		WLog_Print(ice->log, WLOG_INFO,
		           "answer to our check to %s via base %" PRIuz " came from %s via base %" PRIuz
		           ", the check failed",
		           ADDR(&peer->addr), tx->base, ADDR(from), base);
		return;
	}
	if (!peer->checked[base])
		WLog_Print(ice->log, WLOG_INFO, "our check to %s via %s succeeded", ADDR(&peer->addr),
		           (base == 0) ? "our socket" : "our relay");
	peer->checked[base] = TRUE;
}

/* A datagram from a peer, on a base: STUN for ICE, else RDP-UDP on the nominated pair. */
WINPR_ATTR_NODISCARD
static BOOL ice_recv_peer(rdpIce* ice, size_t base, const struct sockaddr_in* from, BYTE* data,
                          size_t length, rdpIceDeliverFn deliver, void* custom)
{
	if (stun_is_message(data, length))
	{
		rdpStunMessage msg = WINPR_C_ARRAY_INIT;
		if (!stun_parse(&msg, data, length) || !ice_fingerprint_ok(&msg))
			return TRUE;
		switch (msg.type & STUN_CLASS_MASK)
		{
			case STUN_CLASS_REQUEST:
				if (msg.type == STUN_BINDING_REQUEST)
					return ice_answer_check(ice, base, from, &msg);
				return TRUE;
			case STUN_CLASS_SUCCESS:
			case STUN_CLASS_ERROR:
				if ((msg.type & ~STUN_CLASS_MASK) == STUN_BINDING_REQUEST)
					ice_check_response(ice, base, from, &msg);
				return TRUE;
			default:
				return TRUE; /* Binding indications are keepalives */
		}
	}

	if (ice->nominated && (base == ice->selectedBase) &&
	    ice_addr_equal(from, &ice->peers[ice->selectedPeer].addr))
		return deliver(custom, data, length);

	if (ice->dropped++ == 0)
		WLog_Print(ice->log, WLOG_INFO, "dropping data from %s, not on the nominated pair",
		           ADDR(from));
	return TRUE;
}

WINPR_ATTR_NODISCARD
static BOOL ice_recv_turn(rdpIce* ice, size_t t, BYTE* data, size_t length, rdpIceDeliverFn deliver,
                          void* custom)
{
	UINT16 channel = 0;
	const BYTE* payload = nullptr;
	size_t payloadLength = 0;
	if (turn_read_channel_data(data, length, &channel, &payload, &payloadLength))
	{
		for (size_t p = 0; p < ice->peerCount; p++)
		{
			if (ice->peers[p].channel[t] == channel)
				return ice_recv_peer(ice, 1 + t, &ice->peers[p].addr, &data[payload - data],
				                     payloadLength, deliver, custom);
		}
		return TRUE;
	}

	rdpStunMessage msg = WINPR_C_ARRAY_INIT;
	if (!stun_is_message(data, length) || !stun_parse(&msg, data, length) ||
	    !ice_fingerprint_ok(&msg))
		return TRUE;

	if (msg.type == TURN_DATA_INDICATION)
	{
		struct sockaddr_storage peer = WINPR_C_ARRAY_INIT;
		size_t peerLength = 0;
		struct sockaddr_in from = WINPR_C_ARRAY_INIT;
		UINT16 dataLength = 0;
		const BYTE* inner = stun_find_attr(&msg, STUN_ATTR_DATA, &dataLength);
		if (!inner || !stun_get_address(&msg, STUN_ATTR_XOR_PEER_ADDRESS, &peer, &peerLength) ||
		    !ice_from_storage(&peer, &from))
			return TRUE;
		return ice_recv_peer(ice, 1 + t, &from, &data[inner - data], dataLength, deliver, custom);
	}

	const UINT16 cls = msg.type & STUN_CLASS_MASK;
	if ((cls != STUN_CLASS_SUCCESS) && (cls != STUN_CLASS_ERROR))
		return TRUE;
	iceTx* tx = ice_tx_find(ice, msg.tid);
	if (!tx || (tx->kind == ICE_TX_CHECK) || (tx->turn != t))
		return TRUE;
	return ice_turn_response(ice, tx, &msg);
}

/* ---- timers ----------------------------------------------------------------------------- */

WINPR_ATTR_NODISCARD
static BOOL ice_tx_expired(rdpIce* ice, iceTx* tx)
{
	if (tx->sends < tx->maxSends)
	{
		tx->rto *= 2;
		return ice_tx_send(ice, tx);
	}

	tx->used = FALSE;
	switch (tx->kind)
	{
		case ICE_TX_ALLOCATE:
			WLog_Print(ice->log, WLOG_WARN, "TURN %" PRIuz ": no usable answer from %s", tx->turn,
			           ADDR(&ice->turn[tx->turn].server));
			ice->turn[tx->turn].state = TURN_STATE_FAILED;
			break;
		case ICE_TX_CHECK:
			WLog_Print(ice->log, WLOG_DEBUG, "our check to %s via base %" PRIuz ": no answer",
			           ADDR(&ice->peers[tx->peer].addr), tx->base);
			break;
		case ICE_TX_REFRESH:
		{
			iceTurn* turn = &ice->turn[tx->turn];
			WLog_Print(ice->log, WLOG_WARN, "TURN %" PRIuz ": no usable answer to Refresh",
			           tx->turn);
			if (ice_now() >= turn->expires)
				return ice_turn_lost(ice, tx->turn,
				                     "no Refresh answered before its lifetime ran out");
			turn->refreshDue = ice_now() + 10000;
		}
		break;
		case ICE_TX_CHANNEL_BIND:
			WLog_Print(ice->log, WLOG_WARN,
			           "TURN %" PRIuz ": no usable answer to ChannelBind for %s", tx->turn,
			           ADDR(&ice->peers[tx->peer].addr));
			ice_channel_lost(ice, tx->turn, tx->peer);
			break;
		case ICE_TX_PERMISSION:
		default:
			WLog_Print(ice->log, WLOG_WARN, "TURN %" PRIuz ": no answer to CreatePermission for %s",
			           tx->turn, ADDR(&ice->peers[tx->peer].addr));
			break;
	}
	return TRUE;
}

WINPR_ATTR_NODISCARD
static BOOL ice_has_tx(const rdpIce* ice, ICE_TX_KIND kind, size_t turn, size_t peer)
{
	for (size_t i = 0; i < ICE_MAX_TX; i++)
	{
		const iceTx* tx = &ice->tx[i];
		if (tx->used && (tx->kind == kind) && (tx->turn == turn) && (tx->peer == peer))
			return TRUE;
	}
	return FALSE;
}

WINPR_ATTR_NODISCARD
static BOOL ice_run_timers(rdpIce* ice)
{
	const UINT64 now = ice_now();

	for (size_t i = 0; i < ICE_MAX_TX; i++)
	{
		iceTx* tx = &ice->tx[i];
		if (tx->used && (tx->due <= now) && !ice_tx_expired(ice, tx))
			return FALSE;
	}

	if (!ice_check_gathering(ice))
		return FALSE;

	/* paced checks */
	if (ice->gathered && (ice->queueCount > 0) && (ice->nextCheck <= now))
	{
		const icePair pair = ice->queue[ice->queueHead];
		ice->queueHead = (ice->queueHead + 1) % ARRAYSIZE(ice->queue);
		ice->queueCount--;
		ice->nextCheck = now + ice->pacingMs;
		if (!ice_tx_start(ice, ICE_TX_CHECK, 0, pair.base, pair.peer))
			WLog_Print(ice->log, WLOG_DEBUG, "check not sent");
	}

	for (size_t t = 0; t < ice->turnCount; t++)
	{
		iceTurn* turn = &ice->turn[t];
		if (turn->state != TURN_STATE_READY)
			continue;
		if (now >= turn->expires)
		{
			if (!ice_turn_lost(ice, t, "its lifetime ran out"))
				return FALSE;
			continue;
		}
		if ((turn->refreshDue <= now) && !ice_has_tx(ice, ICE_TX_REFRESH, t, SIZE_MAX))
		{
			/* until the answer sets it, longer than an unanswered Refresh takes */
			turn->refreshDue = now + 45000;
			if (!ice_tx_start(ice, ICE_TX_REFRESH, t, 0, SIZE_MAX))
				WLog_Print(ice->log, WLOG_DEBUG, "TURN %" PRIuz ": refresh not sent", t);
		}
		for (size_t p = 0; p < ice->peerCount; p++)
		{
			icePeer* peer = &ice->peers[p];
			if (peer->channelBound[t] && (peer->channelDue[t] <= now) &&
			    !ice_has_tx(ice, ICE_TX_CHANNEL_BIND, t, p))
			{
				peer->channelDue[t] = now + 30000;
				ice_bind_channel(ice, t, p);
			}
			/* every peer the relay lets through, also those with a channel and those only
			 * learned from the host's checks */
			if (peer->permission[t] && (peer->permissionDue[t] <= now) &&
			    !ice_has_tx(ice, ICE_TX_PERMISSION, t, p))
			{
				peer->permissionDue[t] = now + 30000;
				if (!ice_tx_start(ice, ICE_TX_PERMISSION, t, 0, p))
					WLog_Print(ice->log, WLOG_DEBUG, "permission refresh not sent");
			}
		}
	}

	/* the nominated pair lost its channel: a new one, Send indications until then */
	if ((ice->rebindDue != 0) && (ice->rebindDue <= now) && (ice->selectedBase > 0))
	{
		const size_t t = ice->selectedBase - 1;
		ice->rebindDue = now + TURN_REBIND_MS;
		if (!ice_has_tx(ice, ICE_TX_CHANNEL_BIND, t, ice->selectedPeer))
			ice_bind_channel(ice, t, ice->selectedPeer);
	}

	if (ice->nominated && !ice->relaysTrimmed && (now - ice->nominatedAt >= ICE_TRIM_RELAYS_MS))
		ice_trim_relays(ice);

	if (!ice->nominated && (now - ice->started > ICE_NOMINATION_TIMEOUT_MS))
	{
		WLog_Print(ice->log, WLOG_WARN, "the host did not nominate a pair in %u s (%s)",
		           ICE_NOMINATION_TIMEOUT_MS / 1000,
		           ice->hostChecksSeen ? "its checks came in" : "none of its checks came in");
		ice->failed = TRUE;
		return FALSE;
	}
	return TRUE;
}

/* ---- API -------------------------------------------------------------------------------- */

SOCKET ice_get_socket(const rdpIce* ice)
{
	WINPR_ASSERT(ice);
	return ice->sockfd;
}

UINT32 ice_get_timeout(const rdpIce* ice)
{
	WINPR_ASSERT(ice);
	const UINT64 now = ice_now();
	UINT64 due = now + 1000;

	for (size_t i = 0; i < ICE_MAX_TX; i++)
	{
		if (ice->tx[i].used && (ice->tx[i].due < due))
			due = ice->tx[i].due;
	}
	if (!ice->gathered && (ice->gatherDeadline < due))
		due = ice->gatherDeadline;
	if (ice->gathered && (ice->queueCount > 0) && (ice->nextCheck < due))
		due = ice->nextCheck;
	for (size_t t = 0; t < ice->turnCount; t++)
	{
		if ((ice->turn[t].state == TURN_STATE_READY) && (ice->turn[t].refreshDue < due))
			due = ice->turn[t].refreshDue;
	}
	return (due <= now) ? 0 : (UINT32)(due - now);
}

BOOL ice_check(rdpIce* ice, rdpIceDeliverFn deliver, void* custom)
{
	WINPR_ASSERT(ice);
	WINPR_ASSERT(deliver);

	if (ice->failed)
		return FALSE;

	for (size_t count = 0; count < 256; count++)
	{
		struct sockaddr_in from = WINPR_C_ARRAY_INIT;
		int fromLength = (int)sizeof(from);
		const int rc = _recvfrom(ice->sockfd, (char*)ice->buffer, (int)sizeof(ice->buffer), 0,
		                         (struct sockaddr*)&from, &fromLength);
		if (rc < 0)
			break; /* nothing left, or an ICMP error for an earlier datagram */
		if (from.sin_family != AF_INET)
			continue;

		const size_t length = (size_t)rc;
		BOOL handled = FALSE;
		BOOL ok = TRUE;
		for (size_t t = 0; t < ice->turnCount; t++)
		{
			if ((ice->turn[t].state != TURN_STATE_IDLE) &&
			    ice_addr_equal(&from, &ice->turn[t].server))
			{
				ok = ice_recv_turn(ice, t, ice->buffer, length, deliver, custom);
				handled = TRUE;
				break;
			}
		}
		if (!handled)
			ok = ice_recv_peer(ice, 0, &from, ice->buffer, length, deliver, custom);
		if (!ok)
		{
			ice->failed = TRUE;
			return FALSE;
		}
	}

	if (!ice_run_timers(ice))
	{
		ice->failed = TRUE;
		return FALSE;
	}
	return TRUE;
}

const char* ice_get_local_description(const rdpIce* ice, size_t* length)
{
	WINPR_ASSERT(ice);
	if (length)
		*length = ice->descriptionLength;
	return ice->description;
}

BOOL ice_is_nominated(const rdpIce* ice)
{
	WINPR_ASSERT(ice);
	return ice->nominated;
}

BOOL ice_send(rdpIce* ice, const BYTE* data, size_t length)
{
	WINPR_ASSERT(ice);
	if (!ice->nominated)
		return TRUE; /* lost */
	return ice_send_on_base(ice, ice->selectedBase, ice->selectedPeer, data, length);
}

void ice_expire_timers(rdpIce* ice)
{
	WINPR_ASSERT(ice);
	ice->nominatedAt = 0; /* the unused relays are freed too */
	for (size_t t = 0; t < ice->turnCount; t++)
	{
		ice->turn[t].refreshDue = 0;
		for (size_t p = 0; p < ice->peerCount; p++)
		{
			ice->peers[p].permissionDue[t] = 0;
			ice->peers[p].channelDue[t] = 0;
		}
	}
}

const char* ice_get_local_password(const rdpIce* ice)
{
	WINPR_ASSERT(ice);
	return ice->password;
}

const char* ice_get_local_ufrag(const rdpIce* ice)
{
	WINPR_ASSERT(ice);
	return ice->ufrag;
}

void ice_free(rdpIce* ice)
{
	if (!ice)
		return;

	if (ice->sockfd != INVALID_SOCKET)
	{
		/* free the allocations instead of letting them time out */
		for (size_t t = 0; t < ice->turnCount; t++)
		{
			if (ice->turn[t].state != TURN_STATE_READY)
				continue;
			iceTx tx = WINPR_C_ARRAY_INIT;
			tx.kind = ICE_TX_REFRESH;
			tx.turn = t;
			tx.lifetime = 0;
			tx.peer = SIZE_MAX;
			tx.rto = TURN_RTO_MS;
			if (!stun_new_tid(tx.tid) || !ice_tx_send(ice, &tx))
				WLog_Print(ice->log, WLOG_DEBUG, "TURN %" PRIuz ": not freed", t);
		}
		closesocket(ice->sockfd);
	}

	for (size_t t = 0; t < ice->turnCount; t++)
	{
		iceTurn* turn = &ice->turn[t];
		free(turn->host);
		ice_free_string(&turn->username);
		ice_free_string(&turn->password);
		free(turn->realmHint);
		memset(turn->key, 0, sizeof(turn->key));
	}
	ice_free_string(&ice->password);
	ice_free_string(&ice->remoteUfrag);
	ice_free_string(&ice->remotePassword);
	ice_free_string(&ice->description);
	free(ice);
}
