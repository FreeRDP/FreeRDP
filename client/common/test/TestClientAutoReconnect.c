#include <stdio.h>

#include <winpr/crt.h>

#include <freerdp/freerdp.h>
#include <freerdp/client.h>
#include <freerdp/transport_io.h>

#define MAX_RETRIES 5

static size_t s_attempts = 0;
static UINT32 s_connectError = FREERDP_ERROR_SUCCESS;

/* Stands in for the server: every reconnect attempt fails with s_connectError. */
WINPR_ATTR_NODISCARD
static int test_tcp_connect(rdpContext* context, WINPR_ATTR_UNUSED rdpSettings* settings,
                            WINPR_ATTR_UNUSED const char* hostname, WINPR_ATTR_UNUSED int port,
                            WINPR_ATTR_UNUSED DWORD timeout)
{
	freerdp_set_last_error_log(context, s_connectError);
	return -1;
}

WINPR_ATTR_NODISCARD
static SSIZE_T test_retry_dialog(WINPR_ATTR_UNUSED freerdp* instance,
                                 WINPR_ATTR_UNUSED const char* what, size_t current,
                                 WINPR_ATTR_UNUSED void* userarg)
{
	s_attempts = current + 1;
	return 0;
}

WINPR_ATTR_NODISCARD
static BOOL test_reconnect(UINT32 connectError, size_t expectedAttempts)
{
	BOOL rc = FALSE;
	RDP_CLIENT_ENTRY_POINTS clientEntryPoints = WINPR_C_ARRAY_INIT;
	clientEntryPoints.Size = sizeof(RDP_CLIENT_ENTRY_POINTS);
	clientEntryPoints.Version = RDP_CLIENT_INTERFACE_VERSION;
	clientEntryPoints.ContextSize = sizeof(rdpClientContext);

	rdpContext* context = freerdp_client_context_new(&clientEntryPoints);
	if (!context)
		return FALSE;

	s_attempts = 0;
	s_connectError = connectError;
	context->instance->RetryDialog = test_retry_dialog;

	rdpSettings* settings = context->settings;
	if (!freerdp_settings_set_string(settings, FreeRDP_ServerHostname, "127.0.0.1") ||
	    !freerdp_settings_set_bool(settings, FreeRDP_AutoReconnectionEnabled, TRUE) ||
	    !freerdp_settings_set_uint32(settings, FreeRDP_AutoReconnectMaxRetries, MAX_RETRIES))
		goto fail;

	const rdpTransportIo* defaultIo = freerdp_get_io_callbacks(context);
	if (!defaultIo)
		goto fail;
	rdpTransportIo io = *defaultIo;
	io.TCPConnect = test_tcp_connect;
	if (!freerdp_set_io_callbacks(context, &io))
		goto fail;

	if (client_auto_reconnect_ex(context->instance, nullptr))
	{
		(void)fprintf(stderr, "[%s] reconnect succeeded\n",
		              freerdp_get_last_error_name(connectError));
		goto fail;
	}

	if (s_attempts != expectedAttempts)
	{
		(void)fprintf(stderr, "[%s] expected %" PRIuz " attempts, got %" PRIuz "\n",
		              freerdp_get_last_error_name(connectError), expectedAttempts, s_attempts);
		goto fail;
	}

	const UINT32 lastError = freerdp_get_last_error(context);
	if (lastError != connectError)
	{
		(void)fprintf(stderr, "[%s] last error is %s\n", freerdp_get_last_error_name(connectError),
		              freerdp_get_last_error_name(lastError));
		goto fail;
	}

	rc = TRUE;
fail:
	freerdp_client_context_free(context);
	return rc;
}

/* 1, 1, 2, 4, 8 s, then the default; never less time in all than that many default delays; a delay
 * of the user's and everything but "connection" as they are */
WINPR_ATTR_NODISCARD
static BOOL test_delays(void)
{
	BOOL rc = FALSE;
	rdpSettings* settings = freerdp_settings_new(0);
	if (!settings)
		return FALSE;

	const UINT32 usual = freerdp_settings_get_uint32(settings, FreeRDP_TcpConnectTimeout);
	const UINT32 expected[] = { 1000, 1000, 2000, 4000, 8000, usual, usual };
	for (size_t x = 0; x < ARRAYSIZE(expected); x++)
	{
		const UINT32 delay = client_common_retry_delay(settings, "connection", x);
		if ((delay != expected[x]) ||
		    (client_common_retry_delay(settings, "arm-transport", x) != usual))
		{
			(void)fprintf(stderr, "try %" PRIuz ": delay %" PRIu32 "\n", x, delay);
			goto fail;
		}
	}

	const UINT32 retries[] = { 1, 2, 5, 20, 1000 };
	for (size_t x = 0; x < ARRAYSIZE(retries); x++)
	{
		if (!freerdp_settings_set_uint32(settings, FreeRDP_AutoReconnectMaxRetries, retries[x]))
			goto fail;
		UINT64 total = 0;
		const UINT32 max = client_common_retry_max(settings, "connection");
		for (size_t y = 0; y < max; y++)
			total += client_common_retry_delay(settings, "connection", y);
		const UINT64 before = 1ull * retries[x] * usual;
		if ((total < before) || (total > before + usual) ||
		    (client_common_retry_max(settings, "arm-transport") != retries[x]))
		{
			(void)fprintf(stderr, "%" PRIu32 " retries: %" PRIu32 " in %" PRIu64 " ms\n",
			              retries[x], max, total);
			goto fail;
		}
	}

	if (!freerdp_settings_set_uint32(settings, FreeRDP_AutoReconnectMaxRetries, 0) ||
	    (client_common_retry_max(settings, "connection") != 0))
		goto fail;

	if (!freerdp_settings_set_uint32(settings, FreeRDP_AutoReconnectMaxRetries, 3) ||
	    !freerdp_settings_set_uint32(settings, FreeRDP_TcpConnectTimeout, 5000) ||
	    (client_common_retry_delay(settings, "connection", 0) != 5000) ||
	    (client_common_retry_max(settings, "connection") != 3))
	{
		(void)fprintf(stderr, "a delay of the user's is not honoured\n");
		goto fail;
	}
	rc = TRUE;
fail:
	freerdp_settings_free(settings);
	return rc;
}

int TestClientAutoReconnect(int argc, char* argv[])
{
	WINPR_UNUSED(argc);
	WINPR_UNUSED(argv);

	if (!test_delays())
		return -1;

	/* A network error keeps retrying until the limit, the short delays' tries on top. */
	if (!test_reconnect(FREERDP_ERROR_CONNECT_FAILED, MAX_RETRIES + 4))
		return -1;

	/* Rejected credentials stop after the attempt that got them. */
	const UINT32 rejected[] = { FREERDP_ERROR_CONNECT_LOGON_FAILURE,
		                        FREERDP_ERROR_CONNECT_WRONG_PASSWORD,
		                        FREERDP_ERROR_CONNECT_ACCOUNT_LOCKED_OUT };
	for (size_t x = 0; x < ARRAYSIZE(rejected); x++)
	{
		if (!test_reconnect(rejected[x], 1))
			return -1;
	}

	return 0;
}
