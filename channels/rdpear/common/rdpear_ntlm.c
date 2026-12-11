/**
 * FreeRDP: A Remote Desktop Protocol Implementation
 * [MS-RDPEAR] NTLM redirected-call computations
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
#include <winpr/assert.h>
#include <winpr/crypto.h>
#include <winpr/endian.h>
#include <winpr/stream.h>

#include <freerdp/channels/log.h>

#include "rdpear-common/rdpear_ntlm.h"

#define TAG CHANNELS_TAG("rdpear.ntlm")

/* Expand a 7-byte block into an 8-byte DES key (7 bits of key per byte + a (ignored) parity bit),
 * per [MS-NLMP] 6 / the classic LM/NTLM key schedule. */
static void des_key_from_7(const BYTE in[7], BYTE out[8])
{
	out[0] = (BYTE)(in[0] & 0xFE);
	out[1] = (BYTE)(((in[0] << 7) | (in[1] >> 1)) & 0xFE);
	out[2] = (BYTE)(((in[1] << 6) | (in[2] >> 2)) & 0xFE);
	out[3] = (BYTE)(((in[2] << 5) | (in[3] >> 3)) & 0xFE);
	out[4] = (BYTE)(((in[3] << 4) | (in[4] >> 4)) & 0xFE);
	out[5] = (BYTE)(((in[4] << 3) | (in[5] >> 5)) & 0xFE);
	out[6] = (BYTE)(((in[5] << 2) | (in[6] >> 6)) & 0xFE);
	out[7] = (BYTE)((in[6] << 1) & 0xFE);
}

/* DES-ECB encrypt an 8-byte block with a 7-byte key (expanded to 8).
 *
 * Single DES is in OpenSSL 3's legacy provider (often not loaded), so compute it as triple DES
 * with all three keys equal: EDE3(K,K,K) = E_K(D_K(E_K(x))) = E_K(x). DES-EDE3 is in the default
 * provider, matching how NTLM elsewhere avoids the legacy single-DES. */
WINPR_ATTR_NODISCARD
static BOOL desl_block(const BYTE key7[7], const BYTE data[8], BYTE out[8])
{
	BYTE key8[8] = WINPR_C_ARRAY_INIT;
	des_key_from_7(key7, key8);

	BYTE key24[24] = WINPR_C_ARRAY_INIT;
	memcpy(&key24[0], key8, 8);
	memcpy(&key24[8], key8, 8);
	memcpy(&key24[16], key8, 8);

	WINPR_CIPHER_CTX* ctx = winpr_Cipher_NewEx(WINPR_CIPHER_DES_EDE3_ECB, WINPR_ENCRYPT, key24,
	                                           sizeof(key24), nullptr, 0);
	if (!ctx)
		return FALSE;

	BOOL rc = FALSE;
	size_t olen = 8;
	if (winpr_Cipher_Update(ctx, data, 8, out, &olen))
		rc = (olen == 8);
	winpr_Cipher_Free(ctx);
	return rc;
}

/* DESL(K[16], D[8]) = DES(K[0:7],D) || DES(K[7:14],D) || DES(K[14:16]+5*0,D). */
WINPR_ATTR_NODISCARD
static BOOL desl(const BYTE key[RDPEAR_NTOWF_LENGTH], const BYTE data[8],
                 BYTE out[RDPEAR_NT_RESPONSE_LENGTH])
{
	BYTE k3[7] = WINPR_C_ARRAY_INIT;
	k3[0] = key[14];
	k3[1] = key[15];
	return desl_block(&key[0], data, &out[0]) && desl_block(&key[7], data, &out[8]) &&
	       desl_block(k3, data, &out[16]);
}

BOOL rdpear_ntowf_v1(const WCHAR* password, size_t passwordLen, BYTE out[RDPEAR_NTOWF_LENGTH])
{
	if (!password && (passwordLen != 0))
		return FALSE;
	if (passwordLen > INT_MAX / sizeof(WCHAR))
		return FALSE;
	return winpr_Digest(WINPR_MD_MD4, password, passwordLen * sizeof(WCHAR), out,
	                    RDPEAR_NTOWF_LENGTH);
}

BOOL rdpear_ntowf_v2(const BYTE ntowfv1[RDPEAR_NTOWF_LENGTH], const WCHAR* user, size_t userLen,
                     const WCHAR* domain, size_t domainLen, BYTE out[RDPEAR_NTOWF_LENGTH])
{
	BOOL rc = FALSE;
	WCHAR* buffer = nullptr;

	if (!ntowfv1 || (!user && (userLen != 0)) || (!domain && (domainLen != 0)))
		return FALSE;
	if ((userLen > (SIZE_MAX / sizeof(WCHAR)) - domainLen - 1))
		return FALSE;

	/* HMAC-MD5(NTOWFv1, ToUpper(user) || domain) as UTF-16LE */
	const size_t count = userLen + domainLen;
	buffer = (WCHAR*)calloc(count + 1, sizeof(WCHAR));
	if (!buffer)
		return FALSE;

	/* WinPR keeps WCHAR strings in UTF-16LE whatever the byte order; winpr_wchar_ToLE swaps on
	 * big-endian hosts, so it also reads such a character back */
	for (size_t i = 0; i < userLen; i++)
	{
		WCHAR c = winpr_wchar_ToLE(user[i]);
		if ((c >= 'a') && (c <= 'z'))
			c = (WCHAR)(c - 'a' + 'A');
		buffer[i] = winpr_wchar_ToLE(c);
	}
	if (domainLen > 0)
		memcpy(&buffer[userLen], domain, domainLen * sizeof(WCHAR));

	rc = winpr_HMAC(WINPR_MD_MD5, ntowfv1, RDPEAR_NTOWF_LENGTH, (const BYTE*)buffer,
	                count * sizeof(WCHAR), out, RDPEAR_NTOWF_LENGTH);

	free(buffer);
	return rc;
}

BOOL rdpear_ntlm_v1_response(const BYTE ntowfv1[RDPEAR_NTOWF_LENGTH], const BYTE challenge[8],
                             BYTE out[RDPEAR_NT_RESPONSE_LENGTH])
{
	if (!ntowfv1 || !challenge || !out)
		return FALSE;
	return desl(ntowfv1, challenge, out);
}

BOOL rdpear_ntlm_v1_user_session_key(const BYTE ntowfv1[RDPEAR_NTOWF_LENGTH],
                                     BYTE out[RDPEAR_SESSION_KEY_LENGTH])
{
	if (!ntowfv1 || !out)
		return FALSE;
	/* The NTLMv1 user session key is MD4 of the NT OWF. */
	return winpr_Digest(WINPR_MD_MD4, ntowfv1, RDPEAR_NTOWF_LENGTH, out, RDPEAR_SESSION_KEY_LENGTH);
}

BOOL rdpear_ntlm_v2_response(const BYTE ntowfv2[RDPEAR_NTOWF_LENGTH], const BYTE challenge[8],
                             const BYTE* blob, size_t blobLen, BYTE ntProof[16],
                             BYTE sessionBaseKey[16])
{
	BOOL rc = FALSE;
	WINPR_HMAC_CTX* hmac = nullptr;

	if (!ntowfv2 || !challenge || (!blob && (blobLen != 0)) || !ntProof || !sessionBaseKey)
		return FALSE;

	/* NTProofStr = HMAC-MD5(NTOWFv2, serverChallenge || blob) */
	hmac = winpr_HMAC_New();
	if (!hmac)
		return FALSE;
	if (!winpr_HMAC_Init(hmac, WINPR_MD_MD5, ntowfv2, RDPEAR_NTOWF_LENGTH))
		goto out;
	if (!winpr_HMAC_Update(hmac, challenge, 8))
		goto out;
	if ((blobLen > 0) && !winpr_HMAC_Update(hmac, blob, blobLen))
		goto out;
	if (!winpr_HMAC_Final(hmac, ntProof, 16))
		goto out;

	/* SessionBaseKey = HMAC-MD5(NTOWFv2, NTProofStr) */
	if (!winpr_HMAC(WINPR_MD_MD5, ntowfv2, RDPEAR_NTOWF_LENGTH, ntProof, 16, sessionBaseKey, 16))
		goto out;

	rc = TRUE;
out:
	winpr_HMAC_Free(hmac);
	return rc;
}

BOOL rdpear_ntlm_av_find(const BYTE* avPairs, size_t len, UINT16 avId, const BYTE** pvalue,
                         UINT16* pvalueLen)
{
	if (!avPairs || !pvalue || !pvalueLen)
		return FALSE;

	wStream sbuffer = WINPR_C_ARRAY_INIT;
	wStream* s = Stream_StaticConstInit(&sbuffer, avPairs, len);
	while (Stream_GetRemainingLength(s) >= 4)
	{
		UINT16 id = 0;
		UINT16 l = 0;
		Stream_Read_UINT16(s, id); /* AvId */
		Stream_Read_UINT16(s, l);  /* AvLen */

		if (id == 0 /* MsvAvEOL */)
			break;
		if (!Stream_CheckAndLogRequiredLength(TAG, s, l))
			return FALSE;
		if (id == avId)
		{
			*pvalue = Stream_ConstPointer(s);
			*pvalueLen = l;
			return TRUE;
		}
		Stream_Seek(s, l);
	}
	return FALSE;
}

BOOL rdpear_ntlm_v2_build_temp(const BYTE timestamp[8], const BYTE clientChallenge[8],
                               const BYTE* targetInfo, size_t targetInfoLen, BYTE** ptemp,
                               size_t* ptempLen)
{
	/* 1 + 1 + Z(6) + 8 + 8 + Z(4) + targetInfo + Z(4) = 32 + targetInfoLen */
	if (!timestamp || !clientChallenge || (!targetInfo && (targetInfoLen != 0)) || !ptemp ||
	    !ptempLen)
		return FALSE;
	if (targetInfoLen > SIZE_MAX - 32)
		return FALSE;

	wStream* s = Stream_New(nullptr, 32 + targetInfoLen);
	if (!s)
		return FALSE;

	Stream_Write_UINT8(s, 0x01);         /* RespType */
	Stream_Write_UINT8(s, 0x01);         /* HiRespType */
	Stream_Zero(s, 6);                   /* Reserved1, Reserved2 */
	Stream_Write(s, timestamp, 8);       /* TimeStamp */
	Stream_Write(s, clientChallenge, 8); /* ChallengeFromClient */
	Stream_Zero(s, 4);                   /* Reserved3 */
	if (targetInfoLen > 0)
		Stream_Write(s, targetInfo, targetInfoLen); /* AvPairs */
	Stream_Zero(s, 4);                              /* Z(4) */

	/* the caller frees the buffer with free() */
	*ptempLen = Stream_GetPosition(s);
	*ptemp = Stream_Buffer(s);
	Stream_Free(s, FALSE);
	return TRUE;
}
