#include <stdio.h>

#include <winpr/crt.h>

#include <freerdp/freerdp.h>
#include <freerdp/client.h>
#include <freerdp/transport_io.h>
#include <freerdp/channels/drdynvc.h>

#include "../client.h"
#include "../connection.h"
#include "../mcs.h"
#include "../rdp.h"

#define TEST_CHANNEL_NAME "cliprdr"
#define TEST_CHANNEL_ID 1004

static rdpContext* s_context = nullptr;
static pTransportFkt s_defaultDisconnect = nullptr;
static size_t s_disconnects = 0;
static size_t s_activeDisconnects = 0;
static size_t s_channelDisconnects = 0;
static size_t s_unsafeChannelDisconnects = 0;

/* The input functions run on other threads than the one that disconnects and only check that
 * the session is active, so it must not be while the transport is torn down. */
WINPR_ATTR_NODISCARD
static BOOL test_transport_disconnect(rdpTransport* transport)
{
	s_disconnects++;
	if (freerdp_is_active_state(s_context))
		s_activeDisconnects++;

	return s_defaultDisconnect(transport);
}

/* The drdynvc thread hands the data of a static channel that a dynamic channel carries to that
 * channel's library and looks the channel up in rdp->mcs. Only the disconnect of drdynvc joins
 * it, so drdynvc must be told first, and before rdp_reset() frees rdp->mcs. */
static VOID VCAPITYPE test_channel_init_event(LPVOID lpUserParam,
                                              WINPR_ATTR_UNUSED LPVOID pInitHandle, UINT event,
                                              WINPR_ATTR_UNUSED LPVOID pData,
                                              WINPR_ATTR_UNUSED UINT dataLength)
{
	const char* name = lpUserParam;

	if (event != CHANNEL_EVENT_DISCONNECTED)
		return;

	const BOOL first = (s_channelDisconnects++ == 0);
	const BOOL drdynvc = (strcmp(name, DRDYNVC_SVC_CHANNEL_NAME) == 0);
	const UINT16 id = freerdp_channels_get_id_by_name(s_context->instance, TEST_CHANNEL_NAME);
	if ((first != drdynvc) || (id != TEST_CHANNEL_ID))
		s_unsafeChannelDisconnects++;
}

int TestDisconnect(int argc, char* argv[])
{
	int rc = -1;
	WINPR_UNUSED(argc);
	WINPR_UNUSED(argv);

	RDP_CLIENT_ENTRY_POINTS clientEntryPoints = WINPR_C_ARRAY_INIT;
	clientEntryPoints.Size = sizeof(RDP_CLIENT_ENTRY_POINTS);
	clientEntryPoints.Version = RDP_CLIENT_INTERFACE_VERSION;
	clientEntryPoints.ContextSize = sizeof(rdpClientContext);

	s_context = freerdp_client_context_new(&clientEntryPoints);
	if (!s_context)
		return -1;

	const rdpTransportIo* defaultIo = freerdp_get_io_callbacks(s_context);
	if (!defaultIo)
		goto fail;
	rdpTransportIo io = *defaultIo;
	s_defaultDisconnect = io.TransportDisconnect;
	io.TransportDisconnect = test_transport_disconnect;
	if (!freerdp_set_io_callbacks(s_context, &io))
		goto fail;

	/* a connected static channel and drdynvc, which is loaded last */
	char names[][CHANNEL_NAME_LEN + 1] = { TEST_CHANNEL_NAME, DRDYNVC_SVC_CHANNEL_NAME };
	rdpChannels* channels = s_context->channels;
	rdpMcs* mcs = s_context->rdp->mcs;
	if (!channels || !mcs)
		goto fail;
	for (size_t x = 0; x < ARRAYSIZE(names); x++)
	{
		channels->clientDataList[x].pChannelInitEventProcEx = test_channel_init_event;
		channels->clientDataList[x].lpUserParam = names[x];
		(void)strncpy(channels->openDataList[x].stats.channelName, names[x], CHANNEL_NAME_LEN);
	}
	channels->clientDataCount = ARRAYSIZE(names);
	channels->openDataCount = ARRAYSIZE(names);
	channels->connected = TRUE;
	mcs->channelCount = 1;
	mcs->channels[0].ChannelId = TEST_CHANNEL_ID;
	(void)strncpy(mcs->channels[0].Name, TEST_CHANNEL_NAME, CHANNEL_NAME_LEN);

	if (!rdp_client_transition_to_state(s_context->rdp, CONNECTION_STATE_ACTIVE))
		goto fail;

	if (!rdp_client_disconnect(s_context->rdp))
		goto fail;

	if (s_disconnects == 0)
	{
		(void)fprintf(stderr, "the transport was not disconnected\n");
		goto fail;
	}

	if (s_activeDisconnects != 0)
	{
		(void)fprintf(stderr,
		              "%" PRIuz " of %" PRIuz " transport disconnects ran in the active state\n",
		              s_activeDisconnects, s_disconnects);
		goto fail;
	}

	if ((s_channelDisconnects != ARRAYSIZE(names)) || (s_unsafeChannelDisconnects != 0))
	{
		(void)fprintf(stderr,
		              "%" PRIuz " of %" PRIuz
		              " channel disconnects ran before drdynvc's or after rdp_reset()\n",
		              s_unsafeChannelDisconnects, s_channelDisconnects);
		goto fail;
	}

	rc = 0;
fail:
	freerdp_client_context_free(s_context);
	s_context = nullptr;
	return rc;
}
