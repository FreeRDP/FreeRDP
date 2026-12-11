#include <stdio.h>

#include <winpr/stream.h>
#include <winpr/path.h>
#include <winpr/crypto.h>
#include <winpr/thread.h>
#include <winpr/synch.h>

#include <freerdp/freerdp.h>
#include <freerdp/streamdump.h>

#include "../streamdump.h"

static BOOL test_entry_read_write(void)
{
	BOOL rc = FALSE;
	FILE* fp = nullptr;
	wStream* sw = nullptr;
	wStream* sr = nullptr;
	size_t offset = 0;
	UINT64 ts = 0;
	UINT32 flags = 0;
	BYTE tmp[16] = WINPR_C_ARRAY_INIT;
	char tmp2[64] = WINPR_C_ARRAY_INIT;
	char* name = nullptr;
	size_t entrysize = sizeof(UINT64) /* timestamp */ + sizeof(BYTE) /* direction */ +
	                   sizeof(UINT32) /* CRC */ + sizeof(UINT64) /* size */;

	if (winpr_RAND(tmp, sizeof(tmp)) < 0)
		goto fail;

	for (size_t x = 0; x < sizeof(tmp); x++)
		(void)_snprintf(&tmp2[x * 2], sizeof(tmp2) - 2 * x, "%02" PRIx8, tmp[x]);
	name = GetKnownSubPath(KNOWN_PATH_TEMP, tmp2);
	if (!name)
	{
		(void)fprintf(stderr, "[%s] Could not create temporary path\n", __func__);
		goto fail;
	}

	sw = Stream_New(nullptr, 8123);
	sr = Stream_New(nullptr, 1024);
	if (!sr || !sw)
	{
		(void)fprintf(stderr, "[%s] Could not create iostreams sw=%p, sr=%p\n", __func__, (void*)sw,
		              (void*)sr);
		goto fail;
	}

	if (winpr_RAND(Stream_Buffer(sw), Stream_Capacity(sw)) < 0)
		goto fail;
	entrysize += Stream_Capacity(sw);
	if (!Stream_SetLength(sw, Stream_Capacity(sw)))
		goto fail;

	fp = fopen(name, "wb");
	if (!fp)
		goto fail;
	if (!stream_dump_write_line(fp, 0, sw))
		goto fail;
	(void)fclose(fp);

	fp = fopen(name, "rb");
	if (!fp)
		goto fail;
	if (!stream_dump_read_line(fp, sr, &ts, &offset, &flags))
		goto fail;

	if (entrysize != offset)
	{
		(void)fprintf(stderr, "[%s] offset %" PRIuz " bytes, entrysize %" PRIuz " bytes\n",
		              __func__, offset, entrysize);
		goto fail;
	}

	if (Stream_Length(sr) != Stream_Capacity(sw))
	{
		(void)fprintf(stderr, "[%s] Written %" PRIuz " bytes, read %" PRIuz " bytes\n", __func__,
		              Stream_Length(sr), Stream_Capacity(sw));
		goto fail;
	}

	if (memcmp(Stream_Buffer(sw), Stream_Buffer(sr), Stream_Capacity(sw)) != 0)
	{
		(void)fprintf(stderr, "[%s] Written data does not match data read back\n", __func__);
		goto fail;
	}
	rc = TRUE;
fail:
	Stream_Free(sr, TRUE);
	Stream_Free(sw, TRUE);
	if (fp)
		(void)fclose(fp);
	if (name)
		winpr_DeleteFile(name);
	free(name);
	(void)fprintf(stderr, "xxxxxxxxxxxxx %d\n", rc);
	return rc;
}

typedef struct
{
	rdpContext* context;
	UINT32 flags;
	size_t size;
	size_t count;
	HANDLE start;
	BOOL rc;
} append_args;

static DWORD WINAPI append_thread(LPVOID arg)
{
	append_args* args = arg;
	size_t offset = 0;
	wStream* s = Stream_New(nullptr, args->size);
	if (!s)
		return 0;
	memset(Stream_Buffer(s), (int)args->flags, args->size);
	Stream_SetLength(s, args->size);

	(void)WaitForSingleObject(args->start, INFINITE);
	args->rc = TRUE;
	for (size_t x = 0; x < args->count; x++)
	{
		if (stream_dump_append(args->context, args->flags, s, &offset) < 0)
		{
			args->rc = FALSE;
			break;
		}
	}
	Stream_Free(s, TRUE);
	return 0;
}

/* PDUs are sent and received on different threads: records appended at the same time must all
 * be read back intact. */
static BOOL test_concurrent_append(void)
{
	BOOL rc = FALSE;
	char* name = nullptr;
	freerdp* instance = nullptr;
	wStream* s = nullptr;
	HANDLE start = nullptr;
	HANDLE threads[2] = WINPR_C_ARRAY_INIT;
	append_args args[2] = { { .flags = STREAM_MSG_SRV_RX, .size = 8000, .count = 500 },
		                    { .flags = STREAM_MSG_SRV_TX, .size = 10, .count = 2000 } };
	size_t found[2] = WINPR_C_ARRAY_INIT;
	BYTE tmp[16] = WINPR_C_ARRAY_INIT;
	char tmp2[64] = WINPR_C_ARRAY_INIT;

	if (winpr_RAND(tmp, sizeof(tmp)) < 0)
		goto fail;
	for (size_t x = 0; x < sizeof(tmp); x++)
		(void)_snprintf(&tmp2[x * 2], sizeof(tmp2) - 2 * x, "%02" PRIx8, tmp[x]);
	name = GetKnownSubPath(KNOWN_PATH_TEMP, tmp2);
	instance = freerdp_new();
	if (!name || !instance || !freerdp_context_new(instance))
		goto fail;
	if (!freerdp_settings_set_string(instance->context->settings, FreeRDP_TransportDumpFile, name))
		goto fail;

	start = CreateEvent(nullptr, TRUE, FALSE, nullptr);
	if (!start)
		goto fail;
	for (size_t x = 0; x < ARRAYSIZE(threads); x++)
	{
		args[x].context = instance->context;
		args[x].start = start;
		threads[x] = CreateThread(nullptr, 0, append_thread, &args[x], 0, nullptr);
		if (!threads[x])
			goto fail;
	}
	(void)SetEvent(start);
	for (size_t x = 0; x < ARRAYSIZE(threads); x++)
	{
		(void)WaitForSingleObject(threads[x], INFINITE);
		(void)CloseHandle(threads[x]);
		threads[x] = nullptr;
		if (!args[x].rc)
			goto fail;
	}

	s = Stream_New(nullptr, 1024);
	if (!s)
		goto fail;
	{
		size_t offset = 0;
		for (;;)
		{
			UINT32 flags = 0;
			UINT64 ts = 0;
			Stream_SetPosition(s, 0);
			if (stream_dump_get(instance->context, &flags, s, &offset, &ts) < 0)
				break;
			found[(flags == STREAM_MSG_SRV_RX) ? 0 : 1]++;
		}
	}
	for (size_t x = 0; x < ARRAYSIZE(args); x++)
	{
		if (found[x] != args[x].count)
		{
			(void)fprintf(stderr,
			              "[%s] read back %" PRIuz " intact records of %" PRIuz
			              " bytes, appended %" PRIuz "\n",
			              __func__, found[x], args[x].size, args[x].count);
			goto fail;
		}
	}
	rc = TRUE;
fail:
	for (size_t x = 0; x < ARRAYSIZE(threads); x++)
	{
		if (threads[x])
		{
			(void)SetEvent(start);
			(void)WaitForSingleObject(threads[x], INFINITE);
			(void)CloseHandle(threads[x]);
		}
	}
	if (start)
		(void)CloseHandle(start);
	Stream_Free(s, TRUE);
	if (instance)
	{
		freerdp_context_free(instance);
		freerdp_free(instance);
	}
	if (name)
		winpr_DeleteFile(name);
	free(name);
	return rc;
}

int TestStreamDump(int argc, char* argv[])
{
	WINPR_UNUSED(argc);
	WINPR_UNUSED(argv);

	if (!test_entry_read_write())
		return -1;
	if (!test_concurrent_append())
		return -1;
	return 0;
}
