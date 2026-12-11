/**
 * FreeRDP: A Remote Desktop Protocol Implementation
 * TCP connection tests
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

#include <freerdp/client.h>
#include <freerdp/settings.h>

#include "../tcp.h"

static SOCKET tcp_listener(UINT16* port)
{
	struct sockaddr_in addr = WINPR_C_ARRAY_INIT;
	addr.sin_family = AF_INET;
	addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);

	const SOCKET fd = _socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
	if (fd == INVALID_SOCKET)
		return INVALID_SOCKET;

	if ((_bind(fd, (struct sockaddr*)&addr, sizeof(addr)) != 0) || (_listen(fd, 1) != 0))
	{
		closesocket(fd);
		return INVALID_SOCKET;
	}

	int len = sizeof(addr);
	if (_getsockname(fd, (struct sockaddr*)&addr, &len) != 0)
	{
		closesocket(fd);
		return INVALID_SOCKET;
	}

	*port = ntohs(addr.sin_port);
	return fd;
}

static BOOL test_target_address_zero_port(void)
{
	BOOL rc = FALSE;
	UINT16 port = 0;
	rdpContext* context = nullptr;
	const SOCKET listener = tcp_listener(&port);

	if (listener == INVALID_SOCKET)
	{
		(void)fprintf(stderr, "failed to create a loopback listener\n");
		return FALSE;
	}

	RDP_CLIENT_ENTRY_POINTS entry = WINPR_C_ARRAY_INIT;
	entry.Size = sizeof(RDP_CLIENT_ENTRY_POINTS);
	entry.Version = RDP_CLIENT_INTERFACE_VERSION;
	entry.ContextSize = sizeof(rdpClientContext);
	context = freerdp_client_context_new(&entry);

	if (!context)
	{
		(void)fprintf(stderr, "failed to create a client context\n");
		goto out;
	}

	if (!freerdp_settings_set_bool(context->settings, FreeRDP_RemoteAssistanceMode, TRUE))
		goto out;

	char* addresses[] = { (char*)"127.0.0.1" };
	if (!freerdp_target_net_addresses_copy(context->settings, addresses, ARRAYSIZE(addresses)))
		goto out;

	/* Server redirection supplies no target ports. Zero means that the default port
	 * passed to freerdp_tcp_connect must be used, not TCP port zero. */
	const UINT32 zero = 0;
	if (!freerdp_settings_set_pointer_array(context->settings, FreeRDP_TargetNetPorts, 0, &zero))
		goto out;

	/* Remote assistance mode forces use of the target address list. The primary
	 * loopback address has no listener, so a successful connection must have used
	 * the target address with the fallback port. */
	const int fd = freerdp_tcp_connect(context, "127.0.0.2", port, 200);
	if (fd < 0)
	{
		(void)fprintf(stderr, "target address with port zero did not use the fallback port\n");
		goto out;
	}

	closesocket((SOCKET)fd);
	rc = TRUE;

out:
	freerdp_client_context_free(context);
	closesocket(listener);
	return rc;
}

int TestTcp(int argc, char* argv[])
{
	WINPR_UNUSED(argc);
	WINPR_UNUSED(argv);

	WSADATA wsaData = WINPR_C_ARRAY_INIT;
	if (WSAStartup(MAKEWORD(2, 2), &wsaData) != 0)
	{
		(void)fprintf(stderr, "WSAStartup failed\n");
		return -1;
	}

	const BOOL rc = test_target_address_zero_port();
	(void)WSACleanup();
	return rc ? 0 : -1;
}
