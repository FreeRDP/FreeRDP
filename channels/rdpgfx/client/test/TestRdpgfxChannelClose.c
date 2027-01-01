/**
 * FreeRDP: A Remote Desktop Protocol Implementation
 * rdpgfx client: messages sent by the application while the channel is closed
 *
 * The application acknowledges frames from threads of its own. The close frees the channel
 * callback before it tells the application, so a message being sent must hold the close up, and
 * one sent afterwards must fail without using the closed channel.
 *
 * The built-in plugin is loaded with a stub dynamic channel manager, as TestFuzzChannelRdpgfx
 * does.
 */

#include <stdio.h>

#include <winpr/crt.h>
#include <winpr/interlocked.h>
#include <winpr/synch.h>
#include <winpr/thread.h>

#include <freerdp/addin.h>
#include <freerdp/client.h>
#include <freerdp/client/channels.h>
#include <freerdp/client/rdpgfx.h>
#include <freerdp/channels/rdpgfx.h>
#include <freerdp/dvc.h>

#define TEST_TIMEOUT 10000 /* ms, for what must happen */
#define TEST_BLOCKED 300   /* ms, for what must not */

typedef struct
{
	IDRDYNVC_ENTRY_POINTS iface;
	rdpContext* context;
	IWTSPlugin* plugin;
} test_entry_points;

typedef struct
{
	IWTSVirtualChannelManager iface;
	IWTSListener listener;
	IWTSListenerCallback* listenerCallback;
} test_channel_manager;

static volatile LONG written = 0;     /* messages the plugin wrote to the channel */
static volatile LONG holdWrite = 0;   /* the next write waits for releaseWrite */
static HANDLE writeStarted = nullptr; /* a held write has begun */
static HANDLE releaseWrite = nullptr;
static size_t surfacesDeleted = 0;
static size_t channelsClosed = 0;
static BOOL callbacksOk = TRUE;

static BOOL check(BOOL ok, const char* what)
{
	if (!ok)
		(void)fprintf(stderr, "TestRdpgfxChannelClose: %s\n", what);
	return ok;
}

static UINT test_register_plugin(IDRDYNVC_ENTRY_POINTS* pEntryPoints,
                                 WINPR_ATTR_UNUSED const char* name, IWTSPlugin* pPlugin)
{
	test_entry_points* ep = (test_entry_points*)pEntryPoints;
	if (ep->plugin)
		return CHANNEL_RC_ALREADY_INITIALIZED;
	ep->plugin = pPlugin;
	return CHANNEL_RC_OK;
}

static IWTSPlugin* test_get_plugin(WINPR_ATTR_UNUSED IDRDYNVC_ENTRY_POINTS* pEntryPoints,
                                   WINPR_ATTR_UNUSED const char* name)
{
	return nullptr;
}

static const ADDIN_ARGV* test_get_plugin_data(WINPR_ATTR_UNUSED IDRDYNVC_ENTRY_POINTS* pEntryPoints)
{
	return nullptr;
}

static rdpSettings* test_get_rdp_settings(IDRDYNVC_ENTRY_POINTS* pEntryPoints)
{
	return ((test_entry_points*)pEntryPoints)->context->settings;
}

static rdpContext* test_get_rdp_context(IDRDYNVC_ENTRY_POINTS* pEntryPoints)
{
	return ((test_entry_points*)pEntryPoints)->context;
}

static UINT test_create_listener(IWTSVirtualChannelManager* pChannelMgr,
                                 WINPR_ATTR_UNUSED const char* pszChannelName,
                                 WINPR_ATTR_UNUSED ULONG ulFlags,
                                 IWTSListenerCallback* pListenerCallback, IWTSListener** ppListener)
{
	test_channel_manager* mgr = (test_channel_manager*)pChannelMgr;
	mgr->listenerCallback = pListenerCallback;
	if (ppListener)
		*ppListener = &mgr->listener;
	return CHANNEL_RC_OK;
}

static UINT test_destroy_listener(IWTSVirtualChannelManager* pChannelMgr,
                                  WINPR_ATTR_UNUSED IWTSListener* pListener)
{
	((test_channel_manager*)pChannelMgr)->listenerCallback = nullptr;
	return CHANNEL_RC_OK;
}

static UINT test_channel_write(WINPR_ATTR_UNUSED IWTSVirtualChannel* pChannel,
                               WINPR_ATTR_UNUSED ULONG cbSize,
                               WINPR_ATTR_UNUSED const BYTE* pBuffer,
                               WINPR_ATTR_UNUSED void* pReserved)
{
	(void)InterlockedIncrement(&written);
	if (InterlockedExchange(&holdWrite, 0))
	{
		(void)SetEvent(writeStarted);
		(void)WaitForSingleObject(releaseWrite, TEST_TIMEOUT);
	}
	return CHANNEL_RC_OK;
}

static UINT test_channel_close(WINPR_ATTR_UNUSED IWTSVirtualChannel* pChannel)
{
	return CHANNEL_RC_OK;
}

static UINT send_ack(RdpgfxClientContext* context)
{
	const RDPGFX_FRAME_ACKNOWLEDGE_PDU ack = { .frameId = 1, .totalFramesDecoded = 1 };
	return context->FrameAcknowledge(context, &ack);
}

static DWORD WINAPI ack_thread(LPVOID arg)
{
	return send_ack(arg);
}

static DWORD WINAPI close_thread(LPVOID arg)
{
	IWTSVirtualChannelCallback* callback = arg;
	return callback->OnClose(callback);
}

/* An application may hold a lock of its own while it acknowledges a frame, and take the same lock
 * when it is told that the channel closes: no plugin lock may be held then, so an
 * acknowledgement sent meanwhile returns. */
static BOOL ack_returns(RdpgfxClientContext* context)
{
	HANDLE thread = CreateThread(nullptr, 0, ack_thread, context, 0, nullptr);
	if (!thread)
		return FALSE;
	const BOOL rc = WaitForSingleObject(thread, TEST_TIMEOUT) == WAIT_OBJECT_0;
	(void)CloseHandle(thread);
	return rc;
}

static UINT test_delete_surface(RdpgfxClientContext* context,
                                const RDPGFX_DELETE_SURFACE_PDU* deleteSurface)
{
	surfacesDeleted++;
	if (!check(ack_returns(context), "an acknowledgement hangs while DeleteSurface is called"))
		callbacksOk = FALSE;
	return context->SetSurfaceData(context, deleteSurface->surfaceId, nullptr);
}

static UINT test_on_close(RdpgfxClientContext* context)
{
	channelsClosed++;
	if (!check(ack_returns(context), "an acknowledgement hangs while OnClose is called"))
		callbacksOk = FALSE;
	return CHANNEL_RC_OK;
}

static IWTSVirtualChannelCallback* open_channel(test_channel_manager* mgr,
                                                IWTSVirtualChannel* channel)
{
	BOOL accept = TRUE;
	IWTSVirtualChannelCallback* callback = nullptr;
	const LONG before = written;

	if (!check(
	        (mgr->listenerCallback->OnNewChannelConnection(mgr->listenerCallback, channel, nullptr,
	                                                       &accept, &callback) == CHANNEL_RC_OK) &&
	            callback,
	        "the channel was refused"))
		return nullptr;

	if (!check((callback->OnOpen(callback) == CHANNEL_RC_OK) && (written == before + 1),
	           "the channel's open sent no caps"))
	{
		(void)callback->OnClose(callback);
		return nullptr;
	}
	return callback;
}

/* a close while a frame acknowledgement is being written */
static BOOL test_close_waits(RdpgfxClientContext* context, IWTSVirtualChannelCallback* callback)
{
	BOOL rc = FALSE;
	HANDLE closer = nullptr;

	holdWrite = 1;
	HANDLE sender = CreateThread(nullptr, 0, ack_thread, context, 0, nullptr);
	if (!check(sender && (WaitForSingleObject(writeStarted, TEST_TIMEOUT) == WAIT_OBJECT_0),
	           "the acknowledgement was not written"))
		goto fail;

	closer = CreateThread(nullptr, 0, close_thread, callback, 0, nullptr);
	if (!check(closer != nullptr, "CreateThread failed"))
		goto fail;

	rc = check(WaitForSingleObject(closer, TEST_BLOCKED) == WAIT_TIMEOUT,
	           "the channel was closed while a message was being written to it");

fail:
	(void)SetEvent(releaseWrite);
	if (sender)
	{
		DWORD error = ERROR_INTERNAL_ERROR;
		if (!check((WaitForSingleObject(sender, TEST_TIMEOUT) == WAIT_OBJECT_0) &&
		               GetExitCodeThread(sender, &error) && (error == CHANNEL_RC_OK),
		           "the acknowledgement being written failed"))
			rc = FALSE;
		(void)CloseHandle(sender);
	}
	if (closer)
	{
		if (!check(WaitForSingleObject(closer, TEST_TIMEOUT) == WAIT_OBJECT_0,
		           "the close did not return"))
			rc = FALSE;
		(void)CloseHandle(closer);
	}
	else
		(void)callback->OnClose(callback);
	return rc;
}

/* every message the application can send, on the closed channel */
static BOOL test_send_after_close(RdpgfxClientContext* context)
{
	RDPGFX_CAPSET capsSet = { .version = RDPGFX_CAPVERSION_8, .length = 4, .flags = 0 };
	const RDPGFX_CAPS_ADVERTISE_PDU caps = { .capsSetCount = 1, .capsSets = &capsSet };
	const RDPGFX_QOE_FRAME_ACKNOWLEDGE_PDU qoe = { .frameId = 1 };
	RDPGFX_CACHE_IMPORT_OFFER_PDU* offer = calloc(1, sizeof(RDPGFX_CACHE_IMPORT_OFFER_PDU));
	if (!offer)
		return FALSE;
	offer->cacheEntriesCount = 1;

	const LONG before = written;
	BOOL rc = check(send_ack(context) != CHANNEL_RC_OK, "FrameAcknowledge succeeded after close");
	if (!check(context->CapsAdvertise(context, &caps) != CHANNEL_RC_OK,
	           "CapsAdvertise succeeded after close"))
		rc = FALSE;
	if (!check(context->QoeFrameAcknowledge(context, &qoe) != CHANNEL_RC_OK,
	           "QoeFrameAcknowledge succeeded after close"))
		rc = FALSE;
	if (!check(context->CacheImportOffer(context, offer) != CHANNEL_RC_OK,
	           "CacheImportOffer succeeded after close"))
		rc = FALSE;
	if (!check(written == before, "a message was written to the closed channel"))
		rc = FALSE;
	free(offer);
	return rc;
}

static BOOL run(RdpgfxClientContext* context, test_channel_manager* mgr,
                IWTSVirtualChannel* channel)
{
	int surface = 0;

	context->DeleteSurface = test_delete_surface;
	context->OnClose = test_on_close;

	IWTSVirtualChannelCallback* callback = open_channel(mgr, channel);
	if (!callback)
		return FALSE;

	BOOL rc = check(context->SetSurfaceData(context, 1, &surface) == CHANNEL_RC_OK,
	                "SetSurfaceData failed");
	if (!test_close_waits(context, callback))
		rc = FALSE;
	if (!check((surfacesDeleted == 1) && (channelsClosed == 1),
	           "the application was not told of the close") ||
	    !callbacksOk)
		rc = FALSE;
	if (!test_send_after_close(context))
		rc = FALSE;

	/* the server may open the channel again */
	callback = open_channel(mgr, channel);
	if (!callback)
		return FALSE;
	if (!check(send_ack(context) == CHANNEL_RC_OK, "FrameAcknowledge failed on the new channel"))
		rc = FALSE;
	(void)callback->OnClose(callback);
	return rc && callbacksOk;
}

int TestRdpgfxChannelClose(int argc, char* argv[])
{
	WINPR_UNUSED(argc);
	WINPR_UNUSED(argv);

	int rc = -1;
	RDP_CLIENT_ENTRY_POINTS entry = WINPR_C_ARRAY_INIT;
	entry.Version = RDP_CLIENT_INTERFACE_VERSION;
	entry.Size = sizeof(RDP_CLIENT_ENTRY_POINTS_V1);
	entry.ContextSize = sizeof(rdpClientContext);

	writeStarted = CreateEvent(nullptr, FALSE, FALSE, nullptr);
	releaseWrite = CreateEvent(nullptr, FALSE, FALSE, nullptr);
	rdpContext* context = freerdp_client_context_new(&entry);
	if (!writeStarted || !releaseWrite || !context)
		goto fail;

	{
		PDVC_PLUGIN_ENTRY pluginEntry = WINPR_FUNC_PTR_CAST(
		    freerdp_channels_load_static_addin_entry(RDPGFX_CHANNEL_NAME, nullptr, nullptr,
		                                             FREERDP_ADDIN_CHANNEL_DYNAMIC),
		    PDVC_PLUGIN_ENTRY);

		test_entry_points ep = WINPR_C_ARRAY_INIT;
		ep.iface.RegisterPlugin = test_register_plugin;
		ep.iface.GetPlugin = test_get_plugin;
		ep.iface.GetPluginData = test_get_plugin_data;
		ep.iface.GetRdpSettings = test_get_rdp_settings;
		ep.iface.GetRdpContext = test_get_rdp_context;
		ep.context = context;

		if (!check(pluginEntry && (pluginEntry(&ep.iface) == CHANNEL_RC_OK) && ep.plugin,
		           "the rdpgfx plugin did not load"))
			goto fail;

		IWTSPlugin* plugin = ep.plugin;

		test_channel_manager mgr = WINPR_C_ARRAY_INIT;
		mgr.iface.CreateListener = test_create_listener;
		mgr.iface.DestroyListener = test_destroy_listener;

		IWTSVirtualChannel channel = WINPR_C_ARRAY_INIT;
		channel.Write = test_channel_write;
		channel.Close = test_channel_close;

		if (check((plugin->Initialize(plugin, &mgr.iface) == CHANNEL_RC_OK) &&
		              mgr.listenerCallback && mgr.listener.pInterface,
		          "the rdpgfx plugin did not initialize") &&
		    run((RdpgfxClientContext*)mgr.listener.pInterface, &mgr, &channel))
			rc = 0;

		/* frees the plugin */
		(void)plugin->Terminated(plugin);
	}

fail:
	freerdp_client_context_free(context);
	if (writeStarted)
		(void)CloseHandle(writeStarted);
	if (releaseWrite)
		(void)CloseHandle(releaseWrite);
	return rc;
}
