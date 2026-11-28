/**
 * FreeRDP: A Remote Desktop Protocol Implementation
 * TestSignalEarlyTerm: a termination signal that comes before a cleanup handler is added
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

typedef struct
{
	int calls;
	int signum;
} handler_record;

static void record(int signum, WINPR_ATTR_UNUSED const char* signame, void* context)
{
	handler_record* r = (handler_record*)context;
	r->calls++;
	r->signum = signum;
}

static BOOL expect(const char* what, const handler_record* r, int calls)
{
	if ((r->calls == calls) && ((calls == 0) || (r->signum == SIGTERM)))
		return TRUE;
	(void)fprintf(stderr, "%s: %d call(s) with signal %d, want %d with %d\n", what, r->calls,
	              r->signum, calls, SIGTERM);
	return FALSE;
}

/* A client asked to stop while it is still starting (by a SIGTERM) gets the
 * signal before the connect has added its abort handler. The handler added afterwards must still
 * run, at once and only once, and so must every one added after it. */
int TestSignalEarlyTerm(int argc, char* argv[])
{
	WINPR_UNUSED(argc);
	WINPR_UNUSED(argv);

	handler_record first = { 0 };
	handler_record second = { 0 };

	if (freerdp_handle_signals() != 0)
	{
		(void)fprintf(stderr, "freerdp_handle_signals failed\n");
		return -1;
	}

	/* the signal, with no cleanup handler yet: caught, the process goes on */
	if (raise(SIGTERM) != 0)
	{
		(void)fprintf(stderr, "raise(SIGTERM) failed\n");
		return -1;
	}

	if (!freerdp_add_signal_cleanup_handler(&first, record))
		return -1;
	if (!expect("the handler added after the signal", &first, 1))
		return -1;

	if (!freerdp_add_signal_cleanup_handler(&second, record))
		return -1;
	if (!expect("a second handler added after the signal", &second, 1))
		return -1;
	if (!expect("the first handler, after the second was added", &first, 1))
		return -1;

	/* run at once, not kept: removing them finds nothing and changes nothing */
	if (!freerdp_del_signal_cleanup_handler(&first, record) ||
	    !freerdp_del_signal_cleanup_handler(&second, record))
		return -1;

#if !defined(_WIN32)
	/* not on Windows: its C runtime resets the handler once it ran, a second SIGTERM would end the
	 * test. Here a second signal runs none of them again: they were run, not stored. */
	if (raise(SIGTERM) != 0)
		return -1;
	if (!expect("the first handler, after a second signal", &first, 1) ||
	    !expect("the second handler, after a second signal", &second, 1))
		return -1;
#endif

	return 0;
}
