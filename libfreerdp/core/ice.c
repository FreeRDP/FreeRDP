/**
 * FreeRDP: A Remote Desktop Protocol Implementation
 * ICE (RFC 8445, controlled agent) for the Azure Virtual Desktop UDP transport, on libjuice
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
 *   and its NAT address. The client then sends the RDP-UDP SYN on that pair.
 *
 * libjuice does the ICE and TURN work on its own thread. This file translates the host's JSON
 * to the SDP attributes libjuice reads and libjuice's candidates back to JSON, and hands the
 * datagrams libjuice receives to the tunnel thread through a loopback socket pair, which is the
 * socket ice_get_socket() gives to wait on.
 *
 * The host takes an ICE password in its own form, base64 of 32 bytes. libjuice refuses the "="
 * padding (it is not an ice-char), so the password goes without it: 43 characters that decode to
 * the same bytes, which the host takes.
 */

#include <freerdp/config.h>

#include <errno.h>
#include <stdio.h>
#include <string.h>

#include <winpr/assert.h>
#include <winpr/cast.h>
#include <winpr/crypto.h>
#include <winpr/interlocked.h>
#include <winpr/json.h>
#include <winpr/stream.h>
#include <winpr/string.h>
#include <winpr/synch.h>
#include <winpr/sysinfo.h>

#include <freerdp/crypto/crypto.h>
#include <freerdp/log.h>

#ifndef _WIN32
#include <netdb.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#endif

#if defined(WITH_LIBJUICE)
#include <juice/juice.h>
#endif

#include "ice.h"

#define ICE_MAX_TURN 2         /* libjuice keeps at most two relays */
#define ICE_MAX_CANDIDATES 16  /* of each side, in the JSON */
#define ICE_MAX_CREDENTIAL 512 /* TURN username or password */
#define ICE_DATAGRAM 65536
#define ICE_SDP_SIZE 4096
#define ICE_UFRAG_LENGTH 12
#define ICE_PASSWORD_BYTES 32 /* base64: 44 characters with the padding */
#define ICE_POLL_MS 1000

#define ICE_JSON_HOST "0"
#define ICE_JSON_SRFLX "1"
#define ICE_JSON_RELAY "3"

#define JUICE_TAG FREERDP_TAG("core.ice.juice")

typedef struct
{
	char* host;
	UINT16 port;
	char* username;
	char* password;
	char server[64]; /* "address:port" once resolved, for the JSON's serverAddress */
} iceTurn;

struct rdp_ice
{
	wLog* log;
	iceTurn turn[ICE_MAX_TURN];
	size_t turnCount;

	char ufrag[ICE_UFRAG_LENGTH + 1];
	char* password;
	char* remoteSdp;
	UINT32 pacingMs;

	/* libjuice's thread sends on wakeWrite: a datagram for the tunnel, or an empty one when
	 * the state has changed. The tunnel thread waits on wakeRead. */
	SOCKET wakeRead;
	SOCKET wakeWrite;
	volatile LONG gathered;

	char* description;
	size_t descriptionLength;
	BOOL nominated;
	BOOL failed;
	BYTE buffer[ICE_DATAGRAM];

#if defined(WITH_LIBJUICE)
	juice_agent_t* agent;
#endif
};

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
 * "turn:host:port?transport=udp" (RFC 7065). libjuice reaches relays over UDP only. */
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
		const UINT32 port = ice_json_uint(url, "port", 3478);
		if ((port == 0) || (port > UINT16_MAX))
			return FALSE;
		turn->host = _strdup(host);
		turn->port = (UINT16)port;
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
		return FALSE;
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
		if (!username || !password || (strlen(username) > ICE_MAX_CREDENTIAL) ||
		    (strlen(password) > ICE_MAX_CREDENTIAL) ||
		    !ice_parse_turn_url(WINPR_JSON_GetObjectItemCaseSensitive(entry, "url"), turn))
		{
			free(turn->host);
			turn->host = nullptr;
			WLog_Print(ice->log, WLOG_WARN, "TURN server %" PRIuz " not usable, skipped", i);
			continue;
		}
		/* libjuice takes the realm from the relay's 401: "realm" is not needed */
		turn->username = _strdup(username);
		turn->password = _strdup(password);
		if (!turn->username || !turn->password)
		{
			/* not counted yet, so ice_free would not see it */
			free(turn->host);
			turn->host = nullptr;
			ice_free_string(&turn->username);
			ice_free_string(&turn->password);
			WINPR_JSON_Delete(root);
			return FALSE;
		}
		ice->turnCount++;
	}
	WINPR_JSON_Delete(root);
	WLog_Print(ice->log, WLOG_INFO, "%" PRIuz " TURN server(s) of %" PRIuz " usable",
	           ice->turnCount, count);
	return TRUE;
}

/* "1.2.3.4:5" to address and port, IPv4 only */
WINPR_ATTR_NODISCARD
static BOOL ice_split_address(const char* str, char* address, size_t size, UINT16* port)
{
	if (!str)
		return FALSE;
	const char* colon = strrchr(str, ':');
	if (!colon || (colon == str) || ((size_t)(colon - str) >= size) || strchr(str, '['))
		return FALSE;
	memcpy(address, str, (size_t)(colon - str));
	address[colon - str] = '\0';
	struct in_addr in = WINPR_C_ARRAY_INIT;
	if (inet_pton(AF_INET, address, &in) != 1)
		return FALSE;
	char* end = nullptr;
	const unsigned long value = strtoul(colon + 1, &end, 10);
	if ((value == 0) || (value > UINT16_MAX) || !end || (*end != '\0'))
		return FALSE;
	*port = (UINT16)value;
	return TRUE;
}

/* An ice-char string (RFC 8445 15.1) of at most 32 characters, as a foundation is. */
WINPR_ATTR_NODISCARD
static BOOL ice_is_foundation(const char* str)
{
	const size_t length = str ? strlen(str) : 0;
	if ((length == 0) || (length > 32))
		return FALSE;
	for (size_t i = 0; i < length; i++)
	{
		const char c = str[i];
		if (!(((c >= 'a') && (c <= 'z')) || ((c >= 'A') && (c <= 'Z')) ||
		      ((c >= '0') && (c <= '9')) || (c == '+') || (c == '/')))
			return FALSE;
	}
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

/* The host's candidates as the SDP attributes libjuice reads (RFC 8839). The values are written
 * from parsed numbers and addresses, never copied, so the JSON cannot inject SDP. */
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
	wStream* s = nullptr;
	const char* ufrag = ice_json_string(root, "Username");
	const char* password = ice_json_string(root, "Password");
	if (!ufrag || !password || !*ufrag || !*password || (strlen(ufrag) > 256) ||
	    (strlen(password) > 256) || strpbrk(ufrag, " \r\n") || strpbrk(password, " \r\n"))
	{
		WLog_Print(ice->log, WLOG_ERROR, "the host's candidates have no usable ICE credentials");
		goto out;
	}

	ice->pacingMs = ice_json_uint(root, "PacingMs", 50);
	if ((ice->pacingMs < 5) || (ice->pacingMs > 1000))
		ice->pacingMs = 50;

	s = Stream_New(nullptr, 1024);
	if (!s)
		goto out;
	if (!ice_write_text(s, "a=ice-ufrag:") || !ice_write_text(s, ufrag) ||
	    !ice_write_text(s, "\r\na=ice-pwd:") || !ice_write_text(s, password) ||
	    !ice_write_text(s, "\r\n"))
		goto out;

	size_t usable = 0;
	WINPR_JSON* candidates = WINPR_JSON_GetObjectItemCaseSensitive(root, "Candidates");
	const UINT32 count = ice_json_uint(candidates, "count", 0);
	for (UINT32 i = 0; (i < count) && (i < 64) && (usable < ICE_MAX_CANDIDATES); i++)
	{
		char key[16] = WINPR_C_ARRAY_INIT;
		(void)_snprintf(key, sizeof(key), "%" PRIu32, i);
		WINPR_JSON* c = WINPR_JSON_GetObjectItemCaseSensitive(candidates, key);
		if (!c)
			continue;

		const char* type = ice_json_string(c, "type");
		const char* sdpType = nullptr;
		if (type && (strcmp(type, ICE_JSON_HOST) == 0))
			sdpType = "host";
		else if (type && (strcmp(type, ICE_JSON_SRFLX) == 0))
			sdpType = "srflx";
		else if (type && (strcmp(type, ICE_JSON_RELAY) == 0))
			sdpType = "relay";

		const char* transport = ice_json_string(c, "transport");
		char address[64] = WINPR_C_ARRAY_INIT;
		UINT16 port = 0;
		if (!sdpType || (transport && (_stricmp(transport, "udp") != 0)) ||
		    !ice_split_address(ice_json_string(c, "transportAddress"), address, sizeof(address),
		                       &port))
		{
			WLog_Print(ice->log, WLOG_DEBUG,
			           "host candidate %" PRIu32 " skipped (type %s, not UDP/IPv4)", i,
			           type ? type : "?");
			continue;
		}

		const char* foundation = ice_json_string(c, "foundation");
		char line[256] = WINPR_C_ARRAY_INIT;
		const int written = _snprintf(
		    line, sizeof(line), "a=candidate:%s 1 UDP %" PRIu32 " %s %" PRIu16 " typ %s%s\r\n",
		    ice_is_foundation(foundation) ? foundation : key, ice_json_uint(c, "priority", 0),
		    address, port, sdpType, (strcmp(sdpType, "host") == 0) ? "" : " raddr 0.0.0.0 rport 0");
		if ((written < 0) || ((size_t)written >= sizeof(line)) || !ice_write_text(s, line))
			goto out;
		usable++;
		WLog_Print(ice->log, WLOG_INFO, "host candidate %" PRIu32 ": %s, %s:%" PRIu16, i, sdpType,
		           address, port);
	}
	if (usable == 0)
	{
		WLog_Print(ice->log, WLOG_ERROR, "the host sent no UDP/IPv4 candidate");
		goto out;
	}
	if (!ice_write_text(s, "a=end-of-candidates\r\n") || !Stream_EnsureRemainingCapacity(s, 1))
		goto out;
	Stream_Write_UINT8(s, 0);
	ice->remoteSdp = _strdup(Stream_BufferAs(s, const char));
	rc = ice->remoteSdp != nullptr;
out:
	if (s)
	{
		memset(Stream_Buffer(s), 0, Stream_Capacity(s));
		Stream_Free(s, TRUE);
	}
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
	/* without its "=" padding, which libjuice refuses (not an ice-char): 43 characters that
	 * decode to the same 32 bytes, and the host takes them */
	char* padding = strchr(ice->password, '=');
	if (padding)
		*padding = '\0';
	return TRUE;
}

rdpIce* ice_new(wLog* log, const char* iceServers, const char* remote, size_t remoteLength)
{
	WINPR_ASSERT(log);
	WINPR_ASSERT(remote);

	rdpIce* ice = calloc(1, sizeof(rdpIce));
	if (!ice)
		return nullptr;
	ice->log = log;
	ice->wakeRead = INVALID_SOCKET;
	ice->wakeWrite = INVALID_SOCKET;

	if (!ice_new_credentials(ice) || !ice_parse_servers(ice, iceServers) ||
	    !ice_parse_remote(ice, remote, remoteLength))
	{
		ice_free(ice);
		return nullptr;
	}
#if !defined(WITH_LIBJUICE)
	WLog_Print(log, WLOG_WARN, "built without libjuice (-DWITH_LIBJUICE=ON), no ICE");
	ice_free(ice);
	ice = nullptr;
#endif
	return ice;
}

void ice_free(rdpIce* ice)
{
	if (!ice)
		return;

#if defined(WITH_LIBJUICE)
	/* no callback runs once it returns */
	if (ice->agent)
		juice_destroy(ice->agent);
#endif
	if (ice->wakeRead != INVALID_SOCKET)
		closesocket(ice->wakeRead);
	if (ice->wakeWrite != INVALID_SOCKET)
		closesocket(ice->wakeWrite);

	for (size_t t = 0; t < ice->turnCount; t++)
	{
		iceTurn* turn = &ice->turn[t];
		free(turn->host);
		ice_free_string(&turn->username);
		ice_free_string(&turn->password);
	}
	ice_free_string(&ice->password);
	ice_free_string(&ice->remoteSdp);
	ice_free_string(&ice->description);
	memset(ice->buffer, 0, sizeof(ice->buffer));
	free(ice);
}

#if defined(WITH_LIBJUICE)

/* ---- libjuice's log --------------------------------------------------------------------- */

/* libjuice logs the ICE passwords, ours and the host's, at debug level and when an integrity
 * check fails. A message is cut where one would start.
 *
 * libjuice logs a failed send for every datagram: a network outage gives hundreds a second. A
 * message that repeats the previous one within ICE_LOG_QUIET_MS is counted instead of logged,
 * and a summary says how many there were: at least every ICE_LOG_REPEAT_MS while they go on,
 * and once they have stopped (ice_check() looks every second). libjuice calls its handler under
 * its own lock; ice_log_lock is for the summary from the tunnel thread. */
#define ICE_LOG_REPEAT_MS 5000
#define ICE_LOG_QUIET_MS 1000

typedef struct
{
	char text[512]; /* as logged, after the redaction */
	size_t length;  /* 0: nothing to compare with */
	DWORD level;
	UINT64 since; /* the first of the run, or the last summary */
	UINT64 last;
	size_t repeats; /* since then, not logged */
} iceLogRun;

static wLog* ice_juice_logger = nullptr;
static CRITICAL_SECTION ice_log_lock;
static iceLogRun ice_log_run;

/* under ice_log_lock */
static void ice_log_summary(wLog* log, UINT64 now)
{
	if (ice_log_run.repeats == 0)
		return;
	const UINT64 ms = ice_log_run.last - ice_log_run.since;
	WLog_Print(log, ice_log_run.level,
	           "last message repeated %" PRIuz " times in %" PRIu64 ".%" PRIu64 " s",
	           ice_log_run.repeats, ms / 1000, (ms % 1000) / 100);
	ice_log_run.repeats = 0;
	ice_log_run.since = now;
}

static void ice_log_message(wLog* log, DWORD level, const char* message, UINT64 now)
{
	const size_t full = strlen(message);
	size_t length = full;
	static const char* secrets[] = { "pwd=", "password=", "a=ice-pwd:" };
	for (size_t i = 0; i < ARRAYSIZE(secrets); i++)
	{
		const char* found = strstr(message, secrets[i]);
		if (found && ((size_t)(found - message) < length))
			length = (size_t)(found - message) + strlen(secrets[i]);
	}

	EnterCriticalSection(&ice_log_lock);
	if (now < ice_log_run.last)
		now = ice_log_run.last; /* read before the lock, by another thread */
	if ((ice_log_run.length > 0) && (ice_log_run.length == length) &&
	    (ice_log_run.level == level) && (now - ice_log_run.last < ICE_LOG_QUIET_MS) &&
	    (memcmp(ice_log_run.text, message, length) == 0))
	{
		ice_log_run.repeats++;
		ice_log_run.last = now;
		if (now - ice_log_run.since >= ICE_LOG_REPEAT_MS)
			ice_log_summary(log, now);
		LeaveCriticalSection(&ice_log_lock);
		return;
	}

	ice_log_summary(log, now); /* what the previous run came to */
	ice_log_run.length = (length < sizeof(ice_log_run.text)) ? length : 0;
	memcpy(ice_log_run.text, message, ice_log_run.length);
	ice_log_run.level = level;
	ice_log_run.since = now;
	ice_log_run.last = now;
	WLog_Print(log, level, "%.*s%s", WINPR_ASSERTING_INT_CAST(int, length), message,
	           (length < full) ? "<redacted>" : "");
	LeaveCriticalSection(&ice_log_lock);
}

static void ice_log_flush(UINT64 now)
{
	EnterCriticalSection(&ice_log_lock);
	if ((now >= ice_log_run.last) && (now - ice_log_run.last >= ICE_LOG_QUIET_MS))
	{
		ice_log_summary(ice_juice_logger, now);
		ice_log_run.length = 0; /* the next one starts a new run */
	}
	LeaveCriticalSection(&ice_log_lock);
}

static DWORD ice_log_level(juice_log_level_t level)
{
	switch (level)
	{
		case JUICE_LOG_LEVEL_FATAL:
			return WLOG_FATAL;
		case JUICE_LOG_LEVEL_ERROR:
			return WLOG_ERROR;
		case JUICE_LOG_LEVEL_WARN:
			return WLOG_WARN;
		case JUICE_LOG_LEVEL_INFO:
			return WLOG_INFO;
		case JUICE_LOG_LEVEL_DEBUG:
			return WLOG_DEBUG;
		default:
			return WLOG_TRACE;
	}
}

static void ice_juice_log(juice_log_level_t level, const char* message)
{
	wLog* log = ice_juice_logger;
	const DWORD wlogLevel = ice_log_level(level);
	if (!log || !message || !WLog_IsLevelActive(log, wlogLevel))
		return;
	ice_log_message(log, wlogLevel, message, GetTickCount64());
}

static BOOL CALLBACK ice_juice_init(PINIT_ONCE once, PVOID param, PVOID* context)
{
	WINPR_UNUSED(once);
	WINPR_UNUSED(param);
	WINPR_UNUSED(context);

	wLog* log = WLog_Get(JUICE_TAG);
	if (!log || !InitializeCriticalSectionAndSpinCount(&ice_log_lock, 4000))
		return FALSE;
	ice_juice_logger = log;
	const DWORD level = WLog_GetLogLevel(log);
	juice_log_level_t juiceLevel = JUICE_LOG_LEVEL_WARN;
	if (level <= WLOG_TRACE)
		juiceLevel = JUICE_LOG_LEVEL_VERBOSE;
	else if (level <= WLOG_DEBUG)
		juiceLevel = JUICE_LOG_LEVEL_DEBUG;
	else if (level <= WLOG_INFO)
		juiceLevel = JUICE_LOG_LEVEL_INFO;
	juice_set_log_handler(ice_juice_log);
	juice_set_log_level(juiceLevel);
	return TRUE;
}

WINPR_ATTR_NODISCARD
static BOOL ice_juice_setup(void)
{
	static INIT_ONCE once = INIT_ONCE_STATIC_INIT;
	return InitOnceExecuteOnce(&once, ice_juice_init, nullptr, nullptr);
}

void ice_juice_log_at(DWORD level, const char* message, UINT64 now)
{
	WINPR_ASSERT(message);
	if (ice_juice_setup() && WLog_IsLevelActive(ice_juice_logger, level))
		ice_log_message(ice_juice_logger, level, message, now);
}

void ice_juice_log_flush_at(UINT64 now)
{
	if (ice_juice_setup())
		ice_log_flush(now);
}

/* ---- libjuice's thread ------------------------------------------------------------------ */

/* An empty datagram: the tunnel thread looks at the agent again. */
static void ice_wake(rdpIce* ice)
{
	if (_send(ice->wakeWrite, "", 0, 0) < 0)
	{
		/* a full socket buffer: the tunnel thread has datagrams to read anyway */
	}
}

static void ice_on_state_changed(juice_agent_t* agent, juice_state_t state, void* user_ptr)
{
	WINPR_UNUSED(agent);
	rdpIce* ice = user_ptr;
	WLog_Print(ice->log, WLOG_DEBUG, "ICE state %s", juice_state_to_string(state));
	ice_wake(ice);
}

static void ice_on_candidate(juice_agent_t* agent, const char* sdp, void* user_ptr)
{
	WINPR_UNUSED(agent);
	rdpIce* ice = user_ptr;
	WLog_Print(ice->log, WLOG_DEBUG, "local %s", sdp);
}

static void ice_on_gathering_done(juice_agent_t* agent, void* user_ptr)
{
	WINPR_UNUSED(agent);
	rdpIce* ice = user_ptr;
	const LONG previous = InterlockedExchange(&ice->gathered, 1);
	WINPR_UNUSED(previous);
	ice_wake(ice);
}

/* A datagram that is not STUN: on to the tunnel thread. A full socket buffer drops it, as the
 * network could have. */
static void ice_on_recv(juice_agent_t* agent, const char* data, size_t size, void* user_ptr)
{
	WINPR_UNUSED(agent);
	rdpIce* ice = user_ptr;
	if ((size == 0) || (size > INT32_MAX))
		return;
	if (_send(ice->wakeWrite, data, WINPR_ASSERTING_INT_CAST(int, size), 0) < 0)
	{
		/* dropped, as the network could have */
	}
}

/* ---- start ------------------------------------------------------------------------------ */

WINPR_ATTR_NODISCARD
static SOCKET ice_loopback_socket(struct sockaddr_in* addr)
{
	SOCKET sock = _socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
	if (sock == INVALID_SOCKET)
		return INVALID_SOCKET;
	memset(addr, 0, sizeof(*addr));
	addr->sin_family = AF_INET;
	addr->sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	int length = (int)sizeof(*addr);
	u_long nonBlocking = 1;
	if ((_bind(sock, (const struct sockaddr*)addr, (int)sizeof(*addr)) != 0) ||
	    (_getsockname(sock, (struct sockaddr*)addr, &length) != 0) ||
	    (_ioctlsocket(sock, FIONBIO, &nonBlocking) != 0))
	{
		closesocket(sock);
		return INVALID_SOCKET;
	}
	return sock;
}

/* Two loopback sockets connected to each other: no other sender gets through. */
WINPR_ATTR_NODISCARD
static BOOL ice_open_wake(rdpIce* ice)
{
	struct sockaddr_in readAddr = WINPR_C_ARRAY_INIT;
	struct sockaddr_in writeAddr = WINPR_C_ARRAY_INIT;
	ice->wakeRead = ice_loopback_socket(&readAddr);
	ice->wakeWrite = ice_loopback_socket(&writeAddr);
	if ((ice->wakeRead == INVALID_SOCKET) || (ice->wakeWrite == INVALID_SOCKET))
		return FALSE;

	const UINT32 optval = 1024 * 1024;
	if (_setsockopt(ice->wakeRead, SOL_SOCKET, SO_RCVBUF, (const char*)&optval,
	                WINPR_ASSERTING_INT_CAST(int, sizeof(optval))) != 0)
		WLog_Print(ice->log, WLOG_DEBUG, "setsockopt() SO_RCVBUF failed");

	return (_connect(ice->wakeRead, (const struct sockaddr*)&writeAddr, (int)sizeof(writeAddr)) ==
	        0) &&
	       (_connect(ice->wakeWrite, (const struct sockaddr*)&readAddr, (int)sizeof(readAddr)) ==
	        0);
}

/* The TURN server's address, as libjuice will find it, for the JSON's serverAddress. */
static void ice_resolve_turn(rdpIce* ice, iceTurn* turn)
{
	struct addrinfo hints = WINPR_C_ARRAY_INIT;
	hints.ai_family = AF_INET;
	hints.ai_socktype = SOCK_DGRAM;
	struct addrinfo* result = nullptr;
	if ((getaddrinfo(turn->host, nullptr, &hints, &result) != 0) || !result)
	{
		WLog_Print(ice->log, WLOG_WARN, "cannot resolve the TURN server %s", turn->host);
		return;
	}
	char address[INET_ADDRSTRLEN] = WINPR_C_ARRAY_INIT;
	struct sockaddr_in in = WINPR_C_ARRAY_INIT;
	if ((result->ai_family == AF_INET) && (result->ai_addrlen >= sizeof(in)))
	{
		memcpy(&in, result->ai_addr, sizeof(in));
		if (inet_ntop(AF_INET, &in.sin_addr, address, sizeof(address)))
			(void)_snprintf(turn->server, sizeof(turn->server), "%s:%" PRIu16, address, turn->port);
	}
	freeaddrinfo(result);
}

BOOL ice_start(rdpIce* ice)
{
	WINPR_ASSERT(ice);
	WINPR_ASSERT(!ice->agent);

	if (!ice_juice_setup())
		return FALSE;

	if (!ice_open_wake(ice))
	{
		WLog_Print(ice->log, WLOG_ERROR, "failed to open the loopback sockets");
		return FALSE;
	}

	juice_turn_server_t servers[ICE_MAX_TURN] = WINPR_C_ARRAY_INIT;
	for (size_t t = 0; t < ice->turnCount; t++)
	{
		ice_resolve_turn(ice, &ice->turn[t]);
		servers[t].host = ice->turn[t].host;
		servers[t].port = ice->turn[t].port;
		servers[t].username = ice->turn[t].username;
		servers[t].password = ice->turn[t].password;
	}

	juice_config_t config = WINPR_C_ARRAY_INIT;
	config.concurrency_mode = JUICE_CONCURRENCY_MODE_POLL;
	/* the relays answer Binding requests too: the server-reflexive candidate */
	if (ice->turnCount > 0)
	{
		config.stun_server_host = ice->turn[0].host;
		config.stun_server_port = ice->turn[0].port;
	}
	config.turn_servers = (ice->turnCount > 0) ? servers : nullptr;
	config.turn_servers_count = WINPR_ASSERTING_INT_CAST(int, ice->turnCount);
	config.cb_state_changed = ice_on_state_changed;
	config.cb_candidate = ice_on_candidate;
	config.cb_gathering_done = ice_on_gathering_done;
	config.cb_recv = ice_on_recv;
	config.user_ptr = ice;

	ice->agent = juice_create(&config);
	if (!ice->agent)
	{
		WLog_Print(ice->log, WLOG_ERROR, "juice_create() failed");
		return FALSE;
	}

	if (juice_set_local_ice_attributes(ice->agent, ice->ufrag, ice->password) != JUICE_ERR_SUCCESS)
	{
		WLog_Print(ice->log, WLOG_ERROR, "libjuice refuses our ICE credentials");
		return FALSE;
	}

	/* The remote description first: libjuice is then the controlled agent. */
	if ((juice_set_remote_description(ice->agent, ice->remoteSdp) != JUICE_ERR_SUCCESS) ||
	    (juice_set_remote_gathering_done(ice->agent) != JUICE_ERR_SUCCESS))
	{
		WLog_Print(ice->log, WLOG_ERROR, "libjuice refuses the host's candidates");
		return FALSE;
	}
	if (juice_gather_candidates(ice->agent) != JUICE_ERR_SUCCESS)
	{
		WLog_Print(ice->log, WLOG_ERROR, "libjuice cannot gather candidates");
		return FALSE;
	}
	WLog_Print(ice->log, WLOG_INFO, "ICE on libjuice, ufrag %s, %" PRIuz " TURN server(s)",
	           ice->ufrag, ice->turnCount);
	return TRUE;
}

/* ---- our candidates --------------------------------------------------------------------- */

typedef struct
{
	char foundation[33];
	UINT32 priority;
	char address[INET_ADDRSTRLEN];
	UINT16 port;
	char type[8];
} iceCandidate;

/* digits only, at most max */
WINPR_ATTR_NODISCARD
static BOOL ice_parse_decimal(const char* str, unsigned long max, unsigned long* value)
{
	if ((*str < '0') || (*str > '9'))
		return FALSE;
	char* end = nullptr;
	errno = 0;
	*value = strtoul(str, &end, 10);
	return (errno == 0) && end && (*end == '\0') && (*value <= max);
}

/* "a=candidate:1 1 UDP 2122317823 192.168.1.2 50000 typ host", IPv4 and UDP only */
WINPR_ATTR_NODISCARD
static BOOL ice_parse_candidate(const char* line, iceCandidate* c)
{
	char component[8] = WINPR_C_ARRAY_INIT;
	char transport[8] = WINPR_C_ARRAY_INIT;
	char priorityText[16] = WINPR_C_ARRAY_INIT;
	char address[64] = WINPR_C_ARRAY_INIT;
	char portText[8] = WINPR_C_ARRAY_INIT;
	if (sscanf(line, "a=candidate:%32s %7s %7s %15s %63s %7s typ %7s", c->foundation, component,
	           transport, priorityText, address, portText, c->type) != 7)
		return FALSE;
	unsigned long priority = 0;
	unsigned long port = 0;
	struct in_addr in = WINPR_C_ARRAY_INIT;
	if ((strcmp(component, "1") != 0) || (_stricmp(transport, "UDP") != 0) ||
	    !ice_parse_decimal(priorityText, UINT32_MAX, &priority) ||
	    !ice_parse_decimal(portText, UINT16_MAX, &port) || (port == 0) ||
	    !ice_is_foundation(c->foundation) || (inet_pton(AF_INET, address, &in) != 1))
		return FALSE;
	(void)_snprintf(c->address, sizeof(c->address), "%s", address);
	c->priority = (UINT32)priority;
	c->port = (UINT16)port;
	return TRUE;
}

WINPR_ATTR_NODISCARD
static BOOL ice_write_candidate(wStream* s, size_t index, const char* type, const iceCandidate* c,
                                const char* base, const char* server)
{
	char entry[512] = WINPR_C_ARRAY_INIT;
	const int length = _snprintf(
	    entry, sizeof(entry),
	    "%s\"%" PRIuz "\":{\"transportAddress\":\"%s:%" PRIu16 "\",\"baseAddress\":\"%s\","
	    "\"serverAddress\":\"%s\",\"ipv6\":\"0\",\"type\":\"%s\",\"addressType\":\"3\","
	    "\"priority\":\"%" PRIu32 "\",\"foundation\":\"%s\",\"transport\":\"udp\"%s}",
	    (index > 0) ? "," : "", index, c->address, c->port, base, server, type, c->priority,
	    c->foundation, (strcmp(type, ICE_JSON_RELAY) == 0) ? ",\"relayStandard\":\"0\"" : "");
	if ((length < 0) || ((size_t)length >= sizeof(entry)))
		return FALSE;
	return ice_write_text(s, entry);
}

/* The shape Microsoft's clients send: one host candidate, the relayed ones, then the
 * server-reflexive one. libjuice gathers a host candidate per interface; the one kept is on the
 * interface libjuice's srflx/relay candidates came from, as far as it can tell: the first. */
WINPR_ATTR_NODISCARD
static BOOL ice_build_description(rdpIce* ice)
{
	char* sdp = calloc(ICE_SDP_SIZE, 1);
	if (!sdp)
		return FALSE;
	if (juice_get_local_description(ice->agent, sdp, ICE_SDP_SIZE) != JUICE_ERR_SUCCESS)
	{
		free(sdp);
		return FALSE;
	}

	iceCandidate host = WINPR_C_ARRAY_INIT;
	iceCandidate srflx = WINPR_C_ARRAY_INIT;
	iceCandidate relays[ICE_MAX_TURN] = WINPR_C_ARRAY_INIT;
	BOOL haveHost = FALSE;
	BOOL haveSrflx = FALSE;
	size_t relayCount = 0;

	char* context = nullptr;
	for (char* line = strtok_s(sdp, "\r\n", &context); line;
	     line = strtok_s(nullptr, "\r\n", &context))
	{
		iceCandidate c = WINPR_C_ARRAY_INIT;
		if ((strncmp(line, "a=candidate:", 12) != 0) || !ice_parse_candidate(line, &c))
			continue;
		if (!haveHost && (strcmp(c.type, "host") == 0))
		{
			host = c;
			haveHost = TRUE;
		}
		else if (!haveSrflx && (strcmp(c.type, "srflx") == 0))
		{
			srflx = c;
			haveSrflx = TRUE;
		}
		else if ((relayCount < ICE_MAX_TURN) && (strcmp(c.type, "relay") == 0))
			relays[relayCount++] = c;
	}
	memset(sdp, 0, ICE_SDP_SIZE);
	free(sdp);

	if (!haveHost)
	{
		WLog_Print(ice->log, WLOG_ERROR, "libjuice gathered no IPv4 host candidate");
		return FALSE;
	}

	char base[64] = WINPR_C_ARRAY_INIT;
	(void)_snprintf(base, sizeof(base), "%s:%" PRIu16, host.address, host.port);
	const size_t count = 1 + relayCount + (haveSrflx ? 1 : 0);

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
	rc = rc && ice_write_candidate(s, index++, ICE_JSON_HOST, &host, base, "");
	/* libjuice does not say which relay a candidate came from: they come in order, mostly */
	for (size_t r = 0; rc && (r < relayCount); r++)
		rc = ice_write_candidate(s, index++, ICE_JSON_RELAY, &relays[r], base,
		                         (r < ice->turnCount) ? ice->turn[r].server : "");
	if (rc && haveSrflx)
		rc = ice_write_candidate(s, index++, ICE_JSON_SRFLX, &srflx, base,
		                         (ice->turnCount > 0) ? ice->turn[0].server : "");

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
		WLog_Print(ice->log, WLOG_INFO,
		           "gathered %" PRIuz " candidate(s): host %s, %" PRIuz " relayed%s", count, base,
		           relayCount, haveSrflx ? ", server-reflexive" : ", no server-reflexive");
	return rc;
}

/* ---- the tunnel thread ------------------------------------------------------------------ */

BOOL ice_check(rdpIce* ice, rdpIceDeliverFn deliver, void* custom)
{
	WINPR_ASSERT(ice);
	WINPR_ASSERT(deliver);

	if (ice->failed || !ice->agent)
		return FALSE;
	ice_log_flush(GetTickCount64());

	for (size_t count = 0; count < 256; count++)
	{
		const int rc = _recv(ice->wakeRead, (char*)ice->buffer, (int)sizeof(ice->buffer), 0);
		if (rc < 0)
			break;
		if (rc == 0)
			continue; /* a wake-up */
		if (!deliver(custom, ice->buffer, (size_t)rc))
		{
			ice->failed = TRUE;
			return FALSE;
		}
	}

	if (!ice->description && (InterlockedCompareExchange(&ice->gathered, 1, 1) != 0) &&
	    !ice_build_description(ice))
	{
		ice->failed = TRUE;
		return FALSE;
	}

	const juice_state_t state = juice_get_state(ice->agent);
	if (state == JUICE_STATE_FAILED)
	{
		WLog_Print(ice->log, WLOG_ERROR, "ICE failed%s",
		           ice->nominated ? " on the nominated pair (no consent)" : "");
		ice->failed = TRUE;
		return FALSE;
	}
	if (!ice->nominated && (state == JUICE_STATE_COMPLETED))
	{
		ice->nominated = TRUE;
		char local[64] = WINPR_C_ARRAY_INIT;
		char remote[64] = WINPR_C_ARRAY_INIT;
		if (juice_get_selected_addresses(ice->agent, local, sizeof(local), remote,
		                                 sizeof(remote)) == JUICE_ERR_SUCCESS)
			WLog_Print(ice->log, WLOG_INFO, "the host nominated %s <-> %s", local, remote);
		else
			WLog_Print(ice->log, WLOG_INFO, "the host nominated a pair");
	}
	return TRUE;
}

BOOL ice_send(rdpIce* ice, const BYTE* data, size_t length)
{
	WINPR_ASSERT(ice);
	if (!ice->nominated || !ice->agent)
		return TRUE; /* lost */
	if (juice_send(ice->agent, (const char*)data, length) != JUICE_ERR_SUCCESS)
		WLog_Print(ice->log, WLOG_TRACE, "a datagram of %" PRIuz " bytes was not sent", length);
	return TRUE;
}

#else /* WITH_LIBJUICE */

BOOL ice_start(rdpIce* ice)
{
	WINPR_UNUSED(ice);
	return FALSE;
}

BOOL ice_check(rdpIce* ice, rdpIceDeliverFn deliver, void* custom)
{
	WINPR_UNUSED(ice);
	WINPR_UNUSED(deliver);
	WINPR_UNUSED(custom);
	return FALSE;
}

BOOL ice_send(rdpIce* ice, const BYTE* data, size_t length)
{
	WINPR_UNUSED(ice);
	WINPR_UNUSED(data);
	WINPR_UNUSED(length);
	return FALSE;
}

#endif /* WITH_LIBJUICE */

SOCKET ice_get_socket(const rdpIce* ice)
{
	WINPR_ASSERT(ice);
	return ice->wakeRead;
}

UINT32 ice_get_timeout(const rdpIce* ice)
{
	WINPR_ASSERT(ice);
	/* libjuice runs its own timers and wakes the socket when something changes */
	return ICE_POLL_MS;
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
