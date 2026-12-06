/**
 * WinPR: Windows Portable Runtime
 * lsa4posix: the daemon's own credentials (LSA4POSIX authentication package)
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

#ifndef WINPR_TOOLS_LSA4POSIX_AP_LOGON_H
#define WINPR_TOOLS_LSA4POSIX_AP_LOGON_H

#include <winpr/wtypes.h>
#include <winpr/nt.h>

/* Set the name of the daemon's Kerberos credential cache (any krb5 cache name, such as
 * FILE:/run/user/1000/lsa4posix-1000/krb5cc). Called once at startup. */
WINPR_ATTR_NODISCARD BOOL ap_logon_init(const char* ccacheName);

/* Forget the NT hash and the cache name. The cache itself is kept. */
void ap_logon_uninit(void);

/* The name passed to ap_logon_init. */
WINPR_ATTR_NODISCARD const char* ap_logon_ccache_name(void);

/* Service an LSA_CALL_PACKAGE for the LSA4POSIX package (see logon_msg.h). *ret (malloc'd, the
 * caller frees) and *retLen hold the reply; *protocolStatus is the call's status. Returns FALSE on
 * an internal error, in which case *protocolStatus carries the NTSTATUS. */
WINPR_ATTR_NODISCARD BOOL ap_logon_call_package(const BYTE* submit, UINT32 submitLen,
                                                NTSTATUS* protocolStatus, BYTE** ret,
                                                UINT32* retLen);

/* For a CredSSP credential without a password: TRUE when the daemon's cache holds a valid TGT
 * for this user (any user when user is empty), so the credential should use that cache. When
 * the daemon also holds the NT hash of that principal, it is copied to owf and *haveOwf set. */
WINPR_ATTR_NODISCARD BOOL ap_logon_select(const WCHAR* user, size_t userChars, const WCHAR* domain,
                                          size_t domainChars, BYTE owf[16], BOOL* haveOwf);

#endif /* WINPR_TOOLS_LSA4POSIX_AP_LOGON_H */
