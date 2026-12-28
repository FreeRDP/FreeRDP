/**
 * FreeRDP: A Remote Desktop Protocol Implementation
 * TestProxyInvalidHostname: a proxy that can not be used must not be bypassed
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

#include <winpr/environment.h>
#include <winpr/winsock.h>

#include <freerdp/freerdp.h>

#include "../rdp.h"
#include "../transport.h"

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

static BOOL check(SOCKET target, UINT16 port, UINT32 type, const char* proxy, BOOL direct)
{
	BOOL rc = FALSE;
	freerdp* instance = freerdp_new();
	if (!instance || !freerdp_context_new(instance))
		goto fail;

	rdpSettings* settings = instance->context->settings;
	if (!freerdp_settings_set_uint32(settings, FreeRDP_ProxyType, type) ||
	    !freerdp_settings_set_string(settings, FreeRDP_ProxyHostname, proxy) ||
	    !freerdp_settings_set_uint16(settings, FreeRDP_ProxyPort, 3128))
		goto fail;

	const BOOL connected =
	    transport_connect(freerdp_get_transport(instance->context), "127.0.0.1", port, 2000);
	struct sockaddr_in addr = WINPR_C_ARRAY_INIT;
	int len = sizeof(addr);
	const SOCKET peer = _accept(target, (struct sockaddr*)&addr, &len);
	const BOOL reached = peer != INVALID_SOCKET;
	if (reached)
		closesocket(peer);

	rc = (connected == direct) && (reached == direct);
	if (!rc)
		(void)fprintf(stderr, "proxy type %" PRIu32 " '%s': connected=%d, target reached=%d\n",
		              type, proxy ? proxy : "(null)", connected, reached);
fail:
	if (instance)
		freerdp_context_free(instance);
	freerdp_free(instance);
	return rc;
}

int TestProxyInvalidHostname(int argc, char* argv[])
{
	WINPR_UNUSED(argc);
	WINPR_UNUSED(argv);

	WSADATA wsa = WINPR_C_ARRAY_INIT;
	if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0)
		return -1;

	/* the settings below must not be replaced by the environment */
	const char* env[] = { "https_proxy", "HTTPS_PROXY", "no_proxy", "NO_PROXY" };
	for (size_t x = 0; x < ARRAYSIZE(env); x++)
		(void)SetEnvironmentVariableA(env[x], nullptr);

	int rc = -1;
	UINT16 port = 0;
	const SOCKET target = listen_local(&port);
	if (target == INVALID_SOCKET)
		goto fail;

	/* without a proxy, or with proxies disabled, the connection is direct */
	if (!check(target, port, PROXY_TYPE_NONE, nullptr, TRUE) ||
	    !check(target, port, PROXY_TYPE_IGNORE, "my_proxy", TRUE))
		goto fail;

	/* a proxy with a name that is not accepted fails the connection */
	const UINT32 types[] = { PROXY_TYPE_HTTP, PROXY_TYPE_SOCKS };
	const char* names[] = { "my_proxy", "localhost.", "", nullptr };
	for (size_t x = 0; x < ARRAYSIZE(types); x++)
	{
		for (size_t y = 0; y < ARRAYSIZE(names); y++)
		{
			if (!check(target, port, types[x], names[y], FALSE))
				goto fail;
		}
	}

	rc = 0;
fail:
	if (target != INVALID_SOCKET)
		closesocket(target);
	WSACleanup();
	return rc;
}
