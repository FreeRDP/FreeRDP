/**
 * FreeRDP: A Remote Desktop Protocol Implementation
 * TestSignalCleanupHandlers: removing a cleanup handler keeps the others
 *
 * Copyright 2026 Cong Zhang <congzhangzh@gmail.com>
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
#include <signal.h>
#include <stdio.h>

#include <freerdp/utils/signal.h>

static int calls[4] = { 0 };

static void record(WINPR_ATTR_UNUSED int signum, WINPR_ATTR_UNUSED const char* signame,
                   void* context)
{
	const size_t* index = (const size_t*)context;
	calls[*index]++;
}

/* Three handlers, the first removed: the other two still run on a termination signal. Before,
 * removing a handler that was not the last one also lost the last one. */
int TestSignalCleanupHandlers(int argc, char* argv[])
{
	static const size_t index[4] = { 0, 1, 2, 3 };
	static const int want[4] = { 0, 1, 1, 0 };

	WINPR_UNUSED(argc);
	WINPR_UNUSED(argv);

	if (freerdp_handle_signals() != 0)
	{
		(void)fprintf(stderr, "freerdp_handle_signals failed\n");
		return -1;
	}

	for (size_t x = 0; x < 3; x++)
	{
		if (!freerdp_add_signal_cleanup_handler((void*)&index[x], record))
			return -1;
	}
	if (!freerdp_del_signal_cleanup_handler((void*)&index[0], record))
		return -1;
	/* not added: removing it changes nothing */
	if (!freerdp_del_signal_cleanup_handler((void*)&index[3], record))
		return -1;

	for (size_t x = 0; x < 4; x++)
	{
		if (calls[x] != 0)
		{
			(void)fprintf(stderr, "handler %" PRIuz " ran before any signal\n", x);
			return -1;
		}
	}

	if (raise(SIGTERM) != 0)
	{
		(void)fprintf(stderr, "raise(SIGTERM) failed\n");
		return -1;
	}

	int rc = 0;
	for (size_t x = 0; x < 4; x++)
	{
		if (calls[x] != want[x])
		{
			(void)fprintf(stderr, "handler %" PRIuz ": %d call(s), want %d\n", x, calls[x],
			              want[x]);
			rc = -1;
		}
	}
	return rc;
}
