#include <stdio.h>

#include <winpr/wlog.h>

/* A logger made by WLog_Create() is no child of the root, and a client makes some before it reads
 * its command line: the transport's, with the context. /log-level (the root's level) and
 * /log-filters, read later, must still reach it, as they reach the loggers of WLog_Get(). The
 * logger reads its level once before they change, as the context's code may. */

static BOOL check(wLog* log, const char* what, DWORD level, BOOL active)
{
	if (WLog_IsLevelActive(log, level) == active)
		return TRUE;
	(void)fprintf(stderr,
	              "%s: level %" PRIu32 " is %s, expected %s (the logger's level %" PRIu32 ")\n",
	              what, level, active ? "off" : "on", active ? "on" : "off", WLog_GetLogLevel(log));
	return FALSE;
}

int TestWLogIndependent(int argc, char* argv[])
{
	WINPR_UNUSED(argc);
	WINPR_UNUSED(argv);

	int rc = -1;
	wLog* root = WLog_GetRoot();
	if (!root)
		return -1;
	if (!WLog_SetLogLevel(root, WLOG_INFO))
		return -1;

	/* made before the command line is read, and read once (INFO, the root's) */
	wLog* filtered = WLog_Create("com.test.independent.filtered", root);
	wLog* plain = WLog_Create("com.test.independent.plain", root);
	if (!filtered || !plain)
		goto out;
	if (!check(filtered, "filtered, before", WLOG_INFO, TRUE) ||
	    !check(plain, "plain, before", WLOG_INFO, TRUE))
		goto out;

	/* /log-level:WARN: both follow the root */
	if (!WLog_SetLogLevel(root, WLOG_WARN))
		goto out;
	if (!check(filtered, "filtered, after /log-level:WARN", WLOG_INFO, FALSE) ||
	    !check(plain, "plain, after /log-level:WARN", WLOG_INFO, FALSE) ||
	    !check(plain, "plain, after /log-level:WARN", WLOG_WARN, TRUE))
		goto out;

	/* /log-filters:com.test.independent.filtered:DEBUG: that logger only */
	if (!WLog_AddStringLogFilters("com.test.independent.filtered:DEBUG"))
		goto out;
	if (!check(filtered, "filtered, after /log-filters", WLOG_DEBUG, TRUE) ||
	    !check(filtered, "filtered, after /log-filters", WLOG_TRACE, FALSE) ||
	    !check(plain, "plain, after /log-filters", WLOG_INFO, FALSE))
		goto out;

	/* a later /log-level does not override the filter, and still reaches the other */
	if (!WLog_SetLogLevel(root, WLOG_ERROR))
		goto out;
	if (!check(filtered, "filtered, after /log-level:ERROR", WLOG_DEBUG, TRUE) ||
	    !check(plain, "plain, after /log-level:ERROR", WLOG_WARN, FALSE) ||
	    !check(plain, "plain, after /log-level:ERROR", WLOG_ERROR, TRUE))
		goto out;

	rc = 0;
out:
	WLog_Discard(filtered);
	WLog_Discard(plain);
	(void)WLog_SetLogLevel(root, WLOG_INFO);
	return rc;
}
