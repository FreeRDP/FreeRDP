/**
 * FreeRDP: A Remote Desktop Protocol Implementation
 * Server side licensing unit test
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

#include <winpr/crt.h>
#include <winpr/stream.h>

#include <freerdp/client.h>
#include <freerdp/license.h>

#include "../client.h"
#include "../license.h"
#include "../rdp.h"
// NOLINTNEXTLINE(bugprone-suspicious-include)
#include "../license.c"

/* The tests use a handcrafted proprietary server certificate with a 512 bit RSA key,
 * so the modulus length is 64 bytes and a spec conformant EncryptedPremasterSecret
 * blob ([MS-RDPELE] 5.1.1.1 referencing [MS-RDPBCGR] 5.3.4.1) is 64 + 8 = 72 bytes. */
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

static void write_blob_header(wStream* s, UINT16 type, UINT16 length)
{
	Stream_Write_UINT16(s, type);
	Stream_Write_UINT16(s, length);
}

/* Feed a handcrafted server LICENSE_REQUEST through the client side state machine.
 * This parses the embedded proprietary certificate into license->certificate,
 * exactly like in a real connection, and generates the client side licensing keys. */
static BOOL feed_license_request(rdpLicense* license)
{
	BOOL rc = FALSE;
	wStream* s = Stream_New(nullptr, 1024);
	if (!s)
		return FALSE;

	/* ServerRandom (32 bytes) */
	Stream_Zero(s, 32);

	/* ProductInfo: dwVersion, cbCompanyName, pbCompanyName, cbProductId, pbProductId.
	 * Names are UTF-16LE including the terminating NUL, byte counts must be even. */
	Stream_Write_UINT32(s, 0x00060000);
	Stream_Write_UINT32(s, 4);
	Stream_Write(s, "A\0\0", 4);
	Stream_Write_UINT32(s, 4);
	Stream_Write(s, "B\0\0", 4);

	/* KeyExchangeList: BB_KEY_EXCHG_ALG_BLOB with KEY_EXCHANGE_ALG_RSA */
	write_blob_header(s, 0x000D, 4);
	Stream_Write_UINT32(s, 0x00000001);

	/* ServerCertificate: BB_CERTIFICATE_BLOB with proprietary certificate */
	{
		wStream* cert = Stream_New(nullptr, 256);
		if (!cert)
			goto fail;
		write_proprietary_certificate(cert);
		Stream_SealLength(cert);
		write_blob_header(s, 0x0003, (UINT16)Stream_Length(cert));
		Stream_Write(s, Stream_Buffer(cert), Stream_Length(cert));
		Stream_Free(cert, TRUE);
	}

	/* ScopeList: ScopeCount = 0 */
	Stream_Write_UINT32(s, 0);

	Stream_SealLength(s);
	if (!Stream_SetPosition(s, 0))
		goto fail;
	rc = license_read_license_request_packet(license, s);

fail:
	Stream_Free(s, TRUE);
	return rc;
}

/* Write a client NEW_LICENSE_REQUEST payload (without preamble) with a
 * customizable EncryptedPremasterSecret blob length. */
static wStream* new_license_request_payload(UINT16 premasterBlobLen)
{
	wStream* s = Stream_New(nullptr, 512);
	if (!s)
		return nullptr;

	/* PreferredKeyExchangeAlg = KEY_EXCHANGE_ALG_RSA, PlatformId, ClientRandom */
	Stream_Write_UINT32(s, 0x00000001);
	Stream_Write_UINT32(s, 0x04000000);
	Stream_Zero(s, 32);

	/* EncryptedPremasterSecret: BB_RANDOM_BLOB */
	write_blob_header(s, 0x0002, premasterBlobLen);
	Stream_Zero(s, premasterBlobLen);

	/* ClientUserName: BB_CLIENT_USER_NAME_BLOB */
	write_blob_header(s, 0x000F, 2);
	Stream_Write(s, "u\0", 2);

	/* ClientMachineName: BB_CLIENT_MACHINE_NAME_BLOB */
	write_blob_header(s, 0x0010, 2);
	Stream_Write(s, "m\0", 2);

	Stream_SealLength(s);
	if (!Stream_SetPosition(s, 0))
	{
		Stream_Free(s, TRUE);
		return nullptr;
	}
	return s;
}

/* Write a client LICENSE_INFO payload (without preamble) with a
 * customizable EncryptedPremasterSecret blob length. */
static wStream* license_info_payload(UINT16 premasterBlobLen)
{
	wStream* s = Stream_New(nullptr, 512);
	if (!s)
		return nullptr;

	/* PreferredKeyExchangeAlg = KEY_EXCHANGE_ALG_RSA, PlatformId, ClientRandom */
	Stream_Write_UINT32(s, 0x00000001);
	Stream_Write_UINT32(s, 0x04000000);
	Stream_Zero(s, 32);

	/* EncryptedPremasterSecret: BB_RANDOM_BLOB */
	write_blob_header(s, 0x0002, premasterBlobLen);
	Stream_Zero(s, premasterBlobLen);

	/* LicenseInfo: BB_DATA_BLOB */
	write_blob_header(s, 0x0001, 4);
	Stream_Write_UINT32(s, 0);

	/* EncryptedHardwareId: BB_ENCRYPTED_DATA_BLOB */
	write_blob_header(s, 0x0009, 20);
	Stream_Zero(s, 20);

	/* MACData (16 bytes) */
	Stream_Zero(s, 16);

	Stream_SealLength(s);
	if (!Stream_SetPosition(s, 0))
	{
		Stream_Free(s, TRUE);
		return nullptr;
	}
	return s;
}

static int check_new_license_request(rdpLicense* license, UINT16 premasterBlobLen,
                                     BOOL expectAccept)
{
	int rc = -1;
	wStream* s = new_license_request_payload(premasterBlobLen);
	if (!s)
		return -1;

	const BOOL accepted = license_read_new_license_request_packet(license, s);
	if (accepted != expectAccept)
	{
		(void)fprintf(stderr,
		              "NEW_LICENSE_REQUEST EncryptedPremasterSecret blob length %u: expected %s, "
		              "got %s\n",
		              premasterBlobLen, expectAccept ? "accept" : "reject",
		              accepted ? "accept" : "reject");
		goto fail;
	}
	rc = 0;
fail:
	Stream_Free(s, TRUE);
	return rc;
}

static int check_license_info(rdpLicense* license, UINT16 premasterBlobLen, BOOL expectAccept)
{
	int rc = -1;
	wStream* s = license_info_payload(premasterBlobLen);
	if (!s)
		return -1;

	const BOOL accepted = license_read_license_info(license, s);
	if (accepted != expectAccept)
	{
		(void)fprintf(
		    stderr, "LICENSE_INFO EncryptedPremasterSecret blob length %u: expected %s, got %s\n",
		    premasterBlobLen, expectAccept ? "accept" : "reject", accepted ? "accept" : "reject");
		goto fail;
	}
	rc = 0;
fail:
	Stream_Free(s, TRUE);
	return rc;
}

int TestLicenseServer(WINPR_ATTR_UNUSED int argc, WINPR_ATTR_UNUSED char* argv[])
{
	int rc = -1;
	RDP_CLIENT_ENTRY_POINTS clientEntryPoints = WINPR_C_ARRAY_INIT;
	clientEntryPoints.Size = sizeof(RDP_CLIENT_ENTRY_POINTS);
	clientEntryPoints.Version = RDP_CLIENT_INTERFACE_VERSION;
	clientEntryPoints.ContextSize = sizeof(rdpClientContext);

	rdpContext* context = freerdp_client_context_new(&clientEntryPoints);
	if (!context)
		return -1;

	rdpLicense* license = license_get(context);
	if (!license)
		goto fail;

	/* Certificate exchange: parse the handcrafted server certificate like a
	 * client would during a real licensing sequence. */
	if (!feed_license_request(license))
	{
		(void)fprintf(stderr, "failed to process handcrafted LICENSE_REQUEST\n");
		goto fail;
	}

	/* [MS-RDPELE] 5.1.1.1 references [MS-RDPBCGR] 5.3.4, so a conformant
	 * EncryptedPremasterSecret blob is (bitlen / 8) + 8 = 72 bytes zero padded.
	 * This is also what the FreeRDP client itself sends. It must be accepted. */
	if (check_new_license_request(license, TEST_MODULUS_LENGTH + 8, TRUE))
		goto fail;
	if (check_license_info(license, TEST_MODULUS_LENGTH + 8, TRUE))
		goto fail;

	/* The raw RSA encryption result without zero padding is exactly the modulus
	 * length. Be lenient and accept it as well. */
	if (check_new_license_request(license, TEST_MODULUS_LENGTH, TRUE))
		goto fail;
	if (check_license_info(license, TEST_MODULUS_LENGTH, TRUE))
		goto fail;

	/* Anything outside [ModulusLength, ModulusLength + 8] is malformed. */
	if (check_new_license_request(license, TEST_MODULUS_LENGTH + 9, FALSE))
		goto fail;
	if (check_license_info(license, TEST_MODULUS_LENGTH + 9, FALSE))
		goto fail;
	if (check_new_license_request(license, TEST_MODULUS_LENGTH - 1, FALSE))
		goto fail;
	if (check_license_info(license, TEST_MODULUS_LENGTH - 1, FALSE))
		goto fail;
	if (check_new_license_request(license, 0, FALSE))
		goto fail;
	if (check_license_info(license, 0, FALSE))
		goto fail;

	rc = 0;
fail:
	freerdp_client_context_free(context);
	return rc;
}
