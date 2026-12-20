/**
 * FreeRDP: A Remote Desktop Protocol Implementation
 * Network Level Authentication (NLA)
 *
 * Copyright 2023 Isaac Klein <fifthdegree@protonmail.com>
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *		 http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#include <freerdp/config.h>

#include <stdio.h>
#include <string.h>

#include <freerdp/crypto/crypto.h>
#include <freerdp/crypto/certificate.h>
#include <freerdp/crypto/privatekey.h>
#include "../crypto/privatekey.h"
#include <freerdp/utils/http.h>
#include <freerdp/utils/aad.h>
#include <freerdp/utils/helpers.h>

#include <winpr/crypto.h>
#include <winpr/json.h>
#include <winpr/rpc.h>

#include "transport.h"
#include "rdp.h"

#include "aad.h"

struct rdp_aad
{
	AAD_STATE state;
	rdpContext* rdpcontext;
	char* access_token;
	rdpPrivateKey* key;
	char* kid;
	char* nonce;
	GUID armDeviceId;
	char* resourceUri;
	char* scope;
	wLog* log;
};

#ifdef WITH_AAD

WINPR_ATTR_NODISCARD
static BOOL aad_fetch_wellknown(wLog* log, rdpContext* context);

WINPR_ATTR_NODISCARD
static BOOL get_encoded_rsa_params(wLog* wlog, rdpPrivateKey* key, char** e, char** n);

WINPR_ATTR_NODISCARD
static BOOL generate_pop_key(rdpAad* aad);

WINPR_ATTR_NODISCARD
static BOOL json_get_object(wLog* wlog, WINPR_JSON* json, const char* key, WINPR_JSON** obj)
{
	WINPR_ASSERT(json);
	WINPR_ASSERT(key);

	if (!WINPR_JSON_HasObjectItem(json, key))
	{
		WLog_Print(wlog, WLOG_ERROR, "[json] does not contain a key '%s'", key);
		return FALSE;
	}

	WINPR_JSON* prop = WINPR_JSON_GetObjectItemCaseSensitive(json, key);
	if (!prop)
	{
		WLog_Print(wlog, WLOG_ERROR, "[json] object for key '%s' is nullptr", key);
		return FALSE;
	}
	*obj = prop;
	return TRUE;
}

WINPR_ATTR_NODISCARD
static BOOL json_get_number(wLog* wlog, WINPR_JSON* json, const char* key, INT64* result)
{
	BOOL rc = FALSE;
	WINPR_JSON* prop = nullptr;
	if (!json_get_object(wlog, json, key, &prop))
		return FALSE;

	if (!WINPR_JSON_IsNumber(prop))
	{
		WLog_Print(wlog, WLOG_ERROR, "[json] object for key '%s' is NOT a NUMBER", key);
		goto fail;
	}

	*result = WINPR_JSON_GetIntegerValue(prop);

	rc = TRUE;
fail:
	return rc;
}

WINPR_ATTR_NODISCARD
static BOOL json_get_const_string(wLog* wlog, WINPR_JSON* json, const char* key,
                                  const char** result)
{
	BOOL rc = FALSE;
	WINPR_ASSERT(result);

	*result = nullptr;

	WINPR_JSON* prop = nullptr;
	if (!json_get_object(wlog, json, key, &prop))
		return FALSE;

	if (!WINPR_JSON_IsString(prop))
	{
		WLog_Print(wlog, WLOG_ERROR, "[json] object for key '%s' is NOT a STRING", key);
		goto fail;
	}

	{
		const char* str = WINPR_JSON_GetStringValue(prop);
		if (!str)
			WLog_Print(wlog, WLOG_ERROR, "[json] object for key '%s' is nullptr", key);
		*result = str;
		rc = str != nullptr;
	}

fail:
	return rc;
}

WINPR_ATTR_NODISCARD
static BOOL json_get_string_alloc(wLog* wlog, WINPR_JSON* json, const char* key, char** result)
{
	const char* str = nullptr;
	if (!json_get_const_string(wlog, json, key, &str))
		return FALSE;
	free(*result);
	*result = _strdup(str);
	if (!*result)
		WLog_Print(wlog, WLOG_ERROR, "[json] object for key '%s' strdup is nullptr", key);
	return *result != nullptr;
}

WINPR_ATTR_NODISCARD
static inline const char* aad_auth_result_to_string(DWORD code)
{
#define ERROR_CASE(cd, x)   \
	if ((cd) == (DWORD)(x)) \
		return #x;

	ERROR_CASE(code, S_OK)
	ERROR_CASE(code, SEC_E_INVALID_TOKEN)
	ERROR_CASE(code, E_ACCESSDENIED)
	ERROR_CASE(code, STATUS_LOGON_FAILURE)
	ERROR_CASE(code, STATUS_NO_LOGON_SERVERS)
	ERROR_CASE(code, STATUS_INVALID_LOGON_HOURS)
	ERROR_CASE(code, STATUS_INVALID_WORKSTATION)
	ERROR_CASE(code, STATUS_PASSWORD_EXPIRED)
	ERROR_CASE(code, STATUS_ACCOUNT_DISABLED)
	return "Unknown error";
}

WINPR_ATTR_NODISCARD
static BOOL ensure_wellknown(rdpContext* context)
{
	if (context->rdp->wellknown)
		return TRUE;

	rdpAad* aad = context->rdp->aad;
	if (!aad)
		return FALSE;

	if (!aad_fetch_wellknown(aad->log, context))
		return FALSE;
	return context->rdp->wellknown != nullptr;
}

WINPR_ATTR_NODISCARD
static BOOL aad_get_nonce(rdpAad* aad)
{
	BOOL ret = FALSE;
	BYTE* response = nullptr;
	long resp_code = 0;
	size_t response_length = 0;
	WINPR_JSON* json = nullptr;

	WINPR_ASSERT(aad);
	WINPR_ASSERT(aad->rdpcontext);

	rdpRdp* rdp = aad->rdpcontext->rdp;
	WINPR_ASSERT(rdp);

	if (!ensure_wellknown(aad->rdpcontext))
		return FALSE;

	WINPR_JSON* obj = WINPR_JSON_GetObjectItemCaseSensitive(rdp->wellknown, "token_endpoint");
	if (!obj)
	{
		WLog_Print(aad->log, WLOG_ERROR, "wellknown does not have 'token_endpoint', aborting");
		return FALSE;
	}
	const char* url = WINPR_JSON_GetStringValue(obj);
	if (!url)
	{
		WLog_Print(aad->log, WLOG_ERROR,
		           "wellknown does have 'token_endpoint=nullptr' value, aborting");
		return FALSE;
	}

	if (!freerdp_http_request_context(aad->rdpcontext, url, "grant_type=srv_challenge", &resp_code,
	                                  &response, &response_length))
	{
		WLog_Print(aad->log, WLOG_ERROR, "nonce request failed");
		goto fail;
	}

	if (resp_code != HTTP_STATUS_OK)
	{
		WLog_Print(aad->log, WLOG_ERROR,
		           "Server unwilling to provide nonce; returned status code %li", resp_code);
		if (response_length > 0)
			WLog_Print(aad->log, WLOG_ERROR, "[status message] %s", response);
		goto fail;
	}

	json = WINPR_JSON_ParseWithLength((const char*)response, response_length);
	if (!json)
	{
		WLog_Print(aad->log, WLOG_ERROR, "Failed to parse nonce response: %s",
		           WINPR_JSON_GetErrorPtr());
		goto fail;
	}

	if (!json_get_string_alloc(aad->log, json, "Nonce", &aad->nonce))
		goto fail;

	ret = TRUE;

fail:
	free(response);
	WINPR_JSON_Delete(json);
	return ret;
}

BOOL aad_set_arm_device_id(rdpAad* aad, const char* deviceId)
{
	WINPR_ASSERT(aad);
	if (deviceId && *deviceId)
	{
		char text[37] = WINPR_C_ARRAY_INIT;
		size_t len = strlen(deviceId);
		if ((len == sizeof(text) + 1) && (deviceId[0] == '{') && (deviceId[len - 1] == '}'))
		{
			deviceId++;
			len -= 2;
		}
		if (len == sizeof(text) - 1)
		{
			RPC_STATUS status = RPC_S_OK;
			memcpy(text, deviceId, len);
			if ((UuidFromStringA((RPC_CSTR)text, &aad->armDeviceId) == RPC_S_OK) &&
			    !UuidIsNil(&aad->armDeviceId, &status))
				return TRUE;
		}
		WLog_Print(aad->log, WLOG_WARN,
		           "Ignoring invalid ARM deviceId; using the hostname for RDS AAD");
	}
	return UuidCreateNil(&aad->armDeviceId) == RPC_S_OK;
}

/* The issuer is "CN = MS-Organization-P2P-Access [<year>]"; the year varies, so match that
 * exact form, not just a prefix. */
WINPR_ATTR_NODISCARD
static BOOL aad_is_p2p_access_issuer(const char* issuer)
{
	const char prefix[] = "CN = MS-Organization-P2P-Access [";
	const size_t plen = sizeof(prefix) - 1;

	if (!issuer || (strncmp(issuer, prefix, plen) != 0))
		return FALSE;

	const char* year = &issuer[plen];
	for (size_t x = 0; x < 4; x++)
	{
		if ((year[x] < '0') || (year[x] > '9'))
			return FALSE;
	}
	return (year[4] == ']') && (year[5] == '\0');
}

/* A Microsoft Entra joined host answering PROTOCOL_RDSAAD presents a certificate issued by
 * "MS-Organization-P2P-Access [<year>]" with subject "DC=<tenant id>, CN=<device id>".
 * The token can be requested for .../id/<device id> or .../name/<hostname>; some hosts
 * reject the latter with SEC_E_INVALID_TOKEN. Use the device id from the server certificate
 * kept by the TLS handshake when nothing more specific was configured. */
static void aad_detect_device_id_from_server_certificate(rdpAad* aad)
{
	WINPR_ASSERT(aad);
	WINPR_ASSERT(aad->rdpcontext);

	const rdpSettings* remoteSettings = freerdp_get_remote_settings(aad->rdpcontext);
	const rdpCertificate* cert =
	    remoteSettings ? freerdp_settings_get_pointer(remoteSettings, FreeRDP_RdpServerCertificate)
	                   : nullptr;
	if (!cert)
		return;

	char* issuer = freerdp_certificate_get_issuer(cert);
	char* deviceId = nullptr;
	if (aad_is_p2p_access_issuer(issuer))
		deviceId = freerdp_certificate_get_common_name(cert, nullptr);

	if (deviceId)
	{
		if (aad_set_arm_device_id(aad, deviceId))
		{
			RPC_STATUS status = RPC_S_OK;
			if (!UuidIsNil(&aad->armDeviceId, &status))
				WLog_Print(aad->log, WLOG_DEBUG,
				           "Using Entra device id %s from the server certificate [%s] for RDS AAD",
				           deviceId, issuer);
		}
	}

	free(deviceId);
	free(issuer);
}

int aad_client_begin(rdpAad* aad)
{
	size_t size = 0;

	WINPR_ASSERT(aad);
	WINPR_ASSERT(aad->rdpcontext);

	rdpSettings* settings = aad->rdpcontext->settings;
	WINPR_ASSERT(settings);

	char deviceId[37] = WINPR_C_ARRAY_INIT;
	RPC_STATUS status = RPC_S_OK;
	const char* target = freerdp_settings_get_string(settings, FreeRDP_AadServerHostname);
	if (!target && UuidIsNil(&aad->armDeviceId, &status))
		aad_detect_device_id_from_server_certificate(aad);
	const BOOL byId = !target && !UuidIsNil(&aad->armDeviceId, &status);
	if (!target)
		target = byId ? freerdp_guid2str(&aad->armDeviceId, deviceId, sizeof(deviceId))
		              : freerdp_settings_get_server_name(settings);
	if (!target)
	{
		WLog_Print(aad->log, WLOG_ERROR, "Missing RDS AAD target");
		return -1;
	}

	/* MS-RDPBCGR: the token scope and the signed assertion identify the same resource. */
	const size_t len = strcspn(target, ".");
	free(aad->resourceUri);
	aad->resourceUri = nullptr;
	if ((len > INT_MAX) || (winpr_asprintf(&aad->resourceUri, &size,
	                                       "ms-device-service://termsrv.wvd.microsoft.com/%s/%.*s",
	                                       byId ? "id" : "name", (int)len, target) <= 0))
		return -1;

	char* encoded = winpr_str_url_encode(aad->resourceUri, size);
	if (!encoded)
		return -1;
	free(aad->scope);
	const int rc = winpr_asprintf(&aad->scope, &size, "%s%%2Fuser_impersonation", encoded);
	free(encoded);
	if (rc <= 0)
		return -1;

	if (!generate_pop_key(aad))
		return -1;

	/* Obtain an oauth authorization code */
	pGetCommonAccessToken GetCommonAccessToken = freerdp_get_common_access_token(aad->rdpcontext);
	if (!GetCommonAccessToken)
	{
		WLog_Print(aad->log, WLOG_ERROR, "GetCommonAccessToken == nullptr");
		return -1;
	}

	if (!aad_fetch_wellknown(aad->log, aad->rdpcontext))
		return -1;

	const BOOL arc = GetCommonAccessToken(aad->rdpcontext, ACCESS_TOKEN_TYPE_AAD,
	                                      &aad->access_token, 2, aad->scope, aad->kid);
	if (!arc)
	{
		WLog_Print(aad->log, WLOG_ERROR, "Unable to obtain access token");
		return -1;
	}

	/* Send the nonce request message */
	if (!aad_get_nonce(aad))
	{
		WLog_Print(aad->log, WLOG_ERROR, "Unable to obtain nonce");
		return -1;
	}

	return 1;
}

WINPR_ATTR_MALLOC(winpr_zfree, 1)
static char* aad_create_jws_header(rdpAad* aad)
{
	WINPR_ASSERT(aad);

	size_t bufferlen = 0;
	char* buffer = nullptr;
	char* jws_header = nullptr;
	WINPR_JSON* json = WINPR_JSON_CreateObject();
	if (!json)
		return nullptr;

	if (!WINPR_JSON_AddStringToObject(json, "alg", "RS256"))
		goto fail;
	if (!WINPR_JSON_AddStringToObject(json, "kid", aad->kid))
		goto fail;

	buffer = WINPR_JSON_PrintUnformatted(json);
	if (!buffer)
		goto fail;
	bufferlen = strlen(buffer);

	jws_header = crypto_base64url_encode((const BYTE*)buffer, bufferlen);
fail:
	WINPR_JSON_Delete(json);
	winpr_znfree(buffer, bufferlen);
	return jws_header;
}

WINPR_ATTR_MALLOC(winpr_zfree, 1)
static char* aad_create_jws_claims(rdpAad* aad)
{
	WINPR_JSON* claims = WINPR_JSON_CreateObject();
	char* claimstr = nullptr;
	if (!claims)
		return nullptr;
	if (WINPR_JSON_AddStringToObject(claims, "aad_nonce", aad->nonce))
		claimstr = WINPR_JSON_PrintUnformatted(claims);
	WINPR_JSON_Delete(claims);
	return claimstr;
}

WINPR_ATTR_MALLOC(winpr_zfree, 1)
static char* aad_create_jws_payload(rdpAad* aad, const char* ts_nonce)
{
	const time_t ts = time(nullptr);

	WINPR_ASSERT(aad);

	char* e = nullptr;
	char* n = nullptr;
	if (!get_encoded_rsa_params(aad->log, aad->key, &e, &n))
		return nullptr;

	size_t bufferlen = 0;
	char* buffer = nullptr;
	char* jws_payload = nullptr;
	char* claimstr = nullptr;
	/* Construct the base64url encoded JWS payload */
	WINPR_JSON* json = WINPR_JSON_CreateObject();
	if (!json)
		goto fail;

	if (!WINPR_JSON_AddIntegerToObject(json, "ts", ts))
		goto fail;
	if (!WINPR_JSON_AddStringToObject(json, "at", aad->access_token))
		goto fail;
	if (!WINPR_JSON_AddStringToObject(json, "u", aad->resourceUri))
		goto fail;
	if (!WINPR_JSON_AddStringToObject(json, "nonce", ts_nonce))
		goto fail;

	claimstr = aad_create_jws_claims(aad);
	if (!claimstr)
		goto fail;
	if (!WINPR_JSON_AddStringToObject(json, "client_claims", claimstr))
		goto fail;

	WINPR_JSON* cnf = WINPR_JSON_AddObjectToObject(json, "cnf");
	if (!cnf)
		goto fail;

	WINPR_JSON* jwk = WINPR_JSON_AddObjectToObject(cnf, "jwk");
	if (!jwk)
		goto fail;
	if (!WINPR_JSON_AddStringToObject(jwk, "kty", "RSA"))
		goto fail;
	if (!WINPR_JSON_AddStringToObject(jwk, "e", e))
		goto fail;
	if (!WINPR_JSON_AddStringToObject(jwk, "n", n))
		goto fail;

	buffer = WINPR_JSON_PrintUnformatted(json);
	if (!buffer)
		goto fail;
	bufferlen = strlen(buffer);

	jws_payload = crypto_base64url_encode((BYTE*)buffer, bufferlen);
fail:
	WINPR_JSON_Delete(json);
	winpr_znfree(buffer, bufferlen);
	winpr_zfree(e);
	winpr_zfree(n);
	winpr_zfree(claimstr);
	return jws_payload;
}

WINPR_ATTR_NODISCARD
static BOOL aad_update_digest(rdpAad* aad, WINPR_DIGEST_CTX* ctx, const char* what)
{
	WINPR_ASSERT(aad);
	WINPR_ASSERT(ctx);
	WINPR_ASSERT(what);

	const BOOL dsu1 = winpr_DigestSign_Update(ctx, what, strlen(what));
	if (!dsu1)
	{
		WLog_Print(aad->log, WLOG_ERROR, "winpr_DigestSign_Update [%s] failed", what);
		return FALSE;
	}
	return TRUE;
}

WINPR_ATTR_MALLOC(winpr_zfree, 1)
static char* aad_final_digest(rdpAad* aad, WINPR_DIGEST_CTX* ctx)
{
	char* jws_signature = nullptr;

	WINPR_ASSERT(aad);
	WINPR_ASSERT(ctx);

	size_t siglen = 0;
	const int dsf = winpr_DigestSign_Final(ctx, nullptr, &siglen);
	if (dsf <= 0)
	{
		WLog_Print(aad->log, WLOG_ERROR, "winpr_DigestSign_Final failed with %d", dsf);
		return nullptr;
	}

	char* buffer = calloc(siglen + 1, sizeof(char));
	if (!buffer)
	{
		WLog_Print(aad->log, WLOG_ERROR, "calloc %" PRIuz " bytes failed", siglen + 1);
		goto fail;
	}

	{
		size_t fsiglen = siglen;
		const int dsf2 = winpr_DigestSign_Final(ctx, (BYTE*)buffer, &fsiglen);
		if (dsf2 <= 0)
		{
			WLog_Print(aad->log, WLOG_ERROR, "winpr_DigestSign_Final failed with %d", dsf2);
			goto fail;
		}

		if (siglen != fsiglen)
		{
			WLog_Print(aad->log, WLOG_ERROR,
			           "winpr_DigestSignFinal returned different sizes, first %" PRIuz
			           " then %" PRIuz,
			           siglen, fsiglen);
			goto fail;
		}
		jws_signature = crypto_base64url_encode((const BYTE*)buffer, fsiglen);
	}

fail:
	free(buffer);
	return jws_signature;
}

WINPR_ATTR_MALLOC(winpr_zfree, 1)
static char* aad_create_jws_signature(rdpAad* aad, const char* jws_header, const char* jws_payload)
{
	char* jws_signature = nullptr;

	WINPR_ASSERT(aad);

	WINPR_DIGEST_CTX* md_ctx = freerdp_key_digest_sign(aad->key, WINPR_MD_SHA256);
	if (!md_ctx)
	{
		WLog_Print(aad->log, WLOG_ERROR, "winpr_Digest_New failed");
		goto fail;
	}

	if (!aad_update_digest(aad, md_ctx, jws_header))
		goto fail;
	if (!aad_update_digest(aad, md_ctx, "."))
		goto fail;
	if (!aad_update_digest(aad, md_ctx, jws_payload))
		goto fail;

	jws_signature = aad_final_digest(aad, md_ctx);
fail:
	winpr_Digest_Free(md_ctx);
	return jws_signature;
}

WINPR_ATTR_MALLOC(winpr_zfree, 1)
static char* create_rdp_assertion(const char* header, const char* payload, const char* signature)
{
	char* str = nullptr;
	char* buffer = nullptr;
	size_t blen = 0;

	winpr_asprintf(&buffer, &blen, "%s.%s.%s", header, payload, signature);
	WINPR_JSON* json = WINPR_JSON_CreateObject();
	if (!json || !buffer)
		goto fail;

	if (!WINPR_JSON_AddStringToObject(json, "rdp_assertion", buffer))
		goto fail;
	str = WINPR_JSON_PrintUnformatted(json);
fail:
	WINPR_JSON_Delete(json);
	winpr_znfree(buffer, blen);
	return str;
}

WINPR_ATTR_NODISCARD
static int aad_send_auth_request(rdpAad* aad, const char* ts_nonce)
{
	int ret = -1;
	char* jws_header = nullptr;
	char* jws_payload = nullptr;
	char* jws_signature = nullptr;
	char* jws_assertion = nullptr;

	WINPR_ASSERT(aad);
	WINPR_ASSERT(ts_nonce);

	wStream* s = Stream_New(nullptr, 1024);
	if (!s)
		goto fail;

	/* Construct the base64url encoded JWS header */
	jws_header = aad_create_jws_header(aad);
	if (!jws_header)
		goto fail;

	/* Construct the base64url encoded JWS payload */
	jws_payload = aad_create_jws_payload(aad, ts_nonce);
	if (!jws_payload)
		goto fail;

	/* Sign the JWS with the pop key */
	jws_signature = aad_create_jws_signature(aad, jws_header, jws_payload);
	if (!jws_signature)
		goto fail;

	/* Construct the Authentication Request PDU with the JWS as the RDP Assertion */
	jws_assertion = create_rdp_assertion(jws_header, jws_payload, jws_signature);
	if (!jws_assertion)
		goto fail;

	const size_t len = strlen(jws_assertion);
	if (!Stream_EnsureRemainingCapacity(s, len))
		goto fail;
	Stream_Write(s, jws_assertion, len);
	if (!Stream_EnsureRemainingCapacity(s, 1))
		goto fail;

	/* Include null terminator in PDU */
	Stream_Write_UINT8(s, 0);

	Stream_SealLength(s);

	{
		rdpTransport* transport = freerdp_get_transport(aad->rdpcontext);
		if (transport_write(transport, s) < 0)
		{
			WLog_Print(aad->log, WLOG_ERROR, "transport_write [%" PRIuz " bytes] failed",
			           Stream_Length(s));
		}
		else
		{
			ret = 1;
			aad->state = AAD_STATE_AUTH;
		}
	}

fail:
	Stream_Free(s, TRUE);
	winpr_zfree(jws_header);
	winpr_zfree(jws_payload);
	winpr_zfree(jws_signature);
	winpr_zfree(jws_assertion);

	return ret;
}

WINPR_ATTR_NODISCARD
static int aad_parse_state_initial(rdpAad* aad, wStream* s)
{
	const char* jstr = Stream_PointerAs(s, char);
	const size_t jlen = Stream_GetRemainingLength(s);
	const char* ts_nonce = nullptr;
	int ret = -1;
	WINPR_JSON* json = nullptr;

	if (!Stream_SafeSeek(s, jlen))
		goto fail;

	json = WINPR_JSON_ParseWithLength(jstr, jlen);
	if (!json)
	{
		WLog_Print(aad->log, WLOG_ERROR, "WINPR_JSON_ParseWithLength failed: %s",
		           WINPR_JSON_GetErrorPtr());
		goto fail;
	}

	if (!json_get_const_string(aad->log, json, "ts_nonce", &ts_nonce))
		goto fail;

	ret = aad_send_auth_request(aad, ts_nonce);
fail:
	WINPR_JSON_Delete(json);
	return ret;
}

WINPR_ATTR_NODISCARD
static int aad_parse_state_auth(rdpAad* aad, wStream* s)
{
	int rc = -1;
	INT64 result = 0;
	WINPR_JSON* json = nullptr;
	const char* jstr = Stream_PointerAs(s, char);
	const size_t jlength = Stream_GetRemainingLength(s);

	if (!Stream_SafeSeek(s, jlength))
		goto fail;

	json = WINPR_JSON_ParseWithLength(jstr, jlength);
	if (!json)
	{
		WLog_Print(aad->log, WLOG_ERROR, "WINPR_JSON_ParseWithLength: %s",
		           WINPR_JSON_GetErrorPtr());
		goto fail;
	}

	if (!json_get_number(aad->log, json, "authentication_result", &result))
		goto fail;

	if ((result > INT32_MAX) || (result < INT32_MIN))
	{
		WLog_Print(aad->log, WLOG_ERROR, "Authentication result out of range: %" PRId64, result);
		goto fail;
	}

	const DWORD error_code = (DWORD)result;
	if (error_code != S_OK)
	{
		WLog_Print(aad->log, WLOG_ERROR, "Authentication result: %s (0x%08" PRIx32 ")",
		           aad_auth_result_to_string(error_code), error_code);
		goto fail;
	}
	aad->state = AAD_STATE_FINAL;
	rc = 1;
fail:
	WINPR_JSON_Delete(json);
	return rc;
}

int aad_recv(rdpAad* aad, wStream* s)
{
	WINPR_ASSERT(aad);
	WINPR_ASSERT(s);

	switch (aad->state)
	{
		case AAD_STATE_INITIAL:
			return aad_parse_state_initial(aad, s);
		case AAD_STATE_AUTH:
			return aad_parse_state_auth(aad, s);
		case AAD_STATE_FINAL:
		default:
			WLog_Print(aad->log, WLOG_ERROR, "Invalid AAD_STATE %u", aad->state);
			return -1;
	}
}

WINPR_ATTR_NODISCARD
static BOOL generate_rsa_2048(rdpAad* aad)
{
	WINPR_ASSERT(aad);
	return freerdp_key_generate(aad->key, "RSA", 1, 2048);
}

WINPR_ATTR_MALLOC(winpr_zfree, 1)
static char* generate_rsa_digest_base64_str(rdpAad* aad, const char* input, size_t ilen)
{
	char* b64 = nullptr;
	WINPR_DIGEST_CTX* digest = winpr_Digest_New();
	if (!digest)
	{
		WLog_Print(aad->log, WLOG_ERROR, "winpr_Digest_New failed");
		goto fail;
	}

	if (!winpr_Digest_Init(digest, WINPR_MD_SHA256))
	{
		WLog_Print(aad->log, WLOG_ERROR, "winpr_Digest_Init(WINPR_MD_SHA256) failed");
		goto fail;
	}

	if (!winpr_Digest_Update(digest, (const BYTE*)input, ilen))
	{
		WLog_Print(aad->log, WLOG_ERROR, "winpr_Digest_Update(%" PRIuz ") failed", ilen);
		goto fail;
	}

	{
		BYTE hash[WINPR_SHA256_DIGEST_LENGTH] = WINPR_C_ARRAY_INIT;
		if (!winpr_Digest_Final(digest, hash, sizeof(hash)))
		{
			WLog_Print(aad->log, WLOG_ERROR, "winpr_Digest_Final(%" PRIuz ") failed", sizeof(hash));
			goto fail;
		}

		/* Base64url encode the hash */
		b64 = crypto_base64url_encode(hash, sizeof(hash));
	}

fail:
	winpr_Digest_Free(digest);
	return b64;
}

WINPR_ATTR_NODISCARD
static BOOL generate_json_base64_str(rdpAad* aad, const char* b64_hash)
{
	WINPR_ASSERT(aad);

	free(aad->kid);
	aad->kid = nullptr;
	char* buffer = nullptr;
	size_t blen = 0;

	WINPR_JSON* json = WINPR_JSON_CreateObject();
	if (!json)
		return FALSE;

	if (!WINPR_JSON_AddStringToObject(json, "kid", b64_hash))
		goto fail;

	buffer = WINPR_JSON_PrintUnformatted(json);
	if (!buffer)
		goto fail;

	blen = strlen(buffer);

	/* Finally, base64url encode the JSON text to form the kid */

	aad->kid = crypto_base64url_encode((const BYTE*)buffer, blen);

fail:
	WINPR_JSON_Delete(json);
	winpr_znfree(buffer, blen);

	return aad->kid != nullptr;
}

WINPR_ATTR_MALLOC(winpr_zfree, 1)
static char* json_rsa_param(const char* e, const char* n)
{
	WINPR_ASSERT(e);
	WINPR_ASSERT(n);

	char* str = nullptr;
	WINPR_JSON* json = WINPR_JSON_CreateObject();
	if (!json)
		return nullptr;

	/* RFC 7638 JWK thumbprint: members MUST be in lexicographic order (e, kty, n).
	 * cJSON and json-c serialize in insertion order, so any other order produces a
	 * kid the server cannot match to the assertion's jwk and AAD auth is rejected. */
	if (!WINPR_JSON_AddStringToObject(json, "e", e))
		goto fail;
	if (!WINPR_JSON_AddStringToObject(json, "kty", "RSA"))
		goto fail;
	if (!WINPR_JSON_AddStringToObject(json, "n", n))
		goto fail;
	str = WINPR_JSON_PrintUnformatted(json);
fail:
	WINPR_JSON_Delete(json);
	return str;
}

BOOL generate_pop_key(rdpAad* aad)
{
	BOOL ret = FALSE;
	char* buffer = nullptr;
	char* b64_hash = nullptr;
	char* e = nullptr;
	char* n = nullptr;

	WINPR_ASSERT(aad);

	/* Generate a 2048-bit RSA key pair */
	if (!generate_rsa_2048(aad))
		goto fail;

	/* Encode the public key as a JWK */
	if (!get_encoded_rsa_params(aad->log, aad->key, &e, &n))
		goto fail;

	buffer = json_rsa_param(e, n);
	if (!buffer)
		goto fail;
	const size_t blen = strlen(buffer);

	/* Hash the encoded public key */
	b64_hash = generate_rsa_digest_base64_str(aad, buffer, blen);
	if (!b64_hash)
		goto fail;

	/* Encode a JSON object with a single property "kid" whose value is the encoded hash */
	ret = generate_json_base64_str(aad, b64_hash);

fail:
	winpr_zfree(b64_hash);
	winpr_zfree(buffer);
	winpr_zfree(e);
	winpr_zfree(n);
	return ret;
}

WINPR_ATTR_MALLOC(winpr_zfree, 1)
static char* bn_to_base64_url(wLog* wlog, rdpPrivateKey* key, enum FREERDP_KEY_PARAM param)
{
	WINPR_ASSERT(wlog);
	WINPR_ASSERT(key);

	size_t len = 0;
	BYTE* bn = freerdp_key_get_param(key, param, &len);
	if (!bn)
		return nullptr;

	char* b64 = crypto_base64url_encode(bn, len);
	free(bn);

	if (!b64)
		WLog_Print(wlog, WLOG_ERROR, "failed  base64 url encode BIGNUM");

	return b64;
}

BOOL get_encoded_rsa_params(wLog* wlog, rdpPrivateKey* key, char** pe, char** pn)
{
	BOOL rc = FALSE;
	char* e = nullptr;
	char* n = nullptr;

	WINPR_ASSERT(wlog);
	WINPR_ASSERT(key);
	WINPR_ASSERT(pe);
	WINPR_ASSERT(pn);

	*pe = nullptr;
	*pn = nullptr;

	e = bn_to_base64_url(wlog, key, FREERDP_KEY_PARAM_RSA_E);
	if (!e)
	{
		WLog_Print(wlog, WLOG_ERROR, "failed  base64 url encode RSA E");
		goto fail;
	}

	n = bn_to_base64_url(wlog, key, FREERDP_KEY_PARAM_RSA_N);
	if (!n)
	{
		WLog_Print(wlog, WLOG_ERROR, "failed  base64 url encode RSA N");
		goto fail;
	}

	rc = TRUE;
fail:
	if (!rc)
	{
		winpr_zfree(e);
		winpr_zfree(n);
	}
	else
	{
		*pe = e;
		*pn = n;
	}
	return rc;
}
#else
int aad_client_begin(rdpAad* aad)
{
	WINPR_ASSERT(aad);
	WLog_Print(aad->log, WLOG_ERROR, "AAD security not compiled in, aborting!");
	return -1;
}

int aad_recv(rdpAad* aad, WINPR_ATTR_UNUSED wStream* s)
{
	WINPR_ASSERT(aad);
	WLog_Print(aad->log, WLOG_ERROR, "AAD security not compiled in, aborting!");
	return -1;
}

static BOOL ensure_wellknown(WINPR_ATTR_UNUSED rdpContext* context)
{
	return FALSE;
}

#endif

rdpAad* aad_new(rdpContext* context)
{
	WINPR_ASSERT(context);

	rdpAad* aad = (rdpAad*)calloc(1, sizeof(rdpAad));

	if (!aad)
		return nullptr;

	aad->log = WLog_Get(FREERDP_TAG("aad"));
	aad->key = freerdp_key_new();
	if (!aad->key)
		goto fail;
	aad->rdpcontext = context;

	return aad;
fail:
	WINPR_PRAGMA_DIAG_PUSH
	WINPR_PRAGMA_DIAG_IGNORED_MISMATCHED_DEALLOC
	aad_free(aad);
	WINPR_PRAGMA_DIAG_POP
	return nullptr;
}

void aad_free(rdpAad* aad)
{
	if (!aad)
		return;

	free(aad->resourceUri);
	free(aad->scope);
	free(aad->nonce);
	free(aad->access_token);
	free(aad->kid);
	freerdp_key_free(aad->key);

	free(aad);
}

AAD_STATE aad_get_state(rdpAad* aad)
{
	WINPR_ASSERT(aad);
	return aad->state;
}

BOOL aad_is_supported(void)
{
#ifdef WITH_AAD
	return TRUE;
#else
	return FALSE;
#endif
}

char* freerdp_utils_aad_get_access_token(wLog* log, const char* data, size_t length)
{
	char* token = nullptr;
	WINPR_JSON* access_token_prop = nullptr;
	const char* access_token_str = nullptr;

	WINPR_JSON* json = WINPR_JSON_ParseWithLength(data, length);
	if (!json)
	{
		WLog_Print(log, WLOG_ERROR,
		           "Failed to parse access token response [got %" PRIuz " bytes: %s", length,
		           WINPR_JSON_GetErrorPtr());
		goto cleanup;
	}

	access_token_prop = WINPR_JSON_GetObjectItemCaseSensitive(json, "access_token");
	if (!access_token_prop)
	{
		WLog_Print(log, WLOG_ERROR, "Response has no \"access_token\" property");
		goto cleanup;
	}

	access_token_str = WINPR_JSON_GetStringValue(access_token_prop);
	if (!access_token_str)
	{
		WLog_Print(log, WLOG_ERROR, "Invalid value for \"access_token\"");
		goto cleanup;
	}

	token = _strdup(access_token_str);

cleanup:
	WINPR_JSON_Delete(json);
	return token;
}

#if defined(WITH_AAD)
BOOL aad_fetch_wellknown(wLog* log, rdpContext* context)
{
	WINPR_ASSERT(context);

	rdpRdp* rdp = context->rdp;
	WINPR_ASSERT(rdp);

	if (rdp->wellknown)
		return TRUE;

	const char* base =
	    freerdp_settings_get_string(context->settings, FreeRDP_GatewayAzureActiveDirectory);
	const BOOL useTenant =
	    freerdp_settings_get_bool(context->settings, FreeRDP_GatewayAvdUseTenantid);
	const char* tenantid = "common";
	if (useTenant)
		tenantid = freerdp_settings_get_string(context->settings, FreeRDP_GatewayAvdAadtenantid);
	rdp->wellknown = freerdp_utils_aad_get_wellknown_context(context, log, base, tenantid);
	return rdp->wellknown != nullptr;
}
#endif

const char* freerdp_utils_aad_get_wellknown_string(rdpContext* context, AAD_WELLKNOWN_VALUES which)
{
	return freerdp_utils_aad_get_wellknown_custom_string(
	    context, freerdp_utils_aad_wellknwon_value_name(which));
}

const char* freerdp_utils_aad_get_wellknown_custom_string(rdpContext* context, const char* which)
{
	WINPR_ASSERT(context);
	WINPR_ASSERT(context->rdp);

	if (!ensure_wellknown(context))
		return nullptr;

	WINPR_JSON* obj = WINPR_JSON_GetObjectItemCaseSensitive(context->rdp->wellknown, which);
	if (!obj)
		return nullptr;

	return WINPR_JSON_GetStringValue(obj);
}

const char* freerdp_utils_aad_wellknwon_value_name(AAD_WELLKNOWN_VALUES which)
{
	switch (which)
	{
		case AAD_WELLKNOWN_token_endpoint:
			return "token_endpoint";
		case AAD_WELLKNOWN_token_endpoint_auth_methods_supported:
			return "token_endpoint_auth_methods_supported";
		case AAD_WELLKNOWN_jwks_uri:
			return "jwks_uri";
		case AAD_WELLKNOWN_response_modes_supported:
			return "response_modes_supported";
		case AAD_WELLKNOWN_subject_types_supported:
			return "subject_types_supported";
		case AAD_WELLKNOWN_id_token_signing_alg_values_supported:
			return "id_token_signing_alg_values_supported";
		case AAD_WELLKNOWN_response_types_supported:
			return "response_types_supported";
		case AAD_WELLKNOWN_scopes_supported:
			return "scopes_supported";
		case AAD_WELLKNOWN_issuer:
			return "issuer";
		case AAD_WELLKNOWN_request_uri_parameter_supported:
			return "request_uri_parameter_supported";
		case AAD_WELLKNOWN_userinfo_endpoint:
			return "userinfo_endpoint";
		case AAD_WELLKNOWN_authorization_endpoint:
			return "authorization_endpoint";
		case AAD_WELLKNOWN_device_authorization_endpoint:
			return "device_authorization_endpoint";
		case AAD_WELLKNOWN_http_logout_supported:
			return "http_logout_supported";
		case AAD_WELLKNOWN_frontchannel_logout_supported:
			return "frontchannel_logout_supported";
		case AAD_WELLKNOWN_end_session_endpoint:
			return "end_session_endpoint";
		case AAD_WELLKNOWN_claims_supported:
			return "claims_supported";
		case AAD_WELLKNOWN_kerberos_endpoint:
			return "kerberos_endpoint";
		case AAD_WELLKNOWN_tenant_region_scope:
			return "tenant_region_scope";
		case AAD_WELLKNOWN_cloud_instance_name:
			return "cloud_instance_name";
		case AAD_WELLKNOWN_cloud_graph_host_name:
			return "cloud_graph_host_name";
		case AAD_WELLKNOWN_msgraph_host:
			return "msgraph_host";
		case AAD_WELLKNOWN_rbac_url:
			return "rbac_url";
		default:
			return "UNKNOWN";
	}
}

WINPR_JSON* freerdp_utils_aad_get_wellknown_object(rdpContext* context, AAD_WELLKNOWN_VALUES which)
{
	return freerdp_utils_aad_get_wellknown_custom_object(
	    context, freerdp_utils_aad_wellknwon_value_name(which));
}

WINPR_JSON* freerdp_utils_aad_get_wellknown_custom_object(rdpContext* context, const char* which)
{
	WINPR_ASSERT(context);
	WINPR_ASSERT(context->rdp);

	if (!ensure_wellknown(context))
		return nullptr;

	return WINPR_JSON_GetObjectItemCaseSensitive(context->rdp->wellknown, which);
}

#if !defined(WITHOUT_FREERDP_3x_DEPRECATED)
WINPR_JSON* freerdp_utils_aad_get_wellknown(wLog* log, const char* base, const char* tenantid)
{
	WINPR_ASSERT(base);
	WINPR_ASSERT(tenantid);

	WLog_Print(log, WLOG_ERROR,
	           "This function is deprecated, use freerdp_utils_aad_get_wellknown_context instead. "
	           "Certificate checks are not properly performed when using this function");
	char* str = nullptr;
	size_t len = 0;
	winpr_asprintf(&str, &len, "https://%s/%s/v2.0/.well-known/openid-configuration", base,
	               tenantid);

	if (!str)
	{
		WLog_Print(log, WLOG_ERROR, "failed to create request URL for tenantid='%s'", tenantid);
		return nullptr;
	}

	BYTE* response = nullptr;
	long resp_code = 0;
	size_t response_length = 0;
	const BOOL rc = freerdp_http_request(str, nullptr, &resp_code, &response, &response_length);
	if (!rc || (resp_code != HTTP_STATUS_OK))
	{
		WLog_Print(log, WLOG_ERROR, "request for '%s' failed with: %s", str,
		           freerdp_http_status_string(resp_code));
		free(str);
		free(response);
		return nullptr;
	}
	free(str);

	WINPR_JSON* json = WINPR_JSON_ParseWithLength((const char*)response, response_length);

	if (!json)
		WLog_Print(log, WLOG_ERROR, "failed to parse response as JSON: %s",
		           WINPR_JSON_GetErrorPtr());
	free(response);

	return json;
}
#endif

WINPR_JSON* freerdp_utils_aad_get_wellknown_context(rdpContext* context, wLog* log,
                                                    const char* base, const char* tenantid)
{
	WINPR_ASSERT(base);
	WINPR_ASSERT(tenantid);

	char* str = nullptr;
	size_t len = 0;
	winpr_asprintf(&str, &len, "https://%s/%s/v2.0/.well-known/openid-configuration", base,
	               tenantid);

	if (!str)
	{
		WLog_Print(log, WLOG_ERROR, "failed to create request URL for tenantid='%s'", tenantid);
		return nullptr;
	}

	BYTE* response = nullptr;
	long resp_code = 0;
	size_t response_length = 0;
	const BOOL rc = freerdp_http_request_context(context, str, nullptr, &resp_code, &response,
	                                             &response_length);
	if (!rc || (resp_code != HTTP_STATUS_OK))
	{
		WLog_Print(log, WLOG_ERROR, "request for '%s' failed with: %s", str,
		           freerdp_http_status_string(resp_code));
		free(str);
		free(response);
		return nullptr;
	}
	free(str);

	WINPR_JSON* json = WINPR_JSON_ParseWithLength((const char*)response, response_length);

	if (!json)
		WLog_Print(log, WLOG_ERROR, "failed to parse response as JSON: %s",
		           WINPR_JSON_GetErrorPtr());
	free(response);

	return json;
}
