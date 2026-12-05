/**
 * FreeRDP: A Remote Desktop Protocol Implementation
 * RAIL server feature negotiation test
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

// NOLINTNEXTLINE(bugprone-suspicious-include)
#include "../../rail_common.c"
#undef TAG

// NOLINTNEXTLINE(bugprone-suspicious-include)
#include "../rail_main.c"

typedef struct
{
	UINT32 snapArrange;
	UINT32 textScale;
	UINT32 caretBlink;
	UINT32 lastTextScale;
	UINT32 lastCaretBlinkRate;
} FeatureCapture;

static UINT test_client_snap_arrange(RailServerContext* context, const RAIL_SNAP_ARRANGE* snap)
{
	FeatureCapture* capture = (FeatureCapture*)context->custom;
	capture->snapArrange++;
	return CHANNEL_RC_OK;
}

static UINT test_client_text_scale(RailServerContext* context, UINT32 textScale)
{
	FeatureCapture* capture = (FeatureCapture*)context->custom;
	capture->textScale++;
	capture->lastTextScale = textScale;
	return CHANNEL_RC_OK;
}

static UINT test_client_caret_blink(RailServerContext* context, UINT32 caretBlinkRate)
{
	FeatureCapture* capture = (FeatureCapture*)context->custom;
	capture->caretBlink++;
	capture->lastCaretBlinkRate = caretBlinkRate;
	return CHANNEL_RC_OK;
}

static void test_context_init(RailServerContext* context, RailServerPrivate* priv,
                              FeatureCapture* capture)
{
	const RailServerContext emptyContext = WINPR_C_ARRAY_INIT;
	const RailServerPrivate emptyPrivate = WINPR_C_ARRAY_INIT;
	const FeatureCapture emptyCapture = WINPR_C_ARRAY_INIT;

	*context = emptyContext;
	*priv = emptyPrivate;
	*capture = emptyCapture;
	context->priv = priv;
	context->custom = capture;
	context->ClientSnapArrange = test_client_snap_arrange;
	context->ClientTextScale = test_client_text_scale;
	context->ClientCaretBlinkRate = test_client_caret_blink;
}

static UINT dispatch_order(RailServerContext* context, UINT16 orderType, BYTE* body,
                           size_t bodyLength)
{
	wStream staticStream = WINPR_C_ARRAY_INIT;
	wStream* s = Stream_StaticInit(&staticStream, body, bodyLength);
	return rail_server_handle_message_completed(context, s, orderType,
	                                            WINPR_ASSERTING_INT_CAST(UINT16, bodyLength + 4));
}

static BOOL expect_snap_arrange(DWORD channelFlags, BOOL supported)
{
	RailServerContext context = WINPR_C_ARRAY_INIT;
	RailServerPrivate priv = WINPR_C_ARRAY_INIT;
	FeatureCapture capture = WINPR_C_ARRAY_INIT;
	BYTE body[RAIL_SNAP_ARRANGE_ORDER_LENGTH] = WINPR_C_ARRAY_INIT;

	test_context_init(&context, &priv, &capture);
	priv.channelFlags = channelFlags;

	const UINT error = dispatch_order(&context, TS_RAIL_ORDER_SNAP_ARRANGE, body, sizeof(body));
	if (supported)
	{
		if ((error != CHANNEL_RC_OK) || (capture.snapArrange != 1))
		{
			(void)fprintf(
			    stderr, "advertised snap arrange rejected: error %" PRIu32 ", calls %" PRIu32 "\n",
			    error, capture.snapArrange);
			return FALSE;
		}
		return TRUE;
	}

	if ((error == CHANNEL_RC_OK) || (capture.snapArrange != 0))
	{
		(void)fprintf(stderr,
		              "unadvertised snap arrange accepted: error %" PRIu32 ", calls %" PRIu32 "\n",
		              error, capture.snapArrange);
		return FALSE;
	}
	return TRUE;
}

static BOOL expect_text_scale(DWORD channelFlags, UINT32 value, BOOL supported)
{
	RailServerContext context = WINPR_C_ARRAY_INIT;
	RailServerPrivate priv = WINPR_C_ARRAY_INIT;
	FeatureCapture capture = WINPR_C_ARRAY_INIT;
	BYTE body[4] = WINPR_C_ARRAY_INIT;

	test_context_init(&context, &priv, &capture);
	priv.channelFlags = channelFlags;
	body[0] = (BYTE)(value & 0xff);
	body[1] = (BYTE)((value >> 8) & 0xff);
	body[2] = (BYTE)((value >> 16) & 0xff);
	body[3] = (BYTE)((value >> 24) & 0xff);

	const UINT error = dispatch_order(&context, TS_RAIL_ORDER_TEXTSCALEINFO, body, sizeof(body));
	if (supported)
	{
		if ((error != CHANNEL_RC_OK) || (capture.textScale != 1) ||
		    (capture.lastTextScale != value))
		{
			(void)fprintf(stderr,
			              "valid text scale rejected: error %" PRIu32 ", calls %" PRIu32
			              ", value %" PRIu32 "\n",
			              error, capture.textScale, capture.lastTextScale);
			return FALSE;
		}
		return TRUE;
	}

	if ((error == CHANNEL_RC_OK) || (capture.textScale != 0))
	{
		(void)fprintf(stderr,
		              "invalid text scale accepted: error %" PRIu32 ", calls %" PRIu32
		              ", value %" PRIu32 "\n",
		              error, capture.textScale, value);
		return FALSE;
	}
	return TRUE;
}

static BOOL expect_caret_blink(DWORD channelFlags, BOOL supported)
{
	RailServerContext context = WINPR_C_ARRAY_INIT;
	RailServerPrivate priv = WINPR_C_ARRAY_INIT;
	FeatureCapture capture = WINPR_C_ARRAY_INIT;
	BYTE body[4] = { 250, 0, 0, 0 };

	test_context_init(&context, &priv, &capture);
	priv.channelFlags = channelFlags;

	const UINT error = dispatch_order(&context, TS_RAIL_ORDER_CARETBLINKINFO, body, sizeof(body));
	if (supported)
	{
		if ((error != CHANNEL_RC_OK) || (capture.caretBlink != 1) ||
		    (capture.lastCaretBlinkRate != 250))
		{
			(void)fprintf(stderr,
			              "advertised caret blink rejected: error %" PRIu32 ", calls %" PRIu32 "\n",
			              error, capture.caretBlink);
			return FALSE;
		}
		return TRUE;
	}

	if ((error == CHANNEL_RC_OK) || (capture.caretBlink != 0))
	{
		(void)fprintf(stderr,
		              "unadvertised caret blink accepted: error %" PRIu32 ", calls %" PRIu32 "\n",
		              error, capture.caretBlink);
		return FALSE;
	}
	return TRUE;
}

static BOOL test_feature_orders_require_advertisement(void)
{
	if (!expect_snap_arrange(0, FALSE) || !expect_text_scale(0, 100, FALSE) ||
	    !expect_caret_blink(0, FALSE))
		return FALSE;

	if (!expect_snap_arrange(TS_RAIL_ORDER_HANDSHAKE_EX_FLAGS_TEXT_SCALE_SUPPORTED, FALSE) ||
	    !expect_text_scale(TS_RAIL_ORDER_HANDSHAKE_EX_FLAGS_SNAP_ARRANGE_SUPPORTED, 100, FALSE) ||
	    !expect_caret_blink(TS_RAIL_ORDER_HANDSHAKE_EX_FLAGS_TEXT_SCALE_SUPPORTED, FALSE))
		return FALSE;

	if (!expect_snap_arrange(TS_RAIL_ORDER_HANDSHAKE_EX_FLAGS_SNAP_ARRANGE_SUPPORTED, TRUE) ||
	    !expect_text_scale(TS_RAIL_ORDER_HANDSHAKE_EX_FLAGS_TEXT_SCALE_SUPPORTED, 100, TRUE) ||
	    !expect_caret_blink(TS_RAIL_ORDER_HANDSHAKE_EX_FLAGS_CARET_BLINK_SUPPORTED, TRUE))
		return FALSE;

	return TRUE;
}

static BOOL test_text_scale_factor_range(void)
{
	const DWORD flags = TS_RAIL_ORDER_HANDSHAKE_EX_FLAGS_TEXT_SCALE_SUPPORTED;

	if (!expect_text_scale(flags, 99, FALSE) || !expect_text_scale(flags, 226, FALSE))
		return FALSE;
	if (!expect_text_scale(flags, 100, TRUE) || !expect_text_scale(flags, 225, TRUE))
		return FALSE;
	return TRUE;
}

int TestRailServerFeatureNegotiation(WINPR_ATTR_UNUSED int argc, WINPR_ATTR_UNUSED char* argv[])
{
	if (!test_feature_orders_require_advertisement())
		return -1;
	if (!test_text_scale_factor_range())
		return -1;
	return 0;
}
