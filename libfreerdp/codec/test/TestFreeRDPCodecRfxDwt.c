#include <winpr/crt.h>
#include <winpr/crypto.h>

#include <freerdp/codec/rfx.h>

#include "../rfx_dwt.h"
#include "../rfx_types.h"

#define COEFFICIENTS 4096
#define ROUNDS 2000

/* The optimized transform of this CPU must give the same samples as the generic one, also where
 * the sums leave the 16 bit range. */
static BOOL test_extrapolate_decode(RFX_CONTEXT* context)
{
	BOOL rc = FALSE;
	const size_t size = COEFFICIENTS * sizeof(INT16);
	INT16* expected = winpr_aligned_calloc(COEFFICIENTS, sizeof(INT16), 32);
	INT16* actual = winpr_aligned_calloc(COEFFICIENTS, sizeof(INT16), 32);
	INT16* temp = winpr_aligned_calloc(COEFFICIENTS, sizeof(INT16), 32);
	if (!expected || !actual || !temp)
		goto fail;

	for (UINT32 round = 0; round < ROUNDS; round++)
	{
		if (winpr_RAND(expected, size) < 0)
			goto fail;
		/* from the full range down to small values */
		for (size_t x = 0; x < COEFFICIENTS; x++)
			expected[x] = (INT16)(expected[x] / (1 << (round % 14)));
		memcpy(actual, expected, size);

		rfx_dwt_2d_extrapolate_decode(expected, temp);
		context->dwt_2d_extrapolate_decode(actual, temp);
		if (memcmp(expected, actual, size) != 0)
		{
			(void)fprintf(stderr, "%s: round %" PRIu32 " differs\n", __func__, round);
			goto fail;
		}
	}

	rc = TRUE;
fail:
	winpr_aligned_free(expected);
	winpr_aligned_free(actual);
	winpr_aligned_free(temp);
	return rc;
}

int TestFreeRDPCodecRfxDwt(int argc, char* argv[])
{
	WINPR_UNUSED(argc);
	WINPR_UNUSED(argv);

	RFX_CONTEXT* context = rfx_context_new(FALSE);
	if (!context)
		return -1;

	const BOOL rc = test_extrapolate_decode(context);
	rfx_context_free(context);
	return rc ? 0 : -1;
}
