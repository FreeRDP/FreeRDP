/**
 * FreeRDP: A Remote Desktop Protocol Implementation
 * FreeRDP Proxy Server
 *
 * Copyright 2019 Kobi Mizrachi <kmizrachi18@gmail.com>
 * Copyright 2019 Idan Freiberg <speidy@gmail.com>
 * Copyright 2021,2023 Armin Novak <anovak@thincast.com>
 * Copyright 2021,2023 Thincast Technologies GmbH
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

#include <ctype.h>
#include <stdio.h>
#include <string.h>
#include <winpr/crt.h>
#include <winpr/path.h>
#include <winpr/collections.h>
#include <winpr/cmdline.h>

#include "pf_server.h"
#include <freerdp/server/proxy/proxy_config.h>

#include <freerdp/server/proxy/proxy_log.h>

#include <freerdp/crypto/crypto.h>
#include <freerdp/channels/cliprdr.h>
#include <freerdp/channels/rdpsnd.h>
#include <freerdp/channels/audin.h>
#include <freerdp/channels/rdpdr.h>
#include <freerdp/channels/disp.h>
#include <freerdp/channels/rail.h>
#include <freerdp/channels/rdpei.h>
#include <freerdp/channels/ainput.h>
#include <freerdp/channels/tsmf.h>
#include <freerdp/channels/video.h>
#include <freerdp/channels/rdpecam.h>
#include <freerdp/channels/rdpeci.h>
#include <freerdp/channels/urbdrc.h>

#include "pf_utils.h"
#include "proxy_modules.h"

#define TAG PROXY_TAG("config")

#define CONFIG_PRINT_SECTION(section) WLog_INFO(TAG, "\t%s:", section)
#define CONFIG_PRINT_SECTION_KEY(section, key) WLog_INFO(TAG, "\t%s/%s:", section, key)
#define CONFIG_PRINT_STR(config, key) WLog_INFO(TAG, "\t\t%s: %s", #key, (config)->key)
#define CONFIG_PRINT_SECRET_STR(config, key) \
	WLog_INFO(TAG, "\t\t%s: %s", #key, (config)->key ? "********" : nullptr)
#define CONFIG_PRINT_BOOL(config, key) WLog_INFO(TAG, "\t\t%s: %s", #key, boolstr((config)->key))
#define CONFIG_PRINT_UINT16(config, key) WLog_INFO(TAG, "\t\t%s: %" PRIu16 "", #key, (config)->key)
#define CONFIG_PRINT_UINT32(config, key) WLog_INFO(TAG, "\t\t%s: %" PRIu32 "", #key, (config)->key)

/* Time in milliseconds a peer has to finish the connection sequence, 0 to disable */
#define PROXY_DEFAULT_HANDSHAKE_TIMEOUT_MS 30000

static const char* bool_str_true = "true";
static const char* bool_str_false = "false";

WINPR_ATTR_NODISCARD
static const char* boolstr(BOOL rc)
{
	return rc ? bool_str_true : bool_str_false;
}

static const char* section_server = "Server";
static const char* key_host = "Host";
static const char* key_port = "Port";
static const char* key_sam_file = "SamFile";
static const char* key_handshake_timeout = "HandshakeTimeout"; /** @since version 3.34.0 */

static const char* section_target = "Target";
static const char* key_target_fixed = "FixedTarget";
static const char* key_target_user = "User";
static const char* key_target_pwd = "Password";
static const char* key_target_domain = "Domain";
static const char* key_target_tls_seclevel = "TlsSecLevel";
static const char* key_target_scard_auth = "SmartcardAuth";
static const char* key_target_scard_cert = "SmartcardCert";
static const char* key_target_scard_key = "SmartcardKey";
static const char* key_target_scard_pem_cert = "SmartcardCertPEMContent";
static const char* key_target_scard_pem_key = "SmartcardKeyPEMContent";
static const char* key_target_cert_policy = "CertificatePolicy"; /** @since version 3.32.0 */
static const char* key_target_cert_pem = "CertificatePEM";       /** @since version 3.32.0 */
static const char* key_target_cert_pem_content =
    "CertificatePEMContent";                                 /** @since version 3.32.0 */
static const char* key_target_cert_hash = "CertificateHash"; /** @since version 3.32.0 */
static const char* key_target_cert_store_path = "CertificateStorePath"; /** @since version 3.33.0 */

static const char* section_plugins = "Plugins";
static const char* key_plugins_modules = "Modules";
static const char* key_plugins_required = "Required";

static const char* section_codecs = "Codecs";
static const char* key_codecs_rfx = "RFX";
static const char* key_codecs_nsc = "NSC";

static const char* section_channels = "Channels";
static const char* key_channels_gfx = "GFX";
static const char* key_channels_disp = "DisplayControl";
static const char* key_channels_clip = "Clipboard";
static const char* key_channels_mic = "AudioInput";
static const char* key_channels_sound = "AudioOutput";
static const char* key_channels_rdpdr = "DeviceRedirection";
static const char* key_channels_video = "VideoRedirection";
static const char* key_channels_camera = "CameraRedirection";
static const char* key_channels_rails = "RemoteApp";
static const char* key_channels_blacklist = "PassthroughIsBlacklist";
static const char* key_channels_pass = "Passthrough";
static const char* key_channels_intercept = "Intercept";

static const char* section_input = "Input";
static const char* key_input_kbd = "Keyboard";
static const char* key_input_mouse = "Mouse";
static const char* key_input_multitouch = "Multitouch";

static const char* section_security = "Security";
static const char* key_security_server_nla = "ServerNlaSecurity";
static const char* key_security_server_ext = "ServerExtSecurity";
static const char* key_security_server_tls = "ServerTlsSecurity";
static const char* key_security_server_rdp = "ServerRdpSecurity";
static const char* key_security_client_nla = "ClientNlaSecurity";
static const char* key_security_client_ext = "ClientExtSecurity";
static const char* key_security_client_tls = "ClientTlsSecurity";
static const char* key_security_client_rdp = "ClientRdpSecurity";
static const char* key_security_client_fallback = "ClientAllowFallbackToTls";

static const char* section_certificates = "Certificates";
static const char* key_private_key_file = "PrivateKeyFile";
static const char* key_private_key_content = "PrivateKeyContent";
static const char* key_cert_file = "CertificateFile";
static const char* key_cert_content = "CertificateContent";

WINPR_ATTR_MALLOC(free, 1)
static char* pf_config_decode_base64(const char* data, const char* name, size_t* pLength);

WINPR_ATTR_NODISCARD
static BOOL pf_config_get_uint16(wIniFile* ini, const char* section, const char* key,
                                 UINT16* result, BOOL required)
{
	int val = 0;
	const char* strval = nullptr;

	WINPR_ASSERT(result);

	strval = IniFile_GetKeyValueString(ini, section, key);
	if (!strval && required)
	{
		WLog_ERR(TAG, "key '%s.%s' does not exist.", section, key);
		return FALSE;
	}
	else if (!strval)
		goto out;

	val = IniFile_GetKeyValueInt(ini, section, key);
	if ((val <= 0) || (val > UINT16_MAX))
	{
		WLog_ERR(TAG, "invalid value %d for key '%s.%s'.", val, section, key);
		return FALSE;
	}

out:
	*result = (UINT16)val;
	return TRUE;
}

WINPR_ATTR_NODISCARD
static BOOL pf_config_get_uint32(wIniFile* ini, const char* section, const char* key,
                                 UINT32* result, BOOL required)
{
	WINPR_ASSERT(result);

	const char* strval = IniFile_GetKeyValueString(ini, section, key);
	if (!strval)
	{
		if (required)
			WLog_ERR(TAG, "key '%s.%s' does not exist.", section, key);
		return !required;
	}

	const int val = IniFile_GetKeyValueInt(ini, section, key);
	if (val < 0)
	{
		WLog_ERR(TAG, "invalid value %d for key '%s.%s'.", val, section, key);
		return FALSE;
	}

	*result = (UINT32)val;
	return TRUE;
}

WINPR_ATTR_NODISCARD
static BOOL pf_config_get_bool(wIniFile* ini, const char* section, const char* key, BOOL fallback)
{
	int num_value = 0;
	const char* str_value = nullptr;

	str_value = IniFile_GetKeyValueString(ini, section, key);
	if (!str_value)
	{
		WLog_WARN(TAG, "key '%s.%s' not found, value defaults to %s.", section, key,
		          fallback ? bool_str_true : bool_str_false);
		return fallback;
	}

	if (_stricmp(str_value, bool_str_true) == 0)
		return TRUE;
	if (_stricmp(str_value, bool_str_false) == 0)
		return FALSE;

	num_value = IniFile_GetKeyValueInt(ini, section, key);

	return (num_value != 0);
}

WINPR_ATTR_NODISCARD
static const char* pf_config_get_str(wIniFile* ini, const char* section, const char* key,
                                     BOOL required)
{
	const char* value = IniFile_GetKeyValueString(ini, section, key);

	if (!value)
	{
		if (required)
			WLog_ERR(TAG, "key '%s.%s' not found.", section, key);
		return nullptr;
	}

	return value;
}

WINPR_ATTR_NODISCARD
static BOOL pf_config_get_list(wIniFile* ini, const char* section, const char* key, char*** list,
                               size_t* count)
{
	WINPR_ASSERT(list);
	WINPR_ASSERT(count);

	*list = nullptr;
	*count = 0;

	const char* value = pf_config_get_str(ini, section, key, FALSE);
	if (!value || (strlen(value) == 0))
		return TRUE;

	*list = CommandLineParseCommaSeparatedValues(value, count);
	if (!*list)
	{
		WLog_ERR(TAG, "failed to parse list '%s' for key '%s.%s'.", value, section, key);
		return FALSE;
	}

	/* Names are compared exactly, so surrounding white space or left over quotes never match */
	for (size_t x = 0; x < *count; x++)
	{
		const char* name = (*list)[x];
		const size_t len = strlen(name);
		if ((len > 0) && (isspace((unsigned char)name[0]) ||
		                  isspace((unsigned char)name[len - 1]) || strpbrk(name, "\"'")))
		{
			WLog_ERR(TAG, "invalid white space or quote in '%s' for key '%s.%s'.", name, section,
			         key);
			return FALSE;
		}
	}

	return TRUE;
}

WINPR_ATTR_NODISCARD
static BOOL pf_config_copy_string(char** dst, const char* src)
{
	WINPR_ASSERT(dst);
	*dst = nullptr;
	if (src)
		*dst = _strdup(src);
	return TRUE;
}

WINPR_ATTR_NODISCARD
static BOOL pf_config_free_and_copy_string(char** dst, const char* src)
{
	WINPR_ASSERT(dst);
	winpr_zfree(*dst);
	return pf_config_copy_string(dst, src);
}

WINPR_ATTR_NODISCARD
static BOOL pf_config_load_server(wIniFile* ini, proxyConfig* config)
{
	WINPR_ASSERT(config);
	const char* host = pf_config_get_str(ini, section_server, key_host, FALSE);

	if (host)
	{
		if (!pf_config_free_and_copy_string(&config->Host, host))
			return FALSE;
	}

	if (!pf_config_get_uint16(ini, section_server, key_port, &config->Port, FALSE))
		return FALSE;

	if (!pf_config_get_uint32(ini, section_server, key_handshake_timeout,
	                          &config->ServerHandshakeTimeout, FALSE))
		return FALSE;

	const char* sam = pf_config_get_str(ini, section_server, key_sam_file, FALSE);
	if (sam)
	{
		if (!pf_config_free_and_copy_string(&config->SamFile, sam))
			return FALSE;
	}

	return TRUE;
}

WINPR_ATTR_NODISCARD
static BOOL pf_config_load_target(wIniFile* ini, proxyConfig* config)
{
	const char* target_value = nullptr;

	WINPR_ASSERT(config);
	config->FixedTarget = pf_config_get_bool(ini, section_target, key_target_fixed, FALSE);

	if (!pf_config_get_uint32(ini, section_target, key_target_tls_seclevel,
	                          &config->TargetTlsSecLevel, FALSE))
		return FALSE;

	if (config->FixedTarget)
	{
		if (!pf_config_get_uint16(ini, section_target, key_port, &config->TargetPort, FALSE))
			return FALSE;

		target_value = pf_config_get_str(ini, section_target, key_host, FALSE);
		if (target_value)
		{
			if (!pf_config_free_and_copy_string(&config->TargetHost, target_value))
				return FALSE;
		}
	}

	target_value = pf_config_get_str(ini, section_target, key_target_user, FALSE);
	if (target_value)
	{
		if (!pf_config_free_and_copy_string(&config->TargetUser, target_value))
			return FALSE;
	}

	target_value = pf_config_get_str(ini, section_target, key_target_pwd, FALSE);
	if (target_value)
	{
		if (!pf_config_free_and_copy_string(&config->TargetPassword, target_value))
			return FALSE;
	}

	target_value = pf_config_get_str(ini, section_target, key_target_domain, FALSE);
	if (target_value)
	{
		if (!pf_config_free_and_copy_string(&config->TargetDomain, target_value))
			return FALSE;
	}

	config->TargetSmartcardAuth =
	    pf_config_get_bool(ini, section_target, key_target_scard_auth, FALSE);

	target_value = pf_config_get_str(ini, section_target, key_target_scard_cert, FALSE);
	if (target_value)
	{
		size_t len = 0;
		char* pem = crypto_read_pem(target_value, &len);
		if (!pem)
			return FALSE;
		winpr_znfree(config->TargetSmartcardCert, config->TargetSmartcardCertLength);
		config->TargetSmartcardCert = pem;
		config->TargetSmartcardCertLength = len;
	}

	{
		const char* pem_value =
		    pf_config_get_str(ini, section_target, key_target_scard_pem_cert, FALSE);
		if (pem_value)
		{
			if (target_value)
				WLog_WARN(TAG, "In section [%s] both, '%s' and '%s' are provided. Ignoring %s",
				          section_target, key_target_scard_cert, key_target_scard_pem_cert,
				          key_target_scard_cert);
			winpr_znfree(config->TargetSmartcardCert, config->TargetSmartcardCertLength);
			size_t len = 0;
			config->TargetSmartcardCert =
			    pf_config_decode_base64(pem_value, key_target_scard_pem_cert, &len);
			if (!config->TargetSmartcardCert)
				return FALSE;
			config->TargetSmartcardCertLength = len;
		}
	}

	target_value = pf_config_get_str(ini, section_target, key_target_scard_key, FALSE);
	if (target_value)
	{
		size_t len = 0;
		char* pem = crypto_read_pem(target_value, &len);
		if (!pem)
			return FALSE;
		winpr_znfree(config->TargetSmartcardKey, config->TargetSmartcardKeyLength);
		config->TargetSmartcardKey = pem;
		config->TargetSmartcardKeyLength = len;
	}

	{
		const char* pem_value =
		    pf_config_get_str(ini, section_target, key_target_scard_pem_key, FALSE);
		if (pem_value)
		{
			if (target_value)
				WLog_WARN(TAG, "In section [%s] both, '%s' and '%s' are provided. Ignoring %s",
				          section_target, key_target_scard_key, key_target_scard_pem_key,
				          key_target_scard_key);
			winpr_znfree(config->TargetSmartcardKey, config->TargetSmartcardKeyLength);

			size_t len = 0;
			config->TargetSmartcardKey =
			    pf_config_decode_base64(pem_value, key_target_scard_pem_key, &len);
			if (!config->TargetSmartcardKey)
				return FALSE;
			config->TargetSmartcardKeyLength = len;
		}
	}

	target_value = pf_config_get_str(ini, section_target, key_target_cert_pem, FALSE);
	if (target_value)
	{
		size_t len = 0;
		char* pem = crypto_read_pem(target_value, &len);
		if (!pem)
			return FALSE;
		winpr_znfree(config->TargetCertPEM, config->TargetCertPEMLength);
		config->TargetCertPEM = pem;
		config->TargetCertPEMLength = len;
	}

	target_value = pf_config_get_str(ini, section_target, key_target_cert_pem_content, FALSE);
	if (target_value)
	{
		const char* pem_value = pf_config_get_str(ini, section_target, key_target_cert_pem, FALSE);
		if (pem_value)
			WLog_WARN(TAG, "In section [%s] both, '%s' and '%s' are provided. Ignoring %s",
			          section_target, key_target_cert_pem, key_target_cert_pem_content,
			          key_target_cert_pem);

		winpr_znfree(config->TargetCertPEM, config->TargetCertPEMLength);
		config->TargetCertPEM = pf_config_decode_base64(target_value, "TargetCertificateContent",
		                                                &config->TargetCertPEMLength);

		if (!config->TargetCertPEM || (config->TargetCertPEMLength == 0))
			return FALSE;
	}

	target_value = pf_config_get_str(ini, section_target, key_target_cert_hash, FALSE);
	if (target_value)
	{
		const char* sep = strchr(target_value, ':');
		char hash[32] = WINPR_C_ARRAY_INIT;
		if (sep)
		{
			const size_t len = WINPR_ASSERTING_INT_CAST(size_t, sep - target_value);
			if (len < sizeof(hash))
			{
				memcpy(hash, target_value, len);
			}
		}
		if (!sep || (winpr_md_type_from_string(hash) == WINPR_MD_NONE))
		{
			WLog_WARN(TAG,
			          "In section [%s] key %s value %s is invalid. Format required is '<hash "
			          "type>:<hash value>'.",
			          section_target, key_target_cert_hash, target_value);
			return FALSE;
		}
		winpr_zfree(config->TargetCertHash);
		config->TargetCertHash = _strdup(target_value);
		if (!config->TargetCertHash)
			return FALSE;
	}

	target_value = pf_config_get_str(ini, section_target, key_target_cert_store_path, FALSE);
	if (target_value)
	{
		winpr_zfree(config->CertStorePath);
		config->CertStorePath = _strdup(target_value);
		if (!config->CertStorePath)
			return FALSE;
	}

	target_value = pf_config_get_str(ini, section_target, key_target_cert_policy, FALSE);
	if (target_value)
	{
		config->TargetCertPolicy = pf_config_policy_from_str(target_value);
		switch (config->TargetCertPolicy)
		{
			case FREERDP_PROXY_CERT_POLICY_PINNED:
			{
				if (!config->TargetCertHash && !config->TargetCertPEM)
				{
					WLog_WARN(
					    TAG, "In section [%s] key %s value %s requires one of %s, %s or %s set.",
					    section_target, key_target_cert_policy, target_value, key_target_cert_hash,
					    key_target_cert_pem, key_target_cert_pem_content);
					return FALSE;
				}
			}
			break;
			default:
				break;
		}
	}

	return TRUE;
}

WINPR_ATTR_NODISCARD
static BOOL pf_config_load_codecs(wIniFile* ini, proxyConfig* config)
{
	WINPR_ASSERT(config);
	config->RFX = pf_config_get_bool(ini, section_codecs, key_codecs_rfx, TRUE);
	config->NSC = pf_config_get_bool(ini, section_codecs, key_codecs_nsc, TRUE);
	return TRUE;
}

WINPR_ATTR_NODISCARD
static BOOL pf_config_load_channels(wIniFile* ini, proxyConfig* config)
{
	WINPR_ASSERT(config);
	config->GFX = pf_config_get_bool(ini, section_channels, key_channels_gfx, TRUE);
	config->DisplayControl = pf_config_get_bool(ini, section_channels, key_channels_disp, TRUE);
	config->Clipboard = pf_config_get_bool(ini, section_channels, key_channels_clip, FALSE);
	config->AudioOutput = pf_config_get_bool(ini, section_channels, key_channels_sound, TRUE);
	config->AudioInput = pf_config_get_bool(ini, section_channels, key_channels_mic, TRUE);
	config->DeviceRedirection = pf_config_get_bool(ini, section_channels, key_channels_rdpdr, TRUE);
	config->VideoRedirection = pf_config_get_bool(ini, section_channels, key_channels_video, TRUE);
	config->CameraRedirection =
	    pf_config_get_bool(ini, section_channels, key_channels_camera, TRUE);
	config->RemoteApp = pf_config_get_bool(ini, section_channels, key_channels_rails, FALSE);
	config->PassthroughIsBlacklist =
	    pf_config_get_bool(ini, section_channels, key_channels_blacklist, FALSE);
	if (!pf_config_get_list(ini, section_channels, key_channels_pass, &config->Passthrough,
	                        &config->PassthroughCount))
		return FALSE;
	if (!pf_config_get_list(ini, section_channels, key_channels_intercept, &config->Intercept,
	                        &config->InterceptCount))
		return FALSE;

	return TRUE;
}

WINPR_ATTR_NODISCARD
static BOOL pf_config_load_input(wIniFile* ini, proxyConfig* config)
{
	WINPR_ASSERT(config);
	config->Keyboard = pf_config_get_bool(ini, section_input, key_input_kbd, TRUE);
	config->Mouse = pf_config_get_bool(ini, section_input, key_input_mouse, TRUE);
	config->Multitouch = pf_config_get_bool(ini, section_input, key_input_multitouch, TRUE);
	return TRUE;
}

WINPR_ATTR_NODISCARD
static BOOL pf_config_load_security(wIniFile* ini, proxyConfig* config)
{
	WINPR_ASSERT(config);
	config->ServerTlsSecurity =
	    pf_config_get_bool(ini, section_security, key_security_server_tls, TRUE);
	config->ServerNlaSecurity =
	    pf_config_get_bool(ini, section_security, key_security_server_nla, FALSE);
	config->ServerExtSecurity =
	    pf_config_get_bool(ini, section_security, key_security_server_ext, FALSE);
	config->ServerRdpSecurity =
	    pf_config_get_bool(ini, section_security, key_security_server_rdp, TRUE);

	config->ClientTlsSecurity =
	    pf_config_get_bool(ini, section_security, key_security_client_tls, TRUE);
	config->ClientNlaSecurity =
	    pf_config_get_bool(ini, section_security, key_security_client_nla, TRUE);
	config->ClientExtSecurity =
	    pf_config_get_bool(ini, section_security, key_security_client_ext, TRUE);
	config->ClientRdpSecurity =
	    pf_config_get_bool(ini, section_security, key_security_client_rdp, TRUE);
	config->ClientAllowFallbackToTls =
	    pf_config_get_bool(ini, section_security, key_security_client_fallback, TRUE);
	return TRUE;
}

WINPR_ATTR_NODISCARD
static BOOL pf_config_load_modules(wIniFile* ini, proxyConfig* config)
{
	WINPR_ASSERT(config);
	if (!pf_config_get_list(ini, section_plugins, key_plugins_modules, &config->Modules,
	                        &config->ModulesCount))
		return FALSE;
	if (!pf_config_get_list(ini, section_plugins, key_plugins_required, &config->RequiredPlugins,
	                        &config->RequiredPluginsCount))
		return FALSE;
	return TRUE;
}

char* pf_config_decode_base64(const char* data, const char* name, size_t* pLength)
{
	const char* headers[] = { "-----BEGIN PUBLIC KEY-----", "-----BEGIN RSA PUBLIC KEY-----",
		                      "-----BEGIN CERTIFICATE-----", "-----BEGIN PRIVATE KEY-----",
		                      "-----BEGIN RSA PRIVATE KEY-----" };

	size_t decoded_length = 0;
	char* decoded = nullptr;
	if (!data)
	{
		WLog_ERR(TAG, "Invalid base64 data [nullptr] for %s", name);
		return nullptr;
	}

	WINPR_ASSERT(name);
	WINPR_ASSERT(pLength);

	const size_t length = strlen(data);

	if (strncmp(data, "-----", 5) == 0)
	{
		BOOL expected = FALSE;
		for (size_t x = 0; x < ARRAYSIZE(headers); x++)
		{
			const char* header = headers[x];

			if (strncmp(data, header, strlen(header)) == 0)
				expected = TRUE;
		}

		if (!expected)
		{
			/* Extract header for log message
			 * expected format is '----- SOMETEXT -----'
			 */
			char hdr[128] = WINPR_C_ARRAY_INIT;
			const char* end = strchr(&data[5], '-');
			if (end)
			{
				while (*end == '-')
					end++;

				const size_t s = MIN(ARRAYSIZE(hdr) - 1ULL, (size_t)(end - data));
				memcpy(hdr, data, s);
			}

			WLog_WARN(TAG, "PEM has unexpected header '%s'. Known supported headers are:", hdr);
			for (size_t x = 0; x < ARRAYSIZE(headers); x++)
			{
				const char* header = headers[x];
				WLog_WARN(TAG, "%s", header);
			}
		}

		*pLength = length;
		return _strdup(data);
	}

	crypto_base64_decode(data, length, (BYTE**)&decoded, &decoded_length);
	if (!decoded || decoded_length == 0)
	{
		WLog_ERR(TAG, "Failed to decode base64 data of length %" PRIuz " for %s", length, name);
		winpr_zfree(decoded);
		return nullptr;
	}

	*pLength = strnlen(decoded, decoded_length) + 1;
	return decoded;
}

WINPR_ATTR_NODISCARD
static BOOL pf_config_load_certificates(wIniFile* ini, proxyConfig* config)
{
	const char* tmp1 = nullptr;
	const char* tmp2 = nullptr;

	WINPR_ASSERT(ini);
	WINPR_ASSERT(config);

	tmp1 = pf_config_get_str(ini, section_certificates, key_cert_file, FALSE);
	if (tmp1)
	{
		if (!winpr_PathFileExists(tmp1))
		{
			WLog_ERR(TAG, "%s/%s file %s does not exist", section_certificates, key_cert_file,
			         tmp1);
			return FALSE;
		}
		config->CertificateFile = _strdup(tmp1);
		config->CertificatePEM =
		    crypto_read_pem(config->CertificateFile, &config->CertificatePEMLength);
		if (!config->CertificatePEM)
			return FALSE;
		config->CertificatePEMLength += 1;
	}
	tmp2 = pf_config_get_str(ini, section_certificates, key_cert_content, FALSE);
	if (tmp2)
	{
		if (strlen(tmp2) < 1)
		{
			WLog_ERR(TAG, "%s/%s has invalid empty value", section_certificates, key_cert_content);
			return FALSE;
		}
		config->CertificateContent = _strdup(tmp2);
		config->CertificatePEM = pf_config_decode_base64(
		    config->CertificateContent, "CertificateContent", &config->CertificatePEMLength);
		if (!config->CertificatePEM)
			return FALSE;
	}
	if (tmp1 && tmp2)
	{
		WLog_ERR(TAG,
		         "%s/%s and %s/%s are "
		         "mutually exclusive options",
		         section_certificates, key_cert_file, section_certificates, key_cert_content);
		return FALSE;
	}
	else if (!tmp1 && !tmp2)
	{
		WLog_ERR(TAG,
		         "%s/%s or %s/%s are "
		         "required settings",
		         section_certificates, key_cert_file, section_certificates, key_cert_content);
		return FALSE;
	}

	tmp1 = pf_config_get_str(ini, section_certificates, key_private_key_file, FALSE);
	if (tmp1)
	{
		if (!winpr_PathFileExists(tmp1))
		{
			WLog_ERR(TAG, "%s/%s file %s does not exist", section_certificates,
			         key_private_key_file, tmp1);
			return FALSE;
		}
		config->PrivateKeyFile = _strdup(tmp1);
		config->PrivateKeyPEM =
		    crypto_read_pem(config->PrivateKeyFile, &config->PrivateKeyPEMLength);
		if (!config->PrivateKeyPEM)
			return FALSE;
		config->PrivateKeyPEMLength += 1;
	}
	tmp2 = pf_config_get_str(ini, section_certificates, key_private_key_content, FALSE);
	if (tmp2)
	{
		if (strlen(tmp2) < 1)
		{
			WLog_ERR(TAG, "%s/%s has invalid empty value", section_certificates,
			         key_private_key_content);
			return FALSE;
		}
		config->PrivateKeyContent = _strdup(tmp2);
		config->PrivateKeyPEM = pf_config_decode_base64(
		    config->PrivateKeyContent, "PrivateKeyContent", &config->PrivateKeyPEMLength);
		if (!config->PrivateKeyPEM)
			return FALSE;
	}

	if (tmp1 && tmp2)
	{
		WLog_ERR(TAG,
		         "%s/%s and %s/%s are "
		         "mutually exclusive options",
		         section_certificates, key_private_key_file, section_certificates,
		         key_private_key_content);
		return FALSE;
	}
	else if (!tmp1 && !tmp2)
	{
		WLog_ERR(TAG,
		         "%s/%s or %s/%s are "
		         "are required settings",
		         section_certificates, key_private_key_file, section_certificates,
		         key_private_key_content);
		return FALSE;
	}

	return TRUE;
}

proxyConfig* server_config_load_ini(wIniFile* ini)
{
	proxyConfig* config = nullptr;

	WINPR_ASSERT(ini);

	config = calloc(1, sizeof(proxyConfig));
	if (config)
	{
		/* Set default values != 0 */
		config->TargetTlsSecLevel = 1;
		config->ServerHandshakeTimeout = PROXY_DEFAULT_HANDSHAKE_TIMEOUT_MS;

		/* Load from ini */
		if (!pf_config_load_server(ini, config))
			goto out;

		if (!pf_config_load_target(ini, config))
			goto out;

		if (!pf_config_load_codecs(ini, config))
			goto out;

		if (!pf_config_load_channels(ini, config))
			goto out;

		if (!pf_config_load_input(ini, config))
			goto out;

		if (!pf_config_load_security(ini, config))
			goto out;

		if (!pf_config_load_modules(ini, config))
			goto out;

		if (!pf_config_load_certificates(ini, config))
			goto out;
		config->ini = IniFile_Clone(ini);
		if (!config->ini)
			goto out;
	}
	return config;
out:
	WINPR_PRAGMA_DIAG_PUSH
	WINPR_PRAGMA_DIAG_IGNORED_MISMATCHED_DEALLOC
	pf_server_config_free(config);
	WINPR_PRAGMA_DIAG_POP

	return nullptr;
}

BOOL pf_server_config_dump(const char* file)
{
	BOOL rc = FALSE;
	wIniFile* ini = IniFile_New();
	if (!ini)
		return FALSE;

	/* Proxy server configuration */
	if (IniFile_SetKeyValueString(ini, section_server, key_host, "0.0.0.0") < 0)
		goto fail;
	if (IniFile_SetKeyValueInt(ini, section_server, key_port, 3389) < 0)
		goto fail;
	if (IniFile_SetKeyValueString(ini, section_server, key_sam_file,
	                              "optional/path/some/file.sam") < 0)
		goto fail;
	if (IniFile_SetKeyValueInt(ini, section_server, key_handshake_timeout,
	                           PROXY_DEFAULT_HANDSHAKE_TIMEOUT_MS) < 0)
		goto fail;

	/* Target configuration */
	if (IniFile_SetKeyValueString(ini, section_target, key_host, "somehost.example.com") < 0)
		goto fail;
	if (IniFile_SetKeyValueInt(ini, section_target, key_port, 3389) < 0)
		goto fail;
	if (IniFile_SetKeyValueString(ini, section_target, key_target_fixed, bool_str_true) < 0)
		goto fail;
	if (IniFile_SetKeyValueInt(ini, section_target, key_target_tls_seclevel, 1) < 0)
		goto fail;
	if (IniFile_SetKeyValueString(ini, section_target, key_target_user, "optionaltargetuser") < 0)
		goto fail;
	if (IniFile_SetKeyValueString(ini, section_target, key_target_domain, "optionaltargetdomain") <
	    0)
		goto fail;
	if (IniFile_SetKeyValueString(ini, section_target, key_target_pwd, "optionaltargetpassword") <
	    0)
		goto fail;
	if (IniFile_SetKeyValueString(ini, section_target, key_target_scard_auth, bool_str_false) < 0)
		goto fail;
	if (IniFile_SetKeyValueString(ini, section_target, key_target_scard_cert,
	                              "optional/path/some/file.pem.crt") < 0)
		goto fail;
	if (IniFile_SetKeyValueString(ini, section_target, key_target_scard_pem_cert,
	                              "<base64 encoded PEM>") < 0)
		goto fail;
	if (IniFile_SetKeyValueString(ini, section_target, key_target_scard_key,
	                              "optional/path/some/file.pem.key") < 0)
		goto fail;

	if (IniFile_SetKeyValueString(ini, section_target, key_target_scard_pem_key,
	                              "<base64 encoded PEM>") < 0)
		goto fail;
	if (IniFile_SetKeyValueString(ini, section_target, key_target_cert_policy,
	                              "[deny|allow|pinned]") < 0)
		goto fail;
	if (IniFile_SetKeyValueString(ini, section_target, key_target_cert_pem,
	                              "optional/path/some/file.pem.crt") < 0)
		goto fail;
	if (IniFile_SetKeyValueString(ini, section_target, key_target_cert_pem_content,
	                              "<base64 encoded PEM>") < 0)
		goto fail;
	if (IniFile_SetKeyValueString(ini, section_target, key_target_cert_hash,
	                              "<hash type>:<hash hex string>") < 0)
		goto fail;
	if (IniFile_SetKeyValueString(ini, section_target, key_target_cert_store_path,
	                              "optional/path/to/cert/store") < 0)
		goto fail;
	/* Codec configuration */
	if (IniFile_SetKeyValueString(ini, section_codecs, key_codecs_rfx, bool_str_true) < 0)
		goto fail;
	if (IniFile_SetKeyValueString(ini, section_codecs, key_codecs_nsc, bool_str_true) < 0)
		goto fail;

	/* Channel configuration */
	if (IniFile_SetKeyValueString(ini, section_channels, key_channels_gfx, bool_str_true) < 0)
		goto fail;
	if (IniFile_SetKeyValueString(ini, section_channels, key_channels_disp, bool_str_true) < 0)
		goto fail;
	if (IniFile_SetKeyValueString(ini, section_channels, key_channels_clip, bool_str_true) < 0)
		goto fail;
	if (IniFile_SetKeyValueString(ini, section_channels, key_channels_mic, bool_str_true) < 0)
		goto fail;
	if (IniFile_SetKeyValueString(ini, section_channels, key_channels_sound, bool_str_true) < 0)
		goto fail;
	if (IniFile_SetKeyValueString(ini, section_channels, key_channels_rdpdr, bool_str_true) < 0)
		goto fail;
	if (IniFile_SetKeyValueString(ini, section_channels, key_channels_video, bool_str_true) < 0)
		goto fail;
	if (IniFile_SetKeyValueString(ini, section_channels, key_channels_camera, bool_str_true) < 0)
		goto fail;
	if (IniFile_SetKeyValueString(ini, section_channels, key_channels_rails, bool_str_false) < 0)
		goto fail;

	if (IniFile_SetKeyValueString(ini, section_channels, key_channels_blacklist, bool_str_true) < 0)
		goto fail;
	if (IniFile_SetKeyValueString(ini, section_channels, key_channels_pass, "") < 0)
		goto fail;
	if (IniFile_SetKeyValueString(ini, section_channels, key_channels_intercept, "") < 0)
		goto fail;

	/* Input configuration */
	if (IniFile_SetKeyValueString(ini, section_input, key_input_kbd, bool_str_true) < 0)
		goto fail;
	if (IniFile_SetKeyValueString(ini, section_input, key_input_mouse, bool_str_true) < 0)
		goto fail;
	if (IniFile_SetKeyValueString(ini, section_input, key_input_multitouch, bool_str_true) < 0)
		goto fail;

	/* Security settings */
	if (IniFile_SetKeyValueString(ini, section_security, key_security_server_tls, bool_str_true) <
	    0)
		goto fail;
	if (IniFile_SetKeyValueString(ini, section_security, key_security_server_nla, bool_str_false) <
	    0)
		goto fail;
	if (IniFile_SetKeyValueString(ini, section_security, key_security_server_ext, bool_str_false) <
	    0)
		goto fail;
	if (IniFile_SetKeyValueString(ini, section_security, key_security_server_rdp, bool_str_true) <
	    0)
		goto fail;

	if (IniFile_SetKeyValueString(ini, section_security, key_security_client_tls, bool_str_true) <
	    0)
		goto fail;
	if (IniFile_SetKeyValueString(ini, section_security, key_security_client_nla, bool_str_true) <
	    0)
		goto fail;
	if (IniFile_SetKeyValueString(ini, section_security, key_security_client_ext, bool_str_true) <
	    0)
		goto fail;
	if (IniFile_SetKeyValueString(ini, section_security, key_security_client_rdp, bool_str_true) <
	    0)
		goto fail;
	if (IniFile_SetKeyValueString(ini, section_security, key_security_client_fallback,
	                              bool_str_true) < 0)
		goto fail;

	/* Module configuration */
	if (IniFile_SetKeyValueString(ini, section_plugins, key_plugins_modules,
	                              "module1,module2,...") < 0)
		goto fail;
	if (IniFile_SetKeyValueString(ini, section_plugins, key_plugins_required,
	                              "module1,module2,...") < 0)
		goto fail;

	/* Certificate configuration */
	if (IniFile_SetKeyValueString(ini, section_certificates, key_cert_file,
	                              "<absolute path to some certificate file> OR") < 0)
		goto fail;
	if (IniFile_SetKeyValueString(ini, section_certificates, key_cert_content,
	                              "<base64 encoded PEM>") < 0)
		goto fail;

	if (IniFile_SetKeyValueString(ini, section_certificates, key_private_key_file,
	                              "<absolute path to some private key file> OR") < 0)
		goto fail;
	if (IniFile_SetKeyValueString(ini, section_certificates, key_private_key_content,
	                              "<base64 encoded PEM>") < 0)
		goto fail;

	if ((strcmp("stdout", file) == 0) || (strcmp("stderr", file) == 0))
	{
		char* buffer = IniFile_WriteBuffer(ini);
		if (!buffer)
			goto fail;
		FILE* fp = stderr;
		if (strcmp("stdout", file) == 0)
			fp = stdout;
		(void)fprintf(fp, "%s", buffer);
		winpr_zfree(buffer);
	}
	else
	{
		/* store configuration */
		if (IniFile_WriteFile(ini, file) < 0)
			goto fail;
	}

	rc = TRUE;

fail:
	IniFile_Free(ini);
	return rc;
}

proxyConfig* pf_server_config_load_buffer(const char* buffer)
{
	proxyConfig* config = nullptr;
	wIniFile* ini = nullptr;

	ini = IniFile_New();

	if (!ini)
	{
		WLog_ERR(TAG, "IniFile_New() failed!");
		return nullptr;
	}

	if (IniFile_ReadBuffer(ini, buffer) < 0)
	{
		WLog_ERR(TAG, "failed to parse ini: '%s'", buffer);
		goto out;
	}

	config = server_config_load_ini(ini);
out:
	IniFile_Free(ini);
	return config;
}

proxyConfig* pf_server_config_load_file(const char* path)
{
	proxyConfig* config = nullptr;
	wIniFile* ini = IniFile_New();

	if (!ini)
	{
		WLog_ERR(TAG, "IniFile_New() failed!");
		return nullptr;
	}

	if (IniFile_ReadFile(ini, path) < 0)
	{
		WLog_ERR(TAG, "failed to parse ini file: '%s'", path);
		goto out;
	}

	config = server_config_load_ini(ini);
out:
	IniFile_Free(ini);
	return config;
}

static void pf_server_config_print_list(char** list, size_t count)
{
	WINPR_ASSERT(list);
	for (size_t i = 0; i < count; i++)
		WLog_INFO(TAG, "\t\t- %s", list[i]);
}

void pf_server_config_print(const proxyConfig* config)
{
	WINPR_ASSERT(config);
	WLog_INFO(TAG, "Proxy configuration:");

	CONFIG_PRINT_SECTION(section_server);
	CONFIG_PRINT_STR(config, Host);
	CONFIG_PRINT_STR(config, SamFile);
	CONFIG_PRINT_UINT16(config, Port);
	CONFIG_PRINT_UINT32(config, ServerHandshakeTimeout);

	if (config->FixedTarget)
	{
		CONFIG_PRINT_SECTION(section_target);
		CONFIG_PRINT_STR(config, TargetHost);
		CONFIG_PRINT_UINT16(config, TargetPort);
		CONFIG_PRINT_UINT32(config, TargetTlsSecLevel);

		CONFIG_PRINT_STR(config, TargetUser);
		CONFIG_PRINT_STR(config, TargetDomain);
		CONFIG_PRINT_SECRET_STR(config, TargetPassword);

		CONFIG_PRINT_BOOL(config, TargetSmartcardAuth);
		CONFIG_PRINT_SECRET_STR(config, TargetSmartcardCert);
		CONFIG_PRINT_SECRET_STR(config, TargetSmartcardKey);

		WLog_INFO(TAG, "\t\t%s%s: %s", section_target, key_target_cert_policy,
		          pf_config_policy_to_str(config->TargetCertPolicy));
		CONFIG_PRINT_SECRET_STR(config, TargetCertPEM);
		CONFIG_PRINT_SECRET_STR(config, TargetCertHash);
	}

	CONFIG_PRINT_SECTION(section_input);
	CONFIG_PRINT_BOOL(config, Keyboard);
	CONFIG_PRINT_BOOL(config, Mouse);
	CONFIG_PRINT_BOOL(config, Multitouch);

	CONFIG_PRINT_SECTION(section_security);
	CONFIG_PRINT_BOOL(config, ServerNlaSecurity);
	CONFIG_PRINT_BOOL(config, ServerExtSecurity);
	CONFIG_PRINT_BOOL(config, ServerTlsSecurity);
	CONFIG_PRINT_BOOL(config, ServerRdpSecurity);
	CONFIG_PRINT_BOOL(config, ClientNlaSecurity);
	CONFIG_PRINT_BOOL(config, ClientExtSecurity);
	CONFIG_PRINT_BOOL(config, ClientTlsSecurity);
	CONFIG_PRINT_BOOL(config, ClientRdpSecurity);
	CONFIG_PRINT_BOOL(config, ClientAllowFallbackToTls);

	CONFIG_PRINT_SECTION(section_codecs);
	CONFIG_PRINT_BOOL(config, RFX);
	CONFIG_PRINT_BOOL(config, NSC);

	CONFIG_PRINT_SECTION(section_channels);
	CONFIG_PRINT_BOOL(config, GFX);
	CONFIG_PRINT_BOOL(config, DisplayControl);
	CONFIG_PRINT_BOOL(config, Clipboard);
	CONFIG_PRINT_BOOL(config, AudioOutput);
	CONFIG_PRINT_BOOL(config, AudioInput);
	CONFIG_PRINT_BOOL(config, DeviceRedirection);
	CONFIG_PRINT_BOOL(config, VideoRedirection);
	CONFIG_PRINT_BOOL(config, CameraRedirection);
	CONFIG_PRINT_BOOL(config, RemoteApp);
	CONFIG_PRINT_BOOL(config, PassthroughIsBlacklist);

	if (config->PassthroughCount)
	{
		WLog_INFO(TAG, "\tStatic Channels Proxy:");
		pf_server_config_print_list(config->Passthrough, config->PassthroughCount);
	}

	if (config->InterceptCount)
	{
		WLog_INFO(TAG, "\tStatic Channels Proxy-Intercept:");
		pf_server_config_print_list(config->Intercept, config->InterceptCount);
	}

	/* modules */
	CONFIG_PRINT_SECTION_KEY(section_plugins, key_plugins_modules);
	for (size_t x = 0; x < config->ModulesCount; x++)
		CONFIG_PRINT_STR(config, Modules[x]);

	/* Required plugins */
	CONFIG_PRINT_SECTION_KEY(section_plugins, key_plugins_required);
	for (size_t x = 0; x < config->RequiredPluginsCount; x++)
		CONFIG_PRINT_STR(config, RequiredPlugins[x]);

	CONFIG_PRINT_SECTION(section_certificates);
	CONFIG_PRINT_STR(config, CertificateFile);
	CONFIG_PRINT_SECRET_STR(config, CertificateContent);
	CONFIG_PRINT_STR(config, PrivateKeyFile);
	CONFIG_PRINT_SECRET_STR(config, PrivateKeyContent);
}

void pf_server_config_free(proxyConfig* config)
{
	if (config == nullptr)
		return;

	winpr_zfree(config->Host);
	winpr_zfree(config->SamFile);
	winpr_zfree(config->TargetHost);
	winpr_zfree(config->TargetUser);
	winpr_zfree(config->TargetDomain);
	winpr_zfree(config->TargetPassword);
	winpr_znfree(config->TargetSmartcardCert, config->TargetSmartcardCertLength);
	winpr_znfree(config->TargetSmartcardKey, config->TargetSmartcardKeyLength);
	winpr_zfree(config->TargetCertHash);
	winpr_znfree(config->TargetCertPEM, config->TargetCertPEMLength);

	CommandLineParserFree(config->Passthrough);
	CommandLineParserFree(config->Intercept);
	CommandLineParserFree(config->Modules);
	CommandLineParserFree(config->RequiredPlugins);

	winpr_zfree(config->CertificateFile);
	winpr_zfree(config->CertificateContent);
	winpr_znfree(config->CertificatePEM, config->CertificatePEMLength);
	winpr_zfree(config->PrivateKeyFile);
	winpr_zfree(config->PrivateKeyContent);
	winpr_znfree(config->PrivateKeyPEM, config->PrivateKeyPEMLength);
	IniFile_Free(config->ini);
	free(config);
}

size_t pf_config_required_plugins_count(const proxyConfig* config)
{
	WINPR_ASSERT(config);
	return config->RequiredPluginsCount;
}

const char* pf_config_required_plugin(const proxyConfig* config, size_t index)
{
	WINPR_ASSERT(config);
	if (index >= config->RequiredPluginsCount)
		return nullptr;

	return config->RequiredPlugins[index];
}

size_t pf_config_modules_count(const proxyConfig* config)
{
	WINPR_ASSERT(config);
	return config->ModulesCount;
}

const char** pf_config_modules(const proxyConfig* config)
{
	union
	{
		char** ppc;
		const char** cppc;
	} cnv;

	WINPR_ASSERT(config);

	cnv.ppc = config->Modules;
	return cnv.cppc;
}

WINPR_ATTR_NODISCARD
static BOOL pf_config_copy_string_n(char** dst, const char* src, size_t size)
{
	*dst = nullptr;

	if (src && (size > 0))
	{
		if (size > SIZE_MAX - 1)
			return FALSE;
		*dst = calloc(size + 1ull, sizeof(char));
		if (!*dst)
			return FALSE;
		memcpy(*dst, src, size);
	}

	return TRUE;
}

WINPR_ATTR_NODISCARD
static BOOL pf_config_copy_string_list(char*** dst, size_t* size, char** src, size_t srcSize)
{
	WINPR_ASSERT(dst);
	WINPR_ASSERT(size);
	WINPR_ASSERT(src || (srcSize == 0));

	*dst = nullptr;
	*size = 0;
	if (srcSize > INT32_MAX)
		return FALSE;

	if (srcSize != 0)
	{
		char* csv = CommandLineToCommaSeparatedValues((INT32)srcSize, src);
		*dst = CommandLineParseCommaSeparatedValues(csv, size);
		winpr_zfree(csv);
	}

	return TRUE;
}

BOOL pf_config_clone(proxyConfig** dst, const proxyConfig* config)
{
	proxyConfig* tmp = calloc(1, sizeof(proxyConfig));

	WINPR_ASSERT(dst);
	WINPR_ASSERT(config);

	if (!tmp)
		return FALSE;

	*tmp = *config;

	if (!pf_config_copy_string(&tmp->Host, config->Host))
		goto fail;
	if (!pf_config_copy_string(&tmp->SamFile, config->SamFile))
		goto fail;
	if (!pf_config_copy_string(&tmp->TargetHost, config->TargetHost))
		goto fail;
	if (!pf_config_copy_string(&tmp->TargetUser, config->TargetUser))
		goto fail;
	if (!pf_config_copy_string(&tmp->TargetDomain, config->TargetDomain))
		goto fail;
	if (!pf_config_copy_string(&tmp->TargetPassword, config->TargetPassword))
		goto fail;
	if (!pf_config_copy_string_n(&tmp->TargetSmartcardCert, config->TargetSmartcardCert,
	                             config->TargetSmartcardCertLength))
		goto fail;
	if (!pf_config_copy_string_n(&tmp->TargetSmartcardKey, config->TargetSmartcardKey,
	                             config->TargetSmartcardKeyLength))
		goto fail;
	if (!pf_config_copy_string_list(&tmp->Passthrough, &tmp->PassthroughCount, config->Passthrough,
	                                config->PassthroughCount))
		goto fail;
	if (!pf_config_copy_string_list(&tmp->Intercept, &tmp->InterceptCount, config->Intercept,
	                                config->InterceptCount))
		goto fail;
	if (!pf_config_copy_string_list(&tmp->Modules, &tmp->ModulesCount, config->Modules,
	                                config->ModulesCount))
		goto fail;
	if (!pf_config_copy_string_list(&tmp->RequiredPlugins, &tmp->RequiredPluginsCount,
	                                config->RequiredPlugins, config->RequiredPluginsCount))
		goto fail;
	if (!pf_config_copy_string(&tmp->CertificateFile, config->CertificateFile))
		goto fail;
	if (!pf_config_copy_string(&tmp->CertificateContent, config->CertificateContent))
		goto fail;
	if (!pf_config_copy_string_n(&tmp->CertificatePEM, config->CertificatePEM,
	                             config->CertificatePEMLength))
		goto fail;
	if (!pf_config_copy_string(&tmp->PrivateKeyFile, config->PrivateKeyFile))
		goto fail;
	if (!pf_config_copy_string(&tmp->PrivateKeyContent, config->PrivateKeyContent))
		goto fail;
	if (!pf_config_copy_string_n(&tmp->PrivateKeyPEM, config->PrivateKeyPEM,
	                             config->PrivateKeyPEMLength))
		goto fail;
	if (!pf_config_copy_string(&tmp->TargetCertPEM, config->TargetCertPEM))
		goto fail;
	if (!pf_config_copy_string(&tmp->TargetCertHash, config->TargetCertHash))
		goto fail;
	tmp->ini = IniFile_Clone(config->ini);
	if (!tmp->ini)
		goto fail;

	*dst = tmp;
	return TRUE;

fail:
	WINPR_PRAGMA_DIAG_PUSH
	WINPR_PRAGMA_DIAG_IGNORED_MISMATCHED_DEALLOC
	pf_server_config_free(tmp);
	WINPR_PRAGMA_DIAG_POP
	return FALSE;
}

struct config_plugin_data
{
	proxyPluginsManager* mgr;
	const proxyConfig* config;
};

static const char config_plugin_name[] = "config";
static const char config_plugin_desc[] =
    "A plugin filtering according to proxy configuration file rules";

WINPR_ATTR_NODISCARD
static BOOL config_plugin_unload(proxyPlugin* plugin)
{
	WINPR_ASSERT(plugin);

	/* Here we have to free up our custom data storage. */
	if (plugin)
	{
		free(plugin->custom);
		plugin->custom = nullptr;
	}

	return TRUE;
}

WINPR_ATTR_NODISCARD
static BOOL config_plugin_keyboard_event(proxyPlugin* plugin, WINPR_ATTR_UNUSED proxyData* pdata,
                                         void* param)
{
	BOOL rc = 0;
	const struct config_plugin_data* custom = nullptr;
	const proxyConfig* cfg = nullptr;
	const proxyKeyboardEventInfo* event_data = (const proxyKeyboardEventInfo*)(param);

	WINPR_ASSERT(plugin);
	WINPR_ASSERT(pdata);
	WINPR_ASSERT(event_data);

	WINPR_UNUSED(event_data);

	custom = plugin->custom;
	WINPR_ASSERT(custom);

	cfg = custom->config;
	WINPR_ASSERT(cfg);

	rc = cfg->Keyboard;
	WLog_DBG(TAG, "%s", boolstr(rc));
	return rc;
}

WINPR_ATTR_NODISCARD
static BOOL config_plugin_unicode_event(proxyPlugin* plugin, WINPR_ATTR_UNUSED proxyData* pdata,
                                        void* param)
{
	BOOL rc = 0;
	const struct config_plugin_data* custom = nullptr;
	const proxyConfig* cfg = nullptr;
	const proxyUnicodeEventInfo* event_data = (const proxyUnicodeEventInfo*)(param);

	WINPR_ASSERT(plugin);
	WINPR_ASSERT(pdata);
	WINPR_ASSERT(event_data);

	WINPR_UNUSED(event_data);

	custom = plugin->custom;
	WINPR_ASSERT(custom);

	cfg = custom->config;
	WINPR_ASSERT(cfg);

	rc = cfg->Keyboard;
	WLog_DBG(TAG, "%s", boolstr(rc));
	return rc;
}

WINPR_ATTR_NODISCARD
static BOOL config_plugin_mouse_event(proxyPlugin* plugin, WINPR_ATTR_UNUSED proxyData* pdata,
                                      void* param)
{
	BOOL rc = 0;
	const struct config_plugin_data* custom = nullptr;
	const proxyConfig* cfg = nullptr;
	const proxyMouseEventInfo* event_data = (const proxyMouseEventInfo*)(param);

	WINPR_ASSERT(plugin);
	WINPR_ASSERT(pdata);
	WINPR_ASSERT(event_data);

	WINPR_UNUSED(event_data);

	custom = plugin->custom;
	WINPR_ASSERT(custom);

	cfg = custom->config;
	WINPR_ASSERT(cfg);

	rc = cfg->Mouse;
	return rc;
}

WINPR_ATTR_NODISCARD
static BOOL config_plugin_mouse_ex_event(proxyPlugin* plugin, WINPR_ATTR_UNUSED proxyData* pdata,
                                         void* param)
{
	BOOL rc = 0;
	const struct config_plugin_data* custom = nullptr;
	const proxyConfig* cfg = nullptr;
	const proxyMouseExEventInfo* event_data = (const proxyMouseExEventInfo*)(param);

	WINPR_ASSERT(plugin);
	WINPR_ASSERT(pdata);
	WINPR_ASSERT(event_data);

	WINPR_UNUSED(event_data);

	custom = plugin->custom;
	WINPR_ASSERT(custom);

	cfg = custom->config;
	WINPR_ASSERT(cfg);

	rc = cfg->Mouse;
	return rc;
}

WINPR_ATTR_NODISCARD
static BOOL config_plugin_client_channel_data(WINPR_ATTR_UNUSED proxyPlugin* plugin,
                                              WINPR_ATTR_UNUSED proxyData* pdata, void* param)
{
	const proxyChannelDataEventInfo* channel = (const proxyChannelDataEventInfo*)(param);

	WINPR_ASSERT(plugin);
	WINPR_ASSERT(pdata);
	WINPR_ASSERT(channel);

	WLog_DBG(TAG, "%s [0x%04" PRIx16 "] got %" PRIuz, channel->channel_name, channel->channel_id,
	         channel->data_len);
	return TRUE;
}

WINPR_ATTR_NODISCARD
static BOOL config_plugin_server_channel_data(WINPR_ATTR_UNUSED proxyPlugin* plugin,
                                              WINPR_ATTR_UNUSED proxyData* pdata, void* param)
{
	const proxyChannelDataEventInfo* channel = (const proxyChannelDataEventInfo*)(param);

	WINPR_ASSERT(plugin);
	WINPR_ASSERT(pdata);
	WINPR_ASSERT(channel);

	WLog_DBG(TAG, "%s [0x%04" PRIx16 "] got %" PRIuz, channel->channel_name, channel->channel_id,
	         channel->data_len);
	return TRUE;
}

WINPR_ATTR_NODISCARD
static BOOL config_plugin_dynamic_channel_create(proxyPlugin* plugin, proxyData* pdata, void* param)
{
	BOOL accept = 0;
	const proxyChannelDataEventInfo* channel = (const proxyChannelDataEventInfo*)(param);

	WINPR_ASSERT(plugin);
	WINPR_ASSERT(pdata);
	WINPR_ASSERT(channel);

	const struct config_plugin_data* custom = plugin->custom;
	WINPR_ASSERT(custom);

	const proxyConfig* cfg = custom->config;
	WINPR_ASSERT(cfg);

	pf_utils_channel_mode rc = pf_utils_get_channel_mode(cfg, channel->channel_name);
	switch (rc)
	{

		case PF_UTILS_CHANNEL_INTERCEPT:
		case PF_UTILS_CHANNEL_PASSTHROUGH:
			accept = TRUE;
			break;
		case PF_UTILS_CHANNEL_BLOCK:
		default:
			accept = FALSE;
			break;
	}

	if (accept)
	{
		if (strncmp(RDPGFX_DVC_CHANNEL_NAME, channel->channel_name,
		            sizeof(RDPGFX_DVC_CHANNEL_NAME)) == 0)
			accept = cfg->GFX;
		else if (strncmp(RDPSND_DVC_CHANNEL_NAME, channel->channel_name,
		                 sizeof(RDPSND_DVC_CHANNEL_NAME)) == 0)
			accept = cfg->AudioOutput;
		else if (strncmp(RDPSND_LOSSY_DVC_CHANNEL_NAME, channel->channel_name,
		                 sizeof(RDPSND_LOSSY_DVC_CHANNEL_NAME)) == 0)
			accept = cfg->AudioOutput;
		else if (strncmp(AUDIN_DVC_CHANNEL_NAME, channel->channel_name,
		                 sizeof(AUDIN_DVC_CHANNEL_NAME)) == 0)
			accept = cfg->AudioInput;
		else if (strncmp(AINPUT_DVC_CHANNEL_NAME, channel->channel_name,
		                 sizeof(AINPUT_DVC_CHANNEL_NAME)) == 0)
			accept = cfg->Mouse;
		else if (strncmp(RDPEI_DVC_CHANNEL_NAME, channel->channel_name,
		                 sizeof(RDPEI_DVC_CHANNEL_NAME)) == 0)
			accept = cfg->Multitouch;
		else if (strncmp(TSMF_DVC_CHANNEL_NAME, channel->channel_name,
		                 sizeof(TSMF_DVC_CHANNEL_NAME)) == 0)
			accept = cfg->VideoRedirection;
		else if (strncmp(VIDEO_CONTROL_DVC_CHANNEL_NAME, channel->channel_name,
		                 sizeof(VIDEO_CONTROL_DVC_CHANNEL_NAME)) == 0)
			accept = cfg->VideoRedirection;
		else if (strncmp(VIDEO_DATA_DVC_CHANNEL_NAME, channel->channel_name,
		                 sizeof(VIDEO_DATA_DVC_CHANNEL_NAME)) == 0)
			accept = cfg->VideoRedirection;
		/* The per device channels have client chosen names that are only announced on the
		 * enumerator channel, so filter that one. */
		else if (strncmp(RDPECAM_CONTROL_DVC_CHANNEL_NAME, channel->channel_name,
		                 sizeof(RDPECAM_CONTROL_DVC_CHANNEL_NAME)) == 0)
			accept = cfg->CameraRedirection;
		else if (strncmp(DISP_DVC_CHANNEL_NAME, channel->channel_name,
		                 sizeof(DISP_DVC_CHANNEL_NAME)) == 0)
			accept = cfg->DisplayControl;
		else if (strncmp(RDPECI_DVC_CHANNEL_NAME, channel->channel_name,
		                 sizeof(RDPECI_DVC_CHANNEL_NAME)) == 0)
			accept = pf_config_core_input_allowed(cfg, pdata->module);
		/* [MS-RDPEUSB] 2.1 Transport defines the channel name in uppercase letters */
		else if (_stricmp(URBDRC_DVC_CHANNEL_NAME, channel->channel_name) == 0)
			accept = cfg->DeviceRedirection;
		/* [MS-RDPEPNP] 2.1 Transport, plug and play devices */
		else if ((strcmp("PNPDR", channel->channel_name) == 0) ||
		         (strcmp("FileRedirectorChannel", channel->channel_name) == 0))
			accept = cfg->DeviceRedirection;
	}

	WLog_DBG(TAG, "%s [0x%04" PRIx16 "]: %s", channel->channel_name, channel->channel_id,
	         boolstr(accept));
	return accept;
}

BOOL pf_config_core_input_allowed(const proxyConfig* cfg, proxyModule* module)
{
	WINPR_ASSERT(cfg);
	WINPR_ASSERT(module);

	/* [MS-RDPECI] carries keyboard and mouse events the proxy does not look at.
	 * Without this channel the input stays on the main channel, where it is filtered. */
	if (!cfg->Keyboard || !cfg->Mouse)
		return FALSE;
	return !pf_modules_filter_input(module, config_plugin_name);
}

BOOL pf_config_static_channel_allowed(const proxyConfig* cfg, const char* name)
{
	BOOL accept = FALSE;

	WINPR_ASSERT(cfg);
	WINPR_ASSERT(name);

	pf_utils_channel_mode rc = pf_utils_get_channel_mode(cfg, name);
	switch (rc)
	{
		case PF_UTILS_CHANNEL_INTERCEPT:
		case PF_UTILS_CHANNEL_PASSTHROUGH:
			accept = TRUE;
			break;
		case PF_UTILS_CHANNEL_BLOCK:
		default:
			accept = FALSE;
			break;
	}
	if (accept)
	{
		if (strncmp(CLIPRDR_SVC_CHANNEL_NAME, name, sizeof(CLIPRDR_SVC_CHANNEL_NAME)) == 0)
			accept = cfg->Clipboard;
		else if (strncmp(RDPSND_CHANNEL_NAME, name, sizeof(RDPSND_CHANNEL_NAME)) == 0)
			accept = cfg->AudioOutput;
		else if (strncmp(RDPDR_SVC_CHANNEL_NAME, name, sizeof(RDPDR_SVC_CHANNEL_NAME)) == 0)
			accept = cfg->DeviceRedirection;
		else if (strncmp(RAIL_SVC_CHANNEL_NAME, name, sizeof(RAIL_SVC_CHANNEL_NAME)) == 0)
			accept = cfg->RemoteApp;
	}

	return accept;
}

WINPR_ATTR_NODISCARD
static BOOL config_plugin_channel_create(proxyPlugin* plugin, WINPR_ATTR_UNUSED proxyData* pdata,
                                         void* param)
{
	const proxyChannelDataEventInfo* channel = (const proxyChannelDataEventInfo*)(param);

	WINPR_ASSERT(plugin);
	WINPR_ASSERT(pdata);
	WINPR_ASSERT(channel);

	const struct config_plugin_data* custom = plugin->custom;
	WINPR_ASSERT(custom);

	const proxyConfig* cfg = custom->config;
	WINPR_ASSERT(cfg);

	const BOOL accept = pf_config_static_channel_allowed(cfg, channel->channel_name);
	WLog_DBG(TAG, "%s [static]: %s", channel->channel_name, boolstr(accept));
	return accept;
}

BOOL pf_config_plugin(proxyPluginsManager* plugins_manager, void* userdata)
{
	struct config_plugin_data* custom = nullptr;
	proxyPlugin plugin = WINPR_C_ARRAY_INIT;

	plugin.name = config_plugin_name;
	plugin.description = config_plugin_desc;
	plugin.PluginUnload = config_plugin_unload;

	plugin.KeyboardEvent = config_plugin_keyboard_event;
	plugin.UnicodeEvent = config_plugin_unicode_event;
	plugin.MouseEvent = config_plugin_mouse_event;
	plugin.MouseExEvent = config_plugin_mouse_ex_event;
	plugin.ClientChannelData = config_plugin_client_channel_data;
	plugin.ServerChannelData = config_plugin_server_channel_data;
	plugin.ChannelCreate = config_plugin_channel_create;
	plugin.DynamicChannelCreate = config_plugin_dynamic_channel_create;
	plugin.userdata = userdata;

	custom = calloc(1, sizeof(struct config_plugin_data));
	if (!custom)
		return FALSE;

	custom->mgr = plugins_manager;
	custom->config = userdata;

	plugin.custom = custom;
	plugin.userdata = userdata;

	return plugins_manager->RegisterPlugin(plugins_manager, &plugin);
}

const char* pf_config_get(const proxyConfig* config, const char* section, const char* key)
{
	WINPR_ASSERT(config);
	WINPR_ASSERT(config->ini);
	WINPR_ASSERT(section);
	WINPR_ASSERT(key);

	return IniFile_GetKeyValueString(config->ini, section, key);
}

const char* pf_config_policy_to_str(FreeRDP_ProxyCertPolicy policy)
{
	switch (policy)
	{
		case FREERDP_PROXY_CERT_POLICY_ALLOW:
			return "allow";
		case FREERDP_PROXY_CERT_POLICY_PINNED:
			return "pinned";
		case FREERDP_PROXY_CERT_POLICY_VERIFIED:
			return "verified";
		case FREERDP_PROXY_CERT_POLICY_VERIFIED_HOST_MATCH:
			return "verified-with-host-match";
		case FREERDP_PROXY_CERT_POLICY_DENY:
		default:
			return "deny";
	}
}

FreeRDP_ProxyCertPolicy pf_config_policy_from_str(const char* val)
{
	if (!val)
		return FREERDP_PROXY_CERT_POLICY_DENY;
	if (_stricmp(val, "allow") == 0)
		return FREERDP_PROXY_CERT_POLICY_ALLOW;
	if (_stricmp(val, "pinned") == 0)
		return FREERDP_PROXY_CERT_POLICY_PINNED;
	if (_stricmp(val, "verified-with-host-match") == 0)
		return FREERDP_PROXY_CERT_POLICY_VERIFIED_HOST_MATCH;
	if (_stricmp(val, "verified") == 0)
		return FREERDP_PROXY_CERT_POLICY_VERIFIED;
	return FREERDP_PROXY_CERT_POLICY_DENY;
}
