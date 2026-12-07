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
 * server the same way.  Socket I/O never blocks: a server message is dropped
 * while the socket is unreachable or full, and the connection is retried every
 * second.
 *
 * Socket paths default to $XDG_RUNTIME_DIR/rdaccess/{speech,braille}.sock and
 * can be set with /dvc:rdaccess,speech:<path>,braille:<path>.
 */

#include <freerdp/config.h>

#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <sys/un.h>
#include <unistd.h>

#include <winpr/assert.h>
#include <winpr/cast.h>
#include <winpr/crt.h>
#include <winpr/endian.h>
#include <winpr/path.h>
#include <winpr/print.h>
#include <winpr/stream.h>
#include <winpr/string.h>
#include <winpr/synch.h>
#include <winpr/thread.h>

#include <freerdp/freerdp.h>
#include <freerdp/client/channels.h>
#include <freerdp/channels/log.h>

#define TAG CHANNELS_TAG("rdaccess.client")

#define RDACCESS_HEADER_SIZE 4
#define RDACCESS_MAX_FRAME_SIZE (16UL * 1024UL * 1024UL)
#define RDACCESS_READ_BLOCK 4096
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
	HANDLE abortEvent;
} RDACCESS_PLUGIN;

/* socket is shared between the channel thread (on_data_received) and the
 * reader thread, which replaces it on reconnection; both hold lock. */
typedef struct
{
	GENERIC_CHANNEL_CALLBACK base;
	BOOL initialized;
	CRITICAL_SECTION lock;
	int socket;
	HANDLE stopEvent;
	HANDLE thread;
	wStream* rx;
} RDACCESS_CHANNEL_CALLBACK;

typedef enum
{
	RDACCESS_WAIT_READY,
	RDACCESS_WAIT_TIMEOUT,
	RDACCESS_WAIT_STOP
} RDACCESS_WAIT;

WINPR_ATTR_NODISCARD
static RDACCESS_PLUGIN* rdaccess_plugin(RDACCESS_CHANNEL_CALLBACK* callback)
{
	WINPR_ASSERT(callback);
	WINPR_ASSERT(callback->base.plugin);
	return (RDACCESS_PLUGIN*)callback->base.plugin;
}

WINPR_ATTR_NODISCARD
static int rdaccess_connect(const char* path)
{
	WINPR_ASSERT(path);

	struct sockaddr_un addr = WINPR_C_ARRAY_INIT;
	addr.sun_family = AF_UNIX;
	(void)strncpy(addr.sun_path, path, sizeof(addr.sun_path) - 1);

	const int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
	if (fd < 0)
		return -1;
	if (connect(fd, (struct sockaddr*)&addr, sizeof(addr)) != 0)
	{
		close(fd);
		return -1;
	}
	return fd;
}

/* Fails once the channel is closing, so on_close never misses a socket. */
WINPR_ATTR_NODISCARD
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
	Stream_ResetPosition(callback->rx);
}

/* Waits for the channel to close, the session to abort, or fdEvent. */
WINPR_ATTR_NODISCARD
static RDACCESS_WAIT rdaccess_wait(RDACCESS_CHANNEL_CALLBACK* callback, HANDLE fdEvent,
                                   DWORD timeout)
{
	HANDLE handles[3] = WINPR_C_ARRAY_INIT;
	DWORD count = 0;

	handles[count++] = callback->stopEvent;
	if (rdaccess_plugin(callback)->abortEvent)
		handles[count++] = rdaccess_plugin(callback)->abortEvent;
	if (fdEvent)
		handles[count++] = fdEvent;

	const DWORD rc = WaitForMultipleObjects(count, handles, FALSE, timeout);
	if (rc == WAIT_TIMEOUT)
		return RDACCESS_WAIT_TIMEOUT;
	if (fdEvent && (rc == WAIT_OBJECT_0 + count - 1))
		return RDACCESS_WAIT_READY;
	return RDACCESS_WAIT_STOP;
}

/* Sends every complete frame of rx to the channel and keeps the rest. */
WINPR_ATTR_NODISCARD
static UINT rdaccess_forward_frames(RDACCESS_CHANNEL_CALLBACK* callback, BOOL* lost)
{
	wLog* log = rdaccess_plugin(callback)->base.log;
	BYTE* buffer = Stream_Buffer(callback->rx);
	const size_t filled = Stream_GetPosition(callback->rx);
	size_t offset = 0;

	while (filled - offset >= RDACCESS_HEADER_SIZE)
	{
		const UINT32 size = winpr_Data_Get_UINT32_BE(&buffer[offset]);
		if (size > RDACCESS_MAX_FRAME_SIZE)
		{
			WLog_Print(log, WLOG_ERROR, "rejecting oversized frame of %" PRIu32 " bytes", size);
			*lost = TRUE;
			return CHANNEL_RC_OK;
		}
		if (filled - offset - RDACCESS_HEADER_SIZE < size)
			break;

		IWTSVirtualChannel* channel = callback->base.channel;
		WINPR_ASSERT(channel);
		const UINT rc =
		    channel->Write(channel, size, &buffer[offset + RDACCESS_HEADER_SIZE], nullptr);
		if (rc != CHANNEL_RC_OK)
		{
			WLog_Print(log, WLOG_ERROR, "channel write failed with error %" PRIu32, rc);
			return rc;
		}
		offset += RDACCESS_HEADER_SIZE + size;
	}

	memmove(buffer, &buffer[offset], filled - offset);
	Stream_SetPosition(callback->rx, filled - offset);
	return CHANNEL_RC_OK;
}

/* Reads what the socket has, without blocking.  lost is set when the socket
 * must be reconnected; only a channel error is returned. */
WINPR_ATTR_NODISCARD
static UINT rdaccess_read_socket(RDACCESS_CHANNEL_CALLBACK* callback, int fd, BOOL* lost)
{
	wStream* rx = callback->rx;

	if (!Stream_EnsureRemainingCapacity(rx, RDACCESS_READ_BLOCK))
		return CHANNEL_RC_NO_MEMORY;

	const ssize_t count =
	    recv(fd, Stream_Pointer(rx), Stream_GetRemainingCapacity(rx), MSG_DONTWAIT);
	if (count < 0)
	{
		if ((errno != EAGAIN) && (errno != EWOULDBLOCK) && (errno != EINTR))
			*lost = TRUE;
		return CHANNEL_RC_OK;
	}
	if (count == 0)
	{
		*lost = TRUE;
		return CHANNEL_RC_OK;
	}

	Stream_Seek(rx, (size_t)count);
	return rdaccess_forward_frames(callback, lost);
}

/* Owns the receiving side of the socket; reconnects when the local program
 * goes away (e.g. a service restart), until the channel closes or the session
 * aborts. */
static DWORD WINAPI rdaccess_reader_thread(LPVOID arg)
{
	RDACCESS_CHANNEL_CALLBACK* callback = arg;
	RDACCESS_PLUGIN* plugin = rdaccess_plugin(callback);
	HANDLE fdEvent = nullptr;
	UINT status = CHANNEL_RC_OK;

	EnterCriticalSection(&callback->lock);
	int fd = callback->socket;
	LeaveCriticalSection(&callback->lock);

	for (;;)
	{
		if (fd < 0)
		{
			if (rdaccess_wait(callback, nullptr, RDACCESS_RETRY_DELAY_MS) != RDACCESS_WAIT_TIMEOUT)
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

		if (!fdEvent)
		{
			fdEvent = CreateFileDescriptorEvent(nullptr, FALSE, FALSE, fd, WINPR_FD_READ);
			if (!fdEvent)
			{
				status = CHANNEL_RC_NO_MEMORY;
				break;
			}
		}

		if (rdaccess_wait(callback, fdEvent, INFINITE) != RDACCESS_WAIT_READY)
			break;

		BOOL lost = FALSE;
		status = rdaccess_read_socket(callback, fd, &lost);
		if (status != CHANNEL_RC_OK)
			break;
		if (!lost)
			continue;

		(void)CloseHandle(fdEvent);
		fdEvent = nullptr;
		rdaccess_drop_socket(callback);
		fd = -1;
		WLog_Print(plugin->base.log, WLOG_WARN, "[%s] lost %s, reconnecting",
		           plugin->base.dynvc_name, plugin->socketPath);
	}

	if (fdEvent)
		(void)CloseHandle(fdEvent);
	ExitThread(status);
	return status;
}

WINPR_ATTR_NODISCARD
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

	BYTE header[RDACCESS_HEADER_SIZE] = WINPR_C_ARRAY_INIT;
	winpr_Data_Write_UINT32_BE(header, (UINT32)size);
	struct iovec iov[2] = { { header, sizeof(header) },
		                    { WINPR_CAST_CONST_PTR_AWAY(data, BYTE*), size } };
	struct msghdr msg = WINPR_C_ARRAY_INIT;
	msg.msg_iov = iov;
	msg.msg_iovlen = ARRAYSIZE(iov);

	/* A message is dropped while the local program is unreachable or not
	 * reading: it restarts the RDAccess handshake when it recovers.  A partial
	 * frame breaks the framing, so the socket is shut down and reconnected. */
	EnterCriticalSection(&callback->lock);
	if (callback->socket >= 0)
	{
		const ssize_t sent = sendmsg(callback->socket, &msg, MSG_DONTWAIT | MSG_NOSIGNAL);
		if ((sent < 0) && ((errno == EAGAIN) || (errno == EWOULDBLOCK) || (errno == EINTR)))
			WLog_Print(log, WLOG_WARN, "socket full, dropping %" PRIuz " bytes", size);
		else if ((sent < 0) || ((size_t)sent != sizeof(header) + size))
			shutdown(callback->socket, SHUT_RDWR);
	}
	LeaveCriticalSection(&callback->lock);

	Stream_Seek(s, size);
	return CHANNEL_RC_OK;
}

static void rdaccess_channel_uninit(RDACCESS_CHANNEL_CALLBACK* callback)
{
	WINPR_ASSERT(callback);

	if (!callback->initialized)
		return;
	callback->initialized = FALSE;

	if (callback->thread)
	{
		(void)SetEvent(callback->stopEvent);
		(void)WaitForSingleObject(callback->thread, INFINITE);
		(void)CloseHandle(callback->thread);
		callback->thread = nullptr;
	}
	if (callback->stopEvent)
		(void)CloseHandle(callback->stopEvent);
	callback->stopEvent = nullptr;
	Stream_Free(callback->rx, TRUE);
	callback->rx = nullptr;
	if (callback->socket >= 0)
		close(callback->socket);
	callback->socket = -1;
	DeleteCriticalSection(&callback->lock);
}

WINPR_ATTR_NODISCARD
static UINT rdaccess_on_open(IWTSVirtualChannelCallback* pChannelCallback)
{
	RDACCESS_CHANNEL_CALLBACK* callback = (RDACCESS_CHANNEL_CALLBACK*)pChannelCallback;
	RDACCESS_PLUGIN* plugin = rdaccess_plugin(callback);

	if (!InitializeCriticalSectionAndSpinCount(&callback->lock, 0))
		return CHANNEL_RC_INITIALIZATION_ERROR;
	callback->initialized = TRUE;

	callback->socket = rdaccess_connect(plugin->socketPath);
	if (callback->socket < 0)
		WLog_Print(plugin->base.log, WLOG_WARN, "[%s] %s unavailable, retrying",
		           plugin->base.dynvc_name, plugin->socketPath);
	else
		WLog_Print(plugin->base.log, WLOG_INFO, "[%s] connected to %s", plugin->base.dynvc_name,
		           plugin->socketPath);

	callback->rx = Stream_New(nullptr, RDACCESS_READ_BLOCK);
	if (!callback->rx)
		goto fail;
	callback->stopEvent = CreateEvent(nullptr, TRUE, FALSE, nullptr);
	if (!callback->stopEvent)
		goto fail;
	callback->thread = CreateThread(nullptr, 0, rdaccess_reader_thread, callback, 0, nullptr);
	if (!callback->thread)
		goto fail;
	return CHANNEL_RC_OK;

fail:
	rdaccess_channel_uninit(callback);
	return CHANNEL_RC_INITIALIZATION_ERROR;
}

WINPR_ATTR_NODISCARD
static UINT rdaccess_on_close(IWTSVirtualChannelCallback* pChannelCallback)
{
	RDACCESS_CHANNEL_CALLBACK* callback = (RDACCESS_CHANNEL_CALLBACK*)pChannelCallback;

	rdaccess_channel_uninit(callback);
	free(callback);
	return CHANNEL_RC_OK;
}

WINPR_ATTR_NODISCARD
static UINT rdaccess_plugin_init(GENERIC_DYNVC_PLUGIN* base, rdpContext* context,
                                 rdpSettings* settings)
{
	RDACCESS_PLUGIN* plugin = (RDACCESS_PLUGIN*)base;
	WINPR_ASSERT(plugin);
	WINPR_UNUSED(settings);

	if (context)
		plugin->abortEvent = freerdp_abort_event(context);
	return CHANNEL_RC_OK;
}

static void rdaccess_plugin_terminate(GENERIC_DYNVC_PLUGIN* base)
{
	RDACCESS_PLUGIN* plugin = (RDACCESS_PLUGIN*)base;
	WINPR_ASSERT(plugin);
	free(plugin->socketPath);
	plugin->socketPath = nullptr;
}

WINPR_ATTR_MALLOC(free, 1)
static char* rdaccess_socket_path(const ADDIN_ARGV* args, const RDACCESS_CHANNEL_CONFIG* config)
{
	char* path = nullptr;

	for (int i = 1; args && (i < args->argc); i++)
	{
		const char* arg = args->argv[i];
		const size_t optlen = strlen(config->option);
		if (strncmp(arg, config->option, optlen) == 0)
		{
			free(path);
			path = _strdup(&arg[optlen]);
			if (!path)
				return nullptr;
		}
	}

	if (!path)
	{
		path = GetKnownSubPathV(KNOWN_PATH_XDG_RUNTIME_DIR, "rdaccess/%s", config->defaultFile);
		if (!path)
		{
			WLog_ERR(TAG, "[%s] no runtime directory, set %s<path>", config->channelName,
			         config->option);
			return nullptr;
		}
	}

	struct sockaddr_un addr = WINPR_C_ARRAY_INIT;
	if (strlen(path) >= sizeof(addr.sun_path))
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
		    sizeof(RDACCESS_CHANNEL_CALLBACK), &rdaccess_callbacks, rdaccess_plugin_init,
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
