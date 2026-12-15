
#include <winpr/crt.h>
#include <winpr/stream.h>
#include <winpr/collections.h>
#include <winpr/synch.h>
#include <winpr/sysinfo.h>
#include <winpr/thread.h>

#define BUFFER_SIZE 16384

static BOOL TestStreamPool_StaticShrink(void)
{
	const size_t limit = TEST_STREAMPOOL_SIZE_LIMIT;
	const size_t extra = 4096;

	if (limit > SIZE_MAX - extra)
		return FALSE;

	const size_t big_size = limit + extra;
	BYTE* backing = malloc(big_size);
	wStream staticStream = WINPR_C_ARRAY_INIT;
	wStream* s = &staticStream;
	wStreamPool* pool = nullptr;
	BYTE* converted = nullptr;
	BOOL success = FALSE;

	if (!backing)
		return FALSE;

	memset(backing, 0x5a, big_size);
	for (size_t i = 0; i < 256; i++)
		backing[i] = (BYTE)i;

	Stream_StaticInit(s, backing, big_size);
	pool = StreamPool_New(TRUE, BUFFER_SIZE);
	if (!pool)
		goto out;

	StreamPool_Return(pool, s);

	if (s->isOwner && (Stream_Buffer(s) != backing))
		converted = Stream_Buffer(s);

	if (converted && (Stream_Capacity(s) == limit) && (Stream_Length(s) == limit) &&
	    (memcmp(Stream_Buffer(s), backing, 256) == 0))
		success = TRUE;

	/* The pool entry does not own the static stream object, so clearing it
	 * will not release the converted buffer. Release that buffer manually. */
	StreamPool_Clear(pool);
	free(converted);

out:
	StreamPool_Free(pool);
	free(backing);
	return success;
}

/* One pool, used from several threads at once, as a dynamic channel's is (the channel thread
 * takes and returns, the main loop returns what it sent, the virtual channel thread takes what
 * it received). Two threads take bursts and return them, so the arrays grow and shrink; two take
 * and return one at a time. Nothing of the pool may be read outside its lock: a check of
 * "in use <= capacity" read before the lock saw the capacity before a burst grew it and the count
 * after (#14568: sdl-freerdp aborted on ((pool->uSize <= pool->uCapacity)) during a session). */
#define STRESS_THREADS 4
#define STRESS_STATS_THREADS 1
#define STRESS_MS 3000
#define STRESS_BURST_MAX 256

typedef struct
{
	wStreamPool* pool;
	size_t id;
	UINT64 ops;
	BOOL failed;
} StressArg;

static DWORD WINAPI stress_thread(LPVOID arg)
{
	StressArg* a = arg;
	wStream* held[STRESS_BURST_MAX] = WINPR_C_ARRAY_INIT;
	UINT32 seed = (UINT32)(a->id * 2654435761u + 1u);
	const UINT64 end = GetTickCount64() + STRESS_MS;
	while (GetTickCount64() < end)
	{
		seed = seed * 1103515245u + 12345u;
		const size_t n = (a->id < 2) ? (1 + (seed >> 16) % STRESS_BURST_MAX) : 1;
		for (size_t x = 0; x < n; x++)
		{
			held[x] = StreamPool_Take(a->pool, 64 + (x % 4) * 512);
			if (!held[x])
			{
				a->failed = TRUE;
				return 1;
			}
			Stream_Write_UINT8(held[x], (BYTE)x);
		}
		for (size_t x = 0; x < n; x++)
		{
			/* half by the stream's reference count, half straight back to the pool */
			if (x % 2)
				Stream_Release(held[n - 1 - x]);
			else
				StreamPool_Return(a->pool, held[n - 1 - x]);
			held[n - 1 - x] = nullptr;
		}
		a->ops += 2 * n;
	}
	return 0;
}

/* StreamPool_WaitForReturn dumps the statistics while other threads still use the pool, so the
 * dump must not read the counters outside the lock either: read them in a loop from another
 * thread while the workers take and return. */
static DWORD WINAPI stress_stats_thread(LPVOID arg)
{
	StressArg* a = arg;
	char buffer[4096] = WINPR_C_ARRAY_INIT;
	const UINT64 end = GetTickCount64() + STRESS_MS;
	while (GetTickCount64() < end)
	{
		if (!StreamPool_GetStatistics(a->pool, buffer, sizeof(buffer)))
		{
			a->failed = TRUE;
			return 1;
		}
		a->ops++;
	}
	return 0;
}

static BOOL test_threads(void)
{
	wStreamPool* pool = StreamPool_New(TRUE, 64);
	if (!pool)
		return FALSE;
	StressArg args[STRESS_THREADS + STRESS_STATS_THREADS] = WINPR_C_ARRAY_INIT;
	HANDLE threads[STRESS_THREADS + STRESS_STATS_THREADS] = WINPR_C_ARRAY_INIT;
	BOOL ok = TRUE;
	for (size_t x = 0; x < STRESS_THREADS + STRESS_STATS_THREADS; x++)
	{
		args[x].pool = pool;
		args[x].id = x;
		const LPTHREAD_START_ROUTINE fkt =
		    (x < STRESS_THREADS) ? stress_thread : stress_stats_thread;
		threads[x] = CreateThread(nullptr, 0, fkt, &args[x], 0, nullptr);
		if (!threads[x])
			ok = FALSE;
	}
	UINT64 ops = 0;
	for (size_t x = 0; x < STRESS_THREADS + STRESS_STATS_THREADS; x++)
	{
		if (!threads[x])
			continue;
		(void)WaitForSingleObject(threads[x], INFINITE);
		(void)CloseHandle(threads[x]);
		ok = ok && !args[x].failed;
		ops += args[x].ops;
	}
	if (StreamPool_UsedCount(pool) != 0)
	{
		(void)fprintf(stderr, "threads: %" PRIuz " streams still in use\n",
		              StreamPool_UsedCount(pool));
		ok = FALSE;
	}
	printf("threads: %d workers and %d statistics readers, %" PRIu64 " operations in %d ms\n",
	       STRESS_THREADS, STRESS_STATS_THREADS, ops, STRESS_MS);
	StreamPool_Free(pool);
	return ok;
}

int TestStreamPool(int argc, char* argv[])
{
	wStream* s[5] = WINPR_C_ARRAY_INIT;
	char buffer[8192] = WINPR_C_ARRAY_INIT;

	WINPR_UNUSED(argc);
	WINPR_UNUSED(argv);

	wStreamPool* pool = StreamPool_New(TRUE, BUFFER_SIZE);

	s[0] = StreamPool_Take(pool, 0);
	s[1] = StreamPool_Take(pool, 0);
	s[2] = StreamPool_Take(pool, 0);

	printf("%s\n", StreamPool_GetStatistics(pool, buffer, sizeof(buffer)));

	Stream_Release(s[0]);
	Stream_Release(s[1]);
	Stream_Release(s[2]);

	printf("%s\n", StreamPool_GetStatistics(pool, buffer, sizeof(buffer)));

	s[3] = StreamPool_Take(pool, 0);
	s[4] = StreamPool_Take(pool, 0);

	printf("%s\n", StreamPool_GetStatistics(pool, buffer, sizeof(buffer)));

	Stream_Release(s[3]);
	Stream_Release(s[4]);

	printf("%s\n", StreamPool_GetStatistics(pool, buffer, sizeof(buffer)));

	s[2] = StreamPool_Take(pool, 0);
	s[3] = StreamPool_Take(pool, 0);
	s[4] = StreamPool_Take(pool, 0);

	printf("%s\n", StreamPool_GetStatistics(pool, buffer, sizeof(buffer)));

	Stream_AddRef(s[2]);

	Stream_AddRef(s[3]);
	Stream_AddRef(s[3]);

	Stream_AddRef(s[4]);
	Stream_AddRef(s[4]);
	Stream_AddRef(s[4]);

	Stream_Release(s[2]);
	Stream_Release(s[2]);

	Stream_Release(s[3]);
	Stream_Release(s[3]);
	Stream_Release(s[3]);

	Stream_Release(s[4]);
	Stream_Release(s[4]);
	Stream_Release(s[4]);
	Stream_Release(s[4]);

	printf("%s\n", StreamPool_GetStatistics(pool, buffer, sizeof(buffer)));

	s[2] = StreamPool_Take(pool, 0);
	s[3] = StreamPool_Take(pool, 0);
	s[4] = StreamPool_Take(pool, 0);

	printf("%s\n", StreamPool_GetStatistics(pool, buffer, sizeof(buffer)));

	Stream_Release(s[2]);
	Stream_Release(s[3]);
	Stream_Release(s[4]);

	StreamPool_Free(pool);

	if (!TestStreamPool_StaticShrink())
		return 1;

	if (!test_threads())
		return 1;

	return 0;
}
