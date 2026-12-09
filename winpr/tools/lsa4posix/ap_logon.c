/**
 * WinPR: Windows Portable Runtime
 * lsa4posix: the daemon's own credentials (LSA4POSIX authentication package)
 *
 * lsa4posix-cli logs on through this package: the daemon gets a forwardable TGT into a Kerberos
 * credential cache of its own, separate from the user's default cache, and keeps the NT hash of
 * the password in memory for the NTLM supplemental credential. CredSSP credentials without a
 * password then use that cache, see ap_tsssp.c.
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
#include <winpr/cast.h>
#include <winpr/string.h>
#include <winpr/wlog.h>
#include <winpr/stream.h>
#include <winpr/crypto.h>

#include <errno.h>
#include <pthread.h>

#include <krb5.h>

#include "ap_logon.h"
#include "logon_msg.h"
#include "lsa4posix.h"

#define TAG LSA4POSIX_TAG

/* how long, in seconds, a TGT must still be valid to be used */
#define TGT_MIN_LIFETIME 60

#ifndef STATUS_LOGON_FAILURE
#define STATUS_LOGON_FAILURE ((NTSTATUS)0xC000006DL)
#endif

static pthread_mutex_t g_logonLock = PTHREAD_MUTEX_INITIALIZER;
static char* g_ccacheName = nullptr;
/* The NT hash of the last logon and the principal it belongs to. Kept in memory only. */
static char* g_principal = nullptr;
static BYTE g_owf[16] = WINPR_C_ARRAY_INIT;
static BOOL g_haveOwf = FALSE;

/* g_logonLock must be held. */
static void forget_secret(void)
{
	SecureZeroMemory(g_owf, sizeof(g_owf));
	g_haveOwf = FALSE;
	free(g_principal);
	g_principal = nullptr;
}

BOOL ap_logon_init(const char* ccacheName)
{
	if (!ccacheName)
		return FALSE;
	char* name = _strdup(ccacheName);
	if (!name)
		return FALSE;
	pthread_mutex_lock(&g_logonLock);
	free(g_ccacheName);
	g_ccacheName = name;
	pthread_mutex_unlock(&g_logonLock);
	return TRUE;
}

void ap_logon_uninit(void)
{
	pthread_mutex_lock(&g_logonLock);
	forget_secret();
	free(g_ccacheName);
	g_ccacheName = nullptr;
	pthread_mutex_unlock(&g_logonLock);
}

const char* ap_logon_ccache_name(void)
{
	/* set once at startup, before any connection is served */
	return g_ccacheName;
}

/* A malloc'd copy of a principal's name, or nullptr. */
WINPR_ATTR_MALLOC(free, 1)
static char* unparse(krb5_context ctx, krb5_const_principal principal)
{
	char* name = nullptr;
	if (krb5_unparse_name(ctx, principal, &name) != 0)
		return nullptr;
	char* copy = _strdup(name);
	krb5_free_unparsed_name(ctx, name);
	return copy;
}

/* The principal of the daemon's cache and its TGT, when the cache holds one that is valid for at
 * least TGT_MIN_LIFETIME seconds. On success the caller frees *principal and the TGT. */
WINPR_ATTR_NODISCARD
static krb5_error_code cache_tgt(krb5_context ctx, char** principal, krb5_creds* tgt)
{
	*principal = nullptr;
	if (!g_ccacheName)
		return KRB5_CC_NOTFOUND;

	krb5_ccache cc = nullptr;
	krb5_principal client = nullptr;
	krb5_creds match = WINPR_C_ARRAY_INIT;
	krb5_error_code rv = krb5_cc_resolve(ctx, g_ccacheName, &cc);
	if (rv == 0)
		rv = krb5_cc_get_principal(ctx, cc, &client);
	if (rv == 0)
		rv = krb5_build_principal_ext(ctx, &match.server, client->realm.length, client->realm.data,
		                              KRB5_TGS_NAME_SIZE, KRB5_TGS_NAME, client->realm.length,
		                              client->realm.data, 0);
	if (rv == 0)
	{
		match.client = client;
		rv = krb5_timeofday(ctx, &match.times.endtime);
		match.times.endtime += TGT_MIN_LIFETIME;
	}
	if (rv == 0)
		rv = krb5_cc_retrieve_cred(ctx, cc, KRB5_TC_MATCH_TIMES, &match, tgt);
	if (rv == 0)
	{
		*principal = unparse(ctx, client);
		if (!*principal)
		{
			krb5_free_cred_contents(ctx, tgt);
			rv = ENOMEM;
		}
	}

	krb5_free_principal(ctx, match.server);
	krb5_free_principal(ctx, client);
	if (cc)
		krb5_cc_close(ctx, cc);
	return rv;
}

/* Whether the principal name@REALM is the user of a credential: the same user (or user
 * principal name), and the realm as the domain when one is given. An empty user matches. */
WINPR_ATTR_NODISCARD
static BOOL principal_matches(const char* principal, const char* user, const char* domain)
{
	if (!user || (*user == '\0'))
		return TRUE;
	if (strchr(user, '@'))
		return _stricmp(user, principal) == 0;

	const char* at = strrchr(principal, '@');
	if (!at)
		return FALSE;
	const size_t nameLen = WINPR_ASSERTING_INT_CAST(size_t, at - principal);
	if ((strlen(user) != nameLen) || (_strnicmp(user, principal, nameLen) != 0))
		return FALSE;
	return !domain || (*domain == '\0') || (_stricmp(domain, &at[1]) == 0);
}

BOOL ap_logon_select(const WCHAR* user, size_t userChars, const WCHAR* domain, size_t domainChars,
                     BYTE owf[16], BOOL* haveOwf)
{
	*haveOwf = FALSE;

	char* u = (user && userChars) ? ConvertWCharNToUtf8Alloc(user, userChars, nullptr) : nullptr;
	char* d =
	    (domain && domainChars) ? ConvertWCharNToUtf8Alloc(domain, domainChars, nullptr) : nullptr;
	if ((userChars && !u) || (domainChars && !d))
	{
		free(u);
		free(d);
		return FALSE;
	}

	BOOL use = FALSE;
	krb5_context ctx = nullptr;
	if (krb5_init_context(&ctx) == 0)
	{
		char* principal = nullptr;
		krb5_creds tgt = WINPR_C_ARRAY_INIT;
		if (cache_tgt(ctx, &principal, &tgt) == 0)
		{
			use = principal_matches(principal, u, d);
			krb5_free_cred_contents(ctx, &tgt);
		}

		if (use)
		{
			pthread_mutex_lock(&g_logonLock);
			if (g_haveOwf && g_principal && (strcmp(g_principal, principal) == 0))
			{
				memcpy(owf, g_owf, sizeof(g_owf));
				*haveOwf = TRUE;
			}
			pthread_mutex_unlock(&g_logonLock);
		}
		free(principal);
		krb5_free_context(ctx);
	}

	free(u);
	free(d);
	return use;
}

/* A string of the request: UINT16 byte count, then the bytes. Returns a NUL-terminated copy. */
WINPR_ATTR_NODISCARD
static BOOL read_string(wStream* s, char** out, size_t* outLen)
{
	*out = nullptr;
	if (!Stream_CheckAndLogRequiredLength(TAG, s, 2))
		return FALSE;
	UINT16 len = 0;
	Stream_Read_UINT16(s, len);
	if ((len > LSA4POSIX_MAX_STRING) || !Stream_CheckAndLogRequiredLength(TAG, s, len))
		return FALSE;
	char* str = (char*)calloc(1ull + len, 1);
	if (!str)
		return FALSE;
	Stream_Read(s, str, len);
	if (strnlen(str, len) != len) /* no embedded NUL */
	{
		SecureZeroMemory(str, len);
		free(str);
		return FALSE;
	}
	*out = str;
	if (outLen)
		*outLen = len;
	return TRUE;
}

WINPR_ATTR_NODISCARD
static BOOL write_string(wStream* s, const char* str)
{
	const size_t len = str ? strnlen(str, LSA4POSIX_MAX_STRING) : 0;
	if (!Stream_EnsureRemainingCapacity(s, 2 + len))
		return FALSE;
	Stream_Write_UINT16(s, (UINT16)len);
	Stream_Write(s, str, len);
	return TRUE;
}

/* Hand the reply buffer to the caller. */
WINPR_ATTR_NODISCARD
static BOOL finish_reply(wStream* s, BYTE** ret, UINT32* retLen)
{
	const size_t len = Stream_GetPosition(s);
	if (len > UINT32_MAX)
	{
		Stream_Free(s, TRUE);
		return FALSE;
	}
	*ret = Stream_Buffer(s);
	*retLen = (UINT32)len;
	Stream_Free(s, FALSE); /* the caller takes ownership of the buffer */
	return TRUE;
}

/* A malloc'd copy of the message of a krb5 error code. */
WINPR_ATTR_MALLOC(free, 1)
static char* krb_error_text(krb5_context ctx, krb5_error_code code)
{
	const char* msg = krb5_get_error_message(ctx, code);
	char* copy = _strdup(msg ? msg : "unknown error");
	krb5_free_error_message(ctx, msg);
	return copy;
}

/* The NT hash of a UTF-8 password: MD4 over its UTF-16LE form. */
WINPR_ATTR_NODISCARD
static BOOL nt_hash(const char* password, BYTE owf[16])
{
	size_t chars = 0;
	WCHAR* pw = ConvertUtf8ToWCharAlloc(password, &chars);
	if (!pw)
		return FALSE;
	const BOOL rc = winpr_Digest(WINPR_MD_MD4, pw, chars * sizeof(WCHAR), owf, 16);
	SecureZeroMemory(pw, chars * sizeof(WCHAR));
	free(pw);
	return rc;
}

/* Get a forwardable TGT for principal and store it in the daemon's cache, replacing what was
 * there; keep the NT hash of the password. */
WINPR_ATTR_NODISCARD
static krb5_error_code logon(krb5_context ctx, const char* principalName, const char* password,
                             char** loggedOn)
{
	*loggedOn = nullptr;
	krb5_principal principal = nullptr;
	krb5_get_init_creds_opt* opt = nullptr;
	krb5_creds creds = WINPR_C_ARRAY_INIT;
	BOOL haveCreds = FALSE;
	krb5_ccache cc = nullptr;

	krb5_error_code rv = krb5_parse_name(ctx, principalName, &principal);
	if (rv == 0)
		rv = krb5_get_init_creds_opt_alloc(ctx, &opt);
	if (rv == 0)
	{
		/* Remote Credential Guard forwards the TGT, so ask for a forwardable one */
		krb5_get_init_creds_opt_set_forwardable(opt, 1);
		rv = krb5_get_init_creds_password(ctx, &creds, principal, password, nullptr, nullptr, 0,
		                                  nullptr, opt);
		haveCreds = (rv == 0);
	}

	/* Only replace the cache once the new TGT is there. */
	if (rv == 0)
		rv = krb5_cc_resolve(ctx, g_ccacheName, &cc);
	if (rv == 0)
		rv = krb5_cc_initialize(ctx, cc, creds.client);
	if (rv == 0)
		rv = krb5_cc_store_cred(ctx, cc, &creds);
	if (rv == 0)
	{
		*loggedOn = unparse(ctx, creds.client);
		if (!*loggedOn)
			rv = ENOMEM;
	}

	if (rv == 0)
	{
		BYTE owf[16] = WINPR_C_ARRAY_INIT;
		const BOOL haveOwf = nt_hash(password, owf);
		if (!haveOwf)
			WLog_WARN(TAG, "logon: no NT hash, NTLM will not be forwarded");

		char* copy = _strdup(*loggedOn);
		pthread_mutex_lock(&g_logonLock);
		forget_secret();
		if (copy && haveOwf)
		{
			g_principal = copy;
			copy = nullptr;
			memcpy(g_owf, owf, sizeof(g_owf));
			g_haveOwf = TRUE;
		}
		pthread_mutex_unlock(&g_logonLock);
		free(copy);
		SecureZeroMemory(owf, sizeof(owf));
	}

	if (cc)
		krb5_cc_close(ctx, cc);
	if (haveCreds)
		krb5_free_cred_contents(ctx, &creds);
	if (opt)
		krb5_get_init_creds_opt_free(ctx, opt);
	krb5_free_principal(ctx, principal);
	return rv;
}

WINPR_ATTR_NODISCARD
static BOOL handle_logon(krb5_context ctx, wStream* s, NTSTATUS* protocolStatus, wStream* reply)
{
	char* principal = nullptr;
	char* password = nullptr;
	size_t passwordLen = 0;
	if (!read_string(s, &principal, nullptr) || !read_string(s, &password, &passwordLen))
	{
		free(principal);
		*protocolStatus = STATUS_INVALID_PARAMETER;
		return TRUE;
	}

	char* loggedOn = nullptr;
	const krb5_error_code rv = logon(ctx, principal, password, &loggedOn);
	SecureZeroMemory(password, passwordLen);
	free(password);

	char* msg = nullptr;
	if (rv == 0)
		WLog_INFO(TAG, "logon: a TGT for %s is in the daemon's cache", loggedOn);
	else
	{
		msg = krb_error_text(ctx, rv);
		WLog_WARN(TAG, "logon of %s failed: %s", principal, msg ? msg : "");
	}
	free(principal);
	free(loggedOn);

	*protocolStatus = (rv == 0) ? STATUS_SUCCESS : STATUS_LOGON_FAILURE;
	BOOL ok = Stream_EnsureRemainingCapacity(reply, 4);
	if (ok)
	{
		Stream_Write_UINT32(reply, (UINT32)rv);
		ok = write_string(reply, msg);
	}
	free(msg);
	return ok;
}

WINPR_ATTR_NODISCARD
static BOOL handle_status(krb5_context ctx, NTSTATUS* protocolStatus, wStream* reply)
{
	char* principal = nullptr;
	krb5_creds tgt = WINPR_C_ARRAY_INIT;
	const krb5_error_code rv = cache_tgt(ctx, &principal, &tgt);

	UINT64 endtime = 0;
	UINT32 flags = 0;
	if (rv == 0)
	{
		endtime = (UINT32)tgt.times.endtime;
		if (tgt.ticket_flags & TKT_FLG_FORWARDABLE)
			flags |= LSA4POSIX_STATUS_FORWARDABLE;
		pthread_mutex_lock(&g_logonLock);
		if (g_haveOwf && g_principal && (strcmp(g_principal, principal) == 0))
			flags |= LSA4POSIX_STATUS_NT_HASH;
		pthread_mutex_unlock(&g_logonLock);
		krb5_free_cred_contents(ctx, &tgt);
	}

	*protocolStatus = STATUS_SUCCESS;
	BOOL ok = Stream_EnsureRemainingCapacity(reply, 4);
	if (ok)
	{
		Stream_Write_UINT32(reply, (UINT32)rv);
		ok = write_string(reply, g_ccacheName) && write_string(reply, principal) &&
		     Stream_EnsureRemainingCapacity(reply, 12);
	}
	if (ok)
	{
		Stream_Write_UINT64(reply, endtime);
		Stream_Write_UINT32(reply, flags);
	}
	free(principal);
	return ok;
}

WINPR_ATTR_NODISCARD
static BOOL handle_logoff(krb5_context ctx, NTSTATUS* protocolStatus)
{
	krb5_ccache cc = nullptr;
	if (g_ccacheName && (krb5_cc_resolve(ctx, g_ccacheName, &cc) == 0))
	{
		/* a cache that does not exist is already logged off */
		if (krb5_cc_destroy(ctx, cc) == 0)
			WLog_INFO(TAG, "logoff: the daemon's cache is destroyed");
	}

	pthread_mutex_lock(&g_logonLock);
	forget_secret();
	pthread_mutex_unlock(&g_logonLock);
	*protocolStatus = STATUS_SUCCESS;
	return TRUE;
}

BOOL ap_logon_call_package(const BYTE* submit, UINT32 submitLen, NTSTATUS* protocolStatus,
                           BYTE** ret, UINT32* retLen)
{
	*ret = nullptr;
	*retLen = 0;
	*protocolStatus = STATUS_INVALID_PARAMETER;

	wStream sbuffer = WINPR_C_ARRAY_INIT;
	wStream* s = Stream_StaticConstInit(&sbuffer, submit, submitLen);
	if (!Stream_CheckAndLogRequiredLength(TAG, s, 4))
		return TRUE;
	UINT32 type = 0;
	Stream_Read_UINT32(s, type);

	krb5_context ctx = nullptr;
	if (krb5_init_context(&ctx) != 0)
	{
		*protocolStatus = STATUS_INTERNAL_ERROR;
		return FALSE;
	}
	wStream* reply = Stream_New(nullptr, 64);
	if (!reply)
	{
		krb5_free_context(ctx);
		*protocolStatus = STATUS_NO_MEMORY;
		return FALSE;
	}

	BOOL ok = TRUE;
	switch (type)
	{
		case LSA4POSIX_MSG_LOGON:
			ok = handle_logon(ctx, s, protocolStatus, reply);
			break;
		case LSA4POSIX_MSG_STATUS:
			ok = handle_status(ctx, protocolStatus, reply);
			break;
		case LSA4POSIX_MSG_LOGOFF:
			ok = handle_logoff(ctx, protocolStatus);
			break;
		default:
			WLog_WARN(TAG, "LSA4POSIX: unknown message type %" PRIu32, type);
			*protocolStatus = STATUS_INVALID_PARAMETER;
			break;
	}
	krb5_free_context(ctx);

	if (!ok)
	{
		Stream_Free(reply, TRUE);
		*protocolStatus = STATUS_NO_MEMORY;
		return FALSE;
	}
	if (Stream_GetPosition(reply) == 0)
	{
		Stream_Free(reply, TRUE);
		return TRUE;
	}
	return finish_reply(reply, ret, retLen);
}
