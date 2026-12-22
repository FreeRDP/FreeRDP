/**
 * FreeRDP: A Remote Desktop Protocol Implementation
 * Connection Control ("conctrl") Static Virtual Channel, client side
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
 * "conctrl" is an undocumented static virtual channel. Microsoft's clients (Windows App,
 * Remote Desktop for Android) open it when connecting to Azure Virtual Desktop and Windows 365.
 * Over it the session host sends the multitransport (UDP) request together with its ICE
 * candidates, which RDP Shortpath for public networks needs. A client that does not open the
 * channel only gets the plain Initiate Multitransport Request on the message channel.
 *
 * The layout below was observed from the Android client; names are ours.
 *
 * Every PDU starts with a 32-bit little-endian type. In one capture the host left the upper
 * 16 bits of the type uninitialized, so only the lower 16 bits are compared.
 *
 *   0x01 caps request   (client -> host)  "CAPS", u32 version 1, u32 length 16, u16 0x18, u16 1
 *   0x02 caps response  (host -> client)  same layout
 *   0x06 heartbeat      (host -> client)  u32 type, u32 value; about once a second
 *   0x15 ICE candidates (both ways)       u32 type, u32 0, u16 version 1, u16 length, JSON
 *   0x17 MT request     (host -> client)  u32 type, u32 requestId, u16 protocol, u16 reserved,
 *                                          16-byte security cookie
 *   0x18 MT response    (client -> host)  u32 type, u32 requestId, u32 HRESULT
 *   0x03 / 0x04         (host request u32 1, client reply u32 0) after the switch to UDP:
 *                       shut the main channel down; the gateway then closes TCP
 *   0x0b set error info, 0x10 logon info, 0x12 auto-reconnect cookie (host -> client)
 *   0x07, 0x2a          seen from the host, not decoded
 *
 * The host sends its candidates and the request during the connection sequence, before
 * static channel add-ins are connected, so the core handles the channel from the Client Info
 * PDU on (libfreerdp/core/conctrl.c) and this add-in gets no data while the core has it, also
 * not once a dynamic channel carries "conctrl" (libfreerdp/core/client.c hands that to the core
 * too). Its
 * job is to put the channel into the connection (/vc:conctrl); it also sends the caps again
 * once connected, as the Android client does. The handlers below log what they receive, with
 * the ICE username and password masked, and decline a multitransport request, so the
 * connection stays on TCP.
 */

#include <freerdp/config.h>

#include <winpr/crt.h>
#include <winpr/assert.h>
#include <winpr/stream.h>
#include <winpr/json.h>
#include <winpr/print.h>

#include <freerdp/freerdp.h>
#include <freerdp/svc.h>
#include <freerdp/addin.h>
#include <freerdp/channels/log.h>

#define TAG CHANNELS_TAG("conctrl.client")

#define CONCTRL_SVC_CHANNEL_NAME "conctrl"
#define CONCTRL_COOKIE_LENGTH 16
#define CONCTRL_MAX_PDU (64 * 1024)

enum
{
	CONCTRL_PDU_CAPS_REQUEST = 0x01,
	CONCTRL_PDU_CAPS_RESPONSE = 0x02,
	CONCTRL_PDU_HEARTBEAT = 0x06,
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

typedef struct
{
	CHANNEL_DEF channelDef;
	CHANNEL_ENTRY_POINTS_FREERDP_EX channelEntryPoints;
	rdpContext* rdpcontext;
	void* InitHandle;
	DWORD OpenHandle;
	wStream* data_in;
	UINT32 heartbeats;
} conctrlPlugin;

WINPR_ATTR_NODISCARD
static UINT conctrl_send(conctrlPlugin* conctrl, const BYTE* data, size_t length)
{
	WINPR_ASSERT(conctrl);
	WINPR_ASSERT(data);

	wStream* s = Stream_New(nullptr, length);
	if (!s)
		return CHANNEL_RC_NO_MEMORY;
	Stream_Write(s, data, length);
	Stream_SealLength(s);

	/* the stream is freed by CHANNEL_EVENT_WRITE_COMPLETE / _CANCELLED */
	const UINT status = conctrl->channelEntryPoints.pVirtualChannelWriteEx(
	    conctrl->InitHandle, conctrl->OpenHandle, Stream_Buffer(s), (UINT32)Stream_Length(s), s);
	if (status != CHANNEL_RC_OK)
	{
		Stream_Free(s, TRUE);
		WLog_ERR(TAG, "VirtualChannelWriteEx failed with %s [%08" PRIX32 "]",
		         WTSErrorToString(status), status);
	}
	return status;
}

/* Overwrites the string value of "key" with '*'. The JSON is not null terminated. */
static void conctrl_mask_json_value(char* json, size_t length, const char* key)
{
	const size_t keylen = strlen(key);
	for (size_t i = 0; i + keylen + 2 <= length; i++)
	{
		if ((json[i] != '"') || (strncmp(&json[i + 1], key, keylen) != 0) ||
		    (json[i + 1 + keylen] != '"'))
			continue;

		size_t pos = i + keylen + 2;
		while ((pos < length) && (json[pos] != '"'))
		{
			if ((json[pos] != ':') && (json[pos] != ' ') && (json[pos] != '\t') &&
			    (json[pos] != '\r') && (json[pos] != '\n'))
				break;
			pos++;
		}
		if ((pos >= length) || (json[pos] != '"'))
			continue;
		for (pos++; (pos < length) && (json[pos] != '"'); pos++)
			json[pos] = '*';
	}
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

static size_t conctrl_json_string_length(WINPR_JSON* object, const char* key)
{
	WINPR_JSON* item = WINPR_JSON_GetObjectItemCaseSensitive(object, key);
	if (!item || !WINPR_JSON_IsString(item))
		return 0;
	const char* value = WINPR_JSON_GetStringValue(item);
	return value ? strlen(value) : 0;
}

static const char* conctrl_candidate_type_string(const char* type)
{
	if (strcmp(type, "0") == 0)
		return "host";
	if (strcmp(type, "1") == 0)
		return "srflx";
	if (strcmp(type, "2") == 0)
		return "prflx";
	if (strcmp(type, "3") == 0)
		return "relay";
	if (strcmp(type, "4") == 0)
		return "manual";
	return "unknown";
}

static void conctrl_log_candidates(const char* json, size_t length)
{
	WINPR_JSON* root = WINPR_JSON_ParseWithLength(json, length);
	if (!root)
	{
		WLog_WARN(TAG, "ICE candidates: the JSON does not parse");
		return;
	}

	WLog_INFO(TAG,
	          "ICE candidates: Version %s, Full %s, PacingMs %s, StunTimeoutMs %s, "
	          "StunRetryCount %s, Username %" PRIuz " chars, Password %" PRIuz " chars",
	          conctrl_json_string(root, "Version"), conctrl_json_string(root, "Full"),
	          conctrl_json_string(root, "PacingMs"), conctrl_json_string(root, "StunTimeoutMs"),
	          conctrl_json_string(root, "StunRetryCount"),
	          conctrl_json_string_length(root, "Username"),
	          conctrl_json_string_length(root, "Password"));

	WINPR_JSON* candidates = WINPR_JSON_GetObjectItemCaseSensitive(root, "Candidates");
	const char* countstr = candidates ? conctrl_json_string(candidates, "count") : "-";
	const unsigned long count = strtoul(countstr, nullptr, 10);
	WLog_INFO(TAG, "ICE candidates: count %s", countstr);

	for (unsigned long i = 0; candidates && (i < count) && (i < 64); i++)
	{
		char key[16] = WINPR_C_ARRAY_INIT;
		(void)_snprintf(key, sizeof(key), "%lu", i);
		WINPR_JSON* c = WINPR_JSON_GetObjectItemCaseSensitive(candidates, key);
		if (!c)
		{
			WLog_WARN(TAG, "ICE candidate %lu: missing", i);
			continue;
		}
		const char* type = conctrl_json_string(c, "type");
		WLog_INFO(TAG,
		          "ICE candidate %lu: %s (type %s) %s transport %s base %s nat %s server %s "
		          "addressType %s priority %s foundation %s relayStandard %s",
		          i, conctrl_candidate_type_string(type), type, conctrl_json_string(c, "transport"),
		          conctrl_json_string(c, "transportAddress"), conctrl_json_string(c, "baseAddress"),
		          conctrl_json_string(c, "natAddress"), conctrl_json_string(c, "serverAddress"),
		          conctrl_json_string(c, "addressType"), conctrl_json_string(c, "priority"),
		          conctrl_json_string(c, "foundation"), conctrl_json_string(c, "relayStandard"));
	}

	WINPR_JSON_Delete(root);
}

WINPR_ATTR_NODISCARD
static UINT conctrl_recv_candidates(WINPR_ATTR_UNUSED conctrlPlugin* conctrl, wStream* s)
{
	if (!Stream_CheckAndLogRequiredLength(TAG, s, 8))
		return ERROR_INVALID_DATA;

	const UINT32 reserved = Stream_Get_UINT32(s);
	const UINT16 version = Stream_Get_UINT16(s);
	const UINT16 length = Stream_Get_UINT16(s);
	WLog_INFO(TAG,
	          "ICE candidates PDU: reserved %" PRIu32 ", version %" PRIu16 ", %" PRIu16
	          " bytes of JSON",
	          reserved, version, length);

	if (!Stream_CheckAndLogRequiredLength(TAG, s, length))
		return ERROR_INVALID_DATA;

	const char* json = Stream_ConstPointer(s);
	conctrl_log_candidates(json, length);

	wLog* log = WLog_Get(TAG);
	if (WLog_IsLevelActive(log, WLOG_DEBUG))
	{
		char* copy = calloc(length + 1ull, sizeof(char));
		if (copy)
		{
			memcpy(copy, json, length);
			conctrl_mask_json_value(copy, length, "Username");
			conctrl_mask_json_value(copy, length, "Password");
			WLog_Print(log, WLOG_DEBUG, "ICE candidates JSON (credentials masked): %s", copy);
			free(copy);
		}
	}

	Stream_Seek(s, length);
	return CHANNEL_RC_OK;
}

WINPR_ATTR_NODISCARD
static UINT conctrl_send_mt_response(conctrlPlugin* conctrl, UINT32 requestId, HRESULT hr)
{
	BYTE pdu[12] = WINPR_C_ARRAY_INIT;
	wStream sbuffer = WINPR_C_ARRAY_INIT;
	wStream* s = Stream_StaticInit(&sbuffer, pdu, sizeof(pdu));
	Stream_Write_UINT32(s, CONCTRL_PDU_MT_RESPONSE);
	Stream_Write_UINT32(s, requestId);
	Stream_Write_INT32(s, hr);
	return conctrl_send(conctrl, pdu, sizeof(pdu));
}

WINPR_ATTR_NODISCARD
static UINT conctrl_recv_mt_request(conctrlPlugin* conctrl, wStream* s)
{
	if (!Stream_CheckAndLogRequiredLength(TAG, s, 8 + CONCTRL_COOKIE_LENGTH))
		return ERROR_INVALID_DATA;

	const UINT32 requestId = Stream_Get_UINT32(s);
	const UINT16 protocol = Stream_Get_UINT16(s);
	const UINT16 reserved = Stream_Get_UINT16(s);
	Stream_Seek(s, CONCTRL_COOKIE_LENGTH);

	const char* name = "unknown";
	if (protocol == 0x01)
		name = "UDP reliable";
	else if (protocol == 0x04)
		name = "UDP lossy";

	WLog_INFO(TAG,
	          "multitransport request %" PRIu32 ": protocol 0x%04" PRIx16 " (%s), reserved %" PRIu16
	          ", %" PRIuz " more bytes; declining, ICE is not implemented",
	          requestId, protocol, name, reserved, Stream_GetRemainingLength(s));
	return conctrl_send_mt_response(conctrl, requestId, E_ABORT);
}

WINPR_ATTR_NODISCARD
static UINT conctrl_process(conctrlPlugin* conctrl, wStream* s)
{
	WINPR_ASSERT(conctrl);

	const size_t length = Stream_GetRemainingLength(s);
	if (!Stream_CheckAndLogRequiredLength(TAG, s, 4))
		return ERROR_INVALID_DATA;

	const UINT32 rawType = Stream_Get_UINT32(s);
	const UINT16 type = (UINT16)(rawType & 0xFFFF);
	wLog* log = WLog_Get(TAG);

	switch (type)
	{
		case CONCTRL_PDU_CAPS_RESPONSE:
			WLog_INFO(TAG, "caps response, %" PRIuz " bytes", length);
			winpr_HexLogDump(log, WLOG_INFO, Stream_Buffer(s), length);
			return CHANNEL_RC_OK;

		case CONCTRL_PDU_HEARTBEAT:
			if (conctrl->heartbeats++ == 0)
			{
				WLog_INFO(TAG, "first heartbeat, %" PRIuz " bytes (further ones at TRACE)", length);
				winpr_HexLogDump(log, WLOG_INFO, Stream_Buffer(s), length);
			}
			else
				winpr_HexLogDump(log, WLOG_TRACE, Stream_Buffer(s), length);
			return CHANNEL_RC_OK;

		case CONCTRL_PDU_ICE_CANDIDATES:
			if (rawType != type)
				WLog_DBG(TAG, "PDU type field 0x%08" PRIx32, rawType);
			return conctrl_recv_candidates(conctrl, s);

		case CONCTRL_PDU_MT_REQUEST:
			return conctrl_recv_mt_request(conctrl, s);

		case CONCTRL_PDU_LOGON_INFO:
		case CONCTRL_PDU_AUTO_RECONNECT_COOKIE:
			/* the user name, the reconnect cookie's random bits: never dumped */
			WLog_INFO(TAG, "PDU type 0x%04" PRIx16 ", %" PRIuz " bytes", type, length);
			return CHANNEL_RC_OK;

		default:
			WLog_INFO(TAG, "PDU type 0x%04" PRIx16 " (0x%08" PRIx32 "), %" PRIuz " bytes", type,
			          rawType, length);
			winpr_HexLogDump(log, WLOG_TRACE, Stream_Buffer(s), length);
			return CHANNEL_RC_OK;
	}
}

WINPR_ATTR_NODISCARD
static UINT conctrl_event_data_received(conctrlPlugin* conctrl, const void* pData,
                                        UINT32 dataLength, UINT32 totalLength, UINT32 dataFlags)
{
	WINPR_ASSERT(conctrl);

	if ((dataFlags & CHANNEL_FLAG_SUSPEND) || (dataFlags & CHANNEL_FLAG_RESUME))
		return CHANNEL_RC_OK;

	if (dataFlags & CHANNEL_FLAG_FIRST)
	{
		Stream_Free(conctrl->data_in, TRUE);
		conctrl->data_in = nullptr;
		if ((totalLength == 0) || (totalLength > CONCTRL_MAX_PDU))
		{
			WLog_WARN(TAG, "skipping a %" PRIu32 " byte PDU", totalLength);
			return CHANNEL_RC_OK;
		}
		conctrl->data_in = Stream_New(nullptr, totalLength);
		if (!conctrl->data_in)
			return CHANNEL_RC_NO_MEMORY;
	}

	wStream* data_in = conctrl->data_in;
	if (!data_in)
		return CHANNEL_RC_OK; /* the rest of a skipped PDU */

	if (!Stream_EnsureRemainingCapacity(data_in, dataLength))
		return CHANNEL_RC_NO_MEMORY;
	Stream_Write(data_in, pData, dataLength);

	if (Stream_GetPosition(data_in) > totalLength)
		return ERROR_INVALID_DATA;

	if (!(dataFlags & CHANNEL_FLAG_LAST))
		return CHANNEL_RC_OK;

	conctrl->data_in = nullptr;
	Stream_SealLength(data_in);
	Stream_ResetPosition(data_in);
	const UINT rc = conctrl_process(conctrl, data_in);
	Stream_Free(data_in, TRUE);
	return rc;
}

static VOID VCAPITYPE conctrl_open_event_ex(LPVOID lpUserParam, DWORD openHandle, UINT event,
                                            LPVOID pData, UINT32 dataLength, UINT32 totalLength,
                                            UINT32 dataFlags)
{
	UINT error = CHANNEL_RC_OK;
	conctrlPlugin* conctrl = lpUserParam;

	switch (event)
	{
		case CHANNEL_EVENT_DATA_RECEIVED:
			if (!conctrl || (conctrl->OpenHandle != openHandle))
			{
				WLog_ERR(TAG, "error no match");
				return;
			}
			error = conctrl_event_data_received(conctrl, pData, dataLength, totalLength, dataFlags);
			if (error)
				WLog_ERR(TAG, "processing received data failed with error %" PRIu32, error);
			break;

		case CHANNEL_EVENT_WRITE_CANCELLED:
		case CHANNEL_EVENT_WRITE_COMPLETE:
			Stream_Free((wStream*)pData, TRUE);
			break;

		default:
			break;
	}

	/* A protocol error here is ours, not the session's: log it and keep the connection. */
	WINPR_UNUSED(error);
}

WINPR_ATTR_NODISCARD
static UINT conctrl_event_connected(conctrlPlugin* conctrl)
{
	WINPR_ASSERT(conctrl);

	const UINT rc = conctrl->channelEntryPoints.pVirtualChannelOpenEx(
	    conctrl->InitHandle, &conctrl->OpenHandle, conctrl->channelDef.name, conctrl_open_event_ex);
	if (rc != CHANNEL_RC_OK)
	{
		WLog_ERR(TAG, "VirtualChannelOpenEx failed with %s [%08" PRIX32 "]", WTSErrorToString(rc),
		         rc);
		return rc;
	}

	WLog_INFO(TAG, "channel open, sending caps request");
	return conctrl_send(conctrl, conctrl_caps_request, sizeof(conctrl_caps_request));
}

WINPR_ATTR_NODISCARD
static UINT conctrl_event_disconnected(conctrlPlugin* conctrl)
{
	WINPR_ASSERT(conctrl);
	if (conctrl->OpenHandle == 0)
		return CHANNEL_RC_OK;

	const UINT rc = conctrl->channelEntryPoints.pVirtualChannelCloseEx(conctrl->InitHandle,
	                                                                   conctrl->OpenHandle);
	if (rc != CHANNEL_RC_OK)
		WLog_ERR(TAG, "VirtualChannelCloseEx failed with %s [%08" PRIX32 "]", WTSErrorToString(rc),
		         rc);

	conctrl->OpenHandle = 0;
	Stream_Free(conctrl->data_in, TRUE);
	conctrl->data_in = nullptr;
	if (conctrl->heartbeats > 0)
		WLog_INFO(TAG, "%" PRIu32 " heartbeats received", conctrl->heartbeats);
	conctrl->heartbeats = 0;
	return rc;
}

static VOID VCAPITYPE conctrl_init_event_ex(LPVOID lpUserParam, LPVOID pInitHandle, UINT event,
                                            WINPR_ATTR_UNUSED LPVOID pData,
                                            WINPR_ATTR_UNUSED UINT dataLength)
{
	conctrlPlugin* conctrl = lpUserParam;
	if (!conctrl || (conctrl->InitHandle != pInitHandle))
	{
		WLog_ERR(TAG, "error no match");
		return;
	}

	UINT error = CHANNEL_RC_OK;
	switch (event)
	{
		case CHANNEL_EVENT_CONNECTED:
			error = conctrl_event_connected(conctrl);
			break;

		case CHANNEL_EVENT_DISCONNECTED:
			error = conctrl_event_disconnected(conctrl);
			break;

		case CHANNEL_EVENT_TERMINATED:
			Stream_Free(conctrl->data_in, TRUE);
			free(conctrl);
			return;

		default:
			break;
	}

	if (error && conctrl->rdpcontext)
		setChannelError(conctrl->rdpcontext, error, "conctrl_init_event_ex reported an error");
}

/* conctrl is always built-in */
#define VirtualChannelEntryEx conctrl_VirtualChannelEntryEx

FREERDP_ENTRY_POINT(BOOL VCAPITYPE VirtualChannelEntryEx(PCHANNEL_ENTRY_POINTS_EX pEntryPoints,
                                                         PVOID pInitHandle))
{
	CHANNEL_ENTRY_POINTS_FREERDP_EX* pEntryPointsEx =
	    (CHANNEL_ENTRY_POINTS_FREERDP_EX*)pEntryPoints;
	WINPR_ASSERT(pEntryPointsEx);

	conctrlPlugin* conctrl = calloc(1, sizeof(conctrlPlugin));
	if (!conctrl)
		return FALSE;

	/* The Android client registers 0x40800000: ENCRYPT_RDP | COMPRESS_RDP. */
	conctrl->channelDef.options =
	    CHANNEL_OPTION_INITIALIZED | CHANNEL_OPTION_ENCRYPT_RDP | CHANNEL_OPTION_COMPRESS_RDP;
	(void)sprintf_s(conctrl->channelDef.name, ARRAYSIZE(conctrl->channelDef.name),
	                CONCTRL_SVC_CHANNEL_NAME);

	if ((pEntryPointsEx->cbSize >= sizeof(CHANNEL_ENTRY_POINTS_FREERDP_EX)) &&
	    (pEntryPointsEx->MagicNumber == FREERDP_CHANNEL_MAGIC_NUMBER))
		conctrl->rdpcontext = pEntryPointsEx->context;

	CopyMemory(&conctrl->channelEntryPoints, pEntryPoints, sizeof(CHANNEL_ENTRY_POINTS_FREERDP_EX));
	conctrl->InitHandle = pInitHandle;

	const UINT rc = conctrl->channelEntryPoints.pVirtualChannelInitEx(
	    conctrl, nullptr, pInitHandle, &conctrl->channelDef, 1, VIRTUAL_CHANNEL_VERSION_WIN2000,
	    conctrl_init_event_ex);
	if (rc != CHANNEL_RC_OK)
	{
		WLog_ERR(TAG, "VirtualChannelInitEx failed with %s [%08" PRIX32 "]", WTSErrorToString(rc),
		         rc);
		free(conctrl);
		return FALSE;
	}

	return TRUE;
}
