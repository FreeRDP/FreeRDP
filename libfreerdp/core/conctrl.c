/**
 * FreeRDP: A Remote Desktop Protocol Implementation
 * Connection Control ("conctrl") channel during the connection sequence
 *
 * Copyright 2026 FreeRDP contributors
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

/*
 * Azure Virtual Desktop and Windows 365: when the client's GCC data carries block 0xC00C with
 * value 1, the host sends the Initiate Multitransport Request with its ICE candidates on the
 * undocumented "conctrl" static channel instead of the message channel. Microsoft's clients
 * (Windows App, Remote Desktop for Android) do this.
 *
 * The channel belongs to the core: client.c registers it for every client connection, like an
 * add-in's channel but without a handler, gcc.c then writes block 0xC00C, and it is used only
 * when the server answers with block 0x0C09. Static channel add-ins are connected after the
 * connection sequence, which is too late, so the core sends the caps right after the Client
 * Info PDU and from then on reads every "conctrl" PDU itself, in every connection state. A
 * server that did not answer 0x0C09 gets no caps, and whatever it sends on the channel is
 * dropped.
 *
 * The layout below was observed from the Android client; names are ours. Every PDU starts with
 * a 32-bit little-endian type. In one capture the host left the upper 16 bits of the type
 * uninitialized, so only the lower 16 bits are compared.
 *
 *   0x01 caps request   (client -> host)  "CAPS", u32 version 1, u32 length 16, u16 0x18, u16 1
 *   0x02 caps response  (host -> client)  same layout
 *   0x06 heartbeat      (host -> client)  u32 type, u32 value; about once a second
 *   0x15 ICE candidates (both ways)       u32 type, u32 0, u16 version 1, u16 length, JSON
 *   0x17 MT request     (host -> client)  u32 type, u32 requestId, u16 protocol, u16 reserved,
 *                                          16-byte security cookie
 *   0x18 MT response    (client -> host)  u32 type, u32 requestId, u32 HRESULT
 *   0x03 / 0x04         (host request, client reply u32 0) after the switch to UDP; unknown
 *   0x07, 0x0b, 0x10, 0x12, 0x2a          seen from the host
 *
 * The request (0x17) goes to multitransport_client_request_ice() with the host's candidates
 * (0x15, which comes first) and the gateway's TURN servers (iceServersConfig, from arm.c). The
 * tunnel thread runs ICE (ice.c), our candidates go back as 0x15, and the response as 0x18 once
 * the tunnel is up or has failed.
 */

#include <freerdp/config.h>

#include <winpr/assert.h>
#include <winpr/json.h>
#include <winpr/print.h>

#include <freerdp/log.h>
#include <freerdp/svc.h>

#include "rdp.h"
#include "mcs.h"
#include "channels.h"
#include "connection.h"
#include "multitransport.h"
#include "conctrl.h"

#define TAG FREERDP_TAG("core.conctrl")

#define CONCTRL_COOKIE_LENGTH 16
#define CONCTRL_MAX_PDU ((size_t)64 * 1024)

enum
{
	CONCTRL_PDU_CAPS_RESPONSE = 0x02,
	CONCTRL_PDU_HEARTBEAT = 0x06,
	CONCTRL_PDU_SET_ERROR_INFO = 0x0b,
	CONCTRL_PDU_LOGON_INFO = 0x10,
	CONCTRL_PDU_AUTO_RECONNECT_COOKIE = 0x12,
	CONCTRL_PDU_ICE_CANDIDATES = 0x15,
	CONCTRL_PDU_MT_REQUEST = 0x17,
	CONCTRL_PDU_MT_RESPONSE = 0x18
};

/* What the Android client sends, byte for byte. */
static const BYTE conctrl_caps_request[] = { 0x01, 0x00, 0x00, 0x00, 'C',  'A',  'P',
	                                         'S',  0x01, 0x00, 0x00, 0x00, 0x10, 0x00,
	                                         0x00, 0x00, 0x18, 0x00, 0x01, 0x00 };

struct rdp_conctrl
{
	rdpRdp* rdp;
	UINT16 channelId;
	BOOL started;
	UINT32 heartbeats;
	wStream* data_in;
	size_t totalLength;

	char* iceServers; /* the gateway's iceServersConfig JSON, holds TURN credentials */
	char* remote;     /* the host's last candidate JSON */
	size_t remoteLength;
};

static void conctrl_free_secret(char** str, size_t length)
{
	if (*str)
	{
		memset(*str, 0, length);
		free(*str);
		*str = nullptr;
	}
}

rdpConctrl* conctrl_new(rdpRdp* rdp)
{
	rdpConctrl* conctrl = calloc(1, sizeof(rdpConctrl));
	if (!conctrl)
		return nullptr;
	conctrl->rdp = rdp;
	return conctrl;
}

void conctrl_reset(rdpConctrl* conctrl)
{
	if (!conctrl)
		return;
	Stream_Free(conctrl->data_in, TRUE);
	conctrl->data_in = nullptr;
	conctrl->totalLength = 0;
	conctrl->channelId = 0;
	conctrl->started = FALSE;
	conctrl->heartbeats = 0;
	conctrl_free_secret(&conctrl->remote, conctrl->remoteLength);
	conctrl->remoteLength = 0;
}

void conctrl_free(rdpConctrl* conctrl)
{
	if (!conctrl)
		return;
	conctrl_reset(conctrl);
	if (conctrl->iceServers)
		conctrl_free_secret(&conctrl->iceServers, strlen(conctrl->iceServers));
	free(conctrl);
}

BOOL conctrl_set_ice_servers(rdpConctrl* conctrl, const char* iceServers)
{
	WINPR_ASSERT(conctrl);
	if (conctrl->iceServers)
		conctrl_free_secret(&conctrl->iceServers, strlen(conctrl->iceServers));
	if (!iceServers)
		return TRUE;
	conctrl->iceServers = _strdup(iceServers);
	return conctrl->iceServers != nullptr;
}

WINPR_ATTR_NODISCARD
static UINT16 conctrl_find_channel(const rdpRdp* rdp)
{
	WINPR_ASSERT(rdp);
	const rdpMcs* mcs = rdp->mcs;
	if (!mcs)
		return 0;
	for (UINT32 i = 0; i < mcs->channelCount; i++)
	{
		const rdpMcsChannel* cur = &mcs->channels[i];
		if (cur->joined && (strncmp(cur->Name, CONCTRL_CHANNEL_NAME, sizeof(cur->Name)) == 0))
			return cur->ChannelId;
	}
	return 0;
}

WINPR_ATTR_NODISCARD
static BOOL conctrl_send(rdpConctrl* conctrl, const BYTE* data, size_t length)
{
	WINPR_ASSERT(conctrl);
	return freerdp_channel_send(conctrl->rdp, conctrl->channelId, data, length);
}

BOOL conctrl_wanted(const rdpConctrl* conctrl)
{
	return conctrl && conctrl->rdp->mcs && conctrl->rdp->mcs->serverConctrl &&
	       (conctrl_find_channel(conctrl->rdp) != 0);
}

BOOL conctrl_peek_channel_id(wStream* s, UINT16* channelId)
{
	WINPR_ASSERT(s);
	WINPR_ASSERT(channelId);

	/* TPKT (4), X.224 Data TPDU (3), MCS choice (1), initiator (2), channelId (2) */
	if (Stream_GetRemainingLength(s) < 12)
		return FALSE;
	const BYTE* p = Stream_ConstPointer(s);
	if ((p[0] != 0x03) || (p[5] != 0xF0))
		return FALSE;
	if ((p[7] >> 2) != DomainMCSPDU_SendDataIndication)
		return FALSE;
	*channelId = (UINT16)((p[10] << 8) | p[11]);
	return TRUE;
}

BOOL conctrl_start(rdpConctrl* conctrl)
{
	if (!conctrl)
		return FALSE;
	if (conctrl->started)
		return TRUE;

	conctrl->channelId = conctrl_find_channel(conctrl->rdp);
	if (!conctrl_wanted(conctrl))
	{
		WLog_DBG(TAG, "the server did not answer GCC block 0xC00C, not using the channel");
		return TRUE;
	}

	WLog_INFO(TAG, "sending caps on channel %" PRIu16, conctrl->channelId);
	if (!conctrl_send(conctrl, conctrl_caps_request, sizeof(conctrl_caps_request)))
		return FALSE;
	conctrl->started = TRUE;
	return TRUE;
}

BOOL conctrl_handles_channel(const rdpConctrl* conctrl, UINT16 channelId)
{
	return conctrl && conctrl->started && (channelId != 0) && (channelId == conctrl->channelId);
}

static const char* conctrl_json_string(WINPR_JSON* object, const char* key)
{
	WINPR_JSON* item = WINPR_JSON_GetObjectItemCaseSensitive(object, key);
	if (!item)
		return "-";
	if (!WINPR_JSON_IsString(item))
		return "?";
	const char* value = WINPR_JSON_GetStringValue(item);
	return value ? value : "?";
}

static size_t conctrl_json_length(WINPR_JSON* object, const char* key)
{
	WINPR_JSON* item = WINPR_JSON_GetObjectItemCaseSensitive(object, key);
	if (!item || !WINPR_JSON_IsString(item))
		return 0;
	const char* value = WINPR_JSON_GetStringValue(item);
	return value ? strlen(value) : 0;
}

/* Logs the candidates. The ICE username and password are only logged as lengths. */
static void conctrl_log_candidates(const char* json, size_t length)
{
	WINPR_JSON* root = WINPR_JSON_ParseWithLength(json, length);
	if (!root)
	{
		WLog_WARN(TAG, "ICE candidates: the JSON does not parse");
		return;
	}

	WINPR_JSON* candidates = WINPR_JSON_GetObjectItemCaseSensitive(root, "Candidates");
	const char* countstr = candidates ? conctrl_json_string(candidates, "count") : "-";
	WLog_INFO(TAG,
	          "ICE candidates: count %s, Version %s, Full %s, PacingMs %s, StunTimeoutMs %s, "
	          "StunRetryCount %s, Username %" PRIuz " chars, Password %" PRIuz " chars",
	          countstr, conctrl_json_string(root, "Version"), conctrl_json_string(root, "Full"),
	          conctrl_json_string(root, "PacingMs"), conctrl_json_string(root, "StunTimeoutMs"),
	          conctrl_json_string(root, "StunRetryCount"), conctrl_json_length(root, "Username"),
	          conctrl_json_length(root, "Password"));

	const unsigned long count = strtoul(countstr, nullptr, 10);
	for (unsigned long i = 0; candidates && (i < count) && (i < 64); i++)
	{
		char key[16] = WINPR_C_ARRAY_INIT;
		(void)_snprintf(key, sizeof(key), "%lu", i);
		WINPR_JSON* c = WINPR_JSON_GetObjectItemCaseSensitive(candidates, key);
		if (!c)
			continue;
		WLog_INFO(TAG,
		          "ICE candidate %lu: type %s, %s %s, base %s, nat %s, server %s, addressType %s, "
		          "priority %s, foundation %s",
		          i, conctrl_json_string(c, "type"), conctrl_json_string(c, "transport"),
		          conctrl_json_string(c, "transportAddress"), conctrl_json_string(c, "baseAddress"),
		          conctrl_json_string(c, "natAddress"), conctrl_json_string(c, "serverAddress"),
		          conctrl_json_string(c, "addressType"), conctrl_json_string(c, "priority"),
		          conctrl_json_string(c, "foundation"));
	}

	WINPR_JSON* smiles = WINPR_JSON_GetObjectItemCaseSensitive(root, "Smiles");
	if (smiles)
		WLog_INFO(TAG, "ICE candidates: Smiles.useSmiles %s",
		          conctrl_json_string(smiles, "useSmiles"));

	WINPR_JSON_Delete(root);
}

WINPR_ATTR_NODISCARD
static BOOL conctrl_recv_candidates(rdpConctrl* conctrl, wStream* s)
{
	if (!Stream_CheckAndLogRequiredLength(TAG, s, 8))
		return FALSE;
	Stream_Seek(s, 4); /* reserved, 0 */
	const UINT16 version = Stream_Get_UINT16(s);
	const UINT16 length = Stream_Get_UINT16(s);
	if (!Stream_CheckAndLogRequiredLength(TAG, s, length))
		return FALSE;
	WLog_INFO(TAG, "ICE candidates PDU: version %" PRIu16 ", %" PRIu16 " bytes of JSON", version,
	          length);
	conctrl_log_candidates(Stream_ConstPointer(s), length);

	conctrl_free_secret(&conctrl->remote, conctrl->remoteLength);
	conctrl->remoteLength = 0;
	conctrl->remote = calloc(length + 1ull, 1);
	if (!conctrl->remote)
		return FALSE;
	Stream_Read(s, conctrl->remote, length);
	conctrl->remoteLength = length;
	return TRUE;
}

WINPR_ATTR_NODISCARD
static BOOL conctrl_recv_mt_request(rdpConctrl* conctrl, wStream* s)
{
	if (!Stream_CheckAndLogRequiredLength(TAG, s, 8 + CONCTRL_COOKIE_LENGTH))
		return FALSE;
	const UINT32 requestId = Stream_Get_UINT32(s);
	const UINT16 protocol = Stream_Get_UINT16(s);
	const UINT16 reserved = Stream_Get_UINT16(s);
	const BYTE* cookie = Stream_ConstPointer(s);
	Stream_Seek(s, CONCTRL_COOKIE_LENGTH);

	WLog_DBG(TAG, "multitransport request %" PRIu32 ", reserved %" PRIu16, requestId, reserved);
	const state_run_t rc = multitransport_client_request_ice(
	    conctrl->rdp->multitransport, requestId, protocol, cookie, conctrl->remote,
	    conctrl->remoteLength, conctrl->iceServers);
	return !state_run_failed(rc);
}

BOOL conctrl_send_mt_response(rdpConctrl* conctrl, UINT32 requestId, HRESULT hr)
{
	WINPR_ASSERT(conctrl);
	WLog_INFO(TAG, "multitransport response %" PRIu32 ": 0x%08" PRIx32, requestId, (UINT32)hr);

	BYTE pdu[12] = WINPR_C_ARRAY_INIT;
	wStream sbuffer = WINPR_C_ARRAY_INIT;
	wStream* r = Stream_StaticInit(&sbuffer, pdu, sizeof(pdu));
	Stream_Write_UINT32(r, CONCTRL_PDU_MT_RESPONSE);
	Stream_Write_UINT32(r, requestId);
	Stream_Write_INT32(r, hr);
	return conctrl_send(conctrl, pdu, sizeof(pdu));
}

BOOL conctrl_send_candidates(rdpConctrl* conctrl, const BYTE* json, size_t length)
{
	WINPR_ASSERT(conctrl);
	WINPR_ASSERT(json);
	if (length > UINT16_MAX)
		return FALSE;

	wStream* s = Stream_New(nullptr, 12 + length);
	if (!s)
		return FALSE;
	Stream_Write_UINT32(s, CONCTRL_PDU_ICE_CANDIDATES);
	Stream_Write_UINT32(s, 0); /* reserved */
	Stream_Write_UINT16(s, 1); /* version */
	Stream_Write_UINT16(s, (UINT16)length);
	Stream_Write(s, json, length);
	const BOOL rc = conctrl_send(conctrl, Stream_Buffer(s), Stream_GetPosition(s));
	memset(Stream_Buffer(s), 0, Stream_Capacity(s));
	Stream_Free(s, TRUE);
	return rc;
}

/* The host's copy of the main channel's Set Error Info PDU: once the UDP transport is up it comes
 * here, with the reason for a disconnect (an idle timeout, for one) that follows. Without it the
 * TCP close looks like a network failure and the client tries to reconnect. */
WINPR_ATTR_NODISCARD
static BOOL conctrl_recv_error_info(rdpConctrl* conctrl, wStream* s)
{
	WINPR_ASSERT(conctrl);

	if (!Stream_CheckAndLogRequiredLength(TAG, s, 4))
		return FALSE;
	const UINT32 errorInfo = Stream_Get_UINT32(s);
	WLog_INFO(TAG, "error info 0x%08" PRIx32, errorInfo);
	return rdp_set_error_info(conctrl->rdp, errorInfo);
}

/* ARC_SC_PRIVATE_PACKET ([MS-RDPBCGR] 2.2.4.2), which the main channel carries in the Save Session
 * Info PDU before the switch to UDP. Kept where an auto-reconnect looks for it, so a reconnect
 * resumes the session instead of signing in again. Its random bits are never logged. */
WINPR_ATTR_NODISCARD
static BOOL conctrl_recv_auto_reconnect_cookie(rdpConctrl* conctrl, wStream* s)
{
	WINPR_ASSERT(conctrl);
	WINPR_ASSERT(conctrl->rdp);

	if (!Stream_CheckAndLogRequiredLength(TAG, s, 28))
		return FALSE;
	const UINT32 cbLen = Stream_Get_UINT32(s);
	if (cbLen != 28)
	{
		WLog_WARN(TAG, "auto-reconnect cookie of %" PRIu32 " bytes, ignored", cbLen);
		return TRUE;
	}

	ARC_SC_PRIVATE_PACKET* cookie = freerdp_settings_get_pointer_writable(
	    conctrl->rdp->settings, FreeRDP_ServerAutoReconnectCookie);
	if (!cookie)
		return FALSE;
	cookie->cbLen = cbLen;
	cookie->version = Stream_Get_UINT32(s);
	cookie->logonId = Stream_Get_UINT32(s);
	Stream_Read(s, cookie->arcRandomBits, sizeof(cookie->arcRandomBits));
	WLog_INFO(TAG, "auto-reconnect cookie for logon id %" PRIu32 " kept", cookie->logonId);
	return TRUE;
}

WINPR_ATTR_NODISCARD
static BOOL conctrl_process(rdpConctrl* conctrl, wStream* s)
{
	const size_t length = Stream_GetRemainingLength(s);
	if (!Stream_CheckAndLogRequiredLength(TAG, s, 4))
		return FALSE;
	const UINT32 rawType = Stream_Get_UINT32(s);
	/* the host sometimes leaves the upper half of the type uninitialized */
	const UINT16 type = (UINT16)(rawType & 0xFFFF);

	switch (type)
	{
		case CONCTRL_PDU_CAPS_RESPONSE:
			WLog_INFO(TAG, "caps response, %" PRIuz " bytes", length);
			return TRUE;
		case CONCTRL_PDU_HEARTBEAT:
			if ((conctrl->heartbeats++ % 60) == 0)
				WLog_INFO(TAG, "heartbeat %" PRIu32, conctrl->heartbeats);
			return TRUE;
		case CONCTRL_PDU_SET_ERROR_INFO:
			return conctrl_recv_error_info(conctrl, s);
		case CONCTRL_PDU_AUTO_RECONNECT_COOKIE:
			return conctrl_recv_auto_reconnect_cookie(conctrl, s);
		case CONCTRL_PDU_LOGON_INFO:
			/* holds the user and domain names: not dumped */
			WLog_INFO(TAG, "logon info, %" PRIuz " bytes", length);
			return TRUE;
		case CONCTRL_PDU_ICE_CANDIDATES:
			return conctrl_recv_candidates(conctrl, s);
		case CONCTRL_PDU_MT_REQUEST:
			return conctrl_recv_mt_request(conctrl, s);
		default:
			WLog_INFO(TAG, "PDU type 0x%04" PRIx16 ", %" PRIuz " bytes", type, length);
			winpr_HexLogDump(WLog_Get(TAG), WLOG_DEBUG, Stream_Buffer(s), length);
			return TRUE;
	}
}

BOOL conctrl_recv(rdpConctrl* conctrl, wStream* s, UINT16 length)
{
	WINPR_ASSERT(conctrl);
	WINPR_ASSERT(s);

	if (!rdp_handle_optional_rdp_decryption(conctrl->rdp, s, &length, nullptr))
		return FALSE;
	if (!Stream_CheckAndLogRequiredLength(TAG, s, 8))
		return FALSE;

	const UINT32 totalLength = Stream_Get_UINT32(s);
	const UINT32 flags = Stream_Get_UINT32(s);
	const size_t chunkLength = Stream_GetRemainingLength(s);

	if (flags & CHANNEL_FLAG_FIRST)
	{
		Stream_Free(conctrl->data_in, TRUE);
		conctrl->data_in = nullptr;
		if (totalLength > CONCTRL_MAX_PDU)
		{
			WLog_WARN(TAG, "skipping a %" PRIu32 " byte PDU", totalLength);
			return Stream_SafeSeek(s, chunkLength);
		}
		conctrl->data_in = Stream_New(nullptr, totalLength);
		if (!conctrl->data_in)
			return FALSE;
		conctrl->totalLength = totalLength;
	}

	wStream* in = conctrl->data_in;
	if (!in || (Stream_GetPosition(in) + chunkLength > conctrl->totalLength))
	{
		WLog_WARN(TAG, "dropping an unexpected %" PRIuz " byte chunk", chunkLength);
		Stream_Free(conctrl->data_in, TRUE);
		conctrl->data_in = nullptr;
		return Stream_SafeSeek(s, chunkLength);
	}
	Stream_Write(in, Stream_ConstPointer(s), chunkLength);
	Stream_Seek(s, chunkLength);

	if (!(flags & CHANNEL_FLAG_LAST))
		return TRUE;

	conctrl->data_in = nullptr;
	Stream_SealLength(in);
	Stream_ResetPosition(in);
	const BOOL rc = conctrl_process(conctrl, in);
	Stream_Free(in, TRUE);
	return rc;
}
