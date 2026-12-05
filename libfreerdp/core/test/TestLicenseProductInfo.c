/**
 * FreeRDP: A Remote Desktop Protocol Implementation
 * Licensing product information unit test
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
#include <stdlib.h>
#include <string.h>

#include <winpr/crt.h>
#include <winpr/stream.h>

#include <freerdp/client.h>
#include <freerdp/license.h>
#include <freerdp/settings.h>

#include "../client.h"
#include "../license.h"
#include "../rdp.h"

#define TEST_COMPANY_NAME "ACME"
#define TEST_PRODUCT_ID "A02"

/* A handcrafted proprietary server certificate is sufficient for
 * license_server_configure(): signature validation is compiled out by default. */
#define TEST_MODULUS_LENGTH 64
#define TEST_KEYLEN (TEST_MODULUS_LENGTH + 8)

static void write_proprietary_certificate(wStream* s)
{
	/* dwVersion = CERT_CHAIN_VERSION_1 */
	Stream_Write_UINT32(s, 0x00000001);
	/* dwSigAlgId = SIGNATURE_ALG_RSA, dwKeyAlgId = KEY_EXCHANGE_ALG_RSA */
	Stream_Write_UINT32(s, 0x00000001);
	Stream_Write_UINT32(s, 0x00000001);

	/* wPublicKeyBlobType = BB_RSA_KEY_BLOB, wPublicKeyBlobLen */
	Stream_Write_UINT16(s, 0x0006);
	Stream_Write_UINT16(s, 20 + TEST_KEYLEN);

	/* RSAPubKey: magic "RSA1", keylen, bitlen, datalen, exponent, modulus, padding */
	Stream_Write(s, "RSA1", 4);
	Stream_Write_UINT32(s, TEST_KEYLEN);
	Stream_Write_UINT32(s, TEST_MODULUS_LENGTH * 8);
	Stream_Write_UINT32(s, TEST_MODULUS_LENGTH - 1);
	Stream_Write(s, "\x01\x00\x01\x00", 4); /* pubExp, nonzero is all we need */
	for (UINT32 i = 0; i < TEST_MODULUS_LENGTH; i++)
		Stream_Write_UINT8(s, (BYTE)(0x11 + i));
	Stream_Zero(s, 8); /* key padding */

	/* wSignatureBlobType = BB_RSA_SIGNATURE_BLOB, wSignatureBlobLen = 72.
	 * The signature content is not validated (validation is compiled out by default). */
	Stream_Write_UINT16(s, 0x0008);
	Stream_Write_UINT16(s, 72);
	Stream_Zero(s, 72);
}

static BOOL configure_test_license(rdpContext* context, rdpLicense* license)
{
	BOOL rc = FALSE;
	wStream* cert = nullptr;

	WINPR_ASSERT(context);
	WINPR_ASSERT(license);

	rdpSettings* settings = context->settings;
	WINPR_ASSERT(settings);

	if (!freerdp_settings_set_string(settings, FreeRDP_ServerLicenseCompanyName, TEST_COMPANY_NAME))
		return FALSE;
	if (!freerdp_settings_set_string(settings, FreeRDP_ServerLicenseProductName, TEST_PRODUCT_ID))
		return FALSE;

	cert = Stream_New(nullptr, 256);
	if (!cert)
		return FALSE;
	write_proprietary_certificate(cert);
	Stream_SealLength(cert);

	if (!freerdp_settings_set_pointer_len(settings, FreeRDP_ServerCertificate, Stream_Buffer(cert),
	                                      Stream_Length(cert)))
		goto fail;

	rc = license_server_configure(license);

fail:
	Stream_Free(cert, TRUE);
	return rc;
}

/* [MS-RDPELE] 2.2.2.1.1 defines cbCompanyName/cbProductId as byte counts
 * including the terminating NUL of the UTF-16LE strings. */
static BOOL check_utf16le_wire_string(const BYTE* wire, UINT32 cb, const char* expected,
                                      const char* what)
{
	BOOL rc = TRUE;
	const size_t chars = strlen(expected);
	const UINT32 textBytes = (UINT32)(chars * 2);
	const UINT32 expectedCb = textBytes + 2;
	const UINT32 compareChars = (cb < textBytes ? cb : textBytes) / 2;

	if (cb != expectedCb)
	{
		(void)fprintf(stderr,
		              "%s byte count %u, expected %u including terminating NUL (delta %d)\n", what,
		              cb, expectedCb, (int)expectedCb - (int)cb);
		rc = FALSE;
	}

	for (UINT32 x = 0; x < compareChars; x++)
	{
		const BYTE lo = (BYTE)expected[x];
		if ((wire[2 * x] != lo) || (wire[2 * x + 1] != 0))
		{
			(void)fprintf(stderr, "%s character byte mismatch at UTF-16LE position %u\n", what, x);
			rc = FALSE;
			break;
		}
	}

	if ((cb < expectedCb) || (cb < 2) || (wire[cb - 2] != 0) || (wire[cb - 1] != 0))
	{
		(void)fprintf(stderr, "%s terminating NUL is absent from the wire field\n", what);
		rc = FALSE;
	}

	return rc;
}

static BOOL check_wire_product_info(wStream* s)
{
	BOOL rc = TRUE;
	UINT32 dwVersion = 0;
	UINT32 cbCompanyName = 0;
	UINT32 cbProductId = 0;
	const BYTE* company = nullptr;
	const BYTE* product = nullptr;

	if (Stream_Length(s) < 32 + 8)
		return FALSE;
	if (!Stream_SetPosition(s, 32)) /* skip ServerRandom */
		return FALSE;

	Stream_Read_UINT32(s, dwVersion);
	Stream_Read_UINT32(s, cbCompanyName);
	if (Stream_GetRemainingLength(s) < cbCompanyName + 4ULL)
		return FALSE;
	company = Stream_Pointer(s);
	Stream_Seek(s, cbCompanyName);
	Stream_Read_UINT32(s, cbProductId);
	if (Stream_GetRemainingLength(s) < cbProductId)
		return FALSE;
	product = Stream_Pointer(s);

	if (dwVersion != 1)
	{
		(void)fprintf(stderr, "unexpected dwVersion 0x%08x, expected 0x00000001\n", dwVersion);
		rc = FALSE;
	}
	if (!check_utf16le_wire_string(company, cbCompanyName, TEST_COMPANY_NAME, "pbCompanyName"))
		rc = FALSE;
	if (!check_utf16le_wire_string(product, cbProductId, TEST_PRODUCT_ID, "pbProductId"))
		rc = FALSE;

	return rc;
}

static void free_product_info(LICENSE_PRODUCT_INFO* productInfo)
{
	free(productInfo->pbCompanyName);
	free(productInfo->pbProductId);
	productInfo->pbCompanyName = nullptr;
	productInfo->pbProductId = nullptr;
	productInfo->cbCompanyName = 0;
	productInfo->cbProductId = 0;
}

int TestLicenseProductInfo(WINPR_ATTR_UNUSED int argc, WINPR_ATTR_UNUSED char* argv[])
{
	int rc = -1;
	rdpContext* context = nullptr;
	rdpLicense* license = nullptr;
	wStream* s = nullptr;
	LICENSE_PRODUCT_INFO parsed = { 0 };

	RDP_CLIENT_ENTRY_POINTS clientEntryPoints = WINPR_C_ARRAY_INIT;
	clientEntryPoints.Size = sizeof(RDP_CLIENT_ENTRY_POINTS);
	clientEntryPoints.Version = RDP_CLIENT_INTERFACE_VERSION;
	clientEntryPoints.ContextSize = sizeof(rdpClientContext);

	context = freerdp_client_context_new(&clientEntryPoints);
	if (!context)
		return -1;

	license = license_get(context);
	if (!license)
		goto fail;
	if (!configure_test_license(context, license))
	{
		(void)fprintf(stderr, "license_server_configure failed\n");
		goto fail;
	}

	s = Stream_New(nullptr, 1024);
	if (!s)
		goto fail;
	if (!license_write_license_request_packet(license, s))
	{
		(void)fprintf(stderr, "license_write_license_request_packet failed\n");
		goto fail;
	}
	Stream_SealLength(s);

	if (!check_wire_product_info(s))
		goto fail;

	/* Feed the serialized PRODUCT_INFO through the real parser as well. The parser
	 * intentionally remains length tolerant; this test validates the wire contract. */
	if (!Stream_SetPosition(s, 32))
		goto fail;
	if (!license_read_product_info(WLog_Get(LICENSE_TAG), s, &parsed))
	{
		(void)fprintf(stderr, "license_read_product_info rejected serialized PRODUCT_INFO\n");
		goto fail;
	}
	if ((parsed.cbCompanyName != ((UINT32)strlen(TEST_COMPANY_NAME) + 1) * 2) ||
	    (parsed.cbProductId != ((UINT32)strlen(TEST_PRODUCT_ID) + 1) * 2))
	{
		(void)fprintf(stderr,
		              "parsed byte counts company=%u product=%u do not include terminators\n",
		              parsed.cbCompanyName, parsed.cbProductId);
		goto fail;
	}

	rc = 0;

fail:
	free_product_info(&parsed);
	Stream_Free(s, TRUE);
	freerdp_client_context_free(context);
	return rc;
}
