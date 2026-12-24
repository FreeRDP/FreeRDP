/* A server that offers only Standard RDP Security: a client with default settings ends the
 * connection after that answer, one with FreeRDP_RdpSecurity set goes on. */

#include <stdio.h>
#include <string.h>

#include <winpr/crt.h>
#include <winpr/synch.h>
#include <winpr/thread.h>
#include <winpr/interlocked.h>
#include <winpr/winsock.h>

#include <freerdp/error.h>
#include <freerdp/freerdp.h>

#define TEST_CONNECTIONS 8 /* one for each security the client asks for, and some to spare */

typedef struct
{
	const char* name;
	BYTE answer[19];
	size_t length;
} Answer;

typedef struct
{
	SOCKET listener;
	volatile LONG end; /* the next connection is the one that ends the thread */
	const Answer* answer;
	unsigned asked; /* connection requests */
	size_t after;   /* bytes the client sent after an answer */
	BOOL password;  /* the password is in anything it sent */
} Server;

static const char s_password[] = "Invented1234";

WINPR_ATTR_NODISCARD
static BOOL contains(const BYTE* data, size_t length, const char* text, size_t step)
{
	const size_t count = strlen(text);
	for (size_t start = 0; start + count * step <= length; start++)
	{
		size_t x = 0;
		while ((x < count) && (data[start + x * step] == (BYTE)text[x]))
			x++;
		if (x == count)
			return TRUE;
	}
	return FALSE;
}

WINPR_ATTR_NODISCARD
static size_t receive(Server* server, SOCKET client)
{
	BYTE buffer[8192] = WINPR_C_ARRAY_INIT;
	const int got = _recv(client, (char*)buffer, sizeof(buffer), 0);
	if (got <= 0)
		return 0;
	if (contains(buffer, (size_t)got, s_password, 1) ||
	    contains(buffer, (size_t)got, s_password, sizeof(WCHAR)))
		server->password = TRUE;
	return (size_t)got;
}

WINPR_ATTR_NODISCARD
static DWORD WINAPI server_thread(LPVOID arg)
{
	Server* server = (Server*)arg;
	for (unsigned x = 0; x < TEST_CONNECTIONS; x++)
	{
		struct sockaddr_in peer = WINPR_C_ARRAY_INIT;
		int len = sizeof(peer);
		SOCKET client = _accept(server->listener, (struct sockaddr*)&peer, &len);
		if (client == INVALID_SOCKET)
			break;
		if (InterlockedCompareExchange(&server->end, 0, 0) != 0)
		{
			closesocket(client);
			break;
		}
		if (receive(server, client) > 0)
		{
			server->asked++;
			if (_send(client, (const char*)server->answer->answer, (int)server->answer->length, 0) >
			    0)
				server->after += receive(server, client);
		}
		closesocket(client);
	}
	ExitThread(0);
	return 0;
}

WINPR_ATTR_NODISCARD
static BOOL connect_to(const Answer* answer, BOOL allowed)
{
	BOOL rc = FALSE;
	Server server = { INVALID_SOCKET, 0, answer, 0, 0, FALSE };
	HANDLE thread = nullptr;
	struct sockaddr_in addr = WINPR_C_ARRAY_INIT;
	int len = sizeof(addr);
	freerdp* instance = freerdp_new();
	if (!instance)
		return FALSE;
	instance->ContextSize = sizeof(rdpContext);
	if (!freerdp_context_new(instance))
	{
		freerdp_free(instance);
		return FALSE;
	}

	addr.sin_family = AF_INET;
	addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	server.listener = _socket(AF_INET, SOCK_STREAM, 0);
	if ((server.listener == INVALID_SOCKET) ||
	    (_bind(server.listener, (struct sockaddr*)&addr, sizeof(addr)) != 0) ||
	    (_listen(server.listener, TEST_CONNECTIONS) != 0) ||
	    (_getsockname(server.listener, (struct sockaddr*)&addr, &len) != 0))
		goto fail;

	rdpSettings* settings = instance->context->settings;
	if (!freerdp_settings_set_string(settings, FreeRDP_ServerHostname, "127.0.0.1") ||
	    !freerdp_settings_set_uint32(settings, FreeRDP_ServerPort, ntohs(addr.sin_port)) ||
	    !freerdp_settings_set_string(settings, FreeRDP_Username, "tester") ||
	    !freerdp_settings_set_string(settings, FreeRDP_Password, s_password) ||
	    !freerdp_settings_set_bool(settings, FreeRDP_AutoLogonEnabled, TRUE) ||
	    !freerdp_settings_set_bool(settings, FreeRDP_DeactivateClientDecoding, TRUE) ||
	    (allowed && !freerdp_settings_set_bool(settings, FreeRDP_RdpSecurity, TRUE)))
		goto fail;

	thread = CreateThread(nullptr, 0, server_thread, &server, 0, nullptr);
	if (!thread)
		goto fail;

	const BOOL connected = freerdp_connect(instance);
	const UINT32 error = freerdp_get_last_error(instance->context);
	(void)freerdp_disconnect(instance);

	/* wakes the server's accept; the socket is closed once nobody uses it */
	(void)InterlockedExchange(&server.end, 1);
	SOCKET last = _socket(AF_INET, SOCK_STREAM, 0);
	if (last != INVALID_SOCKET)
	{
		(void)_connect(last, (struct sockaddr*)&addr, sizeof(addr));
		closesocket(last);
	}
	(void)WaitForSingleObject(thread, INFINITE);

	printf("%s, %s: asked %u times, %" PRIuz " bytes after the answers, %s\n", answer->name,
	       allowed ? "allowed" : "not allowed", server.asked, server.after,
	       freerdp_get_last_error_name(error));
	if (connected || (server.asked == 0) || server.password)
		(void)fprintf(stderr, "%s: connected %d, asked %u, password seen %d\n", answer->name,
		              connected, server.asked, server.password);
	else if (allowed)
		rc = (server.after > 0);
	else
		rc = (server.after == 0) && (error != FREERDP_ERROR_SUCCESS);

fail:
	if (server.listener != INVALID_SOCKET)
		closesocket(server.listener);
	if (thread)
		(void)CloseHandle(thread);
	freerdp_context_free(instance);
	freerdp_free(instance);
	return rc;
}

int TestNegoRdpSecurity(int argc, char* argv[])
{
	(void)argc;
	(void)argv;
	const Answer answers[] = {
		{ "no security answer",
		  { 0x03, 0x00, 0x00, 0x0B, 0x06, 0xD0, 0x00, 0x00, 0x12, 0x34, 0x00 },
		  11 },
		{ "Standard RDP Security selected",
		  { 0x03, 0x00, 0x00, 0x13, 0x0E, 0xD0, 0x00, 0x00, 0x12, 0x34, 0x00, 0x02, 0x00, 0x08,
		    0x00, 0x00, 0x00, 0x00, 0x00 },
		  19 },
		{ "TLS not allowed",
		  { 0x03, 0x00, 0x00, 0x13, 0x0E, 0xD0, 0x00, 0x00, 0x12, 0x34, 0x00, 0x03, 0x00, 0x08,
		    0x00, 0x02, 0x00, 0x00, 0x00 },
		  19 },
		{ "no certificate on the server",
		  { 0x03, 0x00, 0x00, 0x13, 0x0E, 0xD0, 0x00, 0x00, 0x12, 0x34, 0x00, 0x03, 0x00, 0x08,
		    0x00, 0x03, 0x00, 0x00, 0x00 },
		  19 },
	};
	WSADATA wsa = WINPR_C_ARRAY_INIT;
	if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0)
		return -1;

	int rc = 0;
	for (size_t x = 0; x < ARRAYSIZE(answers); x++)
	{
		if (!connect_to(&answers[x], FALSE))
		{
			(void)fprintf(stderr, "%s: not refused as it should be\n", answers[x].name);
			rc = -1;
		}
	}
	/* the first two need no second request */
	for (size_t x = 0; x < 2; x++)
	{
		if (!connect_to(&answers[x], TRUE))
		{
			(void)fprintf(stderr, "%s: refused though it is allowed\n", answers[x].name);
			rc = -1;
		}
	}
	WSACleanup();
	return rc;
}
