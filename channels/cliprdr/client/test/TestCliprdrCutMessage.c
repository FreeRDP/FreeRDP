/**
 * FreeRDP: A Remote Desktop Protocol Implementation
 * A message cut short by the next one costs that message, not the channel
 *
 * Copyright 2026 Cong Zhang <congzhangzh@gmail.com>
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

/* The real cliprdr client plugin, fed chunk by chunk as the network gives them: when a message
 * starts before the last one ended, nothing of the cut one is handed on, and the channel takes the
 * new message and the later ones as before. */

#include <stdio.h>
#include <string.h>

#include <winpr/crt.h>
#include <winpr/stream.h>

#include <freerdp/client.h>
#include <freerdp/client/channels.h>
#include <freerdp/client/cliprdr.h>
#include <freerdp/channels/cliprdr.h>
#include <freerdp/svc.h>

static PCHANNEL_INIT_EVENT_EX_FN g_initEvent = nullptr;
static PCHANNEL_OPEN_EVENT_EX_FN g_openEvent = nullptr;
static LPVOID g_userParam = nullptr;
static LPVOID g_initHandle = nullptr;
static CliprdrClientContext* g_cliprdr = nullptr;
static int g_initHandleValue = 0;
static const DWORD g_openHandle = 7;

typedef struct
{
	UINT16 flags;
	UINT32 length;
	BYTE first;
} Answer;
static Answer g_answers[8] = WINPR_C_ARRAY_INIT;
static size_t g_answerCount = 0;

static UINT VCAPITYPE test_init_ex(LPVOID userParam, LPVOID clientContext, LPVOID initHandle,
                                   WINPR_ATTR_UNUSED PCHANNEL_DEF channel,
                                   WINPR_ATTR_UNUSED INT channelCount,
                                   WINPR_ATTR_UNUSED ULONG version,
                                   PCHANNEL_INIT_EVENT_EX_FN initEvent)
{
	g_userParam = userParam;
	g_cliprdr = clientContext;
	g_initHandle = initHandle;
	g_initEvent = initEvent;
	return CHANNEL_RC_OK;
}

static UINT VCAPITYPE test_open_ex(WINPR_ATTR_UNUSED LPVOID pInitHandle, LPDWORD pOpenHandle,
                                   WINPR_ATTR_UNUSED PCHAR pChannelName,
                                   PCHANNEL_OPEN_EVENT_EX_FN pChannelOpenEventProcEx)
{
	*pOpenHandle = g_openHandle;
	g_openEvent = pChannelOpenEventProcEx;
	return CHANNEL_RC_OK;
}

static UINT VCAPITYPE test_close_ex(WINPR_ATTR_UNUSED LPVOID pInitHandle,
                                    WINPR_ATTR_UNUSED DWORD openHandle)
{
	return CHANNEL_RC_OK;
}

static UINT VCAPITYPE test_write_ex(WINPR_ATTR_UNUSED LPVOID pInitHandle,
                                    WINPR_ATTR_UNUSED DWORD openHandle,
                                    WINPR_ATTR_UNUSED LPVOID pData,
                                    WINPR_ATTR_UNUSED ULONG dataLength, LPVOID pUserData)
{
	Stream_Free((wStream*)pUserData, TRUE); /* what CHANNEL_EVENT_WRITE_COMPLETE does */
	return CHANNEL_RC_OK;
}

static UINT test_response(WINPR_ATTR_UNUSED CliprdrClientContext* context,
                          const CLIPRDR_FORMAT_DATA_RESPONSE* response)
{
	if (g_answerCount >= ARRAYSIZE(g_answers))
		return ERROR_INTERNAL_ERROR;
	Answer* answer = &g_answers[g_answerCount++];
	answer->flags = response->common.msgFlags;
	answer->length = response->common.dataLen;
	answer->first = ((response->common.dataLen > 0) && response->requestedFormatData)
	                    ? response->requestedFormatData[0]
	                    : 0;
	return CHANNEL_RC_OK;
}

/* a Format Data Response of length bytes, each one value */
static BYTE* make_response(UINT16 flags, UINT32 length, BYTE value)
{
	BYTE* pdu = calloc(1, 8ull + length);
	if (!pdu)
		return nullptr;
	wStream sbuffer = WINPR_C_ARRAY_INIT;
	wStream* s = Stream_StaticInit(&sbuffer, pdu, 8ull + length);
	Stream_Write_UINT16(s, CB_FORMAT_DATA_RESPONSE);
	Stream_Write_UINT16(s, flags);
	Stream_Write_UINT32(s, length);
	memset(&pdu[8], value, length);
	return pdu;
}

static void receive(BYTE* pdu, UINT32 total, UINT32 offset, UINT32 size, UINT32 flags)
{
	g_openEvent(g_userParam, g_openHandle, CHANNEL_EVENT_DATA_RECEIVED, &pdu[offset], size, total,
	            flags);
}

static BOOL check_answers(size_t count, const Answer* expected, const char* what)
{
	BOOL ok = (g_answerCount == count);
	for (size_t x = 0; ok && (x < count); x++)
		ok = (g_answers[x].flags == expected[x].flags) &&
		     (g_answers[x].length == expected[x].length) &&
		     (g_answers[x].first == expected[x].first);
	if (!ok)
	{
		(void)fprintf(stderr, "%s: %" PRIuz " answers, expected %" PRIuz "\n", what, g_answerCount,
		              count);
		for (size_t x = 0; x < g_answerCount; x++)
			(void)fprintf(stderr, "  flags 0x%04" PRIx16 " length %" PRIu32 " first %u\n",
			              g_answers[x].flags, g_answers[x].length, g_answers[x].first);
	}
	g_answerCount = 0;
	return ok;
}

static BOOL check_cut(void)
{
	BOOL rc = FALSE;
	const UINT32 bigLength = 5000;
	const UINT32 bigTotal = 8 + bigLength;
	BYTE* big = make_response(CB_RESPONSE_OK, bigLength, 0xAB);
	BYTE* fail = make_response(CB_RESPONSE_FAIL, 0, 0);
	BYTE* normal = make_response(CB_RESPONSE_OK, 3, 0x42);
	if (!big || !fail || !normal)
		goto out;

	/* whole, in chunks: as before */
	receive(big, bigTotal, 0, 1600, CHANNEL_FLAG_FIRST);
	receive(big, bigTotal, 1600, 1600, 0);
	receive(big, bigTotal, 3200, 1600, 0);
	receive(big, bigTotal, 4800, bigTotal - 4800, CHANNEL_FLAG_LAST);
	const Answer whole[] = { { CB_RESPONSE_OK, bigLength, 0xAB } };
	if (!check_answers(ARRAYSIZE(whole), whole, "a whole answer"))
		goto out;

	/* cut after two chunks: the FAIL in its place, nothing of the cut one; the next as before */
	receive(big, bigTotal, 0, 1600, CHANNEL_FLAG_FIRST);
	receive(big, bigTotal, 1600, 1600, 0);
	receive(fail, 8, 0, 8, CHANNEL_FLAG_FIRST | CHANNEL_FLAG_LAST);
	receive(normal, 11, 0, 11, CHANNEL_FLAG_FIRST | CHANNEL_FLAG_LAST);
	const Answer cut[] = { { CB_RESPONSE_FAIL, 0, 0 }, { CB_RESPONSE_OK, 3, 0x42 } };
	if (!check_answers(ARRAYSIZE(cut), cut, "a cut answer"))
		goto out;

	/* cut after its first chunk, by a message of several chunks */
	receive(big, bigTotal, 0, 1600, CHANNEL_FLAG_FIRST);
	receive(big, bigTotal, 0, 1600, CHANNEL_FLAG_FIRST);
	receive(big, bigTotal, 1600, 1600, 0);
	receive(big, bigTotal, 3200, 1600, 0);
	receive(big, bigTotal, 4800, bigTotal - 4800, CHANNEL_FLAG_LAST);
	if (!check_answers(ARRAYSIZE(whole), whole, "a cut answer, then a whole one"))
		goto out;
	rc = TRUE;
out:
	free(big);
	free(fail);
	free(normal);
	return rc;
}

int TestCliprdrCutMessage(int argc, char* argv[])
{
	WINPR_UNUSED(argc);
	WINPR_UNUSED(argv);
	int rc = -1;
	BOOL connected = FALSE;
	RDP_CLIENT_ENTRY_POINTS entry = WINPR_C_ARRAY_INIT;
	entry.Version = RDP_CLIENT_INTERFACE_VERSION;
	entry.Size = sizeof(RDP_CLIENT_ENTRY_POINTS_V1);
	entry.ContextSize = sizeof(rdpClientContext);
	rdpContext* context = freerdp_client_context_new(&entry);
	if (!context)
		return -1;
	/* the plugin's messages are handled on the caller's thread: each check sees them at once */
	if (!freerdp_settings_set_uint32(context->settings, FreeRDP_ThreadingFlags,
	                                 THREADING_FLAGS_DISABLE_THREADS) ||
	    !freerdp_settings_set_uint32(context->settings, FreeRDP_ClipboardFeatureMask,
	                                 CLIPRDR_FLAG_DEFAULT_MASK))
		goto fail;

	PVIRTUALCHANNELENTRYEX entryEx =
	    WINPR_FUNC_PTR_CAST(freerdp_channels_load_static_addin_entry(
	                            CLIPRDR_SVC_CHANNEL_NAME, nullptr, nullptr,
	                            FREERDP_ADDIN_CHANNEL_STATIC | FREERDP_ADDIN_CHANNEL_ENTRYEX),
	                        PVIRTUALCHANNELENTRYEX);
	if (!entryEx)
		goto fail;
	CHANNEL_ENTRY_POINTS_FREERDP_EX channelEntry = WINPR_C_ARRAY_INIT;
	channelEntry.cbSize = sizeof(channelEntry);
	channelEntry.protocolVersion = VIRTUAL_CHANNEL_VERSION_WIN2000;
	channelEntry.pVirtualChannelInitEx = test_init_ex;
	channelEntry.pVirtualChannelOpenEx = test_open_ex;
	channelEntry.pVirtualChannelCloseEx = test_close_ex;
	channelEntry.pVirtualChannelWriteEx = test_write_ex;
	channelEntry.MagicNumber = FREERDP_CHANNEL_MAGIC_NUMBER;
	channelEntry.context = context;
	if (!entryEx((PCHANNEL_ENTRY_POINTS_EX)&channelEntry, &g_initHandleValue))
		goto fail;
	if (!g_cliprdr || !g_initEvent)
		goto terminate;

	g_initEvent(g_userParam, g_initHandle, CHANNEL_EVENT_CONNECTED, nullptr, 0);
	connected = TRUE;
	if (!g_openEvent)
		goto terminate;
	g_cliprdr->ServerFormatDataResponse = test_response;

	if (!check_cut())
		goto terminate;
	rc = 0;
terminate:
	if (connected)
		g_initEvent(g_userParam, g_initHandle, CHANNEL_EVENT_DISCONNECTED, nullptr, 0);
	if (g_initEvent)
		g_initEvent(g_userParam, g_initHandle, CHANNEL_EVENT_TERMINATED, nullptr, 0);
fail:
	freerdp_client_context_free(context);
	return rc;
}
