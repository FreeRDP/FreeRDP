/* A /bind-address entry's host (shadow_bind.c): "[<IPv6>]" without its brackets, any other as is;
 * a bracket left open or text after it is refused, so the server does not start without that
 * address (open_port() returned -1 for them, which a BOOL caller took as success). */

#include <stdio.h>
#include <string.h>

#include <winpr/wtypes.h>

#include "../shadow_bind.h"

typedef struct
{
	const char* address;
	BOOL ok;
	const char* host;
} Case;

int TestShadowBindAddress(int argc, char* argv[])
{
	(void)argc;
	(void)argv;
	const Case cases[] = {
		{ "[::1]", TRUE, "::1" },
		{ "[fe80::1%eth0]", TRUE, "fe80::1%eth0" },
		{ "127.0.0.1", TRUE, "127.0.0.1" },
		{ "localhost", TRUE, "localhost" },
		{ "::1", TRUE, "::1" },
		{ "[::1", FALSE, "" },
		{ "[::1]x", FALSE, "" },
		{ "[::1]:3389", FALSE, "" },
		{ "[]", FALSE, "" },
		{ "[", FALSE, "" },
	};
	int failed = 0;
	for (size_t i = 0; i < ARRAYSIZE(cases); i++)
	{
		char host[64] = { 'x', '\0' };
		const BOOL ok = shadow_bind_address_host(cases[i].address, host, sizeof(host));
		if ((ok != cases[i].ok) || (strcmp(host, cases[i].host) != 0))
		{
			(void)fprintf(stderr, "'%s': %s '%s', expected %s '%s'\n", cases[i].address,
			              ok ? "accepted" : "refused", host, cases[i].ok ? "accepted" : "refused",
			              cases[i].host);
			failed++;
		}
	}

	/* a host that does not fit is refused, one that just fits is not */
	char tiny[4] = WINPR_C_ARRAY_INIT;
	if (shadow_bind_address_host("[::1:2]", tiny, sizeof(tiny)) ||
	    !shadow_bind_address_host("[::1]", tiny, sizeof(tiny)) || (strcmp(tiny, "::1") != 0))
	{
		(void)fprintf(stderr, "the host's size is not kept\n");
		failed++;
	}
	if (shadow_bind_address_host(nullptr, tiny, sizeof(tiny)) ||
	    shadow_bind_address_host("::1", nullptr, 4) || shadow_bind_address_host("::1", tiny, 0))
	{
		(void)fprintf(stderr, "a missing argument is accepted\n");
		failed++;
	}
	return failed ? -1 : 0;
}
