#include <stdio.h>

#include <winpr/wtypes.h>

#include "../shadow_input.h"

int TestShadowInputSync(int argc, char* argv[])
{
	WINPR_UNUSED(argc);
	WINPR_UNUSED(argv);

	const UINT32 mask =
	    KBD_SYNC_SCROLL_LOCK | KBD_SYNC_NUM_LOCK | KBD_SYNC_CAPS_LOCK | KBD_SYNC_KANA_LOCK;

	/* Every initial state against every target state: only the differing
	 * toggle keys may be pressed. */
	for (UINT32 client = 0; client <= mask; client++)
	{
		for (UINT32 local = 0; local <= mask; local++)
		{
			const UINT32 expected = (client ^ local) & mask;
			const UINT32 got = shadow_input_toggle_key_diff(client, local);
			if (got != expected)
			{
				(void)fprintf(stderr,
				              "client 0x%08" PRIx32 ", local 0x%08" PRIx32 ": diff 0x%08" PRIx32
				              ", expected 0x%08" PRIx32 "\n",
				              client, local, got, expected);
				return -1;
			}
		}
	}

	/* Reserved bits carry no toggle keys and must never cause a key press. */
	if (shadow_input_toggle_key_diff(0xffffff00, 0x00000000) != 0)
	{
		(void)fprintf(stderr, "reserved client bits are not ignored\n");
		return -1;
	}
	if (shadow_input_toggle_key_diff(0x00000000, 0xffffff00) != 0)
	{
		(void)fprintf(stderr, "reserved local bits are not ignored\n");
		return -1;
	}
	if (shadow_input_toggle_key_diff(mask | 0xffffff00, 0xffffff00) != mask)
	{
		(void)fprintf(stderr, "reserved bits change the toggle key diff\n");
		return -1;
	}

	return 0;
}
