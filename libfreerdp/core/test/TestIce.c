/* ICE on libjuice against a fake Azure Virtual Desktop host: a second libjuice agent that gathers
 * first and so is the controlling agent. The two exchange candidates in the host's JSON shape and
 * the host nominates a pair on this machine's interfaces. */

#include <stdio.h>
#include <string.h>

#include <winpr/crt.h>
#include <winpr/interlocked.h>
#include <winpr/json.h>
#include <winpr/stream.h>
#include <winpr/synch.h>
#include <winpr/sysinfo.h>

#include <freerdp/log.h>

#include <juice/juice.h>

#include "../ice.h"

/* the host's own form: base64 of 32 bytes */
#define HOST_UFRAG "HostUfrag123"
#define HOST_PASSWORD "aG9zdFBhc3N3b3JkaG9zdFBhc3N3b3JkaG9zdFBhc3M="
#define TIMEOUT_MS 15000
#define ICE_TEST_QUIET_MS 1000 /* ICE_LOG_QUIET_MS of ice.c */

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
	volatile LONG gathered;
	volatile LONG received;
	char data[256];
} Host;

typedef struct
{
	char data[256];
	size_t length;
	UINT32 count;
} Delivered;

static void host_gathering_done(juice_agent_t* agent, void* user_ptr)
{
	WINPR_UNUSED(agent);
	Host* host = user_ptr;
	(void)InterlockedExchange(&host->gathered, 1);
}

static void host_recv(juice_agent_t* agent, const char* data, size_t size, void* user_ptr)
{
	WINPR_UNUSED(agent);
	Host* host = user_ptr;
	if (size < sizeof(host->data))
	{
		memcpy(host->data, data, size);
		host->data[size] = '\0';
		(void)InterlockedExchange(&host->received, 1);
	}
}

static BOOL deliver(void* custom, BYTE* data, size_t length)
{
	Delivered* d = custom;
	if (length < sizeof(d->data))
	{
		memcpy(d->data, data, length);
		d->data[length] = '\0';
		d->length = length;
	}
	d->count++;
	return TRUE;
}

static BOOL host_wait(volatile LONG* flag)
{
	for (UINT64 start = GetTickCount64(); GetTickCount64() - start < TIMEOUT_MS;)
	{
		if (InterlockedCompareExchange(flag, 1, 1))
			return TRUE;
		Sleep(10);
	}
	return FALSE;
}

/* Runs the agent as the tunnel thread does, until done() or the timeout. */
static BOOL pump(rdpIce* ice, Delivered* d, BOOL (*done)(rdpIce*, Delivered*))
{
	for (UINT64 start = GetTickCount64(); GetTickCount64() - start < TIMEOUT_MS;)
	{
		if (!ice_check(ice, deliver, d))
			return FALSE;
		if (done(ice, d))
			return TRUE;
		Sleep(10);
	}
	return FALSE;
}

static BOOL is_gathered(rdpIce* ice, Delivered* d)
{
	WINPR_UNUSED(d);
	return ice_get_local_description(ice, nullptr) != nullptr;
}

static BOOL is_nominated(rdpIce* ice, Delivered* d)
{
	WINPR_UNUSED(d);
	return ice_is_nominated(ice);
}

static BOOL has_data(rdpIce* ice, Delivered* d)
{
	WINPR_UNUSED(ice);
	return d->count > 0;
}

static BOOL append(wStream* s, const char* text)
{
	const size_t length = strlen(text);
	if (!Stream_EnsureRemainingCapacity(s, length + 1))
		return FALSE;
	Stream_Write(s, text, length);
	Stream_Write_UINT8(s, 0); /* kept terminated, overwritten by the next text */
	Stream_Rewind(s, 1);
	return TRUE;
}

/* The host's JSON from its SDP: IPv4 host candidates, as the real host sends its own. */
static char* host_json(const char* sdp, const char* password)
{
	wStream* s = Stream_New(nullptr, 2048);
	if (!s)
		return nullptr;
	char* lines = _strdup(sdp);
	char entries[2048] = WINPR_C_ARRAY_INIT;
	size_t count = 0;
	char* context = nullptr;
	for (char* line = lines ? strtok_s(lines, "\r\n", &context) : nullptr; line;
	     line = strtok_s(nullptr, "\r\n", &context))
	{
		char foundation[33] = WINPR_C_ARRAY_INIT;
		char address[64] = WINPR_C_ARRAY_INIT;
		char type[16] = WINPR_C_ARRAY_INIT;
		char priority[16] = WINPR_C_ARRAY_INIT;
		char port[8] = WINPR_C_ARRAY_INIT;
		if ((sscanf(line, "a=candidate:%32s 1 UDP %15s %63s %7s typ %15s", foundation, priority,
		            address, port, type) != 5) ||
		    (strcmp(type, "host") != 0) || strchr(address, ':'))
			continue;
		char entry[256] = WINPR_C_ARRAY_INIT;
		(void)_snprintf(
		    entry, sizeof(entry),
		    "%s\"%" PRIuz "\":{\"transportAddress\":\"%s:%s\",\"baseAddress\":\"%s:%s\","
		    "\"type\":\"0\",\"priority\":\"%s\",\"foundation\":\"%s\","
		    "\"transport\":\"udp\"}",
		    count ? "," : "", count, address, port, address, port, priority, foundation);
		winpr_str_append(entry, entries, sizeof(entries), nullptr);
		count++;
	}
	free(lines);

	char header[128] = WINPR_C_ARRAY_INIT;
	(void)_snprintf(header, sizeof(header),
	                "{\"PacingMs\":\"50\",\"Full\":\"1\",\"Candidates\":{\"count\":\"%" PRIuz "\",",
	                count);
	char* json = nullptr;
	if ((count > 0) && append(s, header) && append(s, entries) &&
	    append(s, "},\"Username\":\"" HOST_UFRAG "\",\"Password\":\"") && append(s, password) &&
	    append(s, "\",\"StunTimeoutMs\":\"100\",\"StunRetryCount\":\"3\"}"))
		json = _strdup(Stream_BufferAs(s, const char));
	Stream_Free(s, TRUE);
	return json;
}

/* Our JSON as SDP for the host agent. */
static char* client_sdp(const char* json, size_t length, const rdpIce* ice)
{
	char* sdp = nullptr;
	wStream* s = Stream_New(nullptr, 1024);
	WINPR_JSON* root = WINPR_JSON_ParseWithLength(json, length);
	if (!s || !root)
		FAIL("our candidates do not parse");

	const char* ufrag =
	    WINPR_JSON_GetStringValue(WINPR_JSON_GetObjectItemCaseSensitive(root, "Username"));
	const char* password =
	    WINPR_JSON_GetStringValue(WINPR_JSON_GetObjectItemCaseSensitive(root, "Password"));
	if (!ufrag || (strcmp(ufrag, ice_get_local_ufrag(ice)) != 0) || (strlen(ufrag) != 12))
		FAIL("Username is not our ufrag");
	if (!password || (strcmp(password, ice_get_local_password(ice)) != 0))
		FAIL("Password is not our password");
	/* base64 of 32 bytes without the "=" padding, which libjuice refuses */
	if ((strlen(password) != 43) || strchr(password, '='))
		FAIL("Password is not base64 of 32 bytes");

	char line[512] = WINPR_C_ARRAY_INIT;
	(void)_snprintf(line, sizeof(line), "a=ice-ufrag:%s\r\na=ice-pwd:%s\r\n", ufrag, password);
	if (!append(s, line))
		goto fail;

	WINPR_JSON* candidates = WINPR_JSON_GetObjectItemCaseSensitive(root, "Candidates");
	const char* countStr =
	    WINPR_JSON_GetStringValue(WINPR_JSON_GetObjectItemCaseSensitive(candidates, "count"));
	const unsigned long count = countStr ? strtoul(countStr, nullptr, 10) : 0;
	if (count == 0)
		FAIL("no candidates");
	for (unsigned long i = 0; i < count; i++)
	{
		char key[16] = WINPR_C_ARRAY_INIT;
		(void)_snprintf(key, sizeof(key), "%lu", i);
		WINPR_JSON* c = WINPR_JSON_GetObjectItemCaseSensitive(candidates, key);
		const char* type =
		    WINPR_JSON_GetStringValue(WINPR_JSON_GetObjectItemCaseSensitive(c, "type"));
		const char* address =
		    WINPR_JSON_GetStringValue(WINPR_JSON_GetObjectItemCaseSensitive(c, "transportAddress"));
		const char* priority =
		    WINPR_JSON_GetStringValue(WINPR_JSON_GetObjectItemCaseSensitive(c, "priority"));
		const char* foundation =
		    WINPR_JSON_GetStringValue(WINPR_JSON_GetObjectItemCaseSensitive(c, "foundation"));
		if (!type || !address || !priority || !foundation)
			FAIL("candidate %lu is incomplete", i);
		if ((i == 0) && (strcmp(type, "0") != 0))
			FAIL("the first candidate is not the host candidate");
		const char* colon = strrchr(address, ':');
		if (!colon)
			FAIL("candidate %lu: bad address %s", i, address);
		if (strcmp(type, "0") != 0)
			continue; /* no STUN or TURN server here */
		(void)_snprintf(line, sizeof(line), "a=candidate:%s 1 UDP %s %.*s %s typ host\r\n",
		                foundation, priority, (int)(colon - address), address, colon + 1);
		if (!append(s, line))
			goto fail;
	}
	if (!append(s, "a=end-of-candidates\r\n"))
		goto fail;
	sdp = _strdup(Stream_BufferAs(s, const char));
fail:
	WINPR_JSON_Delete(root);
	Stream_Free(s, TRUE);
	return sdp;
}

static BOOL test_bad_remote(void)
{
	wLog* log = WLog_Get(FREERDP_TAG("core.ice"));
	static const char* bad[] = {
		"not json",
		"{\"Candidates\":{\"count\":\"1\",\"0\":{\"transportAddress\":\"192.0.2.1:3478\","
		"\"type\":\"0\",\"transport\":\"udp\"}}}",
		"{\"Username\":\"u\",\"Password\":\"p\",\"Candidates\":{\"count\":\"1\",\"0\":{"
		"\"transportAddress\":\"[2001:db8::1]:3478\",\"type\":\"0\",\"transport\":\"udp\"}}}",
		"{\"Username\":\"u\",\"Password\":\"p\",\"Candidates\":{\"count\":\"1\",\"0\":{"
		"\"transportAddress\":\"192.0.2.1:3478\",\"type\":\"0\",\"transport\":\"tcp\"}}}",
		"{\"Username\":\"u\",\"Password\":\"p\\r\\na=candidate:x\",\"Candidates\":{\"count\":"
		"\"1\",\"0\":{\"transportAddress\":\"192.0.2.1:3478\",\"type\":\"0\"}}}",
	};
	for (size_t i = 0; i < ARRAYSIZE(bad); i++)
	{
		rdpIce* ice = ice_new(log, nullptr, bad[i], strlen(bad[i]));
		if (ice)
		{
			ice_free(ice);
			FAIL("remote %" PRIuz " was taken", i);
		}
	}

	/* TLS and TCP relays are skipped, the agent still comes up */
	static const char servers[] =
	    "{\"turnServers\":[{\"url\":\"turns:192.0.2.1:443\",\"username\":\"u\",\"password\":"
	    "\"p\"},{\"url\":{\"host\":\"192.0.2.1\",\"port\":3478,\"transport\":\"tcp\"},"
	    "\"username\":\"u\",\"password\":\"p\"}]}";
	static const char remote[] =
	    "{\"Username\":\"u\",\"Password\":\"p\",\"Candidates\":{\"count\":\"1\",\"0\":{"
	    "\"transportAddress\":\"192.0.2.1:3478\",\"type\":\"0\",\"transport\":\"udp\"}}}";
	rdpIce* ice = ice_new(log, servers, remote, strlen(remote));
	if (!ice)
		FAIL("a host with one usable candidate was refused");
	ice_free(ice);
	return TRUE;
fail:
	return FALSE;
}

static BOOL test_connect(void)
{
	BOOL rc = FALSE;
	Host host = WINPR_C_ARRAY_INIT;
	Delivered d = WINPR_C_ARRAY_INIT;
	rdpIce* ice = nullptr;
	char* remote = nullptr;
	char* sdp = nullptr;
	char hostSdp[4096] = WINPR_C_ARRAY_INIT;

	juice_config_t config = WINPR_C_ARRAY_INIT;
	config.concurrency_mode = JUICE_CONCURRENCY_MODE_POLL;
	config.cb_gathering_done = host_gathering_done;
	config.cb_recv = host_recv;
	config.user_ptr = &host;
	juice_agent_t* agent = juice_create(&config);
	if (!agent)
		FAIL("juice_create");
	/* a libjuice that refuses the "=" for us does for the fake host too */
	char hostPassword[] = HOST_PASSWORD;
	if (juice_set_local_ice_attributes(agent, HOST_UFRAG, hostPassword) != JUICE_ERR_SUCCESS)
	{
		*strchr(hostPassword, '=') = '\0';
		if (juice_set_local_ice_attributes(agent, HOST_UFRAG, hostPassword) != JUICE_ERR_SUCCESS)
			FAIL("the host agent refused its credentials");
	}
	/* gathering first: the host agent is the controlling one */
	if ((juice_gather_candidates(agent) != JUICE_ERR_SUCCESS) || !host_wait(&host.gathered) ||
	    (juice_get_local_description(agent, hostSdp, sizeof(hostSdp)) != JUICE_ERR_SUCCESS))
		FAIL("the host agent did not gather");
	remote = host_json(hostSdp, hostPassword);
	if (!remote)
		FAIL("the host has no IPv4 interface to test on");

	ice = ice_new(WLog_Get(FREERDP_TAG("core.ice")), nullptr, remote, strlen(remote));
	if (!ice || !ice_start(ice))
		FAIL("ICE did not start");
	if (ice_get_socket(ice) == INVALID_SOCKET)
		FAIL("no socket to wait on");
	if (!pump(ice, &d, is_gathered))
		FAIL("no local description");

	size_t length = 0;
	const char* json = ice_get_local_description(ice, &length);
	sdp = client_sdp(json, length, ice);
	if (!sdp)
		goto fail;
	if ((juice_set_remote_description(agent, sdp) != JUICE_ERR_SUCCESS) ||
	    (juice_set_remote_gathering_done(agent) != JUICE_ERR_SUCCESS))
		FAIL("the host agent refused our candidates");

	if (!pump(ice, &d, is_nominated))
		FAIL("no nomination");
	if (d.count != 0)
		FAIL("data before any was sent");

	/* RDP-UDP both ways */
	static const char toClient[] = "SYN+ACK from the host";
	if ((juice_send(agent, toClient, sizeof(toClient) - 1) != JUICE_ERR_SUCCESS) ||
	    !pump(ice, &d, has_data) || (strcmp(d.data, toClient) != 0))
		FAIL("the host's datagram did not arrive");
	static const char toHost[] = "SYN from the client";
	if (!ice_send(ice, (const BYTE*)toHost, sizeof(toHost) - 1) || !host_wait(&host.received) ||
	    (strcmp(host.data, toHost) != 0))
		FAIL("our datagram did not arrive");
	rc = TRUE;
fail:
	ice_free(ice);
	if (agent)
		juice_destroy(agent);
	free(remote);
	free(sdp);
	return rc;
}

/* ---- libjuice's log --------------------------------------------------------------------- */

static char logged[16][160];
static size_t loggedCount;

static BOOL log_message(const wLogMessage* msg)
{
	if (loggedCount < ARRAYSIZE(logged))
		(void)_snprintf(logged[loggedCount], sizeof(logged[0]), "%s", msg->TextString);
	loggedCount++;
	return TRUE;
}

static BOOL log_nothing(const wLogMessage* msg)
{
	WINPR_UNUSED(msg);
	return TRUE;
}

static BOOL expect_logged(size_t count, const char* const* expected)
{
	if (loggedCount != count)
	{
		(void)fprintf(stderr, "%" PRIuz " message(s) logged, %" PRIuz " expected:\n", loggedCount,
		              count);
		for (size_t i = 0; (i < loggedCount) && (i < ARRAYSIZE(logged)); i++)
			(void)fprintf(stderr, "  %s\n", logged[i]);
		return FALSE;
	}
	for (size_t i = 0; i < count; i++)
	{
		if (strcmp(logged[i], expected[i]) != 0)
		{
			(void)fprintf(stderr, "message %" PRIuz ": \"%s\", expected \"%s\"\n", i, logged[i],
			              expected[i]);
			return FALSE;
		}
	}
	loggedCount = 0;
	return TRUE;
}

/* Repeats are counted, not logged; passwords never reach the log. Runs last: it takes the
 * logger's output for itself. */
static BOOL test_log(void)
{
	/* after what the agents logged, and with no run from them left */
	const UINT64 t0 = GetTickCount64() + 3600000;
	ice_juice_log_flush_at(t0 - ICE_TEST_QUIET_MS);

	wLog* log = WLog_Get(FREERDP_TAG("core.ice.juice"));
	wLogCallbacks callbacks = {
		.message = log_message, .data = log_nothing, .image = log_nothing, .package = log_nothing
	};
	if (!log || !WLog_SetLogLevel(log, WLOG_INFO) ||
	    !WLog_SetLogAppenderType(log, WLOG_APPENDER_CALLBACK) ||
	    !WLog_ConfigureAppender(WLog_GetLogAppender(log), "callbacks", &callbacks) ||
	    !WLog_Layout_SetPrefixFormat(log, WLog_GetLogLayout(log), "") || !WLog_OpenAppender(log))
		FAIL("cannot capture the log");

	/* a burst of 300 over 15 s: the first, a summary every 5 s, the rest once quiet */
	static const char failed[] = "conn_poll.c:654: Send failed, errno=101";
	for (UINT64 i = 0; i < 300; i++)
		ice_juice_log_at(WLOG_WARN, failed, t0 + i * 50);
	const UINT64 last = t0 + (299ull * 50);
	ice_juice_log_flush_at(last + 999); /* not quiet long enough yet */
	ice_juice_log_flush_at(last + 1000);
	const char* burst[] = { failed, "last message repeated 100 times in 5.0 s",
		                    "last message repeated 100 times in 5.0 s",
		                    "last message repeated 99 times in 4.9 s" };
	if (!expect_logged(ARRAYSIZE(burst), burst))
		FAIL("the burst");

	/* the same message after a quiet second starts a new run; another message ends the run */
	const UINT64 t1 = t0 + 60000;
	ice_juice_log_at(WLOG_WARN, failed, t1);
	ice_juice_log_at(WLOG_WARN, failed, t1 + 10);
	ice_juice_log_at(WLOG_WARN, failed, t1 + 20);
	ice_juice_log_at(WLOG_WARN, "conn_poll.c:654: Send failed, errno=113", t1 + 30);
	ice_juice_log_at(WLOG_INFO, "agent.c:1263: Changing state to failed", t1 + 40);
	ice_juice_log_at(WLOG_DEBUG, "below the logger's level", t1 + 50);
	ice_juice_log_flush_at(t1 + 5000);
	const char* mixed[] = { failed, "last message repeated 2 times in 0.0 s",
		                    "conn_poll.c:654: Send failed, errno=113",
		                    "agent.c:1263: Changing state to failed" };
	if (!expect_logged(ARRAYSIZE(mixed), mixed))
		FAIL("mixed messages");

	/* repeated messages with different passwords are one run, the passwords never logged */
	const UINT64 t2 = t1 + 60000;
	ice_juice_log_at(WLOG_WARN, "agent.c:1319: STUN integrity check failed, password=\"one\"", t2);
	ice_juice_log_at(WLOG_WARN, "agent.c:1319: STUN integrity check failed, password=\"two\"",
	                 t2 + 10);
	ice_juice_log_flush_at(t2 + 2000);
	const char* secret[] = { "agent.c:1319: STUN integrity check failed, password=<redacted>",
		                     "last message repeated 1 times in 0.0 s" };
	if (!expect_logged(ARRAYSIZE(secret), secret))
		FAIL("redaction");

	(void)WLog_SetLogAppenderType(log, WLOG_APPENDER_CONSOLE);
	return TRUE;
fail:
	(void)WLog_SetLogAppenderType(log, WLOG_APPENDER_CONSOLE);
	return FALSE;
}

int TestIce(int argc, char* argv[])
{
	WINPR_UNUSED(argc);
	WINPR_UNUSED(argv);

	if (!test_bad_remote())
		return -1;
	if (!test_connect())
		return -1;
	if (!test_log())
		return -1;
	return 0;
}
