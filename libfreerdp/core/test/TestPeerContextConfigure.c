/**
 * FreeRDP: A Remote Desktop Protocol Implementation
 * Server peer pre-attach configuration unit test
 *
 * Copyright 2026 Caomengxuan Cao <caomengxuan666@gmail.com>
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

#include <errno.h>

#include <winpr/crt.h>

#include <freerdp/peer.h>
#include <freerdp/transport_io.h>

typedef struct
{
	HANDLE event;
} TestLayerContext;

static unsigned test_sequence = 0;
static unsigned configure_order = 0;
static unsigned attach_order = 0;
static unsigned context_new_order = 0;
static rdpTransportIo test_default_io = WINPR_C_ARRAY_INIT;
static HANDLE test_layer_event = nullptr;

static int test_layer_read(WINPR_ATTR_UNUSED void* userContext, WINPR_ATTR_UNUSED void* data,
                           WINPR_ATTR_UNUSED int bytes)
{
	errno = EAGAIN;
	return -1;
}

static int test_layer_write(WINPR_ATTR_UNUSED void* userContext, WINPR_ATTR_UNUSED const void* data,
                            int bytes)
{
	return bytes;
}

static BOOL test_layer_close(void* userContext)
{
	TestLayerContext* layer = (TestLayerContext*)userContext;
	if (!layer)
		return FALSE;

	if (layer->event)
		(void)CloseHandle(layer->event);
	layer->event = nullptr;
	return TRUE;
}

static BOOL test_layer_wait(WINPR_ATTR_UNUSED void* userContext, WINPR_ATTR_UNUSED BOOL waitWrite,
                            WINPR_ATTR_UNUSED DWORD timeout)
{
	return TRUE;
}

static HANDLE test_layer_get_event(void* userContext)
{
	TestLayerContext* layer = (TestLayerContext*)userContext;
	if (!layer)
		return nullptr;

	return layer->event;
}

static BOOL test_transport_attach(rdpTransport* transport, int sockfd)
{
	attach_order = ++test_sequence;

	if (sockfd != -1)
		return FALSE;

	rdpContext* context = transport_get_context(transport);
	if (!context)
		return FALSE;

	const rdpTransportIo* current = freerdp_get_io_callbacks(context);
	if (!current || (current->TransportAttach != test_transport_attach))
		return FALSE;

	rdpTransportLayer* layer = transport_layer_new(transport, sizeof(TestLayerContext));
	if (!layer)
		return FALSE;

	TestLayerContext* layerContext = (TestLayerContext*)layer->userContext;
	layerContext->event = CreateEvent(nullptr, TRUE, FALSE, nullptr);
	if (!layerContext->event)
	{
		transport_layer_free(layer);
		return FALSE;
	}

	layer->Read = test_layer_read;
	layer->Write = test_layer_write;
	layer->Close = test_layer_close;
	layer->Wait = test_layer_wait;
	layer->GetEvent = test_layer_get_event;

	if (!test_default_io.AttachLayer || !test_default_io.AttachLayer(transport, layer))
	{
		transport_layer_free(layer);
		return FALSE;
	}

	test_layer_event = layerContext->event;
	return TRUE;
}

static BOOL test_context_configure(WINPR_ATTR_UNUSED freerdp_peer* peer, rdpContext* context)
{
	configure_order = ++test_sequence;

	const rdpTransportIo* base = freerdp_get_io_callbacks(context);
	if (!base)
		return FALSE;

	test_default_io = *base;

	rdpTransportIo io = *base;
	io.TransportAttach = test_transport_attach;
	return freerdp_set_io_callbacks(context, &io);
}

static BOOL test_context_new(WINPR_ATTR_UNUSED freerdp_peer* peer,
                             WINPR_ATTR_UNUSED rdpContext* context)
{
	context_new_order = ++test_sequence;
	return TRUE;
}

static BOOL test_context_configure_order(void)
{
	BOOL rc = FALSE;
	test_sequence = 0;
	configure_order = 0;
	attach_order = 0;
	context_new_order = 0;
	test_layer_event = nullptr;

	freerdp_peer* client = freerdp_peer_new(-1);
	if (!client)
		return FALSE;

	client->ContextConfigure = test_context_configure;
	client->ContextNew = test_context_new;
	if (!freerdp_peer_context_new(client))
		goto fail;

	if ((configure_order != 1) || (attach_order != 2) || (context_new_order != 3))
	{
		(void)fprintf(stderr, "unexpected callback order: configure=%u attach=%u ContextNew=%u\n",
		              configure_order, attach_order, context_new_order);
		goto fail;
	}

	if (!client->GetEventHandle || (client->GetEventHandle(client) != test_layer_event))
	{
		(void)fprintf(stderr, "custom transport layer event was not attached\n");
		goto fail;
	}

	rc = TRUE;
fail:
	freerdp_peer_context_free(client);
	freerdp_peer_free(client);
	return rc;
}

static BOOL test_failing_context_configure(WINPR_ATTR_UNUSED freerdp_peer* peer,
                                           WINPR_ATTR_UNUSED rdpContext* context)
{
	return FALSE;
}

static BOOL test_context_configure_failure(void)
{
	BOOL rc = FALSE;
	test_sequence = 0;
	configure_order = 0;
	attach_order = 0;
	context_new_order = 0;
	test_layer_event = nullptr;

	freerdp_peer* client = freerdp_peer_new(-1);
	if (!client)
		return FALSE;

	client->ContextConfigure = test_failing_context_configure;
	client->ContextNew = test_context_new;
	if (freerdp_peer_context_new(client))
		goto fail;

	if ((attach_order != 0) || (context_new_order != 0))
	{
		(void)fprintf(stderr, "transport or ContextNew called despite configure failure\n");
		goto fail;
	}

	rc = TRUE;
fail:
	freerdp_peer_context_free(client);
	freerdp_peer_free(client);
	return rc;
}

int TestPeerContextConfigure(WINPR_ATTR_UNUSED int argc, WINPR_ATTR_UNUSED char* argv[])
{
	if (!test_context_configure_order())
		return -1;

	if (!test_context_configure_failure())
		return -1;

	return 0;
}
