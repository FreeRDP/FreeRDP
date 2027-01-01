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
#include <string.h>
#ifndef _WIN32
#include <unistd.h>
#endif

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

/* A BIO that takes nothing while it is blocked, like the socket of a peer that does not read. */
typedef struct
{
	BOOL blocked;
	size_t written;
} tcp_test_sink;

static int tcp_test_bio_create(BIO* bio)
{
	BIO_set_init(bio, 1);
	return 1;
}

static int tcp_test_bio_write(BIO* bio, const char* buf, int len)
{
	tcp_test_sink* sink = (tcp_test_sink*)BIO_get_data(bio);

	BIO_clear_retry_flags(bio);
	if (!sink || !buf || (len < 0))
		return -1;

	if (sink->blocked)
	{
		BIO_set_retry_write(bio);
		return -1;
	}

	sink->written += (size_t)len;
	return len;
}

static long tcp_test_bio_ctrl(WINPR_ATTR_UNUSED BIO* bio, int cmd, WINPR_ATTR_UNUSED long larg,
                              WINPR_ATTR_UNUSED void* parg)
{
	return (cmd == BIO_CTRL_FLUSH) ? 1 : 0;
}

WINPR_ATTR_NODISCARD
static BIO* tcp_test_buffered_bio(const BIO_METHOD* method, tcp_test_sink* sink)
{
	BIO* sinkBio = BIO_new(method);
	BIO* bio = BIO_new(BIO_s_buffered_socket());
	if (!sinkBio || !bio)
	{
		BIO_free(sinkBio);
		BIO_free(bio);
		return nullptr;
	}

	BIO_set_data(sinkBio, sink);
	return BIO_push(bio, sinkBio);
}

/* Writes up to count chunks of size bytes, returns how many of them the BIO took. */
WINPR_ATTR_NODISCARD
static size_t tcp_test_write(BIO* bio, size_t size, size_t count)
{
	const char data[16384] = WINPR_C_ARRAY_INIT;
	const int len = WINPR_ASSERTING_INT_CAST(int, size);

	WINPR_ASSERT(size <= sizeof(data));
	for (size_t x = 0; x < count; x++)
	{
		if (BIO_write(bio, data, len) != len)
			return x;
	}
	return count;
}

/* While corked nothing reaches the socket, the first write after uncorking sends everything. */
static BOOL test_buffered_cork(void)
{
	BOOL rc = FALSE;
	tcp_test_sink sink = WINPR_C_ARRAY_INIT;
	BIO* bio = nullptr;
	BIO_METHOD* method = BIO_meth_new(BIO_TYPE_START, "tcp-test-sink");

	if (!method)
		return FALSE;
	BIO_meth_set_write(method, tcp_test_bio_write);
	BIO_meth_set_ctrl(method, tcp_test_bio_ctrl);
	BIO_meth_set_create(method, tcp_test_bio_create);

	bio = tcp_test_buffered_bio(method, &sink);
	if (!bio)
		goto out;

	(void)BIO_set_cork(bio, TRUE);
	if ((tcp_test_write(bio, 1600, 8) != 8) || (sink.written != 0))
	{
		(void)fprintf(stderr, "a corked write was not held back\n");
		goto out;
	}

	(void)BIO_set_cork(bio, FALSE);
	if ((tcp_test_write(bio, 1600, 1) != 1) || (sink.written != 9ull * 1600ull))
	{
		(void)fprintf(stderr, "the corked writes were not sent after uncorking\n");
		goto out;
	}

	rc = TRUE;

out:
	BIO_free_all(bio);
	BIO_meth_free(method);
	return rc;
}

/* The output nobody waits for, the replies written while reading (see BIO_set_replying), must
 * not pile up in the buffered socket BIO for a peer that does not read. */
static BOOL test_buffered_reply_limit(void)
{
	BOOL rc = FALSE;
	const size_t replySize = 27; /* a TLS 1.3 KeyUpdate record */
	const size_t maxReplies = 4ull * 1024ull * 1024ull / replySize;
	tcp_test_sink sink = WINPR_C_ARRAY_INIT;
	BIO* bio = nullptr;
	BIO_METHOD* method = BIO_meth_new(BIO_TYPE_START, "tcp-test-sink");

	if (!method)
		return FALSE;
	BIO_meth_set_write(method, tcp_test_bio_write);
	BIO_meth_set_ctrl(method, tcp_test_bio_ctrl);
	BIO_meth_set_create(method, tcp_test_bio_create);

	bio = tcp_test_buffered_bio(method, &sink);
	if (!bio)
		goto out;

	/* the writers of PDUs see to the buffer themselves: what they write is taken */
	sink.blocked = TRUE;
	if (tcp_test_write(bio, 16384, 64) != 64)
	{
		(void)fprintf(stderr, "a write to a blocked peer was not buffered\n");
		goto out;
	}

	/* some replies on top of that are no error, but they are bounded */
	(void)BIO_set_replying(bio, TRUE);
	{
		const size_t replies = tcp_test_write(bio, replySize, maxReplies);
		if (replies < 16)
		{
			(void)fprintf(stderr, "only %" PRIuz " replies were buffered\n", replies);
			goto out;
		}
		if ((replies >= maxReplies) || BIO_should_retry(bio))
		{
			(void)fprintf(stderr, "%" PRIuz " replies were buffered for a blocked peer\n", replies);
			goto out;
		}
	}
	if (sink.written != 0)
	{
		(void)fprintf(stderr, "the blocked peer was written to\n");
		goto out;
	}

	/* a peer that reads gets any number of replies, also after it was blocked for a while */
	BIO_free_all(bio);
	sink.written = 0;
	bio = tcp_test_buffered_bio(method, &sink);
	if (!bio)
		goto out;

	(void)BIO_set_replying(bio, TRUE);
	if (tcp_test_write(bio, replySize, 16) != 16)
		goto out;
	sink.blocked = FALSE;
	if ((tcp_test_write(bio, replySize, maxReplies) != maxReplies) ||
	    (sink.written != (16 + maxReplies) * replySize))
	{
		(void)fprintf(stderr, "replies to a peer that reads failed or were lost\n");
		goto out;
	}

	/* without the mark nothing is bounded */
	sink.blocked = TRUE;
	(void)BIO_set_replying(bio, FALSE);
	if (tcp_test_write(bio, replySize, maxReplies) != maxReplies)
	{
		(void)fprintf(stderr, "a write that is no reply failed\n");
		goto out;
	}

	rc = TRUE;

out:
	BIO_free_all(bio);
	BIO_meth_free(method);
	return rc;
}

/* A Unix socket path that does not fit sun_path must be rejected, not
 * truncated: truncation would silently connect to a different socket. */
static BOOL test_uds_path_too_long(void)
{
#ifdef _WIN32
	return TRUE;
#else
	BOOL rc = FALSE;
	rdpContext* context = nullptr;
	SOCKET listener = INVALID_SOCKET;
	struct sockaddr_un addr = WINPR_C_ARRAY_INIT;
	/* Longest path that still fits, plus one character too many. */
	char path[sizeof(addr.sun_path) + 1] = WINPR_C_ARRAY_INIT;
	char tooLong[sizeof(addr.sun_path) + 2] = WINPR_C_ARRAY_INIT;
	const size_t maxLen = sizeof(addr.sun_path) - 1;

	(void)snprintf(path, sizeof(path), "/tmp/freerdp-test-uds-%ld-", (long)getpid());
	memset(path + strlen(path), 'a', maxLen - strlen(path));
	path[maxLen] = '\0';
	(void)snprintf(tooLong, sizeof(tooLong), "%sx", path);

	addr.sun_family = AF_UNIX;
	(void)strncpy(addr.sun_path, path, sizeof(addr.sun_path) - 1);
	listener = _socket(AF_UNIX, SOCK_STREAM, 0);
	if (listener == INVALID_SOCKET)
		goto out;
	(void)unlink(path);
	if ((_bind(listener, (struct sockaddr*)&addr, sizeof(addr)) != 0) ||
	    (_listen(listener, 2) != 0))
	{
		(void)fprintf(stderr, "failed to create a unix socket listener\n");
		goto out;
	}

	RDP_CLIENT_ENTRY_POINTS entry = WINPR_C_ARRAY_INIT;
	entry.Size = sizeof(RDP_CLIENT_ENTRY_POINTS);
	entry.Version = RDP_CLIENT_INTERFACE_VERSION;
	entry.ContextSize = sizeof(rdpClientContext);
	context = freerdp_client_context_new(&entry);
	if (!context)
		goto out;

	/* Control: the exact maximum-length path connects. */
	int fd = freerdp_tcp_default_connect(context, context->settings, path, 3389, 200);
	if (fd < 0)
	{
		(void)fprintf(stderr, "maximum-length unix socket path did not connect\n");
		goto out;
	}
	closesocket((SOCKET)fd);

	/* One character more must fail instead of truncating to the path above. */
	fd = freerdp_tcp_default_connect(context, context->settings, tooLong, 3389, 200);
	if (fd >= 0)
	{
		(void)fprintf(stderr, "over-long unix socket path connected via truncation\n");
		closesocket((SOCKET)fd);
		goto out;
	}

	rc = TRUE;

out:
	freerdp_client_context_free(context);
	if (listener != INVALID_SOCKET)
		closesocket(listener);
	(void)unlink(path);
	return rc;
#endif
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

	const BOOL rc =
	    test_target_address_zero_port() && test_buffered_cork() && test_buffered_reply_limit() &&
	    test_uds_path_too_long();
	(void)WSACleanup();
	return rc ? 0 : -1;
}
