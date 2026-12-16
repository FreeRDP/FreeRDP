#include <stdio.h>
#include <stdlib.h>

#include <winpr/crt.h>

#include <freerdp/settings.h>

/* The encoder's set-up and clean-up are library-internal: compile them into the test. */
// NOLINTNEXTLINE(bugprone-suspicious-include)
#include "../shadow_encoder.c"

/* What a session's encoder opened ends with it, HEVC too. */
int TestShadowEncoderHevc(int argc, char* argv[])
{
	WINPR_UNUSED(argc);
	WINPR_UNUSED(argv);

	const UINT32 mask = FREERDP_CODEC_HEVC_I420 | FREERDP_CODEC_HEVC_I444;
	int rc = -1;
	rdpShadowScreen screen = WINPR_C_ARRAY_INIT;
	rdpShadowServer* server = calloc(1, sizeof(rdpShadowServer));
	rdpShadowClient* client = calloc(1, sizeof(rdpShadowClient));
	rdpShadowEncoder* encoder = nullptr;
	if (!server || !client)
		goto fail;
	screen.width = 320;
	screen.height = 256;
	server->screen = &screen;
	server->maxFrameRate = 30;
	server->HEVCBitRate = 1000000;
	client->server = server;

	encoder = shadow_encoder_new(client);
	if (!encoder)
		goto fail;
	if (shadow_encoder_prepare(encoder, FREERDP_CODEC_HEVC_I420) < 0)
	{
		printf("no HEVC encoder in this build: skipped\n");
		rc = 0;
		goto fail;
	}
	if (!encoder->hevc || ((encoder->codecs & mask) == 0))
		goto fail;

	if (shadow_encoder_uninit(encoder) < 0)
		goto fail;
	if (encoder->hevc || ((encoder->codecs & mask) != 0))
	{
		(void)fprintf(stderr, "the HEVC encoder outlives the session's encoder\n");
		goto fail;
	}
	rc = 0;
fail:
	shadow_encoder_free(encoder);
	free(client);
	free(server);
	return rc;
}
