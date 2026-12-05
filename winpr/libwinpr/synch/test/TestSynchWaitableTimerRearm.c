
#include <winpr/crt.h>
#include <winpr/synch.h>
#include <winpr/handle.h>

/* Two one-shot waitable timers with completion routines fire, one is closed, the other is
 * re-armed. The re-armed timer reuses its APC item, which must not keep a link to the
 * closed timer's item. */

static LONG countA = 0;
static LONG countB = 0;

static VOID CALLBACK rearm_completionA(WINPR_ATTR_UNUSED LPVOID arg, WINPR_ATTR_UNUSED DWORD low,
                                       WINPR_ATTR_UNUSED DWORD high)
{
	countA++;
}

static VOID CALLBACK rearm_completionB(WINPR_ATTR_UNUSED LPVOID arg, WINPR_ATTR_UNUSED DWORD low,
                                       WINPR_ATTR_UNUSED DWORD high)
{
	countB++;
}

int TestSynchWaitableTimerRearm(int argc, char* argv[])
{
	int rc = -1;
	LARGE_INTEGER due = { .QuadPart = -100000 }; /* 10ms */
	HANDLE timerA = CreateWaitableTimerA(nullptr, FALSE, nullptr);
	HANDLE timerB = CreateWaitableTimerA(nullptr, FALSE, nullptr);

	WINPR_UNUSED(argc);
	WINPR_UNUSED(argv);

	if (!timerA || !timerB)
		goto fail;

	if (!SetWaitableTimer(timerA, &due, 0, rearm_completionA, nullptr, FALSE))
		goto fail;
	if (!SetWaitableTimer(timerB, &due, 0, rearm_completionB, nullptr, FALSE))
		goto fail;

	for (size_t x = 0; (x < 20) && ((countA < 1) || (countB < 1)); x++)
		(void)SleepEx(50, TRUE);

	if ((countA != 1) || (countB != 1))
	{
		printf("first round: A=%" PRId32 " B=%" PRId32 ", expected 1 1\n", countA, countB);
		goto fail;
	}

	(void)CloseHandle(timerB);
	timerB = nullptr;

	if (!SetWaitableTimer(timerA, &due, 0, rearm_completionA, nullptr, FALSE))
		goto fail;

	for (size_t x = 0; (x < 20) && (countA < 2); x++)
		(void)SleepEx(50, TRUE);

	if ((countA != 2) || (countB != 1))
	{
		printf("second round: A=%" PRId32 " B=%" PRId32 ", expected 2 1\n", countA, countB);
		goto fail;
	}

	rc = 0;
fail:
	if (timerA)
		(void)CloseHandle(timerA);
	if (timerB)
		(void)CloseHandle(timerB);
	return rc;
}
