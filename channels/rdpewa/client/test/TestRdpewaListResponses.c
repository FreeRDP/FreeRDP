/**
 * FreeRDP: A Remote Desktop Protocol Implementation
 * WebAuthn Virtual Channel Extension [MS-RDPEWA]
 * GET_CREDENTIALS / GET_AUTHENTICATOR_LIST response layout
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

#include <winpr/stream.h>

#include "rdpewa_fido.h"

/* MS-RDPEWA 2.2.2: the response is a 32-bit HRESULT followed by a CBOR array. */
static BOOL check_list_response(const char* what, wStream* s, BOOL mustBeEmpty)
{
	BOOL rc = FALSE;

	if (!s)
	{
		(void)fprintf(stderr, "%s: no response\n", what);
		return FALSE;
	}

	const BYTE* data = Stream_Buffer(s);
	const size_t len = Stream_GetPosition(s);
	if (len < 5)
	{
		(void)fprintf(stderr, "%s: %zu bytes, no CBOR array after the HRESULT\n", what, len);
		goto out;
	}

	const BYTE ok[4] = { 0 };
	if (memcmp(data, ok, sizeof(ok)) != 0)
	{
		(void)fprintf(stderr, "%s: HRESULT is not S_OK\n", what);
		goto out;
	}

	const BYTE majorType = data[4] >> 5;
	if (majorType != 4)
	{
		(void)fprintf(stderr, "%s: body is CBOR major type %u, not an array\n", what, majorType);
		goto out;
	}

	if (mustBeEmpty && ((len != 5) || (data[4] != 0x80)))
	{
		(void)fprintf(stderr, "%s: expected an empty array\n", what);
		goto out;
	}

	rc = TRUE;
out:
	Stream_Free(s, TRUE);
	return rc;
}

int TestRdpewaListResponses(int argc, char* argv[])
{
	WINPR_UNUSED(argc);
	WINPR_UNUSED(argv);

	if (!check_list_response("empty array helper", rdpewa_cbor_encode_empty_array_response(), TRUE))
		return -1;

	if (!check_list_response("GET_CREDENTIALS without rpId",
	                         rdpewa_fido_get_credentials(nullptr, nullptr), TRUE))
		return -1;

	if (!check_list_response("GET_CREDENTIALS with empty rpId",
	                         rdpewa_fido_get_credentials(nullptr, ""), TRUE))
		return -1;

	/* Lists whatever authenticators the machine has; an empty list must still carry the array. */
	if (!check_list_response("GET_AUTHENTICATOR_LIST", rdpewa_fido_get_authenticator_list(), FALSE))
		return -1;

	return 0;
}
