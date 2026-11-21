/**
 * WinPR: Windows Portable Runtime
 * lsa4posix-cli: log on to the lsa4posix daemon
 *
 * Fills the daemon's own Kerberos credential cache, as kinit does for the user's cache, and gives
 * the daemon the NT hash of the password for the NTLM supplemental credential of Remote
 * Credential Guard. It talks to the daemon only through the WinPR LSA client API.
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
#include <winpr/string.h>
#include <winpr/stream.h>
#include <winpr/nt.h>
#include <winpr/secapi.h>

#include <stdio.h>
#include <string.h>
#include <time.h>
#include <termios.h>
#include <unistd.h>

#include "logon_msg.h"

static void usage(void)
{
	(void)printf(
	    "Usage: lsa4posix-cli logon [--password-stdin] PRINCIPAL\n"
	    "       lsa4posix-cli status\n"
	    "       lsa4posix-cli logoff\n"
	    "\n"
	    "logon   get a forwardable TGT for PRINCIPAL into the daemon's credential cache and keep\n"
	    "        the NT hash of the password in the daemon, for Remote Credential Guard\n"
	    "status  show what the daemon's credential cache holds\n"
	    "logoff  destroy the daemon's credential cache and forget the NT hash\n");
}

static void free_secret(char* secret, size_t len)
{
	if (secret)
		SecureZeroMemory(secret, len);
	free(secret);
}

/* The password: read from the terminal without echo, or as one line from stdin. */
WINPR_ATTR_MALLOC(free, 1)
static char* read_password(const char* principal, BOOL fromStdin, size_t* len)
{
	const size_t size = LSA4POSIX_MAX_STRING + 2; /* the newline and the terminator */
	char* buf = (char*)calloc(size, 1);
	if (!buf)
		return nullptr;

	/* no stdio buffer keeping a copy of the password */
	(void)setvbuf(stdin, nullptr, _IONBF, 0);

	const BOOL tty = !fromStdin && isatty(STDIN_FILENO);
	struct termios saved = WINPR_C_ARRAY_INIT;
	BOOL restore = FALSE;
	if (tty)
	{
		(void)fprintf(stderr, "Password for %s: ", principal);
		(void)fflush(stderr);
		if (tcgetattr(STDIN_FILENO, &saved) == 0)
		{
			struct termios noEcho = saved;
			noEcho.c_lflag &= ~(tcflag_t)ECHO;
			restore = (tcsetattr(STDIN_FILENO, TCSAFLUSH, &noEcho) == 0);
		}
	}

	const BOOL got = (fgets(buf, (int)size, stdin) != nullptr);
	if (restore)
		(void)tcsetattr(STDIN_FILENO, TCSAFLUSH, &saved);
	if (tty)
		(void)fprintf(stderr, "\n");

	size_t n = got ? strnlen(buf, size) : 0;
	while ((n > 0) && ((buf[n - 1] == '\n') || (buf[n - 1] == '\r')))
		buf[--n] = '\0';
	if (!got || (n > LSA4POSIX_MAX_STRING))
	{
		(void)fprintf(stderr, got ? "the password is too long\n" : "no password\n");
		free_secret(buf, size);
		return nullptr;
	}
	*len = n;
	return buf;
}

WINPR_ATTR_NODISCARD
static BOOL write_string(wStream* s, const char* str, size_t len)
{
	if ((len > LSA4POSIX_MAX_STRING) || !Stream_EnsureRemainingCapacity(s, 2 + len))
		return FALSE;
	Stream_Write_UINT16(s, (UINT16)len);
	Stream_Write(s, str, len);
	return TRUE;
}

/* A string of the reply as a malloc'd, NUL-terminated copy. */
WINPR_ATTR_NODISCARD
static BOOL read_string(wStream* s, char** out)
{
	*out = nullptr;
	if (Stream_GetRemainingLength(s) < 2)
		return FALSE;
	UINT16 len = 0;
	Stream_Read_UINT16(s, len);
	if (Stream_GetRemainingLength(s) < len)
		return FALSE;
	char* str = (char*)calloc(1ull + len, 1);
	if (!str)
		return FALSE;
	Stream_Read(s, str, len);
	*out = str;
	return TRUE;
}

WINPR_ATTR_NODISCARD
static int print_logon(wStream* reply, NTSTATUS protocolStatus)
{
	UINT32 code = 0;
	char* msg = nullptr;
	if ((Stream_GetRemainingLength(reply) < 4))
	{
		(void)fprintf(stderr, "logon failed: 0x%08" PRIx32 "\n", (UINT32)protocolStatus);
		return 1;
	}
	Stream_Read_UINT32(reply, code);
	if (!read_string(reply, &msg))
		return 1;

	int rc = 0;
	if ((protocolStatus != STATUS_SUCCESS) || (code != 0))
	{
		(void)fprintf(stderr, "logon failed: %s\n", (msg && *msg) ? msg : "unknown error");
		rc = 1;
	}
	free(msg);
	return rc;
}

static void print_tgt(const char* principal, UINT64 endtime, UINT32 flags)
{
	char when[64] = "?";
	const time_t t = (time_t)endtime;
	struct tm tm = WINPR_C_ARRAY_INIT;
	if (localtime_r(&t, &tm))
		(void)strftime(when, sizeof(when), "%Y-%m-%d %H:%M:%S", &tm);
	(void)printf("Principal:        %s\n", principal);
	(void)printf("TGT valid until:  %s%s\n", when,
	             (flags & LSA4POSIX_STATUS_FORWARDABLE) ? " (forwardable)" : " (not forwardable)");
	(void)printf("NT hash:          %s\n",
	             (flags & LSA4POSIX_STATUS_NT_HASH) ? "held by the daemon" : "none");
}

WINPR_ATTR_NODISCARD
static int print_status(wStream* reply)
{
	UINT32 code = 0;
	char* cache = nullptr;
	char* principal = nullptr;
	int rc = 1;

	if (Stream_GetRemainingLength(reply) >= 4)
	{
		Stream_Read_UINT32(reply, code);
		if (read_string(reply, &cache) && read_string(reply, &principal) &&
		    (Stream_GetRemainingLength(reply) >= 12))
		{
			UINT64 endtime = 0;
			UINT32 flags = 0;
			Stream_Read_UINT64(reply, endtime);
			Stream_Read_UINT32(reply, flags);

			(void)printf("Credential cache: %s\n", cache);
			if (code == 0)
			{
				print_tgt(principal, endtime, flags);
				rc = 0;
			}
			else
				(void)printf("No valid TGT\n");
		}
	}
	free(cache);
	free(principal);
	return rc;
}

int main(int argc, char* argv[])
{
	const char* command = (argc > 1) ? argv[1] : nullptr;
	const char* principal = nullptr;
	BOOL fromStdin = FALSE;
	UINT32 type = 0;

	if (command && (strcmp(command, "logon") == 0))
	{
		type = LSA4POSIX_MSG_LOGON;
		for (int i = 2; i < argc; i++)
		{
			if (strcmp(argv[i], "--password-stdin") == 0)
				fromStdin = TRUE;
			else if (!principal)
				principal = argv[i];
		}
		if (!principal)
		{
			usage();
			return 1;
		}
	}
	else if (command && (strcmp(command, "status") == 0))
		type = LSA4POSIX_MSG_STATUS;
	else if (command && (strcmp(command, "logoff") == 0))
		type = LSA4POSIX_MSG_LOGOFF;
	else
	{
		usage();
		return (command && (strcmp(command, "--help") == 0)) ? 0 : 1;
	}

	wStream* submit = Stream_New(nullptr, 64);
	if (!submit)
		return 1;
	Stream_Write_UINT32(submit, type);
	if (type == LSA4POSIX_MSG_LOGON)
	{
		size_t passwordLen = 0;
		char* password = read_password(principal, fromStdin, &passwordLen);
		const BOOL ok = password && write_string(submit, principal, strlen(principal)) &&
		                write_string(submit, password, passwordLen);
		free_secret(password, passwordLen);
		if (!ok)
		{
			if (password)
				(void)fprintf(stderr, "the principal is too long\n");
			SecureZeroMemory(Stream_Buffer(submit), Stream_Capacity(submit));
			Stream_Free(submit, TRUE);
			return 1;
		}
	}

	int rc = 1;
	HANDLE lsa = nullptr;
	PVOID ret = nullptr;
	ULONG retLen = 0;
	NTSTATUS protocolStatus = STATUS_SUCCESS;
	CHAR name[] = LSA4POSIX_PACKAGE_NAME;
	LSA_STRING packageName = WINPR_C_ARRAY_INIT;
	packageName.Buffer = name;
	packageName.Length = (USHORT)strlen(name);
	packageName.MaximumLength = (USHORT)sizeof(name);
	ULONG package = 0;

	NTSTATUS res = LsaConnectUntrusted(&lsa);
	if (res != STATUS_SUCCESS)
	{
		(void)fprintf(stderr, "the lsa4posix daemon is not running (0x%08" PRIx32 ")\n",
		              (UINT32)res);
		goto out;
	}

	res = LsaLookupAuthenticationPackage(lsa, &packageName, &package);
	if (res != STATUS_SUCCESS)
	{
		(void)fprintf(stderr, "the lsa4posix daemon has no logon package (0x%08" PRIx32 ")\n",
		              (UINT32)res);
		goto out;
	}

	res = LsaCallAuthenticationPackage(lsa, package, Stream_Buffer(submit),
	                                   (ULONG)Stream_GetPosition(submit), &ret, &retLen,
	                                   &protocolStatus);
	if (res != STATUS_SUCCESS)
	{
		(void)fprintf(stderr, "the call to the lsa4posix daemon failed (0x%08" PRIx32 ")\n",
		              (UINT32)res);
		goto out;
	}

	{
		static const BYTE empty[1] = WINPR_C_ARRAY_INIT;
		wStream rbuffer = WINPR_C_ARRAY_INIT;
		wStream* reply = ret ? Stream_StaticConstInit(&rbuffer, (const BYTE*)ret, retLen)
		                     : Stream_StaticConstInit(&rbuffer, empty, 0);
		switch (type)
		{
			case LSA4POSIX_MSG_LOGON:
				rc = print_logon(reply, protocolStatus);
				break;
			case LSA4POSIX_MSG_STATUS:
				rc = print_status(reply);
				break;
			default:
				rc = (protocolStatus == STATUS_SUCCESS) ? 0 : 1;
				break;
		}
	}

out:
	if (ret)
		(void)LsaFreeReturnBuffer(ret);
	if (lsa)
		(void)LsaDeregisterLogonProcess(lsa);
	SecureZeroMemory(Stream_Buffer(submit), Stream_Capacity(submit));
	Stream_Free(submit, TRUE);
	return rc;
}
