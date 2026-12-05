/**
 * FreeRDP: A Remote Desktop Protocol Implementation
 * Server Audio Input Virtual Channel format negotiation test
 *
 * Copyright 2026 caomengxuan666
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

#include <stdio.h>

#include <winpr/crt.h>
#include <winpr/stream.h>

#include <freerdp/server/server-common.h>

/* The channel only needs the default format helper when count < 0 is used.
 * These tests pass explicit format lists, so keep the unit test independent of
 * freerdp-server and its channel registry. */
size_t server_audin_get_formats(AUDIO_FORMAT** dst_formats)
{
	if (dst_formats)
		*dst_formats = nullptr;
	return 0;
}

// NOLINTNEXTLINE(bugprone-suspicious-include)
#include "../audin.c"

static const AUDIO_FORMAT test_pcm = { WAVE_FORMAT_PCM, 2, 44100, 176400, 4, 16, 0, nullptr };
static const AUDIO_FORMAT test_alaw = { WAVE_FORMAT_ALAW, 1, 8000, 8000, 1, 8, 0, nullptr };

typedef struct
{
	BOOL called;
	UINT32 numFormats;
} FormatsCapture;

static UINT test_receive_formats(audin_server_context* context, const SNDIN_FORMATS* formats)
{
	FormatsCapture* capture = (FormatsCapture*)context->userdata;
	capture->called = TRUE;
	capture->numFormats = formats->NumFormats;
	return CHANNEL_RC_OK;
}

static BOOL test_valid_formats_pdu(audin_server_context* context, FormatsCapture* capture)
{
	BYTE buffer[27] = WINPR_C_ARRAY_INIT;
	wStream staticStream = WINPR_C_ARRAY_INIT;
	wStream* s = Stream_StaticInit(&staticStream, buffer, sizeof(buffer));
	SNDIN_PDU header = { MSG_SNDIN_FORMATS };

	Stream_Write_UINT8(s, MSG_SNDIN_FORMATS);
	Stream_Write_UINT32(s, 1);  /* NumFormats */
	Stream_Write_UINT32(s, 27); /* cbSizeFormatsPacket: complete PDU size */
	if (!audio_format_write(s, &test_pcm) || (Stream_GetPosition(s) != sizeof(buffer)) ||
	    !Stream_SetPosition(s, SNDIN_HEADER_SIZE))
	{
		(void)fprintf(stderr, "failed to build client formats PDU\n");
		return FALSE;
	}

	const UINT error = audin_server_recv_formats(context, s, &header);
	if ((error != CHANNEL_RC_OK) || !capture->called || (capture->numFormats != 1))
	{
		(void)fprintf(stderr,
		              "valid single-format PDU rejected: error %" PRIu32 ", called %" PRIu8
		              ", formats %" PRIu32 "\n",
		              error, (UINT8)capture->called, capture->numFormats);
		return FALSE;
	}
	return TRUE;
}

static BOOL test_truncated_formats_pdu(audin_server_context* context, FormatsCapture* capture)
{
	BYTE buffer[27] = WINPR_C_ARRAY_INIT;
	wStream staticStream = WINPR_C_ARRAY_INIT;
	wStream* s = Stream_StaticInit(&staticStream, buffer, sizeof(buffer));
	SNDIN_PDU header = { MSG_SNDIN_FORMATS };

	Stream_Write_UINT8(s, MSG_SNDIN_FORMATS);
	Stream_Write_UINT32(s, 2);  /* NumFormats */
	Stream_Write_UINT32(s, 45); /* cbSizeFormatsPacket for two fixed-size formats */
	if (!audio_format_write(s, &test_pcm) || (Stream_GetPosition(s) != sizeof(buffer)) ||
	    !Stream_SetPosition(s, SNDIN_HEADER_SIZE))
	{
		(void)fprintf(stderr, "failed to build truncated client formats PDU\n");
		return FALSE;
	}

	capture->called = FALSE;
	capture->numFormats = 0;
	const UINT error = audin_server_recv_formats(context, s, &header);
	if ((error == CHANNEL_RC_OK) || capture->called)
	{
		(void)fprintf(stderr, "truncated two-format PDU accepted\n");
		return FALSE;
	}
	return TRUE;
}

static BOOL test_formats_pdu_wire_size(void)
{
	BOOL rc = FALSE;
	FormatsCapture capture = WINPR_C_ARRAY_INIT;
	audin_server_context* context = audin_server_context_new(nullptr);

	if (!context)
		return FALSE;
	context->userdata = &capture;
	context->ReceiveFormats = test_receive_formats;

	if (!test_valid_formats_pdu(context, &capture) ||
	    !test_truncated_formats_pdu(context, &capture))
		goto fail;

	rc = TRUE;
fail:
	audin_server_context_free(context);
	return rc;
}

typedef struct
{
	BOOL called;
	UINT32 initialFormat;
} OpenCapture;

static UINT test_send_open(audin_server_context* context, const SNDIN_OPEN* open)
{
	OpenCapture* capture = (OpenCapture*)context->userdata;
	capture->called = TRUE;
	capture->initialFormat = open->initialFormat;
	return CHANNEL_RC_OK;
}

static BOOL test_open_initial_format_is_client_index(void)
{
	BOOL rc = FALSE;
	OpenCapture capture = WINPR_C_ARRAY_INIT;
	audin_server_context* context = audin_server_context_new(nullptr);

	if (!context)
		return FALSE;
	context->userdata = &capture;
	context->SendOpen = test_send_open;

	AUDIO_FORMAT clientPcm = test_pcm;
	const AUDIO_FORMAT serverFormats[] = { test_alaw, test_pcm };
	if (!audin_server_set_formats(context, ARRAYSIZE(serverFormats), serverFormats))
	{
		(void)fprintf(stderr, "failed to set server formats\n");
		goto fail;
	}

	SNDIN_FORMATS clientFormats = WINPR_C_ARRAY_INIT;
	clientFormats.NumFormats = 1;
	clientFormats.SoundFormats = &clientPcm;

	/* The client list contains PCM at index 0. The same format is at index 1 in
	 * the server list, but MS-RDPEAI requires initialFormat to reference the
	 * client-established list. */
	const UINT error = context->ReceiveFormats(context, &clientFormats);
	if ((error != CHANNEL_RC_OK) || !capture.called)
	{
		(void)fprintf(stderr, "format negotiation failed: error %" PRIu32 ", called %" PRIu8 "\n",
		              error, (UINT8)capture.called);
		goto fail;
	}
	if (capture.initialFormat != 0)
	{
		(void)fprintf(stderr, "open initialFormat %" PRIu32 " is not client index 0\n",
		              capture.initialFormat);
		goto fail;
	}

	SNDIN_FORMATCHANGE confirm = WINPR_C_ARRAY_INIT;
	confirm.NewFormat = 0;
	const UINT confirmError = context->ReceiveFormatChange(context, &confirm);
	if (confirmError != CHANNEL_RC_OK)
	{
		(void)fprintf(stderr, "client format confirmation rejected: %" PRIu32 "\n", confirmError);
		goto fail;
	}

	rc = TRUE;
fail:
	audin_server_context_free(context);
	return rc;
}

int TestAudinServerFormats(WINPR_ATTR_UNUSED int argc, WINPR_ATTR_UNUSED char* argv[])
{
	if (!test_formats_pdu_wire_size())
		return -1;
	if (!test_open_initial_format_is_client_index())
		return -1;
	return 0;
}
