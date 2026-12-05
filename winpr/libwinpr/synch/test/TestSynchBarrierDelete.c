
#include <winpr/crt.h>
#include <winpr/synch.h>
#include <winpr/thread.h>

/* The thread that EnterSynchronizationBarrier returns TRUE for deletes the barrier right away,
 * while the other threads may still be returning from their wait. DeleteSynchronizationBarrier
 * must wait for them instead of closing the events under them. */

#define TEST_THREADS 6
#define TEST_ROUNDS 200

static SYNCHRONIZATION_BARRIER barrier;

static DWORD WINAPI barrier_delete_thread(WINPR_ATTR_UNUSED LPVOID arg)
{
	if (EnterSynchronizationBarrier(&barrier, SYNCHRONIZATION_BARRIER_FLAGS_BLOCK_ONLY))
	{
		if (!DeleteSynchronizationBarrier(&barrier))
			return 1;
	}
	return 0;
}

int TestSynchBarrierDelete(int argc, char* argv[])
{
	WINPR_UNUSED(argc);
	WINPR_UNUSED(argv);

	for (size_t round = 0; round < TEST_ROUNDS; round++)
	{
		HANDLE threads[TEST_THREADS] = WINPR_C_ARRAY_INIT;

		if (!InitializeSynchronizationBarrier(&barrier, TEST_THREADS, -1))
			return -1;

		for (size_t x = 0; x < TEST_THREADS; x++)
		{
			threads[x] = CreateThread(nullptr, 0, barrier_delete_thread, nullptr, 0, nullptr);
			if (!threads[x])
				return -1;
		}

		if (WaitForMultipleObjects(TEST_THREADS, threads, TRUE, 30000) != WAIT_OBJECT_0)
			return -1;

		for (size_t x = 0; x < TEST_THREADS; x++)
		{
			DWORD code = 0;
			if (!GetExitCodeThread(threads[x], &code) || (code != 0))
				return -1;
			(void)CloseHandle(threads[x]);
		}
	}
	return 0;
}
