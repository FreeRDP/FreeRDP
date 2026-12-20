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

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <winpr/crt.h>
#include <winpr/sysinfo.h>

#include <freerdp/types.h>

#include <AVFoundation/AVAudioBuffer.h>
#include <AVFoundation/AVFoundation.h>

#include "rdpsnd_main.h"

/* macOS 27 deprecates the AVAudioEngine/AVAudioPlayerNode calls without error reporting */
#if defined(MAC_OS_VERSION_27_0) && defined(MAC_OS_X_VERSION_MIN_REQUIRED) && \
    (MAC_OS_X_VERSION_MIN_REQUIRED >= MAC_OS_VERSION_27_0)
#define RDPSND_MAC_AVAUDIO_WITH_ERROR
#endif

typedef struct
{
	rdpsndDevicePlugin device;

	BOOL isOpen;
	BOOL isPlaying;

	UINT32 latency;
	AUDIO_FORMAT format;

	AVAudioEngine *engine;
	AVAudioPlayerNode *player;
	UINT64 diff;
} rdpsndMacPlugin;

static BOOL rdpsnd_mac_set_format(rdpsndDevicePlugin *device, const AUDIO_FORMAT *format,
                                  UINT32 latency)
{
	rdpsndMacPlugin *mac = (rdpsndMacPlugin *)device;
	if (!mac || !format)
		return FALSE;

	mac->latency = latency;
	mac->format = *format;

	audio_format_print(WLog_Get(TAG), WLOG_DEBUG, format);
	return TRUE;
}

static char *FormatError(OSStatus st)
{
	switch (st)
	{
		case kAudioFileUnspecifiedError:
			return "kAudioFileUnspecifiedError";

		case kAudioFileUnsupportedFileTypeError:
			return "kAudioFileUnsupportedFileTypeError";

		case kAudioFileUnsupportedDataFormatError:
			return "kAudioFileUnsupportedDataFormatError";

		case kAudioFileUnsupportedPropertyError:
			return "kAudioFileUnsupportedPropertyError";

		case kAudioFileBadPropertySizeError:
			return "kAudioFileBadPropertySizeError";

		case kAudioFilePermissionsError:
			return "kAudioFilePermissionsError";

		case kAudioFileNotOptimizedError:
			return "kAudioFileNotOptimizedError";

		case kAudioFileInvalidChunkError:
			return "kAudioFileInvalidChunkError";

		case kAudioFileDoesNotAllow64BitDataSizeError:
			return "kAudioFileDoesNotAllow64BitDataSizeError";

		case kAudioFileInvalidPacketOffsetError:
			return "kAudioFileInvalidPacketOffsetError";

		case kAudioFileInvalidFileError:
			return "kAudioFileInvalidFileError";

		case kAudioFileOperationNotSupportedError:
			return "kAudioFileOperationNotSupportedError";

		case kAudioFileNotOpenError:
			return "kAudioFileNotOpenError";

		case kAudioFileEndOfFileError:
			return "kAudioFileEndOfFileError";

		case kAudioFilePositionError:
			return "kAudioFilePositionError";

		case kAudioFileFileNotFoundError:
			return "kAudioFileFileNotFoundError";

		default:
			return "unknown error";
	}
}

static void rdpsnd_mac_release(rdpsndMacPlugin *mac)
{
	if (mac->player)
		[mac->player release];
	mac->player = nullptr;

	if (mac->engine)
		[mac->engine release];
	mac->engine = nullptr;
}

static BOOL rdpsnd_mac_connect_player(rdpsndMacPlugin *mac)
{
	/* AVAudioPlayerNode does not resample scheduled buffers, so the connection
	 * must use the sample rate of the stream instead of the default format. */
	AVAudioFormat *format = [[AVAudioFormat alloc] initWithCommonFormat:AVAudioPCMFormatFloat32
	                                                         sampleRate:mac->format.nSamplesPerSec
	                                                           channels:mac->format.nChannels
	                                                        interleaved:NO];
	if (!format)
	{
		WLog_ERR(TAG, "AVAudioFormat::init() failed");
		return FALSE;
	}

#if defined(RDPSND_MAC_AVAUDIO_WITH_ERROR)
	NSError *error = nil;
	const BOOL rc = [mac->engine connect:mac->player
	                                  to:mac->engine.mainMixerNode
	                              format:format
	                               error:&error];
	[format release];
	if (!rc)
		WLog_ERR(TAG, "AVAudioEngine::connect() failed %s",
		         [error.localizedDescription UTF8String]);
	return rc;
#else
	[mac->engine connect:mac->player to:mac->engine.mainMixerNode format:format];
	[format release];
	return TRUE;
#endif
}

static BOOL rdpsnd_mac_open(rdpsndDevicePlugin *device, const AUDIO_FORMAT *format, UINT32 latency)
{
	@autoreleasepool
	{
		AudioDeviceID outputDeviceID;
		UInt32 propertySize;
		OSStatus err;
		NSError *error;
		rdpsndMacPlugin *mac = (rdpsndMacPlugin *)device;
		AudioObjectPropertyAddress propertyAddress = {
			kAudioHardwarePropertyDefaultOutputDevice,
			kAudioObjectPropertyScopeGlobal,
#if defined(MAC_OS_VERSION_12_0)
			kAudioObjectPropertyElementMain
#else
			kAudioObjectPropertyElementMaster
#endif
		};

		if (mac->isOpen)
			return TRUE;

		if (!rdpsnd_mac_set_format(device, format, latency))
			return FALSE;

		propertySize = sizeof(outputDeviceID);
		err = AudioObjectGetPropertyData(kAudioObjectSystemObject, &propertyAddress, 0, nullptr,
		                                 &propertySize, &outputDeviceID);
		if (err)
		{
			WLog_ERR(TAG, "AudioHardwareGetProperty: %s", FormatError(err));
			return FALSE;
		}

		mac->engine = [[AVAudioEngine alloc] init];
		if (!mac->engine)
			return FALSE;

		AudioUnit outputUnit = mac->engine.outputNode.audioUnit;
		if (!outputUnit)
		{
			rdpsnd_mac_release(mac);
			WLog_ERR(TAG, "AVAudioEngine::outputNode has no audio unit");
			return FALSE;
		}

		err = AudioUnitSetProperty(outputUnit, kAudioOutputUnitProperty_CurrentDevice,
		                           kAudioUnitScope_Global, 0, &outputDeviceID,
		                           sizeof(outputDeviceID));
		if (err)
		{
			rdpsnd_mac_release(mac);
			WLog_ERR(TAG, "AudioUnitSetProperty: %s", FormatError(err));
			return FALSE;
		}

		mac->player = [[AVAudioPlayerNode alloc] init];
		if (!mac->player)
		{
			rdpsnd_mac_release(mac);
			WLog_ERR(TAG, "AVAudioPlayerNode::init() failed");
			return FALSE;
		}

		[mac->engine attachNode:mac->player];

		if (!rdpsnd_mac_connect_player(mac))
		{
			rdpsnd_mac_release(mac);
			return FALSE;
		}

		[mac->engine prepare];

		if (![mac->engine startAndReturnError:&error])
		{
			device->Close(device);
			WLog_ERR(TAG, "Failed to start audio player %s",
			         [error.localizedDescription UTF8String]);
			return FALSE;
		}

		mac->isOpen = TRUE;
		return TRUE;
	}
}

static void rdpsnd_mac_close(rdpsndDevicePlugin *device)
{
	@autoreleasepool
	{
		rdpsndMacPlugin *mac = (rdpsndMacPlugin *)device;

		if (mac->isPlaying)
		{
			[mac->player stop];
			mac->isPlaying = FALSE;
		}

		if (mac->isOpen)
		{
			[mac->engine stop];
			mac->isOpen = FALSE;
		}

		rdpsnd_mac_release(mac);
	}
}

static void rdpsnd_mac_free(rdpsndDevicePlugin *device)
{
	rdpsndMacPlugin *mac = (rdpsndMacPlugin *)device;
	device->Close(device);
	free(mac);
}

static BOOL rdpsnd_mac_format_supported(rdpsndDevicePlugin *device, const AUDIO_FORMAT *format)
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

static BOOL rdpsnd_mac_set_volume(rdpsndDevicePlugin *device, UINT32 value)
{
	@autoreleasepool
	{
		rdpsndMacPlugin *mac = (rdpsndMacPlugin *)device;

		if (!mac->player)
			return FALSE;

		const UINT16 volumeLeft = (value & 0xFFFF);
		const UINT16 volumeRight = ((value >> 16) & 0xFFFF);
		const Float32 fVolumeLeft = ((float)volumeLeft) / 65535.0f;
		const Float32 fVolumeRight = ((float)volumeRight) / 65535.0f;

		mac->player.volume = (fVolumeLeft + fVolumeRight) / 2.0f;

		return TRUE;
	}
}

static void rdpsnd_mac_start(rdpsndDevicePlugin *device)
{
	@autoreleasepool
	{
		rdpsndMacPlugin *mac = (rdpsndMacPlugin *)device;

		if (!mac->engine.isRunning)
		{
			NSError *error;
			if (!rdpsnd_mac_connect_player(mac))
			{
				device->Close(device);
				return;
			}
			[mac->engine prepare];
			if (![mac->engine startAndReturnError:&error])
			{
				device->Close(device);
				WLog_ERR(TAG, "Failed to start audio player %s",
				         [error.localizedDescription UTF8String]);
				return;
			}
			mac->isPlaying = FALSE; /* force [player play] below */
		}

		if (!mac->isPlaying)
		{
#if defined(RDPSND_MAC_AVAUDIO_WITH_ERROR)
			NSError *error = nil;
			if (![mac->player playAndReturnError:&error])
			{
				WLog_ERR(TAG, "AVAudioPlayerNode::play() failed %s",
				         [error.localizedDescription UTF8String]);
				return;
			}
#else
			[mac->player play];
#endif

			mac->isPlaying = TRUE;
			mac->diff = 100; /* Initial latency, corrected after first sample is played. */
		}
	}
}

static UINT rdpsnd_mac_play(rdpsndDevicePlugin *device, const BYTE *data, size_t size)
{
	@autoreleasepool
	{
		WINPR_ASSERT(device);
		WINPR_ASSERT(data || (size == 0));

		rdpsndMacPlugin *mac = (rdpsndMacPlugin *)device;
		const UINT64 start = GetTickCount64();

		if (!mac->isOpen)
			return 0;

		if (mac->format.nChannels == 0)
			return 0;

		const size_t step = 2ull * mac->format.nChannels;
		if (size > UINT32_MAX / step)
			return 0;

		const AVAudioFrameCount count = WINPR_ASSERTING_INT_CAST(AVAudioFrameCount, size / step);
		AVAudioFormat *format =
		    [[AVAudioFormat alloc] initWithCommonFormat:AVAudioPCMFormatFloat32
		                                     sampleRate:mac->format.nSamplesPerSec
		                                       channels:mac->format.nChannels
		                                    interleaved:NO];

		if (!format)
		{
			WLog_WARN(TAG, "AVAudioFormat::init() failed");
			return 0;
		}

		AVAudioPCMBuffer *buffer = [[AVAudioPCMBuffer alloc] initWithPCMFormat:format
		                                                         frameCapacity:count];
		[format release];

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
			for (size_t x = 0; x < mac->format.nChannels; x++)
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
			rdpsnd_mac_start(device);

			[mac->player scheduleBuffer:buffer
			          completionHandler:^{
				          UINT64 stop = GetTickCount64();
				          if (start > stop)
					          mac->diff = 0;
				          else
					          mac->diff = stop - start;
			          }];
		}
		@catch (NSException *e)
		{
			WLog_ERR(TAG, "audio output failed, dropping sound until the device is closed: %s",
			         [e.reason UTF8String]);
			mac->device.Close(&mac->device);
		}

		[buffer release];

		return mac->diff > UINT_MAX ? UINT_MAX : WINPR_ASSERTING_INT_CAST(UINT, mac->diff);
	}
}

/**
 * Function description
 *
 * @return 0 on success, otherwise a Win32 error code
 */
FREERDP_ENTRY_POINT(UINT VCAPITYPE mac_freerdp_rdpsnd_client_subsystem_entry(
    PFREERDP_RDPSND_DEVICE_ENTRY_POINTS pEntryPoints))
{
	rdpsndMacPlugin *mac;
	mac = (rdpsndMacPlugin *)calloc(1, sizeof(rdpsndMacPlugin));

	if (!mac)
		return CHANNEL_RC_NO_MEMORY;

	mac->device.Open = rdpsnd_mac_open;
	mac->device.FormatSupported = rdpsnd_mac_format_supported;
	mac->device.SetVolume = rdpsnd_mac_set_volume;
	mac->device.Play = rdpsnd_mac_play;
	mac->device.Close = rdpsnd_mac_close;
	mac->device.Free = rdpsnd_mac_free;
	pEntryPoints->pRegisterRdpsndDevice(pEntryPoints->rdpsnd, (rdpsndDevicePlugin *)mac);
	return CHANNEL_RC_OK;
}
