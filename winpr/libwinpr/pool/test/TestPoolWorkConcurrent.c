
#include <winpr/wtypes.h>
#include <winpr/crt.h>
#include <winpr/pool.h>
#include <winpr/synch.h>
#include <winpr/thread.h>
#include <winpr/interlocked.h>

/* Several threads make their first use of the default thread pool at the same time,
 * the way independent codec contexts (rfx, progressive, yuv) do. Before the default
 * pool was initialized once, this hung or crashed. */

#define TEST_THREADS 8
#define TEST_WORKS 16

static LONG callbacks = 0;
static HANDLE start = nullptr;

static void CALLBACK concurrent_WorkCallback(WINPR_ATTR_UNUSED PTP_CALLBACK_INSTANCE instance,
                                             WINPR_ATTR_UNUSED void* context,
                                             WINPR_ATTR_UNUSED PTP_WORK work)
{
	InterlockedIncrement(&callbacks);
}

static DWORD WINAPI concurrent_user(WINPR_ATTR_UNUSED LPVOID arg)
{
	PTP_WORK works[TEST_WORKS] = WINPR_C_ARRAY_INIT;

	if (WaitForSingleObject(start, INFINITE) != WAIT_OBJECT_0)
		return 1;

	for (size_t x = 0; x < TEST_WORKS; x++)
	{
		works[x] = CreateThreadpoolWork(concurrent_WorkCallback, nullptr, nullptr);
		if (!works[x])
			return 1;
	}

	for (size_t x = 0; x < TEST_WORKS; x++)
		SubmitThreadpoolWork(works[x]);

	for (size_t x = 0; x < TEST_WORKS; x++)
	{
		WaitForThreadpoolWorkCallbacks(works[x], FALSE);
		CloseThreadpoolWork(works[x]);
	}
	return 0;
}

int TestPoolWorkConcurrent(int argc, char* argv[])
{
	int rc = -1;
	HANDLE threads[TEST_THREADS] = WINPR_C_ARRAY_INIT;

	WINPR_UNUSED(argc);
	WINPR_UNUSED(argv);

	start = CreateEvent(nullptr, TRUE, FALSE, nullptr);
	if (!start)
		return -1;

	for (size_t x = 0; x < TEST_THREADS; x++)
	{
		threads[x] = CreateThread(nullptr, 0, concurrent_user, nullptr, 0, nullptr);
		if (!threads[x])
			goto fail;
	}

	(void)SetEvent(start);

	if (WaitForMultipleObjects(TEST_THREADS, threads, TRUE, 30000) != WAIT_OBJECT_0)
	{
		printf("threads did not finish (hang)\n");
		goto fail;
	}

	for (size_t x = 0; x < TEST_THREADS; x++)
	{
		DWORD code = 0;
		if (!GetExitCodeThread(threads[x], &code) || (code != 0))
			goto fail;
	}

	if (InterlockedCompareExchange(&callbacks, 0, 0) != TEST_THREADS * TEST_WORKS)
	{
		printf("callbacks %" PRId32 " expected %d\n", callbacks, TEST_THREADS * TEST_WORKS);
		goto fail;
	}

	rc = 0;
fail:
	for (size_t x = 0; x < TEST_THREADS; x++)
	{
		if (threads[x])
			(void)CloseHandle(threads[x]);
	}
	(void)CloseHandle(start);
	return rc;
}
