/**
 * FreeRDP: A Remote Desktop Protocol Implementation
 * HTTP response timeout and abort unit test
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

#include <openssl/bio.h>

#include <winpr/crt.h>
#include <winpr/string.h>
#include <winpr/synch.h>

#include <freerdp/client.h>

#include "../rdp.h"
#include "../gateway/http.h"
#include "../../crypto/tls.h"

/* The peer stops sending after that many bytes, a reader that gets there did not give up */
#define PEER_SEND_LIMIT (1024ull * 1024ull)
/* What a reader may consume at most before it notices the abort or the timeout */
#define PEER_READ_LIMIT (64ull * 1024ull)
/* At most that many bytes per read, so that no response is complete after a single read */
#define PEER_READ_SIZE 1024ull

#define RESPONSE_TIMEOUT_MS 50ull

/* A peer that keeps sending: no read of the response fails or would block. */
typedef struct
{
	const char* name;
	const char* start;  /* sent once */
	const char* repeat; /* sent over and over after that */
} testcase_t;

static const testcase_t tests[] = {
	{ "endless header", "HTTP/1.1 200 OK\r\n", "X-Header: value\r\n" },
	{ "endless chunked body", "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n",
	  "1\r\nA\r\n" },
	{ "content length body",
	  "HTTP/1.1 200 OK\r\nContent-Type: text/plain\r\nContent-Length: 2097152\r\n\r\n", "A" }
};

/* Sizes of chunked bodies that must still be received completely */
static const size_t bodySizes[] = { 0, 1, 2047, 2048, 2049, 4095, 4096, 4097, 8192, 100000 };

typedef struct
{
	const testcase_t* tc;
	size_t startOffset;
	size_t repeatOffset;
	size_t sent;
	DWORD delayMS; /* wait that long once before the repeated part starts */
} test_peer;

static int test_peer_bio_create(BIO* bio)
{
	BIO_set_init(bio, 1);
	return 1;
}

static int test_peer_bio_read(BIO* bio, char* buf, int len)
{
	if (!bio || !buf || (len <= 0))
		return -1;

	BIO_clear_retry_flags(bio);
	test_peer* peer = (test_peer*)BIO_get_data(bio);
	if (!peer || (peer->sent >= PEER_SEND_LIMIT))
		return -1;

	if (len > PEER_READ_SIZE)
		len = PEER_READ_SIZE;

	for (int x = 0; x < len; x++)
	{
		const testcase_t* tc = peer->tc;
		if (tc->start[peer->startOffset] != '\0')
		{
			buf[x] = tc->start[peer->startOffset++];
			continue;
		}

		if (peer->delayMS > 0)
		{
			Sleep(peer->delayMS);
			peer->delayMS = 0;
		}

		buf[x] = tc->repeat[peer->repeatOffset++];
		if (tc->repeat[peer->repeatOffset] == '\0')
			peer->repeatOffset = 0;
	}

	peer->sent += (size_t)len;
	return len;
}

static long test_peer_bio_ctrl(WINPR_ATTR_UNUSED BIO* bio, WINPR_ATTR_UNUSED int cmd,
                               WINPR_ATTR_UNUSED long larg, WINPR_ATTR_UNUSED void* parg)
{
	return 0;
}

WINPR_ATTR_NODISCARD
static rdpContext* test_context_new(void)
{
	RDP_CLIENT_ENTRY_POINTS entry = WINPR_C_ARRAY_INIT;
	entry.Version = RDP_CLIENT_INTERFACE_VERSION;
	entry.Size = sizeof(RDP_CLIENT_ENTRY_POINTS_V1);
	entry.ContextSize = sizeof(rdpClientContext);

	return freerdp_client_context_new(&entry);
}

/* The response must be given up although the peer never stops sending, either because the
 * connect was aborted (timeoutMS == 0) or because the response timeout is exceeded. */
WINPR_ATTR_NODISCARD
static int run_endless_case(BIO_METHOD* method, const testcase_t* tc, UINT32 timeoutMS)
{
	int rc = -1;
	const char* what = (timeoutMS > 0) ? "timeout" : "abort";
	test_peer peer = WINPR_C_ARRAY_INIT;
	peer.tc = tc;
	peer.delayMS = 2 * timeoutMS;

	rdpContext* context = test_context_new();
	BIO* bio = BIO_new(method);
	if (!context || !bio)
		goto fail;
	BIO_set_data(bio, &peer);

	if (timeoutMS > 0)
	{
		if (!freerdp_settings_set_uint32(context->settings, FreeRDP_GatewayResponseTimeout,
		                                 timeoutMS))
			goto fail;
	}
	else if (!freerdp_abort_connect_context(context))
		goto fail;

	{
		/* http_response_recv only uses the BIO and context of the TLS connection */
		rdpTls tls = WINPR_C_ARRAY_INIT;
		tls.bio = bio;
		tls.context = context;

		HttpResponse* resp = http_response_recv(&tls, TRUE);
		if (resp)
		{
			(void)fprintf(stderr, "FAIL [%s, %s]: got a response\n", tc->name, what);
			http_response_free(resp);
			goto fail;
		}
	}

	if (peer.sent > PEER_READ_LIMIT)
	{
		(void)fprintf(stderr, "FAIL [%s, %s]: %" PRIuz " bytes were read, expected at most %d\n",
		              tc->name, what, peer.sent, PEER_READ_LIMIT);
		goto fail;
	}

	rc = 0;
fail:
	BIO_free(bio);
	freerdp_client_context_free(context);
	return rc;
}

/* A chunked body of any size must be received completely, whatever it is cut into. */
WINPR_ATTR_NODISCARD
static int run_body_case(rdpContext* context, size_t size)
{
	int rc = -1;
	static const char header[] = "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n";
	const size_t chunkSize = 1500;
	BIO* bio = nullptr;
	HttpResponse* resp = nullptr;
	char* body = calloc(size + 1ull, sizeof(char));
	/* every chunk adds its length line and a line break, then the last chunk follows */
	const size_t length = sizeof(header) + size + (size / chunkSize + 1ull) * 16ull + 16ull + 1ull;
	char* response = calloc(length, sizeof(char));
	if (!body || !response)
		goto fail;

	for (size_t x = 0; x < size; x++)
		body[x] = (char)('A' + (x % 26));

	size_t used = strnlen(header, sizeof(header));
	strncpy(response, header, used);
	for (size_t offset = 0; offset < size;)
	{
		const size_t chunk = MIN(chunkSize, size - offset);
		const int r = _snprintf(&response[used], length - used, "%" PRIxz "\r\n", chunk);
		if (r <= 0)
			goto fail;
		used += (size_t)r;
		strncpy(&response[used], &body[offset], chunk);
		used += chunk;
		strncpy(&response[used], "\r\n", 2);
		used += 2;
		offset += chunk;
	}
	strncpy(&response[used], "0\r\n\r\n", 5);
	used += 5;

	bio = BIO_new_mem_buf(response, WINPR_ASSERTING_INT_CAST(int, used));
	if (!bio)
		goto fail;

	/* http_response_recv only uses the BIO and context of the TLS connection */
	rdpTls tls = WINPR_C_ARRAY_INIT;
	tls.bio = bio;
	tls.context = context;

	resp = http_response_recv(&tls, TRUE);
	if (!resp)
	{
		(void)fprintf(stderr, "FAIL [chunked body of %" PRIuz " bytes]: no response\n", size);
		goto fail;
	}

	const size_t bodyLength = http_response_get_body_length(resp);
	const char* received = http_response_get_body(resp);
	if ((bodyLength != size) || ((size > 0) && (!received || (memcmp(received, body, size) != 0))))
	{
		(void)fprintf(stderr, "FAIL [chunked body of %" PRIuz " bytes]: got %" PRIuz " bytes\n",
		              size, bodyLength);
		goto fail;
	}

	rc = 0;
fail:
	http_response_free(resp);
	BIO_free(bio);
	free(response);
	free(body);
	return rc;
}

int TestHttpResponse(int argc, char* argv[])
{
	int rc = 0;
	WINPR_UNUSED(argc);
	WINPR_UNUSED(argv);

	BIO_METHOD* method = BIO_meth_new(BIO_TYPE_START, "http-response-test");
	if (!method)
		return -1;

	BIO_meth_set_read(method, test_peer_bio_read);
	BIO_meth_set_ctrl(method, test_peer_bio_ctrl);
	BIO_meth_set_create(method, test_peer_bio_create);

	for (size_t x = 0; x < ARRAYSIZE(tests); x++)
	{
		if (run_endless_case(method, &tests[x], 0) != 0)
			rc = -1;
		if (run_endless_case(method, &tests[x], RESPONSE_TIMEOUT_MS) != 0)
			rc = -1;
	}
	BIO_meth_free(method);

	rdpContext* context = test_context_new();
	if (!context)
		return -1;

	for (size_t x = 0; x < ARRAYSIZE(bodySizes); x++)
	{
		if (run_body_case(context, bodySizes[x]) != 0)
			rc = -1;
	}
	freerdp_client_context_free(context);

	return rc;
}
