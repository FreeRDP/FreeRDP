/**
 * WinPR: Windows Portable Runtime
 * Credential Security Support Provider (CredSSP)
 *
 * Copyright 2010-2012 Marc-Andre Moreau <marcandre.moreau@gmail.com>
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

#ifndef WINPR_SSPI_CREDSSP_PRIVATE_H
#define WINPR_SSPI_CREDSSP_PRIVATE_H

#include <winpr/sspi.h>

#include "../sspi.h"

typedef enum
{
	CREDSSP_STATE_NEGO = 0, /* exchanging the inner Negotiate (Kerberos/NTLM) tokens */
	CREDSSP_STATE_PUBKEY,   /* sent pubKeyAuth, waiting for the server's response */
	CREDSSP_STATE_DONE      /* sent the encrypted TSCredentials */
} CREDSSP_STATE;

typedef struct
{
	PSecurityFunctionTableW nego; /* the WinPR Negotiate package */
	CredHandle negoCred;
	BOOL haveNegoCred;
	DWORD flags; /* CREDSSP_FLAG_REDIRECT for Remote Credential Guard */
	SEC_WINNT_AUTH_IDENTITY_W identity;
	BOOL haveIdentity;
	BYTE ntlmOwf[16]; /* NT hash for the NTLM supplemental credential when there is no password */
	BOOL haveNtlmOwf;
} CREDSSP_CREDENTIALS;

typedef struct
{
	BOOL server;
	PSecurityFunctionTableW nego;
	CtxtHandle negoCtx;
	BOOL haveNegoCtx;
	SecPkgContext_Sizes sizes;
	BOOL haveSizes;
	SEC_WCHAR* targetName;
	CREDSSP_STATE state;
	DWORD flags;
	UINT32 version;     /* CredSSP version we negotiate (6) */
	UINT32 peerVersion; /* 0 until the first server TSRequest */
	ULONG sendSeqNum;
	ULONG recvSeqNum;
	SecBuffer publicKey;   /* the server SubjectPublicKey, from the input READONLY|TOKEN buffer */
	SecBuffer clientNonce; /* 32 random bytes, sent in clientNonce[5] */
	SEC_WINNT_AUTH_IDENTITY_W identity;
	BOOL haveIdentity;
	BYTE ntlmRguardKey[32]; /* AES-256 key sealing the forwarded NTLM supplemental OWF (RCG) */
	BOOL haveNtlmRguardKey;
	BYTE ntlmOwf[16]; /* copied from the credential, see CREDSSP_CREDENTIALS */
	BOOL haveNtlmOwf;
} CREDSSP_CONTEXT;

CREDSSP_CONTEXT* credssp_ContextNew(void);
void credssp_ContextFree(CREDSSP_CONTEXT* context);

extern const SecPkgInfoA CREDSSP_SecPkgInfoA;
extern const SecPkgInfoW CREDSSP_SecPkgInfoW;
extern const SecurityFunctionTableA CREDSSP_SecurityFunctionTableA;
extern const SecurityFunctionTableW CREDSSP_SecurityFunctionTableW;

BOOL CREDSSP_init(void);

#endif /* WINPR_SSPI_CREDSSP_PRIVATE_H */
