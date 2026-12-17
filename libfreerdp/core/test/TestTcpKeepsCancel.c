/**
 * FreeRDP: A Remote Desktop Protocol Implementation
 * TestTcpKeepsCancel: a TCP connect keeps a stop's CONNECT_CANCELLED
 *
 * Copyright 2026 Cong Zhang <congzhangzh@gmail.com>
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

#include <winpr/winsock.h>

#include <freerdp/freerdp.h>

#include "../tcp.h"

/* a port on 127.0.0.1 that nobody listens on: bound by the system, then closed */
static int closed_port(void)
{
	const SOCKET s = _socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
	if (s == INVALID_SOCKET)
		return -1;

	struct sockaddr_in addr = WINPR_C_ARRAY_INIT;
	addr.sin_family = AF_INET;
	addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	addr.sin_port = 0;
	int len = sizeof(addr);
	int port = -1;
	if ((_bind(s, (struct sockaddr*)&addr, sizeof(addr)) == 0) &&
	    (_getsockname(s, (struct sockaddr*)&addr, &len) == 0))
		port = ntohs(addr.sin_port);
	closesocket(s);
	return port;
}

/* connect to the closed port with <before> as the context's last error; <want> after */
static BOOL check(rdpContext* context, int port, UINT32 before, UINT32 want, const char* what)
{
	freerdp_set_last_error(context, before);
	const int sockfd =
	    freerdp_tcp_default_connect(context, context->settings, "127.0.0.1", port, 2000);
	if (sockfd >= 0)
	{
		closesocket((SOCKET)sockfd);
		(void)fprintf(stderr, "%s: connected to the closed port %d\n", what, port);
		return FALSE;
	}
	const UINT32 after = freerdp_get_last_error(context);
	if (after != want)
	{
		(void)fprintf(stderr, "%s: last error %s, want %s\n", what,
		              freerdp_get_last_error_name(after), freerdp_get_last_error_name(want));
		return FALSE;
	}
	return TRUE;
}

/* A client stopped while it connects (a termination signal: CONNECT_CANCELLED and the abort set)
 * must end with CONNECT_CANCELLED: the TCP connect used to clear the error once the name resolved,
 * the connect then failed as CONNECT_FAILED, and the SDL client showed an error dialog instead of
 * quitting. A stale error of an earlier try is still cleared. */
int TestTcpKeepsCancel(int argc, char* argv[])
{
	WINPR_UNUSED(argc);
	WINPR_UNUSED(argv);

	int rc = -1;
	WSADATA wsa = WINPR_C_ARRAY_INIT;
	if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0)
		return -1;

	freerdp* instance = freerdp_new();
	if (!instance || !freerdp_context_new(instance))
		goto fail;

	const int port = closed_port();
	if (port <= 0)
	{
		(void)fprintf(stderr, "no closed port\n");
		goto fail;
	}

	if (!check(instance->context, port, FREERDP_ERROR_CONNECT_CANCELLED,
	           FREERDP_ERROR_CONNECT_CANCELLED, "a stop before the connect"))
		goto fail;
	if (!check(instance->context, port, FREERDP_ERROR_DNS_NAME_NOT_FOUND,
	           FREERDP_ERROR_CONNECT_FAILED, "a stale error of an earlier try"))
		goto fail;

	rc = 0;
fail:
	if (instance)
		freerdp_context_free(instance);
	freerdp_free(instance);
	WSACleanup();
	return rc;
}
