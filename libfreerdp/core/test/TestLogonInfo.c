/**
 * FreeRDP: A Remote Desktop Protocol Implementation
 * Save Session Info unicode string parsing regression test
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

#include <string.h>

#include <winpr/crt.h>
#include <winpr/stream.h>

#include <freerdp/client.h>
#include <freerdp/session.h>

#include "../client.h"
#include "../info.h"

#define TEST_SAVE_SESSION_PAYLOAD_SIZE (4 + 576)
#define TEST_SHARE_CONTROL_SIZE (6 + 12 + TEST_SAVE_SESSION_PAYLOAD_SIZE)
#define TEST_MCS_HEADER_SIZE 15
#define TEST_TPKT_SIZE (TEST_MCS_HEADER_SIZE + TEST_SHARE_CONTROL_SIZE)

typedef struct
{
	size_t calls;
	BOOL sessionOk;
	BOOL domainOk;
	BOOL usernameOk;
} test_logon_state;

static test_logon_state s_state;

static BOOL test_save_session_info(WINPR_ATTR_UNUSED rdpContext* context, UINT32 type,
                                   const void* data)
{
	if (type != INFO_TYPE_LOGON)
		return FALSE;

	const logon_info* info = (const logon_info*)data;
	if (!info)
		return FALSE;

	s_state.calls++;
	s_state.sessionOk = (info->sessionId == 42);
	s_state.domainOk = info->domain && (strcmp(info->domain, "D") == 0);
	s_state.usernameOk = info->username && (strcmp(info->username, "U") == 0);
	return TRUE;
}

static void write_utf16le_char(wStream* s, WCHAR c)
{
	Stream_Write_UINT16(s, c);
}

static void write_save_session_payload(wStream* s)
{
	Stream_Write_UINT32(s, INFO_TYPE_LOGON);
	Stream_Write_UINT32(s, 4); /* cbDomain */
	write_utf16le_char(s, 'D');
	write_utf16le_char(s, 0);
	Stream_Zero(s, 52 - 4);
	Stream_Write_UINT32(s, 4); /* cbUserName */
	write_utf16le_char(s, 'U');
	write_utf16le_char(s, 0);
	Stream_Zero(s, 512 - 4);
	Stream_Write_UINT32(s, 42); /* SessionId */
}

static BOOL write_test_tpkt(wStream* s)
{
	Stream_Write_UINT8(s, 3); /* TPKT version */
	Stream_Write_UINT8(s, 0);
	Stream_Write_UINT16_BE(s, TEST_TPKT_SIZE);
	Stream_Write_UINT8(s, 2); /* X.224 data TPDU */
	Stream_Write_UINT8(s, 0xF0);
	Stream_Write_UINT8(s, 0x80);
	Stream_Write_UINT8(s, 0x68);  /* MCS SendDataIndication */
	Stream_Write_UINT16_BE(s, 1); /* initiator, relative to base 1001 */
	Stream_Write_UINT16_BE(s, MCS_GLOBAL_CHANNEL_ID);
	Stream_Write_UINT8(s, 0x70);                                 /* dataPriority + segmentation */
	Stream_Write_UINT16_BE(s, TEST_SHARE_CONTROL_SIZE | 0x8000); /* PER userData length */

	Stream_Write_UINT16(s, TEST_SHARE_CONTROL_SIZE);
	Stream_Write_UINT16(s, PDU_TYPE_DATA | 0x10);
	Stream_Write_UINT16(s, 0); /* pduSource */

	Stream_Write_UINT32(s, 0); /* shareId */
	Stream_Write_UINT8(s, 0);  /* pad1 */
	Stream_Write_UINT8(s, STREAM_LOW);
	Stream_Write_UINT16(s, TEST_SAVE_SESSION_PAYLOAD_SIZE);
	Stream_Write_UINT8(s, DATA_PDU_TYPE_SAVE_SESSION_INFO);
	Stream_Write_UINT8(s, 0);  /* compressedType */
	Stream_Write_UINT16(s, 0); /* compressedLength */
	write_save_session_payload(s);

	return Stream_GetPosition(s) == TEST_TPKT_SIZE;
}

static BOOL test_logon_info_v1_wire_packet(rdpContext* context)
{
	BOOL rc = FALSE;
	BYTE* backing = (BYTE*)calloc(TEST_TPKT_SIZE, sizeof(BYTE));
	if (!backing)
		return FALSE;

	wStream writerBuffer = WINPR_C_ARRAY_INIT;
	wStream* writer = Stream_StaticInit(&writerBuffer, backing, TEST_TPKT_SIZE);
	if (write_test_tpkt(writer))
	{
		wStream inputBuffer = WINPR_C_ARRAY_INIT;
		wStream* input = Stream_StaticConstInit(&inputBuffer, backing, TEST_TPKT_SIZE);

		/* The two byte PER userData length makes the MCS payload start at offset
		 * 15 in this packet. Every following header is even sized, so the UTF-16
		 * logon strings start at odd addresses in the receive buffer. */
		context->rdp->state = CONNECTION_STATE_ACTIVE;
		rc = (rdp_recv_callback(context->rdp->transport, input, context->rdp) == STATE_RUN_SUCCESS);
	}

	free(backing);
	return rc;
}

int TestLogonInfo(WINPR_ATTR_UNUSED int argc, WINPR_ATTR_UNUSED char* argv[])
{
	int rc = -1;
	RDP_CLIENT_ENTRY_POINTS entry = WINPR_C_ARRAY_INIT;
	entry.Version = RDP_CLIENT_INTERFACE_VERSION;
	entry.Size = sizeof(RDP_CLIENT_ENTRY_POINTS_V1);
	entry.ContextSize = sizeof(rdpClientContext);

	rdpContext* context = freerdp_client_context_new(&entry);
	if (!context || !context->rdp || !context->update)
		goto out;

	context->update->SaveSessionInfo = test_save_session_info;
	if (!test_logon_info_v1_wire_packet(context))
		goto out;

	if ((s_state.calls != 1) || !s_state.sessionOk || !s_state.domainOk || !s_state.usernameOk)
		goto out;

	rc = 0;
out:
	freerdp_client_context_free(context);
	return rc;
}
