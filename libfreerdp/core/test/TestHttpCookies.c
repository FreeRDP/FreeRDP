/**
 * FreeRDP: A Remote Desktop Protocol Implementation
 * HTTP Set-Cookie parsing unit test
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

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include <openssl/bio.h>

#include <winpr/crt.h>
#include <winpr/string.h>

#include <freerdp/client.h>

#include "../rdp.h"
#include "../gateway/http.h"
#include "../../crypto/tls.h"

typedef struct
{
	const char* header; /* the Set-Cookie header value, after 'Set-Cookie: ' */
	const char* name;   /* cookie name to query */
	const char* expect; /* expected parsed value, nullptr if parsing must fail/absent */
} testcase_t;

static const testcase_t tests[] = {
	/* quoted values must have both quotes stripped (azure ARRAffinity uses this form) */
	{ "ARRAffinity=\"abcdef\"", "ARRAffinity", "abcdef" },
	{ "ARRAffinity=\"abcdef\"; Path=/", "ARRAffinity", "abcdef" },
	{ "qspaces=\"a b c\"; Path=/", "qspaces", "a b c" },
	{ "qempty=\"\"", "qempty", "" },
	{ "qunbalanced=\"abc", "qunbalanced", "abc" },
	{ "qesc=\"a\\\"b\"", "qesc", "a\\\"b" },

	/* unquoted values, terminated by ';', ' ' or end of line */
	{ "plain=xyz", "plain", "xyz" },
	{ "semi=abc; Path=/", "semi", "abc" },
	{ "empty=", "empty", "" },
};

static int run_case(rdpContext* context, const testcase_t* tc)
{
	int rc = -1;
	char* response = nullptr;
	BIO* bio = nullptr;
	HttpResponse* resp = nullptr;
	size_t len = 0;

	/* build a complete HTTP response with a single Set-Cookie header */
	if (winpr_asprintf(&response, &len,
	                   "HTTP/1.1 200 OK\r\n"
	                   "Content-Type: text/plain\r\n"
	                   "Set-Cookie: %s\r\n"
	                   "\r\n",
	                   tc->header) < 0)
		goto fail;

	bio = BIO_new_mem_buf(response, (int)strlen(response));
	if (!bio)
		goto fail;

	/* http_response_recv only uses the BIO and context of the TLS connection */
	rdpTls tls = WINPR_C_ARRAY_INIT;
	tls.bio = bio;
	tls.context = context;

	resp = http_response_recv(&tls, FALSE);
	if (!resp)
		goto fail;

	const char* value = http_response_get_setcookie(resp, tc->name);
	if (!value || (strcmp(value, tc->expect) != 0))
	{
		(void)fprintf(stderr, "FAIL [%s]: cookie '%s' expected '%s' got '%s'\n", tc->header,
		              tc->name, tc->expect, value ? value : "(null)");
		goto fail;
	}

	rc = 0;
fail:
	http_response_free(resp);
	BIO_free(bio);
	free(response);
	return rc;
}

int TestHttpCookies(int argc, char* argv[])
{
	int rc = -1;
	WINPR_UNUSED(argc);
	WINPR_UNUSED(argv);

	RDP_CLIENT_ENTRY_POINTS entry = WINPR_C_ARRAY_INIT;
	entry.Version = RDP_CLIENT_INTERFACE_VERSION;
	entry.Size = sizeof(RDP_CLIENT_ENTRY_POINTS_V1);
	entry.ContextSize = sizeof(rdpClientContext);

	rdpContext* context = freerdp_client_context_new(&entry);
	if (!context)
		goto fail;

	for (size_t x = 0; x < ARRAYSIZE(tests); x++)
	{
		if (run_case(context, &tests[x]) != 0)
			goto fail_context;
	}

	rc = 0;
fail_context:
	freerdp_client_context_free(context);
fail:
	return rc;
}
