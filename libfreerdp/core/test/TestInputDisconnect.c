#include <stdio.h>

#include <winpr/crt.h>
#include <winpr/synch.h>
#include <winpr/thread.h>

#include <freerdp/freerdp.h>
#include <freerdp/client.h>
#include <freerdp/input.h>
#include <freerdp/transport_io.h>

#include "../connection.h"
#include "../input.h"
#include "../rdp.h"

/* A disconnect on one thread, as after a Server Redirection, while another thread is in the
 * middle of writing the PDU of an input it sent to the active session. The disconnect frees the
 * transport that PDU is written to, so it has to wait until the input function has returned. */
#define TEST_WRITE_TIME_MS 250

static rdpContext* s_context = nullptr;
static pTransportFkt s_defaultDisconnect = nullptr;
static HANDLE s_disconnectEvent = nullptr;
static HANDLE s_thread = nullptr;
static size_t s_writes = 0;
static size_t s_disconnectedWrites = 0;

WINPR_ATTR_NODISCARD
static BOOL test_transport_disconnect(rdpTransport* transport)
{
	(void)SetEvent(s_disconnectEvent);
	return s_defaultDisconnect(transport);
}

static DWORD WINAPI test_disconnect_thread(WINPR_ATTR_UNUSED LPVOID arg)
{
	return rdp_client_disconnect(s_context->rdp) ? 0 : 1;
}

/* Stands for the write of the input PDU. The disconnect is started from here, where the input
 * function is known to be past its check, and may not reach the transport while this lasts. */
WINPR_ATTR_NODISCARD
static int test_transport_write(WINPR_ATTR_UNUSED rdpTransport* transport, wStream* s)
{
	s_writes++;
	if (!s_thread)
		s_thread = CreateThread(nullptr, 0, test_disconnect_thread, nullptr, 0, nullptr);
	if (!s_thread)
		return -1;

	if (WaitForSingleObject(s_disconnectEvent, TEST_WRITE_TIME_MS) != WAIT_TIMEOUT)
		s_disconnectedWrites++;

	return WINPR_ASSERTING_INT_CAST(int, Stream_GetPosition(s));
}

int TestInputDisconnect(int argc, char* argv[])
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

	s_disconnectEvent = CreateEvent(nullptr, TRUE, FALSE, nullptr);
	if (!s_disconnectEvent)
		goto fail;

	const rdpTransportIo* defaultIo = freerdp_get_io_callbacks(s_context);
	if (!defaultIo)
		goto fail;
	rdpTransportIo io = *defaultIo;
	s_defaultDisconnect = io.TransportDisconnect;
	io.TransportDisconnect = test_transport_disconnect;
	io.WritePdu = test_transport_write;
	if (!freerdp_set_io_callbacks(s_context, &io))
		goto fail;

	if (!input_register_client_callbacks(s_context->input) ||
	    !rdp_client_transition_to_state(s_context->rdp, CONNECTION_STATE_ACTIVE))
		goto fail;

	/* active session: the input is sent, and its write is where the other thread disconnects */
	const BOOL sent = freerdp_input_send_mouse_event(s_context->input, PTR_FLAGS_MOVE, 10, 10);

	DWORD failed = 1;
	if (s_thread)
	{
		(void)WaitForSingleObject(s_thread, INFINITE);
		(void)GetExitCodeThread(s_thread, &failed);
	}

	if (!sent || (s_writes != 1))
	{
		(void)fprintf(stderr, "the input sent to the active session was not written\n");
		goto fail;
	}
	if (failed)
	{
		(void)fprintf(stderr, "the disconnect did not succeed\n");
		goto fail;
	}
	if (s_disconnectedWrites != 0)
	{
		(void)fprintf(stderr, "the transport was disconnected during the write of an input PDU\n");
		goto fail;
	}
	if (WaitForSingleObject(s_disconnectEvent, 0) != WAIT_OBJECT_0)
	{
		(void)fprintf(stderr, "the transport was never disconnected\n");
		goto fail;
	}

	/* no longer active: input is skipped, which counts as success, and writes nothing */
	if (!freerdp_input_send_mouse_event(s_context->input, PTR_FLAGS_MOVE, 20, 20) ||
	    (s_writes != 1))
	{
		(void)fprintf(stderr, "input was still sent after the disconnect\n");
		goto fail;
	}

	rc = 0;
fail:
	if (s_thread)
	{
		(void)WaitForSingleObject(s_thread, INFINITE);
		(void)CloseHandle(s_thread);
	}
	s_thread = nullptr;
	freerdp_client_context_free(s_context);
	s_context = nullptr;
	if (s_disconnectEvent)
		(void)CloseHandle(s_disconnectEvent);
	s_disconnectEvent = nullptr;
	return rc;
}
