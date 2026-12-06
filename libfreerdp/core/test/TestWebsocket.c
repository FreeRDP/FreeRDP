/**
 * FreeRDP: A Remote Desktop Protocol Implementation
 * Websocket framing unit test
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

#include <openssl/bio.h>

#include <winpr/crt.h>

#include "../gateway/websocket.h"

typedef struct
{
	const BYTE* data;
	size_t size;
	size_t position;
	size_t retryReads;
	BYTE written[256];
	size_t writtenSize;
} websocket_test_source;

static int websocket_test_bio_create(BIO* bio)
{
	BIO_set_init(bio, 1);
	return 1;
}

static int websocket_test_bio_destroy(BIO* bio)
{
	if (!bio)
		return 0;

	BIO_set_data(bio, nullptr);
	BIO_set_init(bio, 0);
	return 1;
}

static int websocket_test_bio_read(BIO* bio, char* buf, int len)
{
	websocket_test_source* source = nullptr;

	if (!bio || !buf || (len < 0))
		return -1;

	BIO_clear_retry_flags(bio);
	source = (websocket_test_source*)BIO_get_data(bio);
	if (!source)
		return -1;

	if (len == 0)
		return 0;

	if (source->position >= source->size)
	{
		source->retryReads++;
		BIO_set_retry_read(bio);
		return -1;
	}

	const size_t remaining = source->size - source->position;
	const size_t readSize = (remaining < (size_t)len) ? remaining : (size_t)len;
	memcpy(buf, source->data + source->position, readSize);
	source->position += readSize;
	return WINPR_ASSERTING_INT_CAST(int, readSize);
}

static int websocket_test_bio_write(BIO* bio, const char* buf, int len)
{
	websocket_test_source* source = nullptr;

	if (!bio || !buf || (len < 0))
		return -1;

	BIO_clear_retry_flags(bio);
	source = (websocket_test_source*)BIO_get_data(bio);
	if (!source)
		return -1;

	const size_t remaining = sizeof(source->written) - source->writtenSize;
	const size_t writeSize = (remaining < (size_t)len) ? remaining : (size_t)len;
	memcpy(source->written + source->writtenSize, buf, writeSize);
	source->writtenSize += writeSize;
	return len;
}

static long websocket_test_bio_ctrl(BIO* bio, int cmd, WINPR_ATTR_UNUSED long larg,
                                    WINPR_ATTR_UNUSED void* parg)
{
	websocket_test_source* source = nullptr;

	switch (cmd)
	{
		case BIO_CTRL_FLUSH:
			return 1;
		case BIO_CTRL_PENDING:
		case BIO_CTRL_WPENDING:
			return 0;
		case BIO_CTRL_EOF:
			if (!bio)
				return 1;
			source = (websocket_test_source*)BIO_get_data(bio);
			return (!source || (source->position >= source->size)) ? 1 : 0;
		default:
			return 0;
	}
}

WINPR_ATTR_MALLOC(BIO_meth_free, 1)
WINPR_ATTR_NODISCARD
static BIO_METHOD* websocket_test_bio_method(void)
{
	BIO_METHOD* method = BIO_meth_new(BIO_TYPE_START, "websocket-test");
	if (!method)
		return nullptr;

	BIO_meth_set_write(method, websocket_test_bio_write);
	BIO_meth_set_read(method, websocket_test_bio_read);
	BIO_meth_set_ctrl(method, websocket_test_bio_ctrl);
	BIO_meth_set_create(method, websocket_test_bio_create);
	BIO_meth_set_destroy(method, websocket_test_bio_destroy);
	return method;
}

WINPR_ATTR_NODISCARD
static int websocket_test_read(const BYTE* frame, size_t frameSize, websocket_test_source* source,
                               BYTE* output, size_t outputSize)
{
	int rc = -2;
	BIO* bio = nullptr;
	websocket_context* websocket = nullptr;
	BIO_METHOD* method = websocket_test_bio_method();

	if (!method)
		return -2;

	bio = BIO_new(method);
	websocket = websocket_context_new();
	if (bio && websocket)
	{
		source->data = frame;
		source->size = frameSize;
		BIO_set_data(bio, source);
		rc = websocket_context_read(websocket, bio, output, outputSize);
	}

	websocket_context_free(websocket);
	BIO_free(bio);
	BIO_meth_free(method);
	return rc;
}

WINPR_ATTR_NODISCARD
static BOOL websocket_expect_rejected_before_payload(const BYTE* frame, size_t frameSize,
                                                     const char* name)
{
	BYTE output[16] = WINPR_C_ARRAY_INIT;
	websocket_test_source source = WINPR_C_ARRAY_INIT;

	const int rc = websocket_test_read(frame, frameSize, &source, output, sizeof(output));
	if (rc != -1)
	{
		(void)fprintf(stderr, "%s: unexpected parser result %d\n", name, rc);
		return FALSE;
	}

	if (source.retryReads != 0)
	{
		(void)fprintf(stderr,
		              "%s: parser tried to read the declared payload instead of rejecting it\n",
		              name);
		return FALSE;
	}

	return TRUE;
}

WINPR_ATTR_NODISCARD
static BOOL websocket_test_oversized_ping_rejected(void)
{
	/* FIN|PING, 64 bit payload length 64 MiB. This must be rejected after the ten header
	 * bytes: RFC 6455 control frames may carry at most 125 bytes. */
	static const BYTE frame[] = { 0x89, 0x7f, 0x00, 0x00, 0x00,
		                          0x00, 0x04, 0x00, 0x00, 0x00 };
	return websocket_expect_rejected_before_payload(frame, sizeof(frame), "oversized ping");
}

WINPR_ATTR_NODISCARD
static BOOL websocket_test_control_payload_limit_rejected(void)
{
	/* FIN|PING, 16 bit payload length 126. */
	static const BYTE frame[] = { 0x89, 0x7e, 0x00, 0x7e };
	return websocket_expect_rejected_before_payload(frame, sizeof(frame), "126 byte ping");
}

WINPR_ATTR_NODISCARD
static BOOL websocket_test_fragmented_control_rejected(void)
{
	/* FIN clear|PING, one payload byte. Control frames must not be fragmented. */
	static const BYTE frame[] = { 0x09, 0x01 };
	return websocket_expect_rejected_before_payload(frame, sizeof(frame), "fragmented ping");
}

WINPR_ATTR_NODISCARD
static BOOL websocket_test_maximum_ping_accepted(void)
{
	BYTE frame[127] = WINPR_C_ARRAY_INIT;
	BYTE output[16] = WINPR_C_ARRAY_INIT;
	websocket_test_source source = WINPR_C_ARRAY_INIT;

	frame[0] = 0x89; /* FIN|PING */
	frame[1] = 125;
	for (size_t x = 0; x < 125; x++)
		frame[2 + x] = (BYTE)x;

	(void)websocket_test_read(frame, sizeof(frame), &source, output, sizeof(output));

	/* A client side pong is masked: two byte header, four byte masking key, 125 byte payload. */
	if (source.writtenSize != 131)
	{
		(void)fprintf(stderr, "125 byte ping: unexpected pong size %" PRIuz "\n",
		              source.writtenSize);
		return FALSE;
	}
	if ((source.written[0] != 0x8a) || (source.written[1] != (0x80 | 125)))
	{
		(void)fprintf(stderr, "125 byte ping: unexpected pong header %02" PRIx8 " %02" PRIx8 "\n",
		              source.written[0], source.written[1]);
		return FALSE;
	}

	return TRUE;
}

WINPR_ATTR_NODISCARD
static BOOL websocket_test_large_binary_frame_accepted(void)
{
	BYTE frame[4096 + 4] = WINPR_C_ARRAY_INIT;
	BYTE output[4096] = WINPR_C_ARRAY_INIT;
	websocket_test_source source = WINPR_C_ARRAY_INIT;

	frame[0] = 0x82; /* FIN|BINARY */
	frame[1] = 126;
	frame[2] = 0x10;
	frame[3] = 0x00;
	for (size_t x = 0; x < sizeof(output); x++)
		frame[4 + x] = (BYTE)(x & 0xff);

	const int rc = websocket_test_read(frame, sizeof(frame), &source, output, sizeof(output));
	if (rc != (int)sizeof(output))
	{
		(void)fprintf(stderr, "4096 byte binary frame: unexpected parser result %d\n", rc);
		return FALSE;
	}
	if (memcmp(output, frame + 4, sizeof(output)) != 0)
	{
		(void)fprintf(stderr, "4096 byte binary frame: payload mismatch\n");
		return FALSE;
	}

	return TRUE;
}

int TestWebsocket(WINPR_ATTR_UNUSED int argc, WINPR_ATTR_UNUSED char* argv[])
{
	if (!websocket_test_oversized_ping_rejected())
		return -1;
	if (!websocket_test_control_payload_limit_rejected())
		return -1;
	if (!websocket_test_fragmented_control_rejected())
		return -1;
	if (!websocket_test_maximum_ping_accepted())
		return -1;
	if (!websocket_test_large_binary_frame_accepted())
		return -1;
	return 0;
}
