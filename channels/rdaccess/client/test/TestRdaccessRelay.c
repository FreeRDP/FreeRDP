/**
 * FreeRDP: A Remote Desktop Protocol Implementation
 * rdaccess: relay between the NVDA DVCs and local Unix sockets, with mock
 * drdynvc objects: framing both ways, reconnection and close.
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

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include <winpr/crt.h>
#include <winpr/endian.h>
#include <winpr/stream.h>
#include <winpr/synch.h>

#include <freerdp/addin.h>
#include <freerdp/client/channels.h>
#include <freerdp/dvc.h>

#define CHECK(x)                                                          \
	do                                                                    \
	{                                                                     \
		if (!(x))                                                         \
		{                                                                 \
			(void)fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #x); \
			goto fail;                                                    \
		}                                                                 \
	} while (0)

typedef struct
{
	const char* names[2];
	IWTSPlugin* plugins[2];
	size_t nplugins;
	IWTSListenerCallback* listeners[2];
	IWTSListener listenerObjs[2];
	size_t nlisteners;
	const ADDIN_ARGV* args;
	BYTE written[64];
	ULONG writtenLen;
	HANDLE writtenEvent;
} TEST_STATE;

static TEST_STATE state;

static UINT test_register_plugin(IDRDYNVC_ENTRY_POINTS* ep, const char* name, IWTSPlugin* plugin)
{
	WINPR_UNUSED(ep);
	if (state.nplugins >= ARRAYSIZE(state.plugins))
		return ERROR_INTERNAL_ERROR;
	state.names[state.nplugins] = name;
	state.plugins[state.nplugins++] = plugin;
	return CHANNEL_RC_OK;
}

static IWTSPlugin* test_get_plugin(IDRDYNVC_ENTRY_POINTS* ep, const char* name)
{
	WINPR_UNUSED(ep);
	for (size_t i = 0; i < state.nplugins; i++)
	{
		if (strcmp(state.names[i], name) == 0)
			return state.plugins[i];
	}
	return nullptr;
}

static const ADDIN_ARGV* test_get_plugin_data(IDRDYNVC_ENTRY_POINTS* ep)
{
	WINPR_UNUSED(ep);
	return state.args;
}

static rdpSettings* test_get_settings(IDRDYNVC_ENTRY_POINTS* ep)
{
	WINPR_UNUSED(ep);
	return nullptr;
}

static rdpContext* test_get_context(IDRDYNVC_ENTRY_POINTS* ep)
{
	WINPR_UNUSED(ep);
	return nullptr;
}

static UINT test_create_listener(IWTSVirtualChannelManager* mgr, const char* name, ULONG flags,
                                 IWTSListenerCallback* callback, IWTSListener** listener)
{
	WINPR_UNUSED(mgr);
	WINPR_UNUSED(name);
	WINPR_UNUSED(flags);
	if (state.nlisteners >= ARRAYSIZE(state.listeners))
		return ERROR_INTERNAL_ERROR;
	state.listeners[state.nlisteners] = callback;
	if (listener)
		*listener = &state.listenerObjs[state.nlisteners];
	state.nlisteners++;
	return CHANNEL_RC_OK;
}

static UINT test_destroy_listener(IWTSVirtualChannelManager* mgr, IWTSListener* listener)
{
	WINPR_UNUSED(mgr);
	WINPR_UNUSED(listener);
	return CHANNEL_RC_OK;
}

static UINT test_channel_write(IWTSVirtualChannel* channel, ULONG size, const BYTE* buffer,
                               void* reserved)
{
	WINPR_UNUSED(channel);
	WINPR_UNUSED(reserved);
	if (size > sizeof(state.written))
		return ERROR_INVALID_DATA;
	if (size > 0)
		memcpy(state.written, buffer, size);
	state.writtenLen = size;
	(void)SetEvent(state.writtenEvent);
	return CHANNEL_RC_OK;
}

static int test_listen(const char* path)
{
	struct sockaddr_un addr = WINPR_C_ARRAY_INIT;
	addr.sun_family = AF_UNIX;
	(void)strncpy(addr.sun_path, path, sizeof(addr.sun_path) - 1);
	(void)unlink(path);

	const int fd = socket(AF_UNIX, SOCK_STREAM, 0);
	if (fd < 0)
		return -1;
	if ((bind(fd, (struct sockaddr*)&addr, sizeof(addr)) != 0) || (listen(fd, 1) != 0))
	{
		close(fd);
		return -1;
	}
	return fd;
}

static BOOL test_read_frame(int fd, const char* expected)
{
	BYTE header[4] = WINPR_C_ARRAY_INIT;
	char buffer[64] = WINPR_C_ARRAY_INIT;
	const size_t len = strlen(expected);

	if (recv(fd, header, sizeof(header), MSG_WAITALL) != sizeof(header))
		return FALSE;
	if (winpr_Data_Get_UINT32_BE(header) != len)
		return FALSE;
	if (recv(fd, buffer, len, MSG_WAITALL) != (ssize_t)len)
		return FALSE;
	return memcmp(buffer, expected, len) == 0;
}

static BOOL test_write_frame(int fd, const char* msg)
{
	BYTE header[4] = WINPR_C_ARRAY_INIT;
	const size_t len = strlen(msg);

	winpr_Data_Write_UINT32_BE(header, (UINT32)len);
	if (send(fd, header, sizeof(header), MSG_NOSIGNAL) != sizeof(header))
		return FALSE;
	return send(fd, msg, len, MSG_NOSIGNAL) == (ssize_t)len;
}

static BOOL test_expect_written(const char* msg)
{
	if (WaitForSingleObject(state.writtenEvent, 5000) != WAIT_OBJECT_0)
		return FALSE;
	(void)ResetEvent(state.writtenEvent);
	return (state.writtenLen == strlen(msg)) && (memcmp(state.written, msg, state.writtenLen) == 0);
}

static BOOL test_deliver_buffer(IWTSVirtualChannelCallback* callback, const BYTE* data, size_t size)
{
	wStream stream = WINPR_C_ARRAY_INIT;
	wStream* s = Stream_StaticConstInit(&stream, data, size);
	return callback->OnDataReceived(callback, s) == CHANNEL_RC_OK;
}

static BOOL test_deliver(IWTSVirtualChannelCallback* callback, const char* msg)
{
	return test_deliver_buffer(callback, (const BYTE*)msg, strlen(msg));
}

static IWTSVirtualChannelCallback* test_open(size_t index, IWTSVirtualChannel* channel)
{
	IWTSVirtualChannelCallback* callback = nullptr;
	BOOL accept = FALSE;
	IWTSListenerCallback* listener = state.listeners[index];

	if (listener->OnNewChannelConnection(listener, channel, nullptr, &accept, &callback) !=
	    CHANNEL_RC_OK)
		return nullptr;
	if (callback->OnOpen(callback) != CHANNEL_RC_OK)
		return nullptr;
	return callback;
}

int TestRdaccessRelay(int argc, char* argv[])
{
	int rc = -1;
	char dir[] = "/tmp/rdaccess-XXXXXX";
	char speech[64] = WINPR_C_ARRAY_INIT;
	char braille[64] = WINPR_C_ARRAY_INIT;
	char speechArg[80] = WINPR_C_ARRAY_INIT;
	char brailleArg[80] = WINPR_C_ARRAY_INIT;
	int server = -1;
	int client = -1;
	char byte = 0;

	WINPR_UNUSED(argc);
	WINPR_UNUSED(argv);

	state.writtenEvent = CreateEvent(nullptr, TRUE, FALSE, nullptr);
	CHECK(state.writtenEvent);
	CHECK(mkdtemp(dir));
	(void)_snprintf(speech, sizeof(speech), "%s/speech.sock", dir);
	(void)_snprintf(braille, sizeof(braille), "%s/braille.sock", dir);
	(void)_snprintf(speechArg, sizeof(speechArg), "speech:%s", speech);
	(void)_snprintf(brailleArg, sizeof(brailleArg), "braille:%s", braille);

	char* av[] = { "rdaccess", speechArg, brailleArg };
	const ADDIN_ARGV args = { ARRAYSIZE(av), av };
	state.args = &args;

	PDVC_PLUGIN_ENTRY entry = (PDVC_PLUGIN_ENTRY)freerdp_channels_load_static_addin_entry(
	    "rdaccess", nullptr, nullptr, FREERDP_ADDIN_CHANNEL_DYNAMIC);
	CHECK(entry);
	IDRDYNVC_ENTRY_POINTS ep = { test_register_plugin, test_get_plugin, test_get_plugin_data,
		                         test_get_settings, test_get_context };
	CHECK(entry(&ep) == CHANNEL_RC_OK);
	CHECK(state.nplugins == 2);
	CHECK(strcmp(state.names[0], "NVDA-SPEECH") == 0);
	CHECK(strcmp(state.names[1], "NVDA-BRAILLE") == 0);

	IWTSVirtualChannelManager mgr = WINPR_C_ARRAY_INIT;
	mgr.CreateListener = test_create_listener;
	mgr.DestroyListener = test_destroy_listener;
	for (size_t i = 0; i < state.nplugins; i++)
		CHECK(state.plugins[i]->Initialize(state.plugins[i], &mgr) == CHANNEL_RC_OK);
	CHECK(state.nlisteners == 2);

	IWTSVirtualChannel channel = { test_channel_write, nullptr };

	/* Both directions, empty frame included. */
	server = test_listen(speech);
	CHECK(server >= 0);
	IWTSVirtualChannelCallback* callback = test_open(0, &channel);
	CHECK(callback);
	client = accept(server, nullptr, nullptr);
	CHECK(client >= 0);
	CHECK(test_deliver(callback, "hello"));
	CHECK(test_read_frame(client, "hello"));
	CHECK(test_write_frame(client, "world"));
	CHECK(test_expect_written("world"));
	CHECK(test_write_frame(client, ""));
	CHECK(test_expect_written(""));

	/* The local program restarts: the plugin reconnects. */
	close(client);
	client = accept(server, nullptr, nullptr);
	CHECK(client >= 0);
	CHECK(test_write_frame(client, "again"));
	CHECK(test_expect_written("again"));
	CHECK(test_deliver(callback, "back"));
	CHECK(test_read_frame(client, "back"));

	/* A frame split across reads is reassembled. */
	BYTE header[4] = WINPR_C_ARRAY_INIT;
	winpr_Data_Write_UINT32_BE(header, 5);
	CHECK(send(client, header, 3, MSG_NOSIGNAL) == 3);
	Sleep(100);
	CHECK(send(client, &header[3], 1, MSG_NOSIGNAL) == 1);
	CHECK(send(client, "sp", 2, MSG_NOSIGNAL) == 2);
	Sleep(100);
	CHECK(send(client, "lit", 3, MSG_NOSIGNAL) == 3);
	CHECK(test_expect_written("split"));

	/* A local program that stops reading never blocks the channel thread. */
	static BYTE big[64 * 1024];
	for (size_t i = 0; i < 256; i++)
		CHECK(test_deliver_buffer(callback, big, sizeof(big)));

	/* Closing the channel closes the socket. */
	CHECK(callback->OnClose(callback) == CHANNEL_RC_OK);
	while (recv(client, big, sizeof(big), 0) > 0)
		;
	CHECK(recv(client, &byte, 1, 0) == 0);
	close(client);
	client = -1;
	close(server);
	server = -1;

	/* Socket created after the channel opened; earlier data is dropped. */
	callback = test_open(1, &channel);
	CHECK(callback);
	CHECK(test_deliver(callback, "dropped"));
	server = test_listen(braille);
	CHECK(server >= 0);
	client = accept(server, nullptr, nullptr);
	CHECK(client >= 0);
	CHECK(test_deliver(callback, "cells"));
	CHECK(test_read_frame(client, "cells"));
	CHECK(callback->OnClose(callback) == CHANNEL_RC_OK);

	/* Closing while the socket is unreachable must not block. */
	close(client);
	client = -1;
	close(server);
	server = -1;
	(void)unlink(braille);
	callback = test_open(1, &channel);
	CHECK(callback);
	CHECK(callback->OnClose(callback) == CHANNEL_RC_OK);

	rc = 0;
fail:
	for (size_t i = 0; i < state.nplugins; i++)
		(void)state.plugins[i]->Terminated(state.plugins[i]);
	if (client >= 0)
		close(client);
	if (server >= 0)
		close(server);
	(void)unlink(speech);
	(void)unlink(braille);
	(void)rmdir(dir);
	(void)CloseHandle(state.writtenEvent);
	return rc;
}
