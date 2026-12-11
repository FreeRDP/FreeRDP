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
 * value 1 (written by gcc.c when "conctrl" is in the channel list), the host sends the
 * Initiate Multitransport Request with its ICE candidates on the "conctrl" static channel
 * instead of the message channel. Microsoft's clients do this.
 *
 * Static channel add-ins are only connected after the connection sequence, which is too late,
 * so the core handles the channel: it sends the caps right after the Client Info PDU and from
 * then on reads every "conctrl" PDU itself, in every connection state. The conctrl add-in
 * (channels/conctrl, loaded with /vc:conctrl) only puts the channel into the connection.
 * PDU layout: see channels/conctrl/client/conctrl_main.c.
 *
 * The request (0x17) goes to multitransport_client_request_ice() with the host's candidates
 * (0x15, which comes first) and the gateway's TURN servers (iceServersConfig, from arm.c). The
 * tunnel thread runs ICE (ice.c), our candidates go back as 0x15, and the response as 0x18 once
 * the tunnel is up or has failed.
 *
 * Right after the request the host opens dynamic channels for the main channel's work: Core
 * Input ([MS-RDPECI]) for keyboard and mouse, Mouse Cursor ([MS-RDPEMSC]) for the pointer, and
 * one named "conctrl" that carries this channel ([MS-RDPEDYC] 3.1.5.4). Soft-Sync moves them to
 * the tunnel. About 10 s later the host asks to shut the main channel down (0x03). Answered
 * (0x04), the gateway closes the TCP connection and the session runs on UDP alone, as with
 * Windows App; rdp_check_fds() then lets the connection go (transport_release). It is answered
 * only when everything the session needs runs on the tunnel, see conctrl_main_channel_blocker();
 * otherwise, or with /vc:conctrl,keep-tcp, the request stays unanswered and TCP stays open.
 */

#include <freerdp/config.h>

#include <winpr/assert.h>
#include <winpr/json.h>
#include <winpr/print.h>

#include <freerdp/log.h>
#include <freerdp/svc.h>
#include <freerdp/input.h>
#include <freerdp/pointer.h>
#include <freerdp/settings.h>

#include "rdp.h"
#include "mcs.h"
#include "channels.h"
#include "client.h"
#include "connection.h"
#include "multitransport.h"
#include "conctrl.h"

#define TAG FREERDP_TAG("core.conctrl")

#define CONCTRL_CHANNEL_NAME "conctrl"
#define CONCTRL_COOKIE_LENGTH 16
#define CONCTRL_MAX_PDU ((size_t)64 * 1024)

enum
{
	CONCTRL_PDU_CAPS_RESPONSE = 0x02,
	CONCTRL_PDU_SHUTDOWN_MAIN_CHANNEL = 0x03,
	CONCTRL_PDU_SHUTDOWN_MAIN_CHANNEL_RESPONSE = 0x04,
	CONCTRL_PDU_HEARTBEAT = 0x06,
	CONCTRL_PDU_DISCONNECT_ULTIMATUM = 0x07,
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

/* A message being put together from its chunks ([MS-RDPBCGR] 2.2.6.1) */
typedef struct
{
	wStream* in;
	size_t totalLength;
} conctrlReassembly;

struct rdp_conctrl
{
	rdpRdp* rdp;
	UINT16 channelId;
	BOOL started;
	UINT32 heartbeats;
	/* The PDUs come on the static channel, read on the connection's thread, or on the dynamic
	 * channel that carries it, read on drdynvc's thread. Every message is handled on the
	 * connection's thread: those from the dynamic channel are handed over (rdp_defer). */
	conctrlReassembly tcp;
	conctrlReassembly bridged; /* under lock */

	char* iceServers; /* the gateway's iceServersConfig JSON, holds TURN credentials */
	char* remote;     /* the host's last candidate JSON */
	size_t remoteLength;

	/* we answered the host's request to shut the main channel down */
	BOOL mainChannelShutDown;
	CRITICAL_SECTION lock;
};

/* conctrl messages hold ICE passwords, the user name and the auto-reconnect cookie */
static void conctrl_wipe_stream(wStream* s)
{
	if (!s)
		return;
	memset(Stream_Buffer(s), 0, Stream_Capacity(s));
	Stream_Free(s, TRUE);
}

static void conctrl_reassembly_reset(conctrlReassembly* r)
{
	WINPR_ASSERT(r);
	conctrl_wipe_stream(r->in);
	r->in = nullptr;
	r->totalLength = 0;
}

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
	if (!InitializeCriticalSectionAndSpinCount(&conctrl->lock, 4000))
	{
		free(conctrl);
		return nullptr;
	}
	conctrl->rdp = rdp;
	return conctrl;
}

void conctrl_reset(rdpConctrl* conctrl)
{
	if (!conctrl)
		return;
	EnterCriticalSection(&conctrl->lock);
	conctrl_reassembly_reset(&conctrl->tcp);
	conctrl_reassembly_reset(&conctrl->bridged);
	conctrl->channelId = 0;
	conctrl->started = FALSE;
	conctrl->heartbeats = 0;
	conctrl->mainChannelShutDown = FALSE;
	conctrl_free_secret(&conctrl->remote, conctrl->remoteLength);
	conctrl->remoteLength = 0;
	LeaveCriticalSection(&conctrl->lock);
}

void conctrl_free(rdpConctrl* conctrl)
{
	if (!conctrl)
		return;
	conctrl_reset(conctrl);
	if (conctrl->iceServers)
		conctrl_free_secret(&conctrl->iceServers, strlen(conctrl->iceServers));
	DeleteCriticalSection(&conctrl->lock);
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

/* On the dynamic channel that carries "conctrl" once there is one ([MS-RDPEDYC] 3.1.5.4.2: the
 * host then reads it there), else on the static channel. */
WINPR_ATTR_NODISCARD
static BOOL conctrl_send(rdpConctrl* conctrl, const BYTE* data, size_t length)
{
	WINPR_ASSERT(conctrl);
	WINPR_ASSERT(conctrl->rdp);

	BOOL sent = FALSE;
	const BOOL rc = freerdp_channels_send_bridged(conctrl->rdp->context->channels,
	                                              CONCTRL_CHANNEL_NAME, data, length, &sent);
	if (sent)
		return rc;
	return freerdp_channel_send(conctrl->rdp, conctrl->channelId, data, length);
}

BOOL conctrl_bridged(const rdpConctrl* conctrl)
{
	if (!conctrl || !conctrl->rdp || !conctrl->rdp->context)
		return FALSE;
	return freerdp_channels_is_bridged(conctrl->rdp->context->channels, CONCTRL_CHANNEL_NAME);
}

BOOL conctrl_wanted(const rdpConctrl* conctrl)
{
	return conctrl && (conctrl_find_channel(conctrl->rdp) != 0);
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
	if (conctrl->channelId == 0)
		return FALSE;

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

/* The main channel's Disconnect Provider Ultimatum ([MS-RDPBCGR] 2.2.2.3), as conctrl carries it
 * once the session runs on UDP: a u32 MCS reason, 1 (provider-initiated) after an idle limit.
 * Windows App ends the connection at once ("Received disconnect provider request"); without
 * this the host just goes silent and the session only ends on the RDP-UDP timeout, 22 s later.
 * The reason for the user came before it, in Set Error Info (0x0b), and is kept. */
WINPR_ATTR_NODISCARD
static BOOL conctrl_recv_disconnect_ultimatum(rdpConctrl* conctrl, wStream* s)
{
	WINPR_ASSERT(conctrl);

	if (!Stream_CheckAndLogRequiredLength(TAG, s, 4))
		return FALSE;
	const UINT32 reason = Stream_Get_UINT32(s);
	WLog_INFO(TAG, "the host ends the session (Disconnect Provider Ultimatum, reason %" PRIu32 ")",
	          reason);
	/* the MCS reasons are 0 to 4; anything else is taken as the host's own decision */
	const int mcsReason = (reason <= Disconnect_Ultimatum_channel_purged)
	                          ? (int)reason
	                          : Disconnect_Ultimatum_provider_initiated;
	return rdp_recv_disconnect_ultimatum(conctrl->rdp, mcsReason);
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

/* Whether the keep-tcp option was given: /vc:conctrl,keep-tcp */
WINPR_ATTR_NODISCARD
static BOOL conctrl_keep_tcp(rdpConctrl* conctrl)
{
	WINPR_ASSERT(conctrl);
	WINPR_ASSERT(conctrl->rdp);

	const ADDIN_ARGV* args =
	    freerdp_static_channel_collection_find(conctrl->rdp->settings, CONCTRL_CHANNEL_NAME);
	for (int i = 1; args && (i < args->argc); i++)
	{
		if (args->argv[i] && (_stricmp(args->argv[i], "keep-tcp") == 0))
			return TRUE;
	}
	return FALSE;
}

/* What would stop working without the main channel, or nullptr if nothing. */
WINPR_ATTR_NODISCARD
static const char* conctrl_main_channel_blocker(rdpConctrl* conctrl)
{
	WINPR_ASSERT(conctrl);
	rdpRdp* rdp = conctrl->rdp;
	WINPR_ASSERT(rdp);

	if (conctrl_keep_tcp(conctrl))
		return "kept by the keep-tcp option";
	if (!multitransport_tunnel_ready(rdp->multitransport))
		return "the UDP tunnel is not up";
	if (!conctrl_bridged(conctrl))
		return "conctrl is not carried on a dynamic channel (needs /multitransport:udp-preferred)";
	if (!freerdp_settings_get_bool(rdp->settings, FreeRDP_FastPathInput))
		return "fast-path input is off, keyboard and mouse would not use Core Input";
	if (!freerdp_input_has_channel(rdp->context))
		return "no Core Input channel, keyboard and mouse would stop";
	if (!freerdp_pointer_has_channel(rdp->context))
		return "no Mouse Cursor channel, the pointer would stop changing";
	return nullptr;
}

/* The host asks to shut the main channel down: 03 00 00 00 01 00 00 00. Windows App answers
 * 04 00 00 00 00 00 00 00 at once, and the gateway then closes the TCP connection. */
WINPR_ATTR_NODISCARD
static BOOL conctrl_recv_shutdown_main_channel(rdpConctrl* conctrl, wStream* s)
{
	WINPR_ASSERT(conctrl);

	UINT32 value = 0;
	if (Stream_GetRemainingLength(s) >= 4)
		value = Stream_Get_UINT32(s);

	if (conctrl_main_channel_shut_down(conctrl))
		return TRUE;

	const char* blocker = conctrl_main_channel_blocker(conctrl);
	if (blocker)
	{
		WLog_INFO(TAG,
		          "the host asks to shut the main channel down (%" PRIu32 "), TCP stays open: %s",
		          value, blocker);
		return TRUE;
	}

	static const BYTE response[] = { 0x04, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00 };
	/* set first: the gateway may close TCP before the send returns */
	EnterCriticalSection(&conctrl->lock);
	conctrl->mainChannelShutDown = TRUE;
	LeaveCriticalSection(&conctrl->lock);
	transport_set_close_expected(conctrl->rdp->transport, TRUE);
	if (!conctrl_send(conctrl, response, sizeof(response)))
	{
		transport_set_close_expected(conctrl->rdp->transport, FALSE);
		EnterCriticalSection(&conctrl->lock);
		conctrl->mainChannelShutDown = FALSE;
		LeaveCriticalSection(&conctrl->lock);
		return FALSE;
	}
	WLog_INFO(TAG,
	          "the host asks to shut the main channel down (%" PRIu32 "): agreed, "
	          "the gateway closes TCP next",
	          value);
	return TRUE;
}

BOOL conctrl_main_channel_shut_down(rdpConctrl* conctrl)
{
	if (!conctrl)
		return FALSE;
	EnterCriticalSection(&conctrl->lock);
	const BOOL rc = conctrl->mainChannelShutDown;
	LeaveCriticalSection(&conctrl->lock);
	return rc;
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
		case CONCTRL_PDU_SHUTDOWN_MAIN_CHANNEL:
			return conctrl_recv_shutdown_main_channel(conctrl, s);
		case CONCTRL_PDU_HEARTBEAT:
			if ((conctrl->heartbeats++ % 60) == 0)
				WLog_INFO(TAG, "heartbeat %" PRIu32, conctrl->heartbeats);
			return TRUE;
		case CONCTRL_PDU_SET_ERROR_INFO:
			return conctrl_recv_error_info(conctrl, s);
		case CONCTRL_PDU_DISCONNECT_ULTIMATUM:
			return conctrl_recv_disconnect_ultimatum(conctrl, s);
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

/* Adds a chunk. A complete message is returned in complete, for the caller to handle and free.
 * FALSE only when out of memory: what does not fit is dropped and logged. */
WINPR_ATTR_NODISCARD
static BOOL conctrl_reassemble(conctrlReassembly* r, const BYTE* data, size_t chunkLength,
                               UINT32 flags, size_t totalLength, wStream** complete)
{
	WINPR_ASSERT(r);
	WINPR_ASSERT(data || (chunkLength == 0));
	WINPR_ASSERT(complete);

	*complete = nullptr;
	if (flags & CHANNEL_FLAG_FIRST)
	{
		conctrl_reassembly_reset(r);
		if ((totalLength == 0) || (totalLength > CONCTRL_MAX_PDU))
		{
			WLog_WARN(TAG, "skipping a %" PRIuz " byte PDU", totalLength);
			return TRUE;
		}
		r->in = Stream_New(nullptr, totalLength);
		if (!r->in)
			return FALSE;
		r->totalLength = totalLength;
	}

	wStream* in = r->in;
	if (!in || (Stream_GetPosition(in) + chunkLength > r->totalLength))
	{
		WLog_WARN(TAG, "dropping an unexpected %" PRIuz " byte chunk", chunkLength);
		conctrl_reassembly_reset(r);
		return TRUE;
	}
	Stream_Write(in, data, chunkLength);

	if (!(flags & CHANNEL_FLAG_LAST))
		return TRUE;

	r->in = nullptr;
	r->totalLength = 0;
	Stream_SealLength(in);
	Stream_ResetPosition(in);
	*complete = in;
	return TRUE;
}

/* A PDU that cannot be read is logged and skipped, as the host's other channels' are: it is no
 * reason to end the session. */
static void conctrl_handle(rdpConctrl* conctrl, wStream* s)
{
	WINPR_ASSERT(conctrl);
	WINPR_ASSERT(s);
	if (!conctrl_process(conctrl, s))
		WLog_WARN(TAG, "a %" PRIuz " byte PDU could not be handled, skipped", Stream_Length(s));
	conctrl_wipe_stream(s);
}

BOOL conctrl_recv(rdpConctrl* conctrl, wStream* s, UINT16 length)
{
	WINPR_ASSERT(conctrl);
	WINPR_ASSERT(s);

	if (!rdp_handle_optional_rdp_decryption(conctrl->rdp, s, &length, nullptr))
		return FALSE;
	if (Stream_GetRemainingLength(s) < 8)
	{
		WLog_WARN(TAG, "a %" PRIuz " byte chunk without a channel PDU header, skipped",
		          Stream_GetRemainingLength(s));
		Stream_Seek(s, Stream_GetRemainingLength(s));
		return TRUE;
	}

	const UINT32 totalLength = Stream_Get_UINT32(s);
	const UINT32 flags = Stream_Get_UINT32(s);
	const size_t chunkLength = Stream_GetRemainingLength(s);

	wStream* complete = nullptr;
	const BOOL rc = conctrl_reassemble(&conctrl->tcp, Stream_ConstPointer(s), chunkLength, flags,
	                                   totalLength, &complete);
	Stream_Seek(s, chunkLength);
	if (complete)
		conctrl_handle(conctrl, complete);
	return rc;
}

WINPR_ATTR_NODISCARD
static BOOL conctrl_deferred(rdpRdp* rdp, WINPR_ATTR_UNUSED BYTE type, wStream* s)
{
	WINPR_ASSERT(rdp);
	if (!conctrl_process(rdp->conctrl, s))
		WLog_WARN(TAG, "a %" PRIuz " byte PDU could not be handled, skipped", Stream_Length(s));
	return TRUE;
}

BOOL conctrl_recv_bridged(rdpConctrl* conctrl, const BYTE* data, size_t chunkLength, UINT32 flags,
                          size_t totalLength)
{
	WINPR_ASSERT(conctrl);

	wStream* complete = nullptr;
	EnterCriticalSection(&conctrl->lock);
	const BOOL rc =
	    conctrl_reassemble(&conctrl->bridged, data, chunkLength, flags, totalLength, &complete);
	LeaveCriticalSection(&conctrl->lock);

	if (!complete)
		return rc;
	/* rdp_defer takes complete over, also on failure */
	return rdp_defer(conctrl->rdp, conctrl_deferred, 0, complete);
}
