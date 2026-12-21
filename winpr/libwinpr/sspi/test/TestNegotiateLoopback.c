/**
 * WinPR: Windows Portable Runtime
 * Negotiate (SPNEGO) client/server loopback test
 *
 * Runs a complete Negotiate exchange in process, with a client from
 * InitializeSecurityContext and a server from AcceptSecurityContext, then checks
 * that the established contexts can protect messages in both directions.
 *
 * The SPNEGO code path is only taken when Kerberos is usable on the client, so the
 * Kerberos cases need a test realm. Point the test at one with:
 *
 *   WINPR_TEST_KRB5_USER      client principal name, e.g. alice
 *   WINPR_TEST_KRB5_DOMAIN    realm, e.g. TEST.LOCAL
 *   WINPR_TEST_KRB5_PASSWORD  client password (also used for the NTLM SAM entry)
 *   WINPR_TEST_KRB5_KEYTAB    keytab holding the service key
 *   WINPR_TEST_KRB5_TARGET    service principal, e.g. TERMSRV/localhost
 *
 * KRB5_CONFIG must point at a krb5.conf for that realm. USER, DOMAIN, PASSWORD and TARGET
 * are all required, KEYTAB is optional (the default keytab is used without it). If any
 * required variable is missing, or WinPR was built without Kerberos, the Kerberos cases are
 * skipped and only the direct NTLM case runs.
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
#include <stdlib.h>

#include <winpr/crt.h>
#include <winpr/sspi.h>
#include <winpr/ntlm.h>
#include <winpr/path.h>
#include <winpr/file.h>
#include <winpr/rpc.h>
#include <winpr/ssl.h>
#include <winpr/environment.h>

#define MAX_ROUNDS 10

typedef struct
{
	const char* name;
	BOOL kerberos; /* needs the Kerberos test realm */
	const char* clientPackages;
	const char* serverPackages;
	ULONG clientReq;
	BOOL expectSpnego;         /* the exchange must have gone through more than one round */
	const char* expectPackage; /* inner package both sides must have ended up with */
} LoopbackCase;

typedef struct
{
	char* user;
	char* domain;
	char* password;
	char* keytab;
	char* target;
	char* samFile;
} LoopbackEnv;

typedef struct
{
	SEC_WINNT_AUTH_IDENTITY_WINPR_V2 authData;
	SEC_WINPR_NTLM_SETTINGS_V2* ntlm;
	SEC_WINPR_KERBEROS_SETTINGS_V2* krb;
	WCHAR* user;
	WCHAR* domain;
	WCHAR* password;
	WCHAR* packages;
	CredHandle cred;
	CtxtHandle ctx;
	BOOL haveCred;
	BOOL haveCtx;
} Peer;

static void peer_free(const SecurityFunctionTableA* table, Peer* peer)
{
	if (peer->haveCtx)
		(void)table->DeleteSecurityContext(&peer->ctx);
	if (peer->haveCred)
		(void)table->FreeCredentialsHandle(&peer->cred);
	sspi_FreeSecNtlmSettings(peer->ntlm);
	sspi_FreeSecKerberosSettings(peer->krb);
	free(peer->user);
	free(peer->domain);
	free(peer->password);
	free(peer->packages);
	memset(peer, 0, sizeof(*peer));
}

WINPR_ATTR_MALLOC(free, 1)
static WCHAR* to_wide(const char* str, UINT32* len)
{
	size_t wlen = 0;
	WCHAR* w = nullptr;
	if (!str)
	{
		*len = 0;
		return nullptr;
	}
	w = ConvertUtf8ToWCharAlloc(str, &wlen);
	*len = (UINT32)wlen;
	return w;
}

WINPR_ATTR_NODISCARD
static BOOL peer_init(const SecurityFunctionTableA* table, Peer* peer, const LoopbackEnv* env,
                      const char* packages, BOOL server)
{
	UINT32 len = 0;
	SEC_WINNT_AUTH_IDENTITY_EXW* id = &peer->authData.identity;

	id->Version = SEC_WINNT_AUTH_IDENTITY_VERSION;
	id->Length = sizeof(SEC_WINNT_AUTH_IDENTITY_EX);
	id->Flags = SEC_WINNT_AUTH_IDENTITY_UNICODE | SEC_WINNT_AUTH_IDENTITY_EXTENDED_v2;

	if (!server)
	{
		peer->user = to_wide(env->user, &len);
		id->User = (UINT16*)peer->user;
		id->UserLength = len;
		peer->domain = to_wide(env->domain, &len);
		id->Domain = (UINT16*)peer->domain;
		id->DomainLength = len;
		peer->password = to_wide(env->password, &len);
		id->Password = (UINT16*)peer->password;
		id->PasswordLength = len;
	}

	if (packages)
	{
		peer->packages = to_wide(packages, &len);
		id->PackageList = (UINT16*)peer->packages;
		id->PackageListLength = len;
	}

	peer->ntlm = sspi_AllocSecNtlmSettings();
	peer->krb = sspi_AllocSecKerberosSettings();
	if (!peer->ntlm || !peer->krb)
		return FALSE;

	if (server)
	{
		if (!sspi_CloneSecSettingsString(&peer->ntlm->samFile, env->samFile))
			return FALSE;
		if (env->keytab && !sspi_CloneSecSettingsString(&peer->krb->keytab, env->keytab))
			return FALSE;
	}
	else if (!sspi_CloneSecSettingsString(&peer->krb->cache, "MEMORY:TestNegotiateLoopback"))
		return FALSE;

	peer->authData.version = SEC_WINNT_AUTH_IDENTITY_WINPR_V2_REVISION_1;
	peer->authData.ntlmSettingsV2 = peer->ntlm;
	peer->authData.kerberosSettingsV2 = peer->krb;

	TimeStamp expiry = WINPR_C_ARRAY_INIT;
	const SECURITY_STATUS status = table->AcquireCredentialsHandleA(
	    nullptr, "Negotiate", server ? SECPKG_CRED_INBOUND : SECPKG_CRED_OUTBOUND, nullptr,
	    &peer->authData, nullptr, nullptr, &peer->cred, &expiry);
	if (status != SEC_E_OK)
	{
		(void)fprintf(stderr, "AcquireCredentialsHandle(%s) failed: %s\n",
		              server ? "server" : "client", GetSecurityStatusString(status));
		return FALSE;
	}
	peer->haveCred = TRUE;
	return TRUE;
}

/* Wrap one message on one side and unwrap it on the other, then check that a second,
 * modified message is rejected. A context that reported success without session keys
 * fails here. The genuine message goes first because NTLM sealing is a stream cipher
 * whose state a rejected message would consume. */
WINPR_ATTR_NODISCARD
static BOOL wrap_message(const SecurityFunctionTableA* table, Peer* sender, ULONG seq, BYTE* data,
                         ULONG dataLen, BYTE* trailer, ULONG* trailerLen)
{
	SecBuffer buffers[2] = { { *trailerLen, SECBUFFER_TOKEN, trailer },
		                     { dataLen, SECBUFFER_DATA, data } };
	SecBufferDesc desc = { SECBUFFER_VERSION, 2, buffers };
	const SECURITY_STATUS status = table->EncryptMessage(&sender->ctx, 0, &desc, seq);
	if (status != SEC_E_OK)
	{
		(void)fprintf(stderr, "EncryptMessage failed: %s\n", GetSecurityStatusString(status));
		return FALSE;
	}
	*trailerLen = buffers[0].cbBuffer;
	return TRUE;
}

WINPR_ATTR_NODISCARD
static SECURITY_STATUS unwrap_message(const SecurityFunctionTableA* table, Peer* receiver,
                                      ULONG seq, BYTE* data, ULONG dataLen, BYTE* trailer,
                                      ULONG trailerLen)
{
	ULONG qop = 0;
	SecBuffer buffers[2] = { { trailerLen, SECBUFFER_TOKEN, trailer },
		                     { dataLen, SECBUFFER_DATA, data } };
	SecBufferDesc desc = { SECBUFFER_VERSION, 2, buffers };
	return table->DecryptMessage(&receiver->ctx, &desc, seq, &qop);
}

WINPR_ATTR_NODISCARD
static BOOL check_protection(const SecurityFunctionTableA* table, Peer* sender, Peer* receiver)
{
	SecPkgContext_Sizes sizes = WINPR_C_ARRAY_INIT;
	const BYTE plain[] = "negotiate loopback message";
	BYTE data[sizeof(plain)] = WINPR_C_ARRAY_INIT;
	BYTE trailer[256] = WINPR_C_ARRAY_INIT;

	if (table->QueryContextAttributesA(&sender->ctx, SECPKG_ATTR_SIZES, &sizes) != SEC_E_OK)
		return FALSE;
	if (sizes.cbSecurityTrailer > sizeof(trailer))
		return FALSE;

	/* Genuine message */
	ULONG trailerLen = sizes.cbSecurityTrailer;
	memcpy(data, plain, sizeof(plain));
	if (!wrap_message(table, sender, 0, data, sizeof(data), trailer, &trailerLen))
		return FALSE;
	SECURITY_STATUS status =
	    unwrap_message(table, receiver, 0, data, sizeof(data), trailer, trailerLen);
	if (status != SEC_E_OK)
	{
		(void)fprintf(stderr, "DecryptMessage failed: %s\n", GetSecurityStatusString(status));
		return FALSE;
	}
	if (memcmp(data, plain, sizeof(plain)) != 0)
	{
		(void)fprintf(stderr, "DecryptMessage returned the wrong plaintext\n");
		return FALSE;
	}

	/* Modified message */
	trailerLen = sizes.cbSecurityTrailer;
	memcpy(data, plain, sizeof(plain));
	if (!wrap_message(table, sender, 1, data, sizeof(data), trailer, &trailerLen))
		return FALSE;
	data[0] ^= 0x01;
	status = unwrap_message(table, receiver, 1, data, sizeof(data), trailer, trailerLen);
	if (status == SEC_E_OK)
	{
		(void)fprintf(stderr, "DecryptMessage accepted a modified message\n");
		return FALSE;
	}
	return TRUE;
}

WINPR_ATTR_NODISCARD
static BOOL check_package(const SecurityFunctionTableA* table, Peer* peer, const char* expect,
                          const char* side)
{
	SecPkgContext_PackageInfoA info = WINPR_C_ARRAY_INIT;
	const SECURITY_STATUS status =
	    table->QueryContextAttributesA(&peer->ctx, SECPKG_ATTR_PACKAGE_INFO, &info);
	if ((status != SEC_E_OK) || !info.PackageInfo || !info.PackageInfo->Name)
	{
		(void)fprintf(stderr, "%s: SECPKG_ATTR_PACKAGE_INFO failed: %s\n", side,
		              GetSecurityStatusString(status));
		return FALSE;
	}
	const BOOL match = _stricmp(info.PackageInfo->Name, expect) == 0;
	(void)printf("  %s package: %s\n", side, info.PackageInfo->Name);
	if (!match)
		(void)fprintf(stderr, "%s negotiated %s, expected %s\n", side, info.PackageInfo->Name,
		              expect);
	(void)table->FreeContextBuffer(info.PackageInfo);
	return match;
}

WINPR_ATTR_NODISCARD
static BOOL run_case(const SecurityFunctionTableA* table, const LoopbackEnv* env,
                     const LoopbackCase* tc)
{
	Peer client = WINPR_C_ARRAY_INIT;
	Peer server = WINPR_C_ARRAY_INIT;
	PSecPkgInfoA info = nullptr;
	BYTE* c2s = nullptr;
	BYTE* s2c = nullptr;
	ULONG c2sLen = 0;
	ULONG s2cLen = 0;
	BOOL clientDone = FALSE;
	BOOL serverDone = FALSE;
	BOOL rc = FALSE;
	int round = 0;

	(void)printf("== %s\n", tc->name);

	if (table->QuerySecurityPackageInfoA("Negotiate", &info) != SEC_E_OK)
		return FALSE;
	const ULONG maxToken = info->cbMaxToken;
	(void)table->FreeContextBuffer(info);

	c2s = calloc(1, maxToken);
	s2c = calloc(1, maxToken);
	if (!c2s || !s2c)
		goto out;

	if (!peer_init(table, &client, env, tc->clientPackages, FALSE) ||
	    !peer_init(table, &server, env, tc->serverPackages, TRUE))
		goto out;

	for (round = 0; round < MAX_ROUNDS && !(clientDone && serverDone); round++)
	{
		if (!clientDone)
		{
			SecBuffer inBuf[1] = { { s2cLen, SECBUFFER_TOKEN, s2c } };
			SecBufferDesc inDesc = { SECBUFFER_VERSION, 1, inBuf };
			SecBuffer outBuf[1] = { { maxToken, SECBUFFER_TOKEN, c2s } };
			SecBufferDesc outDesc = { SECBUFFER_VERSION, 1, outBuf };
			ULONG attrs = 0;
			TimeStamp expiry = WINPR_C_ARRAY_INIT;

			if (client.haveCtx && s2cLen == 0)
			{
				(void)fprintf(stderr, "client is waiting but the server sent nothing\n");
				goto out;
			}

			const SECURITY_STATUS status = table->InitializeSecurityContextA(
			    &client.cred, client.haveCtx ? &client.ctx : nullptr, env->target, tc->clientReq, 0,
			    SECURITY_NATIVE_DREP, client.haveCtx ? &inDesc : nullptr, 0, &client.ctx, &outDesc,
			    &attrs, &expiry);
			(void)printf("  round %d client: %s, %" PRIu32 " bytes out\n", round,
			             GetSecurityStatusString(status), outBuf[0].cbBuffer);
			if (status != SEC_E_OK && status != SEC_I_CONTINUE_NEEDED)
				goto out;
			client.haveCtx = TRUE;
			clientDone = (status == SEC_E_OK);
			c2sLen = outBuf[0].cbBuffer;
			s2cLen = 0;
		}

		if (c2sLen > 0)
		{
			SecBuffer inBuf[1] = { { c2sLen, SECBUFFER_TOKEN, c2s } };
			SecBufferDesc inDesc = { SECBUFFER_VERSION, 1, inBuf };
			SecBuffer outBuf[1] = { { maxToken, SECBUFFER_TOKEN, s2c } };
			SecBufferDesc outDesc = { SECBUFFER_VERSION, 1, outBuf };
			ULONG attrs = 0;
			TimeStamp expiry = WINPR_C_ARRAY_INIT;

			if (serverDone)
			{
				(void)fprintf(stderr, "client sent a token after the server completed\n");
				goto out;
			}

			const SECURITY_STATUS status = table->AcceptSecurityContext(
			    &server.cred, server.haveCtx ? &server.ctx : nullptr, &inDesc,
			    ASC_REQ_MUTUAL_AUTH | ASC_REQ_CONFIDENTIALITY, SECURITY_NATIVE_DREP, &server.ctx,
			    &outDesc, &attrs, &expiry);
			(void)printf("  round %d server: %s, %" PRIu32 " bytes out\n", round,
			             GetSecurityStatusString(status), outBuf[0].cbBuffer);
			if (status != SEC_E_OK && status != SEC_I_CONTINUE_NEEDED)
				goto out;
			server.haveCtx = TRUE;
			serverDone = (status == SEC_E_OK);
			s2cLen = outBuf[0].cbBuffer;
			c2sLen = 0;

			if (clientDone && s2cLen > 0)
			{
				(void)fprintf(stderr, "server sent a token after the client completed\n");
				goto out;
			}
		}
		else if (!clientDone || !serverDone)
		{
			(void)fprintf(stderr, "exchange stalled\n");
			goto out;
		}
	}

	if (!clientDone || !serverDone)
	{
		(void)fprintf(stderr, "exchange did not complete in %d rounds\n", MAX_ROUNDS);
		goto out;
	}

	if (tc->expectSpnego && round < 2)
	{
		(void)fprintf(stderr, "exchange finished too early to have used SPNEGO\n");
		goto out;
	}

	if (!check_package(table, &client, tc->expectPackage, "client") ||
	    !check_package(table, &server, tc->expectPackage, "server"))
		goto out;

	if (!check_protection(table, &client, &server) || !check_protection(table, &server, &client))
		goto out;

	(void)printf("  ok after %d round(s)\n", round);
	rc = TRUE;
out:
	peer_free(table, &client);
	peer_free(table, &server);
	free(c2s);
	free(s2c);
	return rc;
}

WINPR_ATTR_NODISCARD
static BOOL write_sam_file(LoopbackEnv* env)
{
	BYTE ntHash[16] = WINPR_C_ARRAY_INIT;
	char hex[33] = WINPR_C_ARRAY_INIT;
	char name[64] = WINPR_C_ARRAY_INIT;

	if (!NTOWFv1A(env->password, (UINT32)strlen(env->password), ntHash))
		return FALSE;
	for (size_t i = 0; i < sizeof(ntHash); i++)
		(void)sprintf_s(&hex[i * 2], 3, "%02x", ntHash[i]);

	GUID uuid = WINPR_C_ARRAY_INIT;
	if (UuidCreate(&uuid) != RPC_S_OK)
		return FALSE;

	RPC_CSTR strguid = nullptr;
	RPC_STATUS rpcStatus = UuidToStringA(&uuid, &strguid);

	if (rpcStatus != RPC_S_OK)
		return FALSE;

	env->samFile = GetKnownSubPathV(KNOWN_PATH_TEMP, "TestNegotiateLoopback-%s.sam", strguid);
	RpcStringFreeA(&strguid);
	if (!env->samFile)
		return FALSE;

	FILE* fp = winpr_fopen(env->samFile, "w");
	if (!fp)
		return FALSE;
	/* NTLM receives the user without a realm when Kerberos hands over the identity,
	 * so add entries for both forms. */
	(void)fprintf(fp, "%s:%s::%s:::\n", env->user, env->domain ? env->domain : "", hex);
	(void)fprintf(fp, "%s:::%s:::\n", env->user, hex);
	(void)fclose(fp);
	return TRUE;
}

/* Returns buffer if the variable is set to a non-empty value that fits, nullptr otherwise.
 * GetEnvironmentVariable returns the required size (not 0) when the buffer is too small,
 * so a nonzero return alone does not mean the buffer was filled. */
WINPR_ATTR_NODISCARD
static char* get_env(const char* name, char* buffer, DWORD size)
{
	const DWORD rc = GetEnvironmentVariableX(name, buffer, size);
	if ((rc == 0) || (rc >= size) || (buffer[0] == '\0'))
	{
		buffer[0] = '\0';
		return nullptr;
	}
	return buffer;
}

int TestNegotiateLoopback(int argc, char* argv[])
{
	WINPR_UNUSED(argc);
	WINPR_UNUSED(argv);

	if (!winpr_InitializeSSL(WINPR_SSL_INIT_DEFAULT))
		return -1;

	const ULONG req = ISC_REQ_CONFIDENTIALITY | ISC_REQ_INTEGRITY | ISC_REQ_SEQUENCE_DETECT;
	/* "u2u" is its own package-list entry, so "!kerberos" alone leaves user-to-user enabled */
	const LoopbackCase cases[] = {
		{ "Direct NTLM", FALSE, "!kerberos,!u2u", "!kerberos,!u2u", req | ISC_REQ_MUTUAL_AUTH,
		  FALSE, "NTLM" },
		{ "SPNEGO Kerberos with mutual auth", TRUE, "!u2u", "!u2u,!ntlm", req | ISC_REQ_MUTUAL_AUTH,
		  FALSE, "Kerberos" },
		{ "SPNEGO Kerberos without mutual auth", TRUE, "!u2u", "!u2u,!ntlm", req, FALSE,
		  "Kerberos" },
		{ "SPNEGO Kerberos, both sides offer NTLM", TRUE, "!u2u", "!u2u", req | ISC_REQ_MUTUAL_AUTH,
		  FALSE, "Kerberos" },
		{ "SPNEGO Kerberos user-to-user", TRUE, nullptr, nullptr, req | ISC_REQ_MUTUAL_AUTH, TRUE,
		  "Kerberos" },
		{ "SPNEGO NTLM chosen by a server without Kerberos (mechListMIC)", TRUE, "!u2u",
		  "!kerberos,!u2u", req | ISC_REQ_MUTUAL_AUTH, TRUE, "NTLM" },
	};

	LoopbackEnv env = WINPR_C_ARRAY_INIT;
	char user[512] = WINPR_C_ARRAY_INIT;
	char domain[512] = WINPR_C_ARRAY_INIT;
	char pwd[512] = WINPR_C_ARRAY_INIT;
	char keytab[512] = WINPR_C_ARRAY_INIT;
	char target[512] = WINPR_C_ARRAY_INIT;

	char* envUser = get_env("WINPR_TEST_KRB5_USER", user, sizeof(user));
	char* envDomain = get_env("WINPR_TEST_KRB5_DOMAIN", domain, sizeof(domain));
	char* envPassword = get_env("WINPR_TEST_KRB5_PASSWORD", pwd, sizeof(pwd));
	char* envTarget = get_env("WINPR_TEST_KRB5_TARGET", target, sizeof(target));

	/* The Kerberos cases need the whole realm description, a partial one is not enough */
	const BOOL haveRealm = envUser && envDomain && envPassword && envTarget;

	env.user = envUser ? envUser : "TestUser";
	env.domain = envDomain ? envDomain : "TESTDOMAIN";
	env.password = envPassword ? envPassword : "TestPassword1!";
	env.target = envTarget ? envTarget : "TERMSRV/localhost";
	env.keytab = get_env("WINPR_TEST_KRB5_KEYTAB", keytab, sizeof(keytab));

#if defined(TEST_SSPI_WITH_KRB5)
	const BOOL haveKerberos = TRUE;
#else
	const BOOL haveKerberos = FALSE;
#endif

	if (!write_sam_file(&env))
		return -1;

	const SecurityFunctionTableA* table = InitSecurityInterfaceExA(0);
	if (!table)
		return -1;

	int failed = 0;
	for (size_t i = 0; i < ARRAYSIZE(cases); i++)
	{
		if (cases[i].kerberos && !haveKerberos)
		{
			(void)printf("== %s: skipped, WinPR was built without Kerberos\n", cases[i].name);
			continue;
		}
		if (cases[i].kerberos && !haveRealm)
		{
			(void)printf("== %s: skipped, no Kerberos test realm configured\n", cases[i].name);
			continue;
		}
		if (!run_case(table, &env, &cases[i]))
		{
			(void)printf("  FAILED\n");
			failed++;
		}
	}

	(void)winpr_DeleteFile(env.samFile);
	free(env.samFile);
	return failed ? -1 : 0;
}
