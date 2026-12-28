#include <stdio.h>
#include <string.h>

#include <freerdp/client.h>
#include <freerdp/settings.h>
#include <freerdp/crypto/privatekey.h>
#include <freerdp/server/proxy/proxy_context.h>
#include <freerdp/private/proxy_client.h>

#define CHECK(cond)                                                                        \
	do                                                                                     \
	{                                                                                      \
		if (!(cond))                                                                       \
		{                                                                                  \
			(void)fprintf(stderr, "%s:%d: check failed: %s\n", __func__, __LINE__, #cond); \
			goto fail;                                                                     \
		}                                                                                  \
	} while (0)

static BOOL string_equals(const rdpSettings* settings, FreeRDP_Settings_Keys_String id,
                          const char* expected)
{
	const char* value = freerdp_settings_get_string(settings, id);
	return value && (strcmp(value, expected) == 0);
}

static BOOL set_key(rdpSettings* settings)
{
	rdpPrivateKey* key = freerdp_key_new();
	if (!key)
		return FALSE;
	/* a real key, so that a retained copy can be told apart from an empty one */
	if (!freerdp_key_generate(key, "RSA", 1, 2048))
	{
		freerdp_key_free(key);
		return FALSE;
	}
	return freerdp_settings_set_pointer_len(settings, FreeRDP_RdpServerRsaKey, key, 1);
}

/* Settings the copy is expected to take over from the source */
static BOOL set_source_values(rdpSettings* src)
{
	return freerdp_settings_set_string(src, FreeRDP_ConfigPath, "/source/config") &&
	       freerdp_settings_set_string(src, FreeRDP_CertificateName, "source-certificate") &&
	       freerdp_settings_set_string(src, FreeRDP_Username, "source-user") &&
	       freerdp_settings_set_uint32(src, FreeRDP_DesktopWidth, 1234) &&
	       freerdp_settings_set_uint32(src, FreeRDP_ColorDepth, 16) &&
	       freerdp_settings_set_bool(src, FreeRDP_SupportGraphicsPipeline, TRUE) &&
	       freerdp_settings_set_bool(src, FreeRDP_RemoteFxCodec, TRUE) &&
	       freerdp_settings_set_bool(src, FreeRDP_NSCodec, TRUE) &&
	       freerdp_settings_set_bool(src, FreeRDP_ExternalCertificateManagement, FALSE);
}

static BOOL set_destination_values(rdpSettings* dst)
{
	return freerdp_settings_set_string(dst, FreeRDP_ConfigPath, "/destination/config") &&
	       freerdp_settings_set_string(dst, FreeRDP_CertificateName, "destination-certificate") &&
	       freerdp_settings_set_string(dst, FreeRDP_Username, "destination-user") &&
	       freerdp_settings_set_uint32(dst, FreeRDP_DesktopWidth, 800) &&
	       freerdp_settings_set_uint32(dst, FreeRDP_ColorDepth, 32) &&
	       freerdp_settings_set_bool(dst, FreeRDP_SupportGraphicsPipeline, FALSE) &&
	       freerdp_settings_set_bool(dst, FreeRDP_RemoteFxCodec, FALSE) &&
	       freerdp_settings_set_bool(dst, FreeRDP_NSCodec, FALSE);
}

/* Behaviour common to both use cases */
static BOOL check_common(const rdpSettings* dst)
{
	CHECK(string_equals(dst, FreeRDP_ConfigPath, "/destination/config"));
	CHECK(string_equals(dst, FreeRDP_CertificateName, "destination-certificate"));
	CHECK(string_equals(dst, FreeRDP_Username, "source-user"));
	CHECK(freerdp_settings_get_uint32(dst, FreeRDP_DesktopWidth) == 1234);
	CHECK(freerdp_settings_get_uint32(dst, FreeRDP_ColorDepth) == 16);
	CHECK(freerdp_settings_get_bool(dst, FreeRDP_SupportGraphicsPipeline));
	CHECK(freerdp_settings_get_bool(dst, FreeRDP_RemoteFxCodec));
	CHECK(freerdp_settings_get_bool(dst, FreeRDP_NSCodec));
	CHECK(freerdp_settings_get_bool(dst, FreeRDP_ExternalCertificateManagement));
	return TRUE;
fail:
	return FALSE;
}

/* Initial client settings, created from the settings of the connected peer */
static BOOL test_initial_client_settings(void)
{
	BOOL rc = FALSE;
	int dst_instance = 0;
	int src_instance = 0;
	rdpSettings* dst = freerdp_settings_new(0);
	rdpSettings* src = freerdp_settings_new(FREERDP_SETTINGS_SERVER_MODE);

	CHECK(dst && src);
	CHECK(set_destination_values(dst));
	CHECK(set_source_values(src));
	CHECK(freerdp_settings_set_pointer(dst, FreeRDP_instance, &dst_instance));
	CHECK(freerdp_settings_set_pointer(src, FreeRDP_instance, &src_instance));
	CHECK(set_key(src));

	CHECK(pf_context_copy_settings(dst, src));

	CHECK(check_common(dst));
	CHECK(!freerdp_settings_get_bool(dst, FreeRDP_ServerMode));
	CHECK(freerdp_settings_get_pointer(dst, FreeRDP_instance) == &dst_instance);
	/* The source key is dropped. The destination is not left without one though,
	 * set_pointer_len(nullptr, 1) allocates an empty key. It has no PEM representation. */
	const rdpPrivateKey* dst_key = freerdp_settings_get_pointer(dst, FreeRDP_RdpServerRsaKey);
	CHECK(dst_key);
	CHECK(!freerdp_key_get_pem(dst_key, nullptr, nullptr));

	/* the source is left alone */
	const rdpPrivateKey* src_key = freerdp_settings_get_pointer(src, FreeRDP_RdpServerRsaKey);
	CHECK(src_key);
	CHECK(freerdp_key_get_bits(src_key) == 2048);

	rc = TRUE;
fail:
	freerdp_settings_free(dst);
	freerdp_settings_free(src);
	return rc;
}

/* Target settings applied back to the peer before the reactivation sequence */
static BOOL test_reactivation_settings(void)
{
	BOOL rc = FALSE;
	int dst_instance = 0;
	int src_instance = 0;
	rdpSettings* dst = freerdp_settings_new(FREERDP_SETTINGS_SERVER_MODE);
	rdpSettings* src = freerdp_settings_new(0);

	CHECK(dst && src);
	CHECK(set_destination_values(dst));
	CHECK(set_source_values(src));
	CHECK(freerdp_settings_set_pointer(dst, FreeRDP_instance, &dst_instance));
	CHECK(freerdp_settings_set_pointer(src, FreeRDP_instance, &src_instance));
	CHECK(set_key(dst));

	CHECK(pf_context_copy_settings(dst, src));

	CHECK(check_common(dst));
	CHECK(freerdp_settings_get_bool(dst, FreeRDP_ServerMode));

	/* Unlike the initial client settings these are not preserved, the source wins */
	CHECK(freerdp_settings_get_pointer(dst, FreeRDP_instance) == &src_instance);
	CHECK(!freerdp_settings_get_pointer(dst, FreeRDP_RdpServerRsaKey));

	rc = TRUE;
fail:
	freerdp_settings_free(dst);
	freerdp_settings_free(src);
	return rc;
}

static BOOL test_create_client_context(void)
{
	BOOL rc = FALSE;
	pClientContext* pc = nullptr;
	rdpSettings* src = freerdp_settings_new(FREERDP_SETTINGS_SERVER_MODE);

	CHECK(src);
	CHECK(set_source_values(src));

	pc = pf_context_create_client_context(src);
	CHECK(pc);

	const rdpSettings* dst = pc->cctx.context.settings;
	CHECK(!freerdp_settings_get_bool(dst, FreeRDP_ServerMode));
	CHECK(string_equals(dst, FreeRDP_Username, "source-user"));
	CHECK(!string_equals(dst, FreeRDP_ConfigPath, "/source/config"));
	CHECK(!string_equals(dst, FreeRDP_CertificateName, "source-certificate"));
	CHECK(freerdp_settings_get_pointer(dst, FreeRDP_instance) == pc->cctx.context.instance);
	CHECK(freerdp_settings_get_bool(dst, FreeRDP_ExternalCertificateManagement));

	rc = TRUE;
fail:
	if (pc)
		freerdp_client_context_free(&pc->cctx.context);
	freerdp_settings_free(src);
	return rc;
}

static BOOL test_invalid_arguments(void)
{
	BOOL rc = FALSE;
	rdpSettings* settings = freerdp_settings_new(0);

	CHECK(settings);
	CHECK(!pf_context_copy_settings(nullptr, settings));
	CHECK(!pf_context_copy_settings(settings, nullptr));
	CHECK(!pf_context_copy_settings(nullptr, nullptr));

	rc = TRUE;
fail:
	freerdp_settings_free(settings);
	return rc;
}

int TestFreeRDPProxyCopySettings(WINPR_ATTR_UNUSED int argc, WINPR_ATTR_UNUSED char* argv[])
{
	if (!test_initial_client_settings())
		return -1;
	if (!test_reactivation_settings())
		return -1;
	if (!test_create_client_context())
		return -1;
	if (!test_invalid_arguments())
		return -1;
	return 0;
}
