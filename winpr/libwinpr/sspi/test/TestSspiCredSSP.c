#include <stdio.h>
#include <string.h>

#include <winpr/crt.h>
#include <winpr/sspi.h>
#include <winpr/credssp.h>
#include <winpr/endian.h>

/* Smoke-test the WinPR CredSSP package without a KDC: it registers, acquires an outbound
 * credential (which wires up the inner Negotiate credential from the CREDSSP_CRED_EX), and
 * frees it. The full exchange (Negotiate tokens, pubKeyAuth, delegated credentials) uses
 * Kerberos and is validated end to end through the lsa4posix daemon against the live DC. */

/* Acquire a CredSSP credential for this SPNEGO identity, or report why not. */
static BOOL acquire(SecurityFunctionTableW* table, SEC_WCHAR* pkg, void* identity,
                    CredHandle* creds)
{
	CREDSSP_CRED cred = { .Type = CredsspSubmitBufferBothOld };
	cred.pSpnegoCred = identity;
	CREDSSP_CRED_EX credEx = { .Type = (CREDSPP_SUBMIT_TYPE)CredsspCredEx };
	credEx.Version = CREDSSP_CRED_EX_VERSION;
	credEx.Cred = cred;

	TimeStamp expiry = WINPR_C_ARRAY_INIT;
	const SECURITY_STATUS status = table->AcquireCredentialsHandleW(
	    nullptr, pkg, SECPKG_CRED_OUTBOUND, nullptr, &credEx, nullptr, nullptr, creds, &expiry);
	if (status != SEC_E_OK)
	{
		(void)fprintf(stderr, "AcquireCredentialsHandle(CREDSSP) failed: 0x%08" PRIx32 "\n",
		              (UINT32)status);
		return FALSE;
	}
	return TRUE;
}

static BOOL release(SecurityFunctionTableW* table, CredHandle* creds)
{
	const SECURITY_STATUS freed = table->FreeCredentialsHandle(creds);
	if (freed != SEC_E_OK)
	{
		(void)fprintf(stderr, "FreeCredentialsHandle(CREDSSP) failed: 0x%08" PRIx32 "\n",
		              (UINT32)freed);
		return FALSE;
	}
	return TRUE;
}

/* The NT hash attribute takes exactly 16 bytes and nothing else is settable. */
static BOOL check_ntlm_owf(SecurityFunctionTableW* table, CredHandle* creds)
{
	BYTE owf[16] = { 0x88, 0x46, 0xf7, 0xea, 0xee, 0x8f, 0xb1, 0x17,
		             0xad, 0x06, 0xbd, 0xd8, 0x30, 0xb7, 0x58, 0x6c };
	const SECURITY_STATUS ok =
	    table->SetCredentialsAttributesW(creds, SECPKG_CRED_ATTR_WINPR_NTLM_OWF, owf, sizeof(owf));
	const SECURITY_STATUS shortOwf =
	    table->SetCredentialsAttributesW(creds, SECPKG_CRED_ATTR_WINPR_NTLM_OWF, owf, 15);
	const SECURITY_STATUS other =
	    table->SetCredentialsAttributesW(creds, SECPKG_CRED_ATTR_NAMES, owf, sizeof(owf));
	if ((ok != SEC_E_OK) || (shortOwf != SEC_E_INVALID_PARAMETER) ||
	    (other != SEC_E_UNSUPPORTED_FUNCTION))
	{
		(void)fprintf(stderr,
		              "SetCredentialsAttributes(CREDSSP): 0x%08" PRIx32 " 0x%08" PRIx32
		              " 0x%08" PRIx32 "\n",
		              (UINT32)ok, (UINT32)shortOwf, (UINT32)other);
		return FALSE;
	}
	return TRUE;
}

int TestSspiCredSSP(int argc, char* argv[])
{
	WINPR_UNUSED(argc);
	WINPR_UNUSED(argv);

	SecurityFunctionTableW* table = InitSecurityInterfaceExW(SSPI_INTERFACE_WINPR);
	if (!table || !table->QuerySecurityPackageInfoW || !table->AcquireCredentialsHandleW ||
	    !table->FreeCredentialsHandle || !table->SetCredentialsAttributesW)
	{
		(void)fprintf(stderr, "no WinPR security function table\n");
		return -1;
	}

	WCHAR pkg[] = { winpr_wchar_ToLE('C'), winpr_wchar_ToLE('R'), winpr_wchar_ToLE('E'),
		            winpr_wchar_ToLE('D'), winpr_wchar_ToLE('S'), winpr_wchar_ToLE('S'),
		            winpr_wchar_ToLE('P'), winpr_wchar_ToLE('\0') };

	/* the package must resolve by name */
	PSecPkgInfoW info = nullptr;
	if (table->QuerySecurityPackageInfoW(pkg, &info) != SEC_E_OK)
	{
		(void)fprintf(stderr, "QuerySecurityPackageInfoW(CREDSSP) failed\n");
		return -1;
	}
	if (table->FreeContextBuffer)
		(void)table->FreeContextBuffer(info);

	WCHAR user[] = { winpr_wchar_ToLE('t'), winpr_wchar_ToLE('e'), winpr_wchar_ToLE('s'),
		             winpr_wchar_ToLE('t'), winpr_wchar_ToLE('u'), winpr_wchar_ToLE('s'),
		             winpr_wchar_ToLE('e'), winpr_wchar_ToLE('r'), winpr_wchar_ToLE('\0') };
	WCHAR domain[] = { winpr_wchar_ToLE('T'), winpr_wchar_ToLE('E'), winpr_wchar_ToLE('S'),
		               winpr_wchar_ToLE('T'), winpr_wchar_ToLE('\0') };
	WCHAR pass[] = { winpr_wchar_ToLE('S'), winpr_wchar_ToLE('e'), winpr_wchar_ToLE('c'),
		             winpr_wchar_ToLE('r'), winpr_wchar_ToLE('e'), winpr_wchar_ToLE('t'),
		             winpr_wchar_ToLE('1'), winpr_wchar_ToLE('!'), winpr_wchar_ToLE('\0') };
	SEC_WINNT_AUTH_IDENTITY_W identity = WINPR_C_ARRAY_INIT;
	identity.User = (UINT16*)user;
	identity.UserLength = _wcsnlen(user, ARRAYSIZE(user));
	identity.Domain = (UINT16*)domain;
	identity.DomainLength = _wcsnlen(domain, ARRAYSIZE(domain));
	identity.Password = (UINT16*)pass;
	identity.PasswordLength = _wcsnlen(pass, ARRAYSIZE(pass));
	identity.Flags = SEC_WINNT_AUTH_IDENTITY_UNICODE;

	CredHandle creds = WINPR_C_ARRAY_INIT;
	if (!acquire(table, pkg, &identity, &creds))
		return -1;
	const BOOL owfOk = check_ntlm_owf(table, &creds);
	if (!release(table, &creds) || !owfOk)
		return -1;

	/* The same identity as a SEC_WINNT_AUTH_IDENTITY_WINPR_V2 naming a credential cache, as the
	 * lsa4posix daemon passes it for its own cache. */
	SEC_WINPR_KERBEROS_SETTINGS_V2* krbSettings = sspi_AllocSecKerberosSettings();
	if (!krbSettings || !sspi_CloneSecSettingsString(&krbSettings->cache, "MEMORY:TestSspiCredSSP"))
	{
		sspi_FreeSecKerberosSettings(krbSettings);
		return -1;
	}
	SEC_WINNT_AUTH_IDENTITY_WINPR_V2 v2 = WINPR_C_ARRAY_INIT;
	v2.identity.Version = SEC_WINNT_AUTH_IDENTITY_VERSION;
	v2.identity.Length = sizeof(v2.identity);
	v2.identity.User = identity.User;
	v2.identity.UserLength = identity.UserLength;
	v2.identity.Domain = identity.Domain;
	v2.identity.DomainLength = identity.DomainLength;
	v2.identity.Password = identity.Password;
	v2.identity.PasswordLength = identity.PasswordLength;
	v2.identity.Flags = SEC_WINNT_AUTH_IDENTITY_UNICODE | SEC_WINNT_AUTH_IDENTITY_EXTENDED_v2;
	v2.version = SEC_WINNT_AUTH_IDENTITY_WINPR_V2_REVISION_1;
	v2.kerberosSettingsV2 = krbSettings;

	const BOOL v2Ok = acquire(table, pkg, &v2, &creds) && release(table, &creds);
	sspi_FreeSecKerberosSettings(krbSettings);
	return v2Ok ? 0 : -1;
}
