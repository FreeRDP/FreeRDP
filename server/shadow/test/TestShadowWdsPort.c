#include <stdio.h>

#include <winpr/wtypes.h>

#include "../Win/win_wds_port.h"

static BOOL expect_port(DWORD publicPort, long expected, const char* what)
{
	const long got = win_shadow_wds_port_id(publicPort);
	if (got != expected)
	{
		(void)fprintf(stderr, "%s: public port %" PRIu32 " maps to %ld, expected %ld\n", what,
		              (UINT32)publicPort, got, expected);
		return FALSE;
	}
	return TRUE;
}

int TestShadowWdsPort(int argc, char* argv[])
{
	WINPR_UNUSED(argc);
	WINPR_UNUSED(argv);

	BOOL ok = TRUE;

	/* No public server port uses the base endpoint. */
	ok &= expect_port(0, 40000, "no public port");

	/* The default RDP port keeps its historical derived endpoint. */
	ok &= expect_port(3389, 43389, "default RDP port");

	/* The range wraps exactly at its boundaries. */
	ok &= expect_port(1, 40001, "first port");
	ok &= expect_port(4999, 44999, "last port before wrap");
	ok &= expect_port(5000, 40000, "first wrap");
	ok &= expect_port(9999, 44999, "last port before second wrap");
	ok &= expect_port(10000, 40000, "second wrap");
	ok &= expect_port(65535, 40535, "largest public port");

	/* Ports 5000 apart intentionally share one WDS endpoint: there are only
	 * 5000 endpoints in the reserved band. The derivation must stay stable. */
	ok &= expect_port(3389, win_shadow_wds_port_id(8389), "collision spacing");

	/* Every valid TCP port stays inside the non-ephemeral 40000-44999 band. */
	for (DWORD port = 1; port <= UINT16_MAX; port++)
	{
		const long derived = win_shadow_wds_port_id(port);
		if ((derived < 40000) || (derived > 44999))
		{
			(void)fprintf(stderr, "public port %" PRIu32 " leaves the WDS band: %ld\n",
			              (UINT32)port, derived);
			return -1;
		}
	}

	return ok ? 0 : -1;
}
