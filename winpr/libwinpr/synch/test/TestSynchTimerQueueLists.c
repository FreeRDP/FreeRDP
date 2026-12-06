
#include <winpr/crt.h>
#include <winpr/sysinfo.h>
#include <winpr/file.h>
#include <winpr/synch.h>
#include <winpr/interlocked.h>

/* Timers created out of order must all fire, and deleting a timer that already
 * fired must not leave it linked in the queue (double free on DeleteTimerQueue). */

static LONG fired[4] = WINPR_C_ARRAY_INIT;

static VOID CALLBACK lists_TimerRoutine(PVOID lpParam, WINPR_ATTR_UNUSED BOOLEAN TimerOrWaitFired)
{
	InterlockedIncrement(&fired[(size_t)lpParam]);
}

static BOOL test_out_of_order(void)
{
	BOOL rc = FALSE;
	HANDLE timers[4] = WINPR_C_ARRAY_INIT;
	const DWORD due[4] = { 0, 100, 300, 200 };
	HANDLE queue = CreateTimerQueue();
	if (!queue)
		return FALSE;

	for (size_t x = 1; x < ARRAYSIZE(timers); x++)
	{
		if (!CreateTimerQueueTimer(&timers[x], queue, lists_TimerRoutine, (PVOID)x, due[x], 0, 0))
			goto fail;
	}

	Sleep(1000);

	rc = TRUE;
	for (size_t x = 1; x < ARRAYSIZE(timers); x++)
	{
		const LONG count = InterlockedCompareExchange(&fired[x], 0, 0);
		if (count != 1)
		{
			printf("timer %" PRIuz " (due %" PRIu32 "ms) fired %" PRId32 " times, expected 1\n", x,
			       due[x], count);
			rc = FALSE;
		}
	}

fail:
	if (!DeleteTimerQueue(queue))
		rc = FALSE;
	return rc;
}

static BOOL test_delete_fired(void)
{
	HANDLE timer = nullptr;
	HANDLE other = nullptr;
	HANDLE queue = CreateTimerQueue();
	if (!queue)
		return FALSE;

	if (!CreateTimerQueueTimer(&timer, queue, lists_TimerRoutine, (PVOID)0, 10, 0, 0))
		goto fail;
	Sleep(200);
	if (!DeleteTimerQueueTimer(queue, timer, INVALID_HANDLE_VALUE))
		goto fail;
	if (!CreateTimerQueueTimer(&other, queue, lists_TimerRoutine, (PVOID)0, 10, 0, 0))
		goto fail;
	Sleep(200);
	return DeleteTimerQueue(queue);

fail:
	(void)DeleteTimerQueue(queue);
	return FALSE;
}

int TestSynchTimerQueueLists(int argc, char* argv[])
{
	WINPR_UNUSED(argc);
	WINPR_UNUSED(argv);

	if (!test_out_of_order())
		return -1;
	if (!test_delete_fired())
		return -1;
	return 0;
}
