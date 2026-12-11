/**
 * WinPR: Windows Portable Runtime
 * lsa4posix: TSSSP authentication package servicing
 *
 * Runs the CredSSP exchange on a client's behalf: the daemon owns the CredSSP
 * credential and context; the client proxies AcquireCredentialsHandle /
 * InitializeSecurityContext over the SSPI wire messages.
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

#include <winpr/crt.h>
#include <winpr/wlog.h>
#include <winpr/nt.h>
#include <winpr/sspi.h>
#include <winpr/credssp.h>
#include <winpr/stream.h>
#include <winpr/endian.h>

#include <pthread.h>

#include <krb5.h>
#include <rdpear-common/rdpear_kerb.h>

#include "ap_tsssp.h"
#include "ap_logon.h"
#include "lsa4posix.h"

#define TAG LSA4POSIX_TAG

#define AP_TSSSP_MAX_CREDS 16
#define AP_TSSSP_MAX_CTX 16

typedef struct
{
	BOOL used;
	UINT64 id;
	UINT64 owner; /* connection that owns this entry; only the owner frees it */
	CredHandle cred;
	/* identity backing store, kept alive for the credential's lifetime */
	WCHAR* user;
	WCHAR* domain;
	WCHAR* password;
	SEC_WINNT_AUTH_IDENTITY_W identity;
	/* the identity naming the daemon's own cache, when the credential uses it */
	SEC_WINNT_AUTH_IDENTITY_WINPR_V2 ownCacheIdentity;
	SEC_WINPR_KERBEROS_SETTINGS_V2* krbSettings;
	CREDSSP_CRED_EX credEx;
} ApCred;

typedef struct
{
	BOOL used;
	UINT64 id;
	UINT64 owner;
	UINT64 credId;
	CtxtHandle ctx;
	BOOL haveCtx;
} ApCtx;

/* The credential and context tables are process-global so that a later same-uid connection (for
 * example the AuthRedirection channel servicing a redirected call) can reach a context created on
 * the connection that authenticated. Entries are tagged with their owning connection and freed
 * when that connection closes. The peer uid is already checked when the connection is accepted. */
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static PSecurityFunctionTableW g_table = nullptr;
static UINT64 g_nextId = 1;
static UINT64 g_nextOwner = 1;
static ApCred g_creds[AP_TSSSP_MAX_CREDS];
static ApCtx g_ctxs[AP_TSSSP_MAX_CTX];

struct ap_tsssp_state
{
	UINT64 owner;
};

ApTssspState* ap_tsssp_new(void)
{
	ApTssspState* state = (ApTssspState*)calloc(1, sizeof(ApTssspState));
	if (!state)
		return nullptr;
	pthread_mutex_lock(&g_lock);
	if (!g_table)
		g_table = InitSecurityInterfaceExW(SSPI_INTERFACE_WINPR);
	state->owner = g_nextOwner++;
	pthread_mutex_unlock(&g_lock);
	return state;
}

/* g_lock must be held. */
static void ap_cred_clear(ApCred* c)
{
	if (c->used && g_table && g_table->FreeCredentialsHandle)
		(void)g_table->FreeCredentialsHandle(&c->cred);
	free(c->user);
	free(c->domain);
	if (c->password)
		SecureZeroMemory(c->password, (c->identity.PasswordLength + 1) * sizeof(WCHAR));
	free(c->password);
	sspi_FreeSecKerberosSettings(c->krbSettings);
	memset(c, 0, sizeof(*c));
}

/* g_lock must be held. Point the credential at the daemon's own credential cache. */
WINPR_ATTR_NODISCARD
static BOOL ap_cred_use_own_cache(ApCred* c)
{
	c->krbSettings = sspi_AllocSecKerberosSettings();
	if (!c->krbSettings ||
	    !sspi_CloneSecSettingsString(&c->krbSettings->cache, ap_logon_ccache_name()))
		return FALSE;

	/* No user or domain: ap_logon_select already matched them to the principal of the cache,
	 * which the Kerberos package then takes from the cache. Given a user, it would look the
	 * principal up by an exact, case-sensitive name and, when that differs only in case,
	 * reinitialize the cache. */
	SEC_WINNT_AUTH_IDENTITY_EXW* ex = &c->ownCacheIdentity.identity;
	ex->Version = SEC_WINNT_AUTH_IDENTITY_VERSION;
	ex->Length = sizeof(*ex);
	ex->Flags = SEC_WINNT_AUTH_IDENTITY_UNICODE | SEC_WINNT_AUTH_IDENTITY_EXTENDED_v2;
	c->ownCacheIdentity.version = SEC_WINNT_AUTH_IDENTITY_WINPR_V2_REVISION_1;
	c->ownCacheIdentity.kerberosSettingsV2 = c->krbSettings;
	return TRUE;
}

/* g_lock must be held. */
static void ap_ctx_clear(ApCtx* c)
{
	if (c->used && c->haveCtx && g_table && g_table->DeleteSecurityContext)
		(void)g_table->DeleteSecurityContext(&c->ctx);
	memset(c, 0, sizeof(*c));
}

void ap_tsssp_free(ApTssspState* state)
{
	if (!state)
		return;
	pthread_mutex_lock(&g_lock);
	for (size_t i = 0; i < AP_TSSSP_MAX_CTX; i++)
		if (g_ctxs[i].used && (g_ctxs[i].owner == state->owner))
			ap_ctx_clear(&g_ctxs[i]);
	for (size_t i = 0; i < AP_TSSSP_MAX_CREDS; i++)
		if (g_creds[i].used && (g_creds[i].owner == state->owner))
			ap_cred_clear(&g_creds[i]);
	pthread_mutex_unlock(&g_lock);
	free(state);
}

/* g_lock must be held. */
WINPR_ATTR_NODISCARD
static ApCred* ap_cred_find(UINT64 id)
{
	for (size_t i = 0; i < AP_TSSSP_MAX_CREDS; i++)
		if (g_creds[i].used && (g_creds[i].id == id))
			return &g_creds[i];
	return nullptr;
}

/* g_lock must be held. */
WINPR_ATTR_NODISCARD
static ApCred* ap_cred_alloc(void)
{
	for (size_t i = 0; i < AP_TSSSP_MAX_CREDS; i++)
		if (!g_creds[i].used)
			return &g_creds[i];
	return nullptr;
}

/* g_lock must be held. */
WINPR_ATTR_NODISCARD
static ApCtx* ap_ctx_find(UINT64 id)
{
	for (size_t i = 0; i < AP_TSSSP_MAX_CTX; i++)
		if (g_ctxs[i].used && (g_ctxs[i].id == id))
			return &g_ctxs[i];
	return nullptr;
}

/* g_lock must be held. */
WINPR_ATTR_NODISCARD
static ApCtx* ap_ctx_alloc(void)
{
	for (size_t i = 0; i < AP_TSSSP_MAX_CTX; i++)
		if (!g_ctxs[i].used)
			return &g_ctxs[i];
	return nullptr;
}

/* Read a UTF-16 string blob into a NUL-terminated WCHAR buffer; *outChars excludes the NUL. */
WINPR_ATTR_NODISCARD
static BOOL read_wstring(LsaProtoReader* r, WCHAR** out, ULONG* outChars)
{
	BYTE* data = nullptr;
	UINT32 len = 0;
	if (!lsa_proto_read_blob(r, &data, &len))
		return FALSE;
	const UINT32 chars = len / sizeof(WCHAR);
	WCHAR* buf = (WCHAR*)calloc(chars + 1, sizeof(WCHAR));
	if (!buf)
	{
		free(data);
		return FALSE;
	}
	if (len)
		memcpy(buf, data, chars * sizeof(WCHAR));
	free(data);
	*out = buf;
	*outChars = chars;
	return TRUE;
}

BOOL ap_tsssp_acquire(ApTssspState* state, LsaProtoReader* r, LsaProtoWriter* w)
{
	/* WinPR keeps WCHAR strings in UTF-16LE whatever the byte order */
	WCHAR credsspName[] = { winpr_wchar_ToLE('C'), winpr_wchar_ToLE('R'), winpr_wchar_ToLE('E'),
		                    winpr_wchar_ToLE('D'), winpr_wchar_ToLE('S'), winpr_wchar_ToLE('S'),
		                    winpr_wchar_ToLE('P'), winpr_wchar_ToLE('\0') };
	UINT32 flags = 0;
	UINT16 haveIdentity = 0;
	if (!lsa_proto_read_u32(r, &flags) || !lsa_proto_read_u16(r, &haveIdentity))
		return FALSE;

	NTSTATUS status = STATUS_SUCCESS;
	UINT64 credId = 0;

	pthread_mutex_lock(&g_lock);
	ApCred* c = ap_cred_alloc();
	if (!c)
		status = STATUS_INSUFFICIENT_RESOURCES;

	if (c)
	{
		c->owner = state->owner;
		ULONG ulen = 0;
		ULONG dlen = 0;
		ULONG plen = 0;
		if (haveIdentity)
		{
			if (!read_wstring(r, &c->user, &ulen) || !read_wstring(r, &c->domain, &dlen) ||
			    !read_wstring(r, &c->password, &plen))
			{
				ap_cred_clear(c);
				pthread_mutex_unlock(&g_lock);
				return FALSE;
			}
			c->identity.User = (UINT16*)c->user;
			c->identity.UserLength = ulen;
			c->identity.Domain = (UINT16*)c->domain;
			c->identity.DomainLength = dlen;
			c->identity.Password = (UINT16*)c->password;
			c->identity.PasswordLength = plen;
			c->identity.Flags = SEC_WINNT_AUTH_IDENTITY_UNICODE;
			WLog_DBG(TAG,
			         "credential: identity user=%" PRIu32 " domain=%" PRIu32 " chars, password %s",
			         (UINT32)ulen, (UINT32)dlen, (plen > 0) ? "present" : "absent");
		}

		c->credEx.Type = CredsspCredEx;
		c->credEx.Version = CREDSSP_CRED_EX_VERSION;
		c->credEx.Flags = flags;
		c->credEx.Cred.Type = CredsspSubmitBufferBothOld;
		c->credEx.Cred.pSpnegoCred = haveIdentity ? &c->identity : nullptr;

		/* Without a password, use the daemon's own credential cache when it holds a TGT for this
		 * user (lsa4posix-cli logon), with the NT hash of that logon for NTLM. Otherwise the
		 * user's default cache is used. */
		BYTE owf[16] = WINPR_C_ARRAY_INIT;
		BOOL haveOwf = FALSE;
		if ((plen == 0) && ap_logon_select(c->user, ulen, c->domain, dlen, owf, &haveOwf))
		{
			if (ap_cred_use_own_cache(c))
			{
				c->credEx.Cred.pSpnegoCred = &c->ownCacheIdentity;
				WLog_DBG(TAG, "credential: the daemon's cache%s",
				         haveOwf ? ", with the NT hash" : "");
			}
			else
			{
				status = STATUS_NO_MEMORY;
				haveOwf = FALSE;
			}
		}

		TimeStamp expiry = WINPR_C_ARRAY_INIT;
		if (status == STATUS_SUCCESS)
			status = g_table ? g_table->AcquireCredentialsHandleW(
			                       nullptr, credsspName, SECPKG_CRED_OUTBOUND, nullptr, &c->credEx,
			                       nullptr, nullptr, &c->cred, &expiry)
			                 : SEC_E_SECPKG_NOT_FOUND;
		if (status == SEC_E_OK)
		{
			c->used = TRUE;
			c->id = g_nextId++;
			credId = c->id;
			if (haveOwf)
			{
				const SECURITY_STATUS ost =
				    g_table->SetCredentialsAttributesW
				        ? g_table->SetCredentialsAttributesW(
				              &c->cred, SECPKG_CRED_ATTR_WINPR_NTLM_OWF, owf, sizeof(owf))
				        : SEC_E_UNSUPPORTED_FUNCTION;
				if (ost != SEC_E_OK)
					WLog_WARN(TAG, "the NT hash could not be set on the credential: 0x%08" PRIx32,
					          (UINT32)ost);
			}
		}
		else
		{
			WLog_ERR(TAG, "CredSSP AcquireCredentialsHandle failed: 0x%08" PRIx32, (UINT32)status);
			ap_cred_clear(c);
		}
		SecureZeroMemory(owf, sizeof(owf));
	}
	pthread_mutex_unlock(&g_lock);

	return lsa_proto_write_u32(w, (UINT32)status) && lsa_proto_write_u64(w, credId);
}

BOOL ap_tsssp_isc(ApTssspState* state, LsaProtoReader* r, LsaProtoWriter* w)
{
	UINT64 credId = 0;
	UINT64 ctxId = 0;
	UINT32 contextReq = 0;
	BYTE* target = nullptr;
	UINT32 targetLen = 0;
	BYTE* inToken = nullptr;
	UINT32 inLen = 0;
	BYTE* publicKey = nullptr;
	UINT32 pkLen = 0;

	if (!lsa_proto_read_u64(r, &credId) || !lsa_proto_read_u64(r, &ctxId) ||
	    !lsa_proto_read_u32(r, &contextReq) || !lsa_proto_read_blob(r, &target, &targetLen) ||
	    !lsa_proto_read_blob(r, &inToken, &inLen) || !lsa_proto_read_blob(r, &publicKey, &pkLen))
	{
		free(target);
		free(inToken);
		free(publicKey);
		return FALSE;
	}

	NTSTATUS status = SEC_E_INVALID_HANDLE;
	UINT64 outCtxId = 0;
	BYTE* outToken = nullptr;
	UINT32 outLen = 0;

	/* Rebuild the NUL-terminated UTF-16 target SPN from the blob the client sent. */
	WCHAR* targetName = nullptr;
	if (targetLen > 0)
	{
		const UINT32 chars = targetLen / sizeof(WCHAR);
		targetName = (WCHAR*)calloc(chars + 1, sizeof(WCHAR));
		if (targetName)
			memcpy(targetName, target, chars * sizeof(WCHAR));
	}

	pthread_mutex_lock(&g_lock);
	ApCred* cred = ap_cred_find(credId);
	ApCtx* ctx = ctxId ? ap_ctx_find(ctxId) : ap_ctx_alloc();
	if (cred && ctx && g_table)
	{
		SecBuffer inBuffers[3] = WINPR_C_ARRAY_INIT;
		inBuffers[0].BufferType = SECBUFFER_TOKEN;
		inBuffers[0].pvBuffer = inToken;
		inBuffers[0].cbBuffer = inLen;
		ULONG inCount = 1;
		if (pkLen > 0)
		{
			inBuffers[1].BufferType = SECBUFFER_READONLY | SECBUFFER_TOKEN;
			inBuffers[1].pvBuffer = publicKey;
			inBuffers[1].cbBuffer = pkLen;
			inCount = 2;
		}
		SecBufferDesc inDesc = { SECBUFFER_VERSION, inCount, inBuffers };

		SecBuffer outBuffer = { 0, SECBUFFER_TOKEN, nullptr };
		SecBufferDesc outDesc = { SECBUFFER_VERSION, 1, &outBuffer };
		ULONG attr = 0;
		TimeStamp expiry = WINPR_C_ARRAY_INIT;
		CtxtHandle* inCtx = ctx->haveCtx ? &ctx->ctx : nullptr;

		status = g_table->InitializeSecurityContextW(
		    &cred->cred, inCtx, targetName, contextReq | ISC_REQ_ALLOCATE_MEMORY, 0,
		    SECURITY_NATIVE_DREP, (inLen > 0) ? &inDesc : nullptr, 0, &ctx->ctx, &outDesc, &attr,
		    &expiry);

		if ((status == SEC_E_OK) || (status == SEC_I_CONTINUE_NEEDED))
		{
			if (!ctx->used)
			{
				ctx->used = TRUE;
				ctx->owner = state->owner;
				ctx->id = g_nextId++;
				ctx->credId = credId;
			}
			ctx->haveCtx = TRUE;
			outCtxId = ctx->id;
			if (outBuffer.cbBuffer && outBuffer.pvBuffer)
			{
				outToken = (BYTE*)malloc(outBuffer.cbBuffer);
				if (outToken)
				{
					memcpy(outToken, outBuffer.pvBuffer, outBuffer.cbBuffer);
					outLen = outBuffer.cbBuffer;
				}
			}
		}
		if (outBuffer.pvBuffer && g_table->FreeContextBuffer)
			(void)g_table->FreeContextBuffer(outBuffer.pvBuffer);
	}
	pthread_mutex_unlock(&g_lock);

	free(targetName);
	free(target);
	free(inToken);
	free(publicKey);

	const BOOL rc = lsa_proto_write_u32(w, (UINT32)status) && lsa_proto_write_u64(w, outCtxId) &&
	                lsa_proto_write_blob(w, outToken, outLen);
	free(outToken);
	return rc;
}

BOOL ap_tsssp_delete_ctx(ApTssspState* state, LsaProtoReader* r, LsaProtoWriter* w)
{
	UINT64 ctxId = 0;
	if (!lsa_proto_read_u64(r, &ctxId))
		return FALSE;
	pthread_mutex_lock(&g_lock);
	ApCtx* ctx = ap_ctx_find(ctxId);
	/* Only the owning connection may free a context. */
	if (ctx && (ctx->owner == state->owner))
		ap_ctx_clear(ctx);
	pthread_mutex_unlock(&g_lock);
	return lsa_proto_write_u32(w, STATUS_SUCCESS);
}

BOOL ap_tsssp_free_cred(ApTssspState* state, LsaProtoReader* r, LsaProtoWriter* w)
{
	UINT64 credId = 0;
	if (!lsa_proto_read_u64(r, &credId))
		return FALSE;
	pthread_mutex_lock(&g_lock);
	ApCred* cred = ap_cred_find(credId);
	if (cred && (cred->owner == state->owner))
		ap_cred_clear(cred);
	pthread_mutex_unlock(&g_lock);
	return lsa_proto_write_u32(w, STATUS_SUCCESS);
}

/* [MS-RDPEAR] TSRemoteGuardPacket: ProtocolMagic, Length, Version, Reserved, TsPkgContext. */
#define RDPEAR_PROTOCOL_MAGIC 0x4EACC3C8
#define RDPEAR_HEADER_LENGTH 24

BOOL ap_tsssp_call_package(const BYTE* submit, UINT32 submitLen, NTSTATUS* protocolStatus,
                           BYTE** ret, UINT32* retLen)
{
	*ret = nullptr;
	*retLen = 0;
	*protocolStatus = STATUS_NOT_IMPLEMENTED;

	wStream sbuffer = WINPR_C_ARRAY_INIT;
	wStream* s = Stream_StaticConstInit(&sbuffer, submit, submitLen);
	if (!Stream_CheckAndLogRequiredLength(TAG, s, RDPEAR_HEADER_LENGTH))
	{
		*protocolStatus = STATUS_INVALID_PARAMETER;
		return FALSE;
	}

	UINT32 magic = 0;
	UINT32 bodyLen = 0;
	UINT64 ctxId = 0;
	Stream_Read_UINT32(s, magic);   /* ProtocolMagic */
	Stream_Read_UINT32(s, bodyLen); /* Length */
	Stream_Seek(s, 8);              /* Version, Reserved */
	Stream_Read_UINT64(s, ctxId);   /* TsPkgContext */
	if ((magic != RDPEAR_PROTOCOL_MAGIC) || !Stream_CheckAndLogRequiredLength(TAG, s, bodyLen))
	{
		*protocolStatus = STATUS_INVALID_PARAMETER;
		return FALSE;
	}
	const BYTE* body = Stream_ConstPointer(s);

	pthread_mutex_lock(&g_lock);
	ApCtx* ctx = ap_ctx_find(ctxId);
	if (!ctx || !ctx->haveCtx || !g_table || !g_table->QueryContextAttributesW ||
	    !g_table->DecryptMessage)
	{
		pthread_mutex_unlock(&g_lock);
		WLog_ERR(TAG, "rdpear: no TSSSP context 0x%016" PRIx64, ctxId);
		*protocolStatus = STATUS_INVALID_HANDLE;
		return FALSE;
	}

	SecPkgContext_Sizes sizes = WINPR_C_ARRAY_INIT;
	if (g_table->QueryContextAttributesW(&ctx->ctx, SECPKG_ATTR_SIZES, &sizes) != SEC_E_OK)
	{
		pthread_mutex_unlock(&g_lock);
		*protocolStatus = STATUS_INTERNAL_ERROR;
		return FALSE;
	}

	/* The body is [signature (cbSecurityTrailer)][encrypted payload]. */
	if (bodyLen < sizes.cbSecurityTrailer)
	{
		pthread_mutex_unlock(&g_lock);
		*protocolStatus = STATUS_INVALID_PARAMETER;
		return FALSE;
	}
	const UINT32 dataLen = bodyLen - sizes.cbSecurityTrailer;
	BYTE* data = (BYTE*)malloc(dataLen ? dataLen : 1);
	if (!data)
	{
		pthread_mutex_unlock(&g_lock);
		*protocolStatus = STATUS_NO_MEMORY;
		return FALSE;
	}
	memcpy(data, &body[sizes.cbSecurityTrailer], dataLen);

	SecBuffer buffers[2] = WINPR_C_ARRAY_INIT;
	buffers[0].BufferType = SECBUFFER_TOKEN;
	buffers[0].pvBuffer = WINPR_CAST_CONST_PTR_AWAY(body, void*);
	buffers[0].cbBuffer = sizes.cbSecurityTrailer;
	buffers[1].BufferType = SECBUFFER_DATA;
	buffers[1].pvBuffer = data;
	buffers[1].cbBuffer = dataLen;
	SecBufferDesc desc = { SECBUFFER_VERSION, 2, buffers };
	ULONG qop = 0;
	const SECURITY_STATUS st = g_table->DecryptMessage(&ctx->ctx, &desc, 0, &qop);
	if (st != SEC_E_OK)
	{
		pthread_mutex_unlock(&g_lock);
		WLog_ERR(TAG, "rdpear DecryptMessage failed: 0x%08" PRIx32, (UINT32)st);
		free(data);
		*protocolStatus = STATUS_INTERNAL_ERROR;
		return FALSE;
	}

	/* Dispatch the redirected call to the krb5 handlers (the keys ride in the request, so a
	 * throwaway krb5 context suffices) and get the plaintext response payload. */
	krb5_context krb = nullptr;
	wStream* respPlain = nullptr;
	/* The forwarded NTLM sealing key (if any) lets the NTLM handlers open the redirected secrets.
	 */
	SecPkgContext_WinPrNtlmRGuardKey rguardKey = WINPR_C_ARRAY_INIT;
	const SECURITY_STATUS keyStatus =
	    g_table->QueryContextAttributesW(&ctx->ctx, SECPKG_ATTR_WINPR_NTLM_RGUARD_KEY, &rguardKey);
	if (keyStatus != SEC_E_OK)
	{
		/* A Kerberos-only session carries no NTLM key; only the NTLM calls need one. */
		rguardKey.KeyLength = 0;
	}
	if (krb5_init_context(&krb) == 0)
	{
		respPlain =
		    rdpear_kerb_service(krb, rguardKey.KeyLength ? rguardKey.Key : nullptr,
		                        rguardKey.KeyLength, buffers[1].pvBuffer, buffers[1].cbBuffer);
		krb5_free_context(krb);
	}
	SecureZeroMemory(&rguardKey, sizeof(rguardKey));
	free(data);
	if (!respPlain)
	{
		pthread_mutex_unlock(&g_lock);
		*protocolStatus = STATUS_INTERNAL_ERROR;
		return FALSE;
	}

	/* Encrypt the response with the same context ([signature][ciphertext]) and build the reply
	 * TSRemoteGuardPacket. The sequence number continues from the request, so keep the lock. */
	const ULONG plainLen = (ULONG)Stream_GetPosition(respPlain);
	BYTE* encBuf = (BYTE*)calloc(1, (size_t)plainLen + sizes.cbSecurityTrailer);
	BOOL built = FALSE;
	if (encBuf)
	{
		SecBuffer encBuffers[2] = WINPR_C_ARRAY_INIT;
		encBuffers[0].BufferType = SECBUFFER_TOKEN;
		encBuffers[0].pvBuffer = encBuf;
		encBuffers[0].cbBuffer = sizes.cbSecurityTrailer;
		encBuffers[1].BufferType = SECBUFFER_DATA;
		encBuffers[1].pvBuffer = encBuf + sizes.cbSecurityTrailer;
		encBuffers[1].cbBuffer = plainLen;
		memcpy(encBuffers[1].pvBuffer, Stream_Buffer(respPlain), plainLen);
		SecBufferDesc encDesc = { SECBUFFER_VERSION, 2, encBuffers };
		if (g_table->EncryptMessage &&
		    (g_table->EncryptMessage(&ctx->ctx, 0, &encDesc, 0) == SEC_E_OK))
		{
			/* The signature may be shorter than cbSecurityTrailer; pack the buffers contiguously.
			 */
			if (encBuffers[0].cbBuffer < sizes.cbSecurityTrailer)
				memmove(encBuf + encBuffers[0].cbBuffer, encBuffers[1].pvBuffer,
				        encBuffers[1].cbBuffer);
			const UINT32 wrappedLen = encBuffers[0].cbBuffer + encBuffers[1].cbBuffer;
			wStream* pkt = Stream_New(nullptr, (size_t)RDPEAR_HEADER_LENGTH + wrappedLen);
			if (pkt)
			{
				Stream_Write_UINT32(pkt, RDPEAR_PROTOCOL_MAGIC); /* ProtocolMagic */
				Stream_Write_UINT32(pkt, wrappedLen);            /* Length */
				Stream_Write_UINT32(pkt, 0);                     /* Version */
				Stream_Write_UINT32(pkt, 0);                     /* Reserved */
				Stream_Write_UINT64(pkt, 0); /* TsPkgContext (zero on the wire) */
				Stream_Write(pkt, encBuf, wrappedLen);
				*ret = Stream_Buffer(pkt);
				*retLen = RDPEAR_HEADER_LENGTH + wrappedLen;
				Stream_Free(pkt, FALSE); /* the caller takes ownership of the buffer */
				built = TRUE;
			}
		}
		free(encBuf);
	}
	pthread_mutex_unlock(&g_lock);
	Stream_Free(respPlain, TRUE);

	if (!built)
	{
		*protocolStatus = STATUS_INTERNAL_ERROR;
		return FALSE;
	}
	WLog_DBG(TAG, "rdpear serviced: response %" PRIu32 " bytes", *retLen);
	*protocolStatus = STATUS_SUCCESS;
	return TRUE;
}
