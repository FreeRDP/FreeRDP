#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../pf_utils.h"

typedef struct
{
	const char* target;
	const char* host; /* nullptr if the target is not valid */
	UINT16 port;
} test_case_t;

static BOOL check(const test_case_t* test)
{
	/* the routing token is not terminated */
	const size_t length = strlen(test->target);
	char* buffer = malloc(length + 1);
	if (!buffer)
		return FALSE;
	memcpy(buffer, test->target, length);
	buffer[length] = '9';

	char* host = nullptr;
	UINT16 port = 0;
	const BOOL valid = pf_utils_parse_target(buffer, length, &host, &port);
	BOOL rc = valid == (test->host != nullptr);
	if (rc && valid)
		rc = (strcmp(host, test->host) == 0) && (port == test->port);
	if (!rc)
		(void)fprintf(stderr, "'%s': got valid=%d host='%s' port=%u\n", test->target, valid,
		              host ? host : "", port);
	free(host);
	free(buffer);
	return rc;
}

int TestFreeRDPProxyTarget(WINPR_ATTR_UNUSED int argc, WINPR_ATTR_UNUSED char* argv[])
{
	const test_case_t tests[] = {
		{ "server", "server", 0 },
		{ "server.example.com", "server.example.com", 0 },
		{ "server.example.com:3390", "server.example.com", 3390 },
		{ "192.0.2.1", "192.0.2.1", 0 },
		{ "192.0.2.1:65535", "192.0.2.1", 65535 },
		{ "2001:db8::1", "2001:db8::1", 0 },
		{ "[2001:db8::1]", "2001:db8::1", 0 },
		{ "[2001:db8::1]:3390", "2001:db8::1", 3390 },
		{ "", nullptr, 0 },
		{ ":3390", nullptr, 0 },
		{ "server:", nullptr, 0 },
		{ "server:0", nullptr, 0 },
		{ "server:65536", nullptr, 0 },
		{ "server:-1", nullptr, 0 },
		{ "server: 1", nullptr, 0 },
		{ "server:3390x", nullptr, 0 },
		{ "server:3389:3390", nullptr, 0 },
		{ "server/path", nullptr, 0 },
		{ "[server]:3390", nullptr, 0 },
		{ "[192.0.2.1]:3390", nullptr, 0 },
		{ "[2001:db8::1", nullptr, 0 },
		{ "[2001:db8::1]3390", nullptr, 0 },
	};

	for (size_t x = 0; x < ARRAYSIZE(tests); x++)
	{
		if (!check(&tests[x]))
			return -1;
	}
	return 0;
}
