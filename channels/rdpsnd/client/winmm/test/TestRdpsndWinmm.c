/* The winmm backend against a sound device made of a list: how much sound it keeps queued */

#include <stdio.h>

#include <windows.h>
#include <mmsystem.h>

#define FAKE_MAX_BUFFERS 4096

typedef struct
{
	LPWAVEHDR queue[FAKE_MAX_BUFFERS];
	size_t count;
	size_t bytes;
	size_t writes;
	size_t silences;
	DWORD thread;
} FakeDevice;

static FakeDevice fake;

#define FAKE_HANDLE ((HWAVEOUT)(ULONG_PTR)0x1234)

/* a new thread has no message queue until it asks for a message */
static void fake_post(UINT message, LPARAM param)
{
	for (size_t x = 0; x < 5000; x++)
	{
		if (PostThreadMessage(fake.thread, message, (WPARAM)FAKE_HANDLE, param))
			return;
		Sleep(1);
	}
	(void)fprintf(stderr, "message %u was not taken\n", message);
}

static void fake_done(void)
{
	LPWAVEHDR hdr = fake.queue[0];
	fake.count--;
	memmove(&fake.queue[0], &fake.queue[1], fake.count * sizeof(fake.queue[0]));
	fake.bytes -= hdr->dwBufferLength;
	fake_post(MM_WOM_DONE, (LPARAM)hdr);
}

static UINT fake_waveOutGetNumDevs(void)
{
	return 1;
}

static MMRESULT fake_waveOutOpen(LPHWAVEOUT handle, UINT id, LPCWAVEFORMATEX format,
                                 DWORD_PTR callback, DWORD_PTR instance, DWORD flags)
{
	(void)id;
	(void)format;
	(void)instance;
	if (flags & WAVE_FORMAT_QUERY)
		return MMSYSERR_NOERROR;
	ZeroMemory(&fake, sizeof(fake));
	fake.thread = (DWORD)callback;
	*handle = FAKE_HANDLE;
	return MMSYSERR_NOERROR;
}

static MMRESULT fake_waveOutReset(HWAVEOUT handle)
{
	(void)handle;
	while (fake.count > 0)
		fake_done();
	return MMSYSERR_NOERROR;
}

static MMRESULT fake_waveOutClose(HWAVEOUT handle)
{
	(void)handle;
	fake_post(MM_WOM_CLOSE, 0);
	return MMSYSERR_NOERROR;
}

static MMRESULT fake_waveOutHeader(HWAVEOUT handle, LPWAVEHDR hdr, UINT size)
{
	(void)handle;
	(void)hdr;
	(void)size;
	return MMSYSERR_NOERROR;
}

static MMRESULT fake_waveOutWrite(HWAVEOUT handle, LPWAVEHDR hdr, UINT size)
{
	(void)handle;
	(void)size;
	if (fake.count >= FAKE_MAX_BUFFERS)
		return MMSYSERR_NOMEM;
	fake.queue[fake.count++] = hdr;
	fake.bytes += hdr->dwBufferLength;
	fake.writes++;
	if (hdr->lpData[0] == 0)
		fake.silences++;
	return MMSYSERR_NOERROR;
}

static MMRESULT fake_waveOutSetVolume(HWAVEOUT handle, DWORD volume)
{
	(void)handle;
	(void)volume;
	return MMSYSERR_NOERROR;
}

static MMRESULT fake_waveOutGetVolume(HWAVEOUT handle, LPDWORD volume)
{
	(void)handle;
	*volume = 0;
	return MMSYSERR_NOERROR;
}

#define waveOutGetNumDevs fake_waveOutGetNumDevs
#define waveOutOpen fake_waveOutOpen
#define waveOutReset fake_waveOutReset
#define waveOutClose fake_waveOutClose
#define waveOutPrepareHeader fake_waveOutHeader
#define waveOutUnprepareHeader fake_waveOutHeader
#define waveOutWrite fake_waveOutWrite
#define waveOutSetVolume fake_waveOutSetVolume
#define waveOutGetVolume fake_waveOutGetVolume

// NOLINTNEXTLINE(bugprone-suspicious-include)
#include "../rdpsnd_winmm.c"

#define WAVE_MS 20ull
#define BYTES_PER_MS 192u
#define WAVE_BYTES (WAVE_MS * BYTES_PER_MS)

static rdpsndDevicePlugin* device;

static void register_device(rdpsndPlugin* rdpsnd, rdpsndDevicePlugin* plugin)
{
	(void)rdpsnd;
	device = plugin;
}

static size_t queued_ms(void)
{
	return fake.bytes / BYTES_PER_MS;
}

/* the device plays one buffer; waits until the backend has heard of it */
static BOOL play_one(void)
{
	rdpsndWinmmPlugin* winmm = (rdpsndWinmmPlugin*)device;

	if (fake.count == 0)
		return TRUE;
	fake_done();
	for (size_t x = 0; x < 5000; x++)
	{
		EnterCriticalSection(&winmm->cs);
		const size_t pending = winmm->pending;
		LeaveCriticalSection(&winmm->cs);
		if (pending == fake.bytes)
			return TRUE;
		Sleep(1);
	}
	(void)fprintf(stderr, "the backend still counts a buffer that was played\n");
	return FALSE;
}

static UINT feed(void)
{
	static BYTE wave[WAVE_BYTES];
	memset(wave, 1, sizeof(wave));
	return device->Play(device, wave, sizeof(wave));
}

#define CHECK(what)                                                                      \
	do                                                                                   \
	{                                                                                    \
		if (!(what))                                                                     \
		{                                                                                \
			(void)fprintf(stderr, "line %d, latency %u: %s (%zu ms queued)\n", __LINE__, \
			              (unsigned)latency, #what, queued_ms());                        \
			return FALSE;                                                                \
		}                                                                                \
	} while (0)

static BOOL test_latency(UINT32 latency)
{
	const AUDIO_FORMAT format = { .wFormatTag = WAVE_FORMAT_PCM,
		                          .nChannels = 2,
		                          .nSamplesPerSec = 48000,
		                          .nAvgBytesPerSec = 1000 * BYTES_PER_MS,
		                          .nBlockAlign = 4,
		                          .wBitsPerSample = 16 };
	const size_t ahead = (latency > 0) ? latency : WINMM_DEFAULT_PREBUFFER_MS;
	/* one wave is still taken at the limit, and the limit leaves room for one */
	const size_t most = ahead + WINMM_OVERRUN_SLACK_MS + 2ull * WAVE_MS;

	CHECK(device->Open(device, &format, latency));

	/* it starts with silence, and tells the queue it has */
	CHECK(feed() == ahead + WAVE_MS);
	CHECK(fake.silences == 1);
	CHECK(queued_ms() == ahead + WAVE_MS);

	/* the 3 s of sound that a stalled network delivers at once: most of it is skipped */
	for (size_t x = 0; x < 3000 / WAVE_MS; x++)
	{
		CHECK(feed() <= most);
		CHECK(queued_ms() <= most);
	}
	CHECK(queued_ms() > ahead + WINMM_OVERRUN_SLACK_MS);

	/* then sound comes as fast as it plays: nothing more is skipped, nothing piles up */
	while (queued_ms() > most - WAVE_MS)
		CHECK(play_one());
	const size_t writes = fake.writes;
	for (size_t x = 0; x < 200; x++)
	{
		(void)feed();
		CHECK(queued_ms() <= most);
		CHECK(play_one());
	}
	CHECK(fake.writes == writes + 200);
	CHECK(fake.silences == 1);

	/* a device that ran dry starts with silence again */
	while (fake.count > 0)
		CHECK(play_one());
	CHECK(feed() == ahead + WAVE_MS);
	CHECK(fake.silences == 2);

	device->Close(device);
	return TRUE;
}

int TestRdpsndWinmm(int argc, char* argv[])
{
	(void)argc;
	(void)argv;

	const ADDIN_ARGV args = WINPR_C_ARRAY_INIT;
	FREERDP_RDPSND_DEVICE_ENTRY_POINTS entry = WINPR_C_ARRAY_INIT;
	entry.pRegisterRdpsndDevice = register_device;
	entry.args = &args;
	if ((winmm_freerdp_rdpsnd_client_subsystem_entry(&entry) != CHANNEL_RC_OK) || !device)
		return -1;

	const BOOL rc = test_latency(0) && test_latency(40) && test_latency(500);
	device->Free(device);
	return rc ? 0 : -1;
}
