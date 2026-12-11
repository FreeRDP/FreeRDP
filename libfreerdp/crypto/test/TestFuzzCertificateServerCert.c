/*
 * FreeRDP: A Remote Desktop Protocol Implementation
 * libFuzzer harness for server certificate parsing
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
#include <stdlib.h>
#include <string.h>

#include <winpr/wlog.h>

#include <freerdp/crypto/certificate.h>

#include "../certificate.h"

#define FUZZ_CERTIFICATE_MAX_INPUT 65536u

static void fuzz_write_uint32le(uint8_t* dst, uint32_t value)
{
	dst[0] = (uint8_t)value;
	dst[1] = (uint8_t)(value >> 8);
	dst[2] = (uint8_t)(value >> 16);
	dst[3] = (uint8_t)(value >> 24);
}

static void fuzz_read_server_cert(const uint8_t* data, size_t size)
{
	rdpCertificate* certificate = freerdp_certificate_new();
	if (!certificate)
		return;

	(void)freerdp_certificate_read_server_cert(certificate, data, size);
	freerdp_certificate_free(certificate);
}

int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size)
{
	static BOOL loggingInitialized = FALSE;

	if (!loggingInitialized)
	{
		(void)WLog_SetLogLevel(WLog_GetRoot(), WLOG_OFF);
		loggingInitialized = TRUE;
	}

	if ((size == 0) || (size > FUZZ_CERTIFICATE_MAX_INPUT))
		return 0;

	/* Exercise the complete server-certificate container exactly as received. */
	fuzz_read_server_cert(data, size);

	/* Wrap the input as a proprietary certificate body. This lets the fuzzer
	 * reach the proprietary parser directly instead of spending most inputs on
	 * the four-byte dwVersion discriminator. */
	{
		const size_t wrapperSize = size + sizeof(uint32_t);
		uint8_t* wrapped = malloc(wrapperSize);
		if (wrapped)
		{
			fuzz_write_uint32le(wrapped, CERT_CHAIN_VERSION_1);
			memcpy(wrapped + sizeof(uint32_t), data, size);
			fuzz_read_server_cert(wrapped, wrapperSize);
			free(wrapped);
		}
	}

	/* Wrap the input as the single certificate blob of an X.509 certificate
	 * chain. The blob payload itself is the attacker-controlled DER/BER data
	 * parsed by certificate_read_x509_certificate. */
	{
		const size_t headerSize = 3u * sizeof(uint32_t);
		const size_t wrapperSize = size + headerSize;
		uint8_t* wrapped = malloc(wrapperSize);
		if (wrapped)
		{
			fuzz_write_uint32le(wrapped, CERT_CHAIN_VERSION_2);
			fuzz_write_uint32le(wrapped + sizeof(uint32_t), 1u);
			fuzz_write_uint32le(wrapped + 2u * sizeof(uint32_t), (uint32_t)size);
			memcpy(wrapped + headerSize, data, size);
			fuzz_read_server_cert(wrapped, wrapperSize);
			free(wrapped);
		}
	}

	return 0;
}
