#include <stdio.h>

#include <winpr/crt.h>

#include "../ticks.h"

/* The Windows performance counter usually runs at 10 MHz. */
#define HZ 10000000ull

int TestTicksToNS(int argc, char* argv[])
{
	WINPR_UNUSED(argc);
	WINPR_UNUSED(argv);

	const struct
	{
		UINT64 count;
		UINT64 hz;
		UINT64 ns;
	} cases[] = {
		{ 0, HZ, 0 },
		{ 1, HZ, 100 },
		{ 1844 * HZ, HZ, 1844000000000ull },
		{ 1845 * HZ, HZ, 1845000000000ull }, /* count * 10^9 no longer fits 64 bits */
		{ 365ull * 86400ull * HZ + 1, HZ, 31536000000000100ull },
		{ 3 * 3579545ull, 3579545ull, 3000000000ull },
		{ 86400 * 3000000000ull, 3000000000ull, 86400000000000ull },
	};

	for (size_t x = 0; x < ARRAYSIZE(cases); x++)
	{
		const UINT64 ns = winpr_ticks_to_ns(cases[x].count, cases[x].hz);
		if (ns != cases[x].ns)
		{
			(void)fprintf(stderr,
			              "%" PRIu64 " ticks at %" PRIu64 " Hz: got %" PRIu64 " ns, want %" PRIu64
			              "\n",
			              cases[x].count, cases[x].hz, ns, cases[x].ns);
			return -1;
		}
	}

	/* an hour in steps of a second: never back */
	UINT64 last = 0;
	for (UINT64 s = 1; s <= 3600; s++)
	{
		const UINT64 now = winpr_ticks_to_ns(s * HZ, HZ);
		if (now <= last)
		{
			(void)fprintf(stderr, "ran back after %" PRIu64 " s: %" PRIu64 " after %" PRIu64 "\n",
			              s, now, last);
			return -1;
		}
		last = now;
	}
	return 0;
}
