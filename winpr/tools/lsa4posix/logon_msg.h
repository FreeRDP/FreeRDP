/**
 * WinPR: Windows Portable Runtime
 * lsa4posix: messages of the LSA4POSIX authentication package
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

#ifndef WINPR_TOOLS_LSA4POSIX_LOGON_MSG_H
#define WINPR_TOOLS_LSA4POSIX_LOGON_MSG_H

/* lsa4posix-cli talks to the daemon through the WinPR LSA client API: it looks up this package
 * and sends one of the messages below with LsaCallAuthenticationPackage. All integers are
 * little-endian, strings are UTF-8 with a UINT16 byte count in front and no terminator.
 *
 * LOGON  request: UINT32 type, string principal, string password
 *        reply:   UINT32 krb5 error code (0 on success), string error message
 * STATUS request: UINT32 type
 *        reply:   UINT32 krb5 error code (0: the cache holds a TGT), string cache name,
 *                 string principal, UINT64 TGT end time (seconds since the epoch), UINT32 flags
 * LOGOFF request: UINT32 type
 *        reply:   empty
 */
#define LSA4POSIX_PACKAGE_NAME "LSA4POSIX"

#define LSA4POSIX_MSG_LOGON 1
#define LSA4POSIX_MSG_STATUS 2
#define LSA4POSIX_MSG_LOGOFF 3

/* STATUS flags */
#define LSA4POSIX_STATUS_FORWARDABLE 0x00000001 /* the TGT is forwardable */
#define LSA4POSIX_STATUS_NT_HASH 0x00000002     /* the daemon holds the NT hash of that principal */

/* longest principal and password accepted, in bytes */
#define LSA4POSIX_MAX_STRING 1024

#endif /* WINPR_TOOLS_LSA4POSIX_LOGON_MSG_H */
