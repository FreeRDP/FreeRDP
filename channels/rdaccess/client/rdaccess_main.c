/**
 * FreeRDP: A Remote Desktop Protocol Implementation
 * RDAccess Virtual Channel Extension
 *
 * Copyright 2026 Patrick Cressant <patrick.cressant@gmail.com>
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

/*
 * Relays the NVDA-SPEECH and NVDA-BRAILLE dynamic virtual channels of the
 * RDAccess NVDA add-on (https://github.com/LeonarddeR/rdAccess) to local Unix
 * sockets, so that a local program can render the remote screen reader's
 * speech and braille.
 *
 * Each channel message is written to its socket as a 32-bit big-endian length
 * followed by the payload; frames read from the socket are sent back to the
 * server the same way.  While the socket is unreachable, server messages are
 * dropped and the connection is retried every second.
 *
 * Socket paths default to $XDG_RUNTIME_DIR/rdaccess/{speech,braille}.sock and
 * can be set with /dvc:rdaccess,speech:<path>,braille:<path>.
 */

#include <freerdp/config.h>

#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include <winpr/assert.h>
#include <winpr/crt.h>
#include <winpr/endian.h>
#include <winpr/print.h>
#include <winpr/stream.h>
#include <winpr/string.h>
#include <winpr/synch.h>
#include <winpr/thread.h>

#include <freerdp/client/channels.h>
#include <freerdp/channels/log.h>

#define TAG CHANNELS_TAG("rdaccess.client")

#define RDACCESS_MAX_FRAME_SIZE (16UL * 1024UL * 1024UL)
#define RDACCESS_RETRY_DELAY_MS 1000

typedef struct
{
	const char* channelName;
	const char* option;
	const char* defaultFile;
} RDACCESS_CHANNEL_CONFIG;

static const RDACCESS_CHANNEL_CONFIG rdaccess_channels[] = {
	{ "NVDA-SPEECH", "speech:", "speech.sock" },
	{ "NVDA-BRAILLE", "braille:", "braille.sock" },
};

typedef struct
{
	GENERIC_DYNVC_PLUGIN base;
	char* socketPath;
} RDACCESS_PLUGIN;

/* socket is shared between the channel thread (on_data_received) and the
 * reader thread, which replaces it on reconnection; both hold lock. */
typedef struct
{
	GENERIC_CHANNEL_CALLBACK base;
	CRITICAL_SECTION lock;
	int socket;
	HANDLE stopEvent;
	HANDLE thread;
} RDACCESS_CHANNEL_CALLBACK;

static RDACCESS_PLUGIN* rdaccess_plugin(RDACCESS_CHANNEL_CALLBACK* callback)
{
	WINPR_ASSERT(callback);
	WINPR_ASSERT(callback->base.plugin);
	return (RDACCESS_PLUGIN*)callback->base.plugin;
}

static BOOL rdaccess_send_all(int fd, const void* buffer, size_t size)
{
	const BYTE* pos = buffer;

	while (size > 0)
	{
		const ssize_t rc = send(fd, pos, size, MSG_NOSIGNAL);
		if (rc < 0)
		{
			if (errno == EINTR)
				continue;
			return FALSE;
		}
		if (rc == 0)
			return FALSE;
		pos += rc;
		size -= (size_t)rc;
	}
	return TRUE;
}

static BOOL rdaccess_recv_all(int fd, void* buffer, size_t size)
{
	BYTE* pos = buffer;

	while (size > 0)
	{
		const ssize_t rc = recv(fd, pos, size, 0);
		if (rc < 0)
		{
			if (errno == EINTR)
				continue;
			return FALSE;
		}
		if (rc == 0)
			return FALSE;
		pos += rc;
		size -= (size_t)rc;
	}
	return TRUE;
}

static int rdaccess_connect(const char* path)
{
	WINPR_ASSERT(path);

	struct sockaddr_un addr = WINPR_C_ARRAY_INIT;
	addr.sun_family = AF_UNIX;
	(void)strncpy(addr.sun_path, path, sizeof(addr.sun_path) - 1);

	const int fd = socket(AF_UNIX, SOCK_STREAM, 0);
	if (fd < 0)
		return -1;
	if (connect(fd, (struct sockaddr*)&addr, sizeof(addr)) != 0)
	{
		close(fd);
		return -1;
	}
	return fd;
}

static int rdaccess_get_socket(RDACCESS_CHANNEL_CALLBACK* callback)
{
	EnterCriticalSection(&callback->lock);
	const int fd = callback->socket;
	LeaveCriticalSection(&callback->lock);
	return fd;
}

/* Fails once the channel is closing, so on_close never misses a socket. */
static BOOL rdaccess_set_socket(RDACCESS_CHANNEL_CALLBACK* callback, int fd)
{
	BOOL rc = FALSE;

	EnterCriticalSection(&callback->lock);
	if (WaitForSingleObject(callback->stopEvent, 0) == WAIT_TIMEOUT)
	{
		callback->socket = fd;
		rc = TRUE;
	}
	LeaveCriticalSection(&callback->lock);
	return rc;
}

static void rdaccess_drop_socket(RDACCESS_CHANNEL_CALLBACK* callback)
{
	EnterCriticalSection(&callback->lock);
	if (callback->socket >= 0)
		close(callback->socket);
	callback->socket = -1;
	LeaveCriticalSection(&callback->lock);
}

/* Forward socket frames to the channel until the socket fails.  Only a
 * channel write error is returned: reconnecting is then pointless. */
static UINT rdaccess_forward_frames(RDACCESS_CHANNEL_CALLBACK* callback, int fd)
{
	wLog* log = rdaccess_plugin(callback)->base.log;

	for (;;)
	{
		BYTE header[4] = WINPR_C_ARRAY_INIT;
		if (!rdaccess_recv_all(fd, header, sizeof(header)))
			return CHANNEL_RC_OK;

		const UINT32 size = winpr_Data_Get_UINT32_BE(header);
		if (size > RDACCESS_MAX_FRAME_SIZE)
		{
			WLog_Print(log, WLOG_ERROR, "rejecting oversized frame of %" PRIu32 " bytes", size);
			return CHANNEL_RC_OK;
		}

		BYTE* payload = nullptr;
		if (size > 0)
		{
			payload = malloc(size);
			if (!payload)
				return CHANNEL_RC_NO_MEMORY;
			if (!rdaccess_recv_all(fd, payload, size))
			{
				free(payload);
				return CHANNEL_RC_OK;
			}
		}

		IWTSVirtualChannel* channel = callback->base.channel;
		WINPR_ASSERT(channel);
		const UINT rc = channel->Write(channel, size, payload, nullptr);
		free(payload);
		if (rc != CHANNEL_RC_OK)
		{
			WLog_Print(log, WLOG_ERROR, "channel write failed with error %" PRIu32, rc);
			return rc;
		}
	}
}

/* Owns the receiving side of the socket; reconnects when the local program
 * goes away (e.g. a service restart), until on_close sets stopEvent. */
static DWORD WINAPI rdaccess_reader_thread(LPVOID arg)
{
	RDACCESS_CHANNEL_CALLBACK* callback = arg;
	RDACCESS_PLUGIN* plugin = rdaccess_plugin(callback);
	UINT status = CHANNEL_RC_OK;

	for (;;)
	{
		int fd = rdaccess_get_socket(callback);
		if (fd < 0)
		{
			if (WaitForSingleObject(callback->stopEvent, RDACCESS_RETRY_DELAY_MS) != WAIT_TIMEOUT)
				break;
			fd = rdaccess_connect(plugin->socketPath);
			if (fd < 0)
				continue;
			if (!rdaccess_set_socket(callback, fd))
			{
				close(fd);
				break;
			}
			WLog_Print(plugin->base.log, WLOG_INFO, "[%s] connected to %s", plugin->base.dynvc_name,
			           plugin->socketPath);
		}

		status = rdaccess_forward_frames(callback, fd);
		if (status != CHANNEL_RC_OK)
			break;
		if (WaitForSingleObject(callback->stopEvent, 0) != WAIT_TIMEOUT)
			break;
		rdaccess_drop_socket(callback);
		WLog_Print(plugin->base.log, WLOG_WARN, "[%s] lost %s, reconnecting",
		           plugin->base.dynvc_name, plugin->socketPath);
	}

	ExitThread(status);
	return status;
}

static UINT rdaccess_on_data_received(IWTSVirtualChannelCallback* pChannelCallback, wStream* s)
{
	RDACCESS_CHANNEL_CALLBACK* callback = (RDACCESS_CHANNEL_CALLBACK*)pChannelCallback;
	WINPR_ASSERT(callback);
	WINPR_ASSERT(s);

	const BYTE* data = Stream_ConstPointer(s);
	const size_t size = Stream_GetRemainingLength(s);
	if (size > RDACCESS_MAX_FRAME_SIZE)
		return ERROR_INVALID_DATA;
	if (!callback->thread)
		return CHANNEL_RC_OK;

	wLog* log = rdaccess_plugin(callback)->base.log;
	if (WLog_IsLevelActive(log, WLOG_TRACE))
		winpr_HexLogDump(log, WLOG_TRACE, data, size);

	BYTE header[4] = WINPR_C_ARRAY_INIT;
	winpr_Data_Write_UINT32_BE(header, (UINT32)size);

	/* Dropped while the local program is unreachable: it restarts the
	 * RDAccess handshake when it comes back.  On failure the socket is only
	 * shut down; the reader thread then reconnects. */
	EnterCriticalSection(&callback->lock);
	if ((callback->socket >= 0) && (!rdaccess_send_all(callback->socket, header, sizeof(header)) ||
	                                !rdaccess_send_all(callback->socket, data, size)))
		shutdown(callback->socket, SHUT_RDWR);
	LeaveCriticalSection(&callback->lock);

	Stream_Seek(s, size);
	return CHANNEL_RC_OK;
}

static UINT rdaccess_on_open(IWTSVirtualChannelCallback* pChannelCallback)
{
	RDACCESS_CHANNEL_CALLBACK* callback = (RDACCESS_CHANNEL_CALLBACK*)pChannelCallback;
	RDACCESS_PLUGIN* plugin = rdaccess_plugin(callback);

	callback->socket = rdaccess_connect(plugin->socketPath);
	if (callback->socket < 0)
		WLog_Print(plugin->base.log, WLOG_WARN, "[%s] %s unavailable, retrying",
		           plugin->base.dynvc_name, plugin->socketPath);
	else
		WLog_Print(plugin->base.log, WLOG_INFO, "[%s] connected to %s", plugin->base.dynvc_name,
		           plugin->socketPath);

	if (!InitializeCriticalSectionAndSpinCount(&callback->lock, 0))
		goto fail_lock;
	callback->stopEvent = CreateEvent(nullptr, TRUE, FALSE, nullptr);
	if (!callback->stopEvent)
		goto fail_event;
	callback->thread = CreateThread(nullptr, 0, rdaccess_reader_thread, callback, 0, nullptr);
	if (!callback->thread)
		goto fail_thread;
	return CHANNEL_RC_OK;

fail_thread:
	(void)CloseHandle(callback->stopEvent);
	callback->stopEvent = nullptr;
fail_event:
	DeleteCriticalSection(&callback->lock);
fail_lock:
	if (callback->socket >= 0)
		close(callback->socket);
	callback->socket = -1;
	return CHANNEL_RC_INITIALIZATION_ERROR;
}

static UINT rdaccess_on_close(IWTSVirtualChannelCallback* pChannelCallback)
{
	RDACCESS_CHANNEL_CALLBACK* callback = (RDACCESS_CHANNEL_CALLBACK*)pChannelCallback;
	WINPR_ASSERT(callback);

	if (callback->thread)
	{
		/* shutdown() wakes up a recv() blocked in the reader thread. */
		(void)SetEvent(callback->stopEvent);
		EnterCriticalSection(&callback->lock);
		if (callback->socket >= 0)
			shutdown(callback->socket, SHUT_RDWR);
		LeaveCriticalSection(&callback->lock);

		(void)WaitForSingleObject(callback->thread, INFINITE);
		(void)CloseHandle(callback->thread);
		(void)CloseHandle(callback->stopEvent);
		DeleteCriticalSection(&callback->lock);
		if (callback->socket >= 0)
			close(callback->socket);
	}

	free(callback);
	return CHANNEL_RC_OK;
}

static void rdaccess_plugin_terminate(GENERIC_DYNVC_PLUGIN* base)
{
	RDACCESS_PLUGIN* plugin = (RDACCESS_PLUGIN*)base;
	WINPR_ASSERT(plugin);
	free(plugin->socketPath);
	plugin->socketPath = nullptr;
}

static char* rdaccess_socket_path(const ADDIN_ARGV* args, const RDACCESS_CHANNEL_CONFIG* config)
{
	char* path = nullptr;
	size_t len = 0;

	for (int i = 1; args && (i < args->argc); i++)
	{
		const char* arg = args->argv[i];
		const size_t optlen = strlen(config->option);
		if (strncmp(arg, config->option, optlen) == 0)
		{
			free(path);
			path = _strdup(&arg[optlen]);
		}
	}

	if (!path)
	{
		// NOLINTNEXTLINE(concurrency-mt-unsafe)
		const char* runtime = getenv("XDG_RUNTIME_DIR");
		if (!runtime)
		{
			WLog_ERR(TAG, "[%s] XDG_RUNTIME_DIR undefined, set %s<path>", config->channelName,
			         config->option);
			return nullptr;
		}
		(void)winpr_asprintf(&path, &len, "%s/rdaccess/%s", runtime, config->defaultFile);
	}

	struct sockaddr_un addr = WINPR_C_ARRAY_INIT;
	if (path && (strlen(path) >= sizeof(addr.sun_path)))
	{
		WLog_ERR(TAG, "[%s] socket path too long: %s", config->channelName, path);
		free(path);
		return nullptr;
	}
	return path;
}

static const IWTSVirtualChannelCallback rdaccess_callbacks = { rdaccess_on_data_received,
	                                                           rdaccess_on_open, rdaccess_on_close,
	                                                           nullptr };

FREERDP_ENTRY_POINT(UINT VCAPITYPE rdaccess_DVCPluginEntry(IDRDYNVC_ENTRY_POINTS* pEntryPoints))
{
	WINPR_ASSERT(pEntryPoints);
	WINPR_ASSERT(pEntryPoints->GetPlugin);
	WINPR_ASSERT(pEntryPoints->GetPluginData);

	const ADDIN_ARGV* args = pEntryPoints->GetPluginData(pEntryPoints);

	for (size_t i = 0; i < ARRAYSIZE(rdaccess_channels); i++)
	{
		const RDACCESS_CHANNEL_CONFIG* config = &rdaccess_channels[i];
		const UINT rc = freerdp_generic_DVCPluginEntry(
		    pEntryPoints, TAG, config->channelName, sizeof(RDACCESS_PLUGIN),
		    sizeof(RDACCESS_CHANNEL_CALLBACK), &rdaccess_callbacks, nullptr,
		    rdaccess_plugin_terminate);
		if (rc != CHANNEL_RC_OK)
			return rc;

		RDACCESS_PLUGIN* plugin =
		    (RDACCESS_PLUGIN*)pEntryPoints->GetPlugin(pEntryPoints, config->channelName);
		if (!plugin)
			return CHANNEL_RC_INITIALIZATION_ERROR;
		plugin->socketPath = rdaccess_socket_path(args, config);
		if (!plugin->socketPath)
			return CHANNEL_RC_INITIALIZATION_ERROR;
	}
	return CHANNEL_RC_OK;
}
