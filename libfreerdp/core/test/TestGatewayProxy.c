/**
 * FreeRDP: A Remote Desktop Protocol Implementation
 * TestGatewayProxy: a gateway is reached through the proxy, by its own name
 *
 * Copyright 2026 Ayush Raj Singh Parihar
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
#include <stdio.h>
#include <string.h>

#include <winpr/environment.h>
#include <winpr/synch.h>
#include <winpr/thread.h>
#include <winpr/winsock.h>

#include <freerdp/freerdp.h>

#include "../rdp.h"
#include "../transport.h"

enum
{
	GATEWAY = 0,
	PROXY = 1
};

typedef struct
{
	SOCKET sockets[2];
	UINT16 ports[2];
	HANDLE stop;
	size_t hits[2];
	char request[1024]; /* the first request the proxy got */
} test_server;

/* read a request, refuse it */
static void serve(test_server* server, size_t which)
{
	struct sockaddr_in addr = WINPR_C_ARRAY_INIT;
	int len = sizeof(addr);
	const SOCKET peer = _accept(server->sockets[which], (struct sockaddr*)&addr, &len);
	if (peer == INVALID_SOCKET)
		return;

	u_long nonblocking = 0;
	(void)_ioctlsocket(peer, FIONBIO, &nonblocking);

	char buffer[sizeof(server->request)] = WINPR_C_ARRAY_INIT;
	size_t used = 0;
	while (!strstr(buffer, "\r\n\r\n") && (used < sizeof(buffer) - 1))
	{
		const int rc = _recv(peer, &buffer[used], (int)(sizeof(buffer) - 1 - used), 0);
		if (rc <= 0)
			break;
		used += (size_t)rc;
	}

	if ((which == PROXY) && (server->hits[which] == 0))
		memcpy(server->request, buffer, sizeof(buffer));
	server->hits[which]++;

	const char refuse[] = "HTTP/1.1 502 Bad Gateway\r\n\r\n";
	(void)_send(peer, refuse, (int)strlen(refuse), 0);
	closesocket(peer);
}

static DWORD WINAPI server_thread(LPVOID arg)
{
	test_server* server = arg;
	while (WaitForSingleObject(server->stop, 5) == WAIT_TIMEOUT)
	{
		serve(server, GATEWAY);
		serve(server, PROXY);
	}
	return 0;
}

/* listen on a port of 127.0.0.1 chosen by the system */
static SOCKET listen_local(UINT16* port)
{
	const SOCKET s = _socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
	if (s == INVALID_SOCKET)
		return INVALID_SOCKET;

	struct sockaddr_in addr = WINPR_C_ARRAY_INIT;
	addr.sin_family = AF_INET;
	addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	int len = sizeof(addr);
	u_long nonblocking = 1;
	if ((_bind(s, (struct sockaddr*)&addr, sizeof(addr)) != 0) || (_listen(s, 5) != 0) ||
	    (_getsockname(s, (struct sockaddr*)&addr, &len) != 0) ||
	    (_ioctlsocket(s, FIONBIO, &nonblocking) != 0))
	{
		closesocket(s);
		return INVALID_SOCKET;
	}
	*port = ntohs(addr.sin_port);
	return s;
}

static BOOL connect_gateway(const test_server* server, const char* type)
{
	BOOL rc = FALSE;
	freerdp* instance = freerdp_new();
	if (!instance || !freerdp_context_new(instance))
		goto fail;

	rdpSettings* settings = instance->context->settings;
	char url[64] = WINPR_C_ARRAY_INIT;
	(void)_snprintf(url, sizeof(url), "wss://localhost:%" PRIu16 "/test", server->ports[GATEWAY]);

	if (!freerdp_settings_set_uint32(settings, FreeRDP_ProxyType, PROXY_TYPE_HTTP) ||
	    !freerdp_settings_set_string(settings, FreeRDP_ProxyHostname, "127.0.0.1") ||
	    !freerdp_settings_set_uint16(settings, FreeRDP_ProxyPort, server->ports[PROXY]) ||
	    !freerdp_settings_set_uint32(settings, FreeRDP_TcpConnectTimeout, 2000) ||
	    !freerdp_settings_set_bool(settings, FreeRDP_GatewayEnabled, TRUE) ||
	    !freerdp_settings_set_string(settings, FreeRDP_GatewayHostname, "localhost") ||
	    !freerdp_settings_set_uint32(settings, FreeRDP_GatewayPort, server->ports[GATEWAY]) ||
	    !freerdp_settings_set_string(settings, FreeRDP_GatewayUsername, "user") ||
	    !freerdp_settings_set_string(settings, FreeRDP_GatewayPassword, "password") ||
	    !freerdp_settings_set_bool(settings, FreeRDP_GatewayRpcTransport,
	                               strcmp(type, "rpc") == 0) ||
	    !freerdp_settings_set_bool(settings, FreeRDP_GatewayHttpTransport,
	                               strcmp(type, "http") == 0) ||
	    !freerdp_settings_set_string(settings, FreeRDP_GatewayUrl,
	                                 (strcmp(type, "websocket") == 0) ? url : nullptr))
		goto fail;

	rdpTransport* transport = freerdp_get_transport(instance->context);
	transport_set_gateway_enabled(transport, TRUE);

	/* the proxy refuses the request */
	rc = !transport_connect(transport, "target.example.com", 3389, 2000);
fail:
	if (instance)
		freerdp_context_free(instance);
	freerdp_free(instance);
	return rc;
}

static BOOL check(const char* type)
{
	BOOL rc = FALSE;
	HANDLE thread = nullptr;
	test_server server = WINPR_C_ARRAY_INIT;
	server.sockets[GATEWAY] = listen_local(&server.ports[GATEWAY]);
	server.sockets[PROXY] = listen_local(&server.ports[PROXY]);
	server.stop = CreateEvent(nullptr, TRUE, FALSE, nullptr);
	if ((server.sockets[GATEWAY] == INVALID_SOCKET) || (server.sockets[PROXY] == INVALID_SOCKET) ||
	    !server.stop)
		goto fail;

	thread = CreateThread(nullptr, 0, server_thread, &server, 0, nullptr);
	if (!thread)
		goto fail;

	const BOOL refused = connect_gateway(&server, type);
	(void)SetEvent(server.stop);
	(void)WaitForSingleObject(thread, INFINITE);

	char want[64] = WINPR_C_ARRAY_INIT;
	(void)_snprintf(want, sizeof(want), "CONNECT localhost:%" PRIu16 " HTTP/1.1\r\n",
	                server.ports[GATEWAY]);
	rc = refused && (server.hits[GATEWAY] == 0) && (server.hits[PROXY] > 0) &&
	     (strncmp(server.request, want, strlen(want)) == 0);
	if (!rc)
		(void)fprintf(stderr,
		              "%s gateway: %" PRIuz " direct connections, %" PRIuz
		              " to the proxy\nwant: %sgot: %s\n",
		              type, server.hits[GATEWAY], server.hits[PROXY], want, server.request);
fail:
	if (thread)
		(void)CloseHandle(thread);
	if (server.stop)
		(void)CloseHandle(server.stop);
	if (server.sockets[GATEWAY] != INVALID_SOCKET)
		closesocket(server.sockets[GATEWAY]);
	if (server.sockets[PROXY] != INVALID_SOCKET)
		closesocket(server.sockets[PROXY]);
	return rc;
}

int TestGatewayProxy(int argc, char* argv[])
{
	WINPR_UNUSED(argc);
	WINPR_UNUSED(argv);

	WSADATA wsa = WINPR_C_ARRAY_INIT;
	if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0)
		return -1;

	/* the proxy of the settings must not be disabled by the environment */
	(void)SetEnvironmentVariableA("no_proxy", nullptr);
	(void)SetEnvironmentVariableA("NO_PROXY", nullptr);

	int rc = 0;
	const char* types[] = { "rpc", "http", "websocket" };
	for (size_t x = 0; x < ARRAYSIZE(types); x++)
	{
		if (!check(types[x]))
			rc = -1;
	}

	WSACleanup();
	return rc;
}
