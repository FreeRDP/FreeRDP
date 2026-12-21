/**
 * FreeRDP: A Remote Desktop Protocol Implementation
 * Audio Output Virtual Channel
 *
 * Copyright 2012 Laxmikant Rashinkar <LK.Rashinkar@gmail.com>
 * Copyright 2015 Thincast Technologies GmbH
 * Copyright 2015 DI (FH) Martin Haimberger <martin.haimberger@thincast.com>
 * Copyright 2016 Inuvika Inc.
 * Copyright 2016 David PHAM-VAN <d.phamvan@inuvika.com>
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

#include <freerdp/config.h>

#include <winpr/crt.h>
#include <winpr/synch.h>
#include <winpr/sysinfo.h>

#include <freerdp/types.h>

#import <AVFoundation/AVFoundation.h>

#include "rdpsnd_main.h"

// interval between attempts to reopen the device
#define RDPSND_IOS_REOPEN_INTERVAL 1000

#define RDPSND_IOS_STALL_TIMEOUT 500

typedef struct
{
	rdpsndDevicePlugin device;

	BOOL isOpen;
	BOOL isPlaying;

	UINT32 latency;
	AUDIO_FORMAT format;
	UINT64 lastReopen;

	AVAudioEngine *engine;
	AVAudioPlayerNode *player;
	UINT64 diff;

	// restore app from background --> drop old audio data
	CRITICAL_SECTION lock;
	UINT32 pending;
	UINT64 lastProgress;
	UINT32 generation;
} rdpsndIOSPlugin;

static void rdpsnd_ios_release(rdpsndIOSPlugin *ios)
{
	ios->player = nil;
	ios->engine = nil;
}

static void rdpsnd_ios_reset_queue(rdpsndIOSPlugin *ios)
{
	EnterCriticalSection(&ios->lock);
	ios->generation++;
	ios->pending = 0;
	LeaveCriticalSection(&ios->lock);
}

// drop old audio data
// ios stops the output of a background app while the session keeps receiving audio data
static void rdpsnd_ios_drop_stalled(rdpsndIOSPlugin *ios, UINT64 now)
{
	EnterCriticalSection(&ios->lock);
	const BOOL stalled = (ios->pending > 0) && (now > ios->lastProgress) &&
	                     (now - ios->lastProgress >= RDPSND_IOS_STALL_TIMEOUT);
	LeaveCriticalSection(&ios->lock);

	if (!stalled)
		return;

	WLog_DBG(TAG, "audio output stalled, dropping the queued sound");
	rdpsnd_ios_reset_queue(ios);
	[ios->player stop];
	ios->isPlaying = FALSE;
}

static BOOL rdpsnd_ios_connect_player(rdpsndIOSPlugin *ios)
{
	/* AVAudioPlayerNode does not resample scheduled buffers, so the connection
	 * must use the sample rate of the stream instead of the default format. */
	AVAudioFormat *format = [[AVAudioFormat alloc] initWithCommonFormat:AVAudioPCMFormatFloat32
	                                                         sampleRate:ios->format.nSamplesPerSec
	                                                           channels:ios->format.nChannels
	                                                        interleaved:NO];
	if (!format)
	{
		WLog_ERR(TAG, "AVAudioFormat::init() failed");
		return FALSE;
	}

	[ios->engine connect:ios->player to:ios->engine.mainMixerNode format:format];
	return TRUE;
}

static BOOL rdpsnd_ios_open(rdpsndDevicePlugin *device, const AUDIO_FORMAT *format, UINT32 latency)
{
	@autoreleasepool
	{
		NSError *error = nil;
		rdpsndIOSPlugin *ios = (rdpsndIOSPlugin *)device;

		if (ios->isOpen)
			return TRUE;

		if (!format)
			return FALSE;

		ios->latency = latency;
		ios->format = *format;
		audio_format_print(WLog_Get(TAG), WLOG_DEBUG, format);

		// the output route is chosen by the app's AVAudioSession
		ios->engine = [[AVAudioEngine alloc] init];
		ios->player = [[AVAudioPlayerNode alloc] init];
		if (!ios->engine || !ios->player)
		{
			rdpsnd_ios_release(ios);
			WLog_ERR(TAG, "AVAudioEngine/AVAudioPlayerNode::init() failed");
			return FALSE;
		}

		[ios->engine attachNode:ios->player];

		if (!rdpsnd_ios_connect_player(ios))
		{
			rdpsnd_ios_release(ios);
			return FALSE;
		}

		[ios->engine prepare];

		if (![ios->engine startAndReturnError:&error])
		{
			device->Close(device);
			WLog_ERR(TAG, "Failed to start audio player %s",
			         [error.localizedDescription UTF8String]);
			return FALSE;
		}

		ios->isOpen = TRUE;
		return TRUE;
	}
}

static void rdpsnd_ios_close(rdpsndDevicePlugin *device)
{
	@autoreleasepool
	{
		rdpsndIOSPlugin *ios = (rdpsndIOSPlugin *)device;

		if (ios->isPlaying)
		{
			[ios->player stop];
			ios->isPlaying = FALSE;
		}

		if (ios->isOpen)
		{
			[ios->engine stop];
			ios->isOpen = FALSE;
		}

		rdpsnd_ios_reset_queue(ios);
		rdpsnd_ios_release(ios);
	}
}

static void rdpsnd_ios_free(rdpsndDevicePlugin *device)
{
	rdpsndIOSPlugin *ios = (rdpsndIOSPlugin *)device;
	device->Close(device);
	DeleteCriticalSection(&ios->lock);
	free(ios);
}

static BOOL rdpsnd_ios_format_supported(rdpsndDevicePlugin *device, const AUDIO_FORMAT *format)
{
	WINPR_UNUSED(device);

	switch (format->wFormatTag)
	{
		case WAVE_FORMAT_PCM:
			if (format->wBitsPerSample != 16)
				return FALSE;

			if (format->nChannels != 2)
				return FALSE;
			return TRUE;

		default:
			return FALSE;
	}
}

static BOOL rdpsnd_ios_set_volume(rdpsndDevicePlugin *device, UINT32 value)
{
	rdpsndIOSPlugin *ios = (rdpsndIOSPlugin *)device;

	if (!ios->player)
		return FALSE;

	const UINT16 volumeLeft = (value & 0xFFFF);
	ios->player.volume = ((float)volumeLeft) / 65535.0f;
	return TRUE;
}

static void rdpsnd_ios_start(rdpsndDevicePlugin *device)
{
	rdpsndIOSPlugin *ios = (rdpsndIOSPlugin *)device;

	if (!ios->engine.isRunning)
	{
		NSError *error = nil;
		if (!rdpsnd_ios_connect_player(ios))
		{
			device->Close(device);
			return;
		}
		[ios->engine prepare];
		if (![ios->engine startAndReturnError:&error])
		{
			device->Close(device);
			WLog_ERR(TAG, "Failed to start audio player %s",
			         [error.localizedDescription UTF8String]);
			return;
		}
		ios->isPlaying = FALSE; /* force [player play] below */
	}

	if (!ios->isPlaying)
	{
		[ios->player play];

		ios->isPlaying = TRUE;
		ios->diff = 100; /* Initial latency, corrected after first sample is played. */
	}
}

static UINT rdpsnd_ios_play(rdpsndDevicePlugin *device, const BYTE *data, size_t size)
{
	@autoreleasepool
	{
		rdpsndIOSPlugin *ios = (rdpsndIOSPlugin *)device;
		const UINT64 start = GetTickCount64();

		if (!ios->isOpen)
		{
			if (start - ios->lastReopen < RDPSND_IOS_REOPEN_INTERVAL)
				return 0;

			ios->lastReopen = start;
			const AUDIO_FORMAT format = ios->format;
			if (!rdpsnd_ios_open(device, &format, ios->latency))
				return 0;
		}

		const size_t step = 2 * ios->format.nChannels;
		const AVAudioFrameCount count = (AVAudioFrameCount)(size / step);
		AVAudioFormat *format =
		    [[AVAudioFormat alloc] initWithCommonFormat:AVAudioPCMFormatFloat32
		                                     sampleRate:ios->format.nSamplesPerSec
		                                       channels:ios->format.nChannels
		                                    interleaved:NO];
		if (!format)
		{
			WLog_WARN(TAG, "AVAudioFormat::init() failed");
			return 0;
		}

		AVAudioPCMBuffer *buffer = [[AVAudioPCMBuffer alloc] initWithPCMFormat:format
		                                                         frameCapacity:count];
		if (!buffer)
		{
			WLog_WARN(TAG, "AVAudioPCMBuffer::init() failed");
			return 0;
		}

		buffer.frameLength = buffer.frameCapacity;
		float *const *db = buffer.floatChannelData;

		for (size_t pos = 0; pos < count; pos++)
		{
			const BYTE *d = &data[pos * step];
			for (size_t x = 0; x < ios->format.nChannels; x++)
			{
				const float val = (int16_t)((uint16_t)d[0] | ((uint16_t)d[1] << 8)) / 32768.0f;
				db[x][pos] = val;
				d += sizeof(int16_t);
			}
		}

		/* AVAudioEngine reports some failures as exceptions, e.g. "player did not see an IO
		 * cycle" from [player play] when the output device runs no IO for this process.
		 * Uncaught, one ends the whole client process. */
		@try
		{
			rdpsnd_ios_drop_stalled(ios, start);
			rdpsnd_ios_start(device);

			EnterCriticalSection(&ios->lock);
			if (ios->pending++ == 0)
				ios->lastProgress = start;
			const UINT32 generation = ios->generation;
			LeaveCriticalSection(&ios->lock);

			[ios->player scheduleBuffer:buffer
			          completionHandler:^{
				          const UINT64 stop = GetTickCount64();

				          EnterCriticalSection(&ios->lock);
				          if (generation == ios->generation)
				          {
					          ios->pending--;
					          ios->lastProgress = stop;
					          ios->diff = (start > stop) ? 0 : stop - start;
				          }
				          LeaveCriticalSection(&ios->lock);
			          }];
		}
		@catch (NSException *e)
		{
			WLog_ERR(TAG, "audio output failed, dropping sound until the device is reopened: %s",
			         [e.reason UTF8String]);
			device->Close(device);
		}

		return ios->diff > UINT_MAX ? UINT_MAX : (UINT)ios->diff;
	}
}

/**
 * Function description
 *
 * @return 0 on success, otherwise a Win32 error code
 */
FREERDP_ENTRY_POINT(UINT VCAPITYPE ios_freerdp_rdpsnd_client_subsystem_entry(
    PFREERDP_RDPSND_DEVICE_ENTRY_POINTS pEntryPoints))
{
	rdpsndIOSPlugin *ios = (rdpsndIOSPlugin *)calloc(1, sizeof(rdpsndIOSPlugin));

	if (!ios)
		return CHANNEL_RC_NO_MEMORY;

	InitializeCriticalSection(&ios->lock);
	ios->device.Open = rdpsnd_ios_open;
	ios->device.FormatSupported = rdpsnd_ios_format_supported;
	ios->device.SetVolume = rdpsnd_ios_set_volume;
	ios->device.Play = rdpsnd_ios_play;
	ios->device.Close = rdpsnd_ios_close;
	ios->device.Free = rdpsnd_ios_free;
	pEntryPoints->pRegisterRdpsndDevice(pEntryPoints->rdpsnd, (rdpsndDevicePlugin *)ios);
	return CHANNEL_RC_OK;
}
