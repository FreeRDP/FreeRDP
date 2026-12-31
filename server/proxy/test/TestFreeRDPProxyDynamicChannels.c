#include <stdio.h>
#include <stdlib.h>

#include <winpr/cmdline.h>
#include <winpr/path.h>

#include <freerdp/channels/audin.h>
#include <freerdp/channels/disp.h>
#include <freerdp/channels/drdynvc.h>
#include <freerdp/channels/echo.h>
#include <freerdp/channels/rdpeci.h>
#include <freerdp/channels/rdpgfx.h>
#include <freerdp/server/proxy/proxy_config.h>
#include <freerdp/server/proxy/proxy_context.h>
#include <freerdp/private/proxy_server.h>

#include "../proxy_modules.h"

/* the names on the wire, there is no define for these */
#define USB_CHANNEL_NAME "URBDRC"
#define PNP_CHANNEL_NAME "PNPDR"
#define PNP_IO_CHANNEL_NAME "FileRedirectorChannel"

typedef struct
{
	const char* name;
	BOOL (*configure)(proxyConfig* config);
	proxyModuleEntryPoint plugin; /* an additional module, might be nullptr */
	BOOL intercept;               /* the proxy must look at the dynamic channels */
	const char* blocked[4];
	const char* allowed[8];
} TEST_CASE;

static BOOL all_enabled(proxyConfig* config)
{
	return config->Keyboard && config->Mouse && config->DisplayControl && config->DeviceRedirection;
}

static BOOL no_audio_input(proxyConfig* config)
{
	config->AudioInput = FALSE;
	return TRUE;
}

static BOOL no_display_control(proxyConfig* config)
{
	config->DisplayControl = FALSE;
	return TRUE;
}

static BOOL no_device_redirection(proxyConfig* config)
{
	config->DeviceRedirection = FALSE;
	return TRUE;
}

static BOOL no_keyboard(proxyConfig* config)
{
	config->Keyboard = FALSE;
	return TRUE;
}

static BOOL no_mouse(proxyConfig* config)
{
	config->Mouse = FALSE;
	return TRUE;
}

static BOOL listed_channel(proxyConfig* config)
{
	CommandLineParserFree(config->Passthrough);
	config->Passthrough =
	    CommandLineParseCommaSeparatedValues(ECHO_DVC_CHANNEL_NAME, &config->PassthroughCount);
	return config->PassthroughIsBlacklist && (config->PassthroughCount == 1);
}

static BOOL see_event(WINPR_ATTR_UNUSED proxyPlugin* plugin, WINPR_ATTR_UNUSED proxyData* pdata,
                      WINPR_ATTR_UNUSED void* param)
{
	return TRUE;
}

static BOOL input_plugin(proxyPluginsManager* mgr, WINPR_ATTR_UNUSED void* userdata)
{
	const proxyPlugin plugin = { .name = "input", .KeyboardEvent = see_event };
	return mgr->RegisterPlugin(mgr, &plugin);
}

static BOOL other_plugin(proxyPluginsManager* mgr, WINPR_ATTR_UNUSED void* userdata)
{
	const proxyPlugin plugin = { .name = "other", .ServerPeerLogon = see_event };
	return mgr->RegisterPlugin(mgr, &plugin);
}

static const TEST_CASE tests[] = {
	{ "all enabled",
	  all_enabled,
	  nullptr,
	  FALSE,
	  { nullptr },
	  { AUDIN_DVC_CHANNEL_NAME, DISP_DVC_CHANNEL_NAME, ECHO_DVC_CHANNEL_NAME,
	    RDPECI_DVC_CHANNEL_NAME, RDPGFX_DVC_CHANNEL_NAME, USB_CHANNEL_NAME, PNP_CHANNEL_NAME } },
	{ "AudioInput",
	  no_audio_input,
	  nullptr,
	  TRUE,
	  { AUDIN_DVC_CHANNEL_NAME },
	  { DISP_DVC_CHANNEL_NAME, ECHO_DVC_CHANNEL_NAME, RDPECI_DVC_CHANNEL_NAME, USB_CHANNEL_NAME } },
	{ "DisplayControl",
	  no_display_control,
	  nullptr,
	  TRUE,
	  { DISP_DVC_CHANNEL_NAME },
	  { ECHO_DVC_CHANNEL_NAME, RDPECI_DVC_CHANNEL_NAME, USB_CHANNEL_NAME } },
	{ "DeviceRedirection",
	  no_device_redirection,
	  nullptr,
	  TRUE,
	  { USB_CHANNEL_NAME, PNP_CHANNEL_NAME, PNP_IO_CHANNEL_NAME },
	  { DISP_DVC_CHANNEL_NAME, ECHO_DVC_CHANNEL_NAME, RDPECI_DVC_CHANNEL_NAME } },
	{ "Keyboard",
	  no_keyboard,
	  nullptr,
	  TRUE,
	  { RDPECI_DVC_CHANNEL_NAME },
	  { DISP_DVC_CHANNEL_NAME, ECHO_DVC_CHANNEL_NAME, USB_CHANNEL_NAME } },
	{ "Mouse",
	  no_mouse,
	  nullptr,
	  TRUE,
	  { RDPECI_DVC_CHANNEL_NAME },
	  { DISP_DVC_CHANNEL_NAME, ECHO_DVC_CHANNEL_NAME, USB_CHANNEL_NAME } },
	{ "module without input filter",
	  all_enabled,
	  other_plugin,
	  FALSE,
	  { nullptr },
	  { DISP_DVC_CHANNEL_NAME, ECHO_DVC_CHANNEL_NAME, RDPECI_DVC_CHANNEL_NAME } },
	{ "module with input filter",
	  all_enabled,
	  input_plugin,
	  TRUE,
	  { RDPECI_DVC_CHANNEL_NAME },
	  { DISP_DVC_CHANNEL_NAME, ECHO_DVC_CHANNEL_NAME, USB_CHANNEL_NAME } },
	{ "Passthrough",
	  listed_channel,
	  nullptr,
	  TRUE,
	  { ECHO_DVC_CHANNEL_NAME },
	  { DISP_DVC_CHANNEL_NAME, RDPECI_DVC_CHANNEL_NAME, USB_CHANNEL_NAME } },
};

static BOOL is_allowed(proxyData* pdata, const char* name)
{
	proxyChannelDataEventInfo ev = { .channel_name = name, .channel_id = 1 };
	return pf_modules_run_filter(pdata->module, FILTER_TYPE_CLIENT_PASSTHROUGH_DYN_CHANNEL_CREATE,
	                             pdata, &ev);
}

static BOOL check_channels(proxyData* pdata, const TEST_CASE* test)
{
	BOOL rc = TRUE;

	for (size_t x = 0; (x < ARRAYSIZE(test->blocked)) && test->blocked[x]; x++)
	{
		if (is_allowed(pdata, test->blocked[x]))
		{
			(void)fprintf(stderr, "[%s] %s is allowed\n", test->name, test->blocked[x]);
			rc = FALSE;
		}
	}

	for (size_t x = 0; (x < ARRAYSIZE(test->allowed)) && test->allowed[x]; x++)
	{
		if (!is_allowed(pdata, test->allowed[x]))
		{
			(void)fprintf(stderr, "[%s] %s is blocked\n", test->name, test->allowed[x]);
			rc = FALSE;
		}
	}
	return rc;
}

/* The options only have an effect if the proxy looks at the dynamic channels at all */
static BOOL check_intercept(proxyData* pdata, const TEST_CASE* test)
{
	BOOL rc = FALSE;
	pServerContext* ps = calloc(1, sizeof(pServerContext));
	if (!ps)
		return FALSE;
	ps->pdata = pdata;

	pServerStaticChannelContext* channel =
	    StaticChannelContext_new(ps, DRDYNVC_SVC_CHANNEL_NAME, 1);
	if (channel)
	{
		const BOOL intercept = channel->channelMode == PF_UTILS_CHANNEL_INTERCEPT;
		rc = intercept == test->intercept;
		if (!rc)
			(void)fprintf(stderr, "[%s] dynamic channels are%s intercepted\n", test->name,
			              intercept ? "" : " not");
	}
	StaticChannelContext_free(channel);
	free(ps);
	return rc;
}

static BOOL run_test(const char* file, const TEST_CASE* test)
{
	BOOL rc = FALSE;
	proxyData* pdata = proxy_data_new();
	proxyConfig* config = pf_server_config_load_file(file);
	proxyModule* module = pf_modules_new(nullptr, nullptr, 0);

	if (!pdata || !config || !module)
		goto fail;
	if (!test->configure(config))
		goto fail;
	if (!pf_modules_add(module, pf_config_plugin, config))
		goto fail;
	if (test->plugin && !pf_modules_add(module, test->plugin, nullptr))
		goto fail;
	pdata->config = config;
	pdata->module = module;

	rc = check_channels(pdata, test);
	if (!check_intercept(pdata, test))
		rc = FALSE;

fail:
	proxy_data_free(pdata);
	pf_modules_free(module);
	pf_server_config_free(config);
	return rc;
}

int TestFreeRDPProxyDynamicChannels(WINPR_ATTR_UNUSED int argc, WINPR_ATTR_UNUSED char* argv[])
{
	int rc = 0;
	char* file = GetCombinedPath(CMAKE_CURRENT_SOURCE_DIR, "conf/test1.conf");
	if (!file)
		return -1;

	for (size_t x = 0; x < ARRAYSIZE(tests); x++)
	{
		if (!run_test(file, &tests[x]))
			rc = -1;
	}
	free(file);
	return rc;
}
