/*
 * FreeRDP: A Remote Desktop Protocol Implementation
 * libFuzzer harness for GCC conference create user data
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

#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include <winpr/stream.h>
#include <winpr/wlog.h>

#include <freerdp/freerdp.h>
#include <freerdp/settings.h>

#include "../gcc.h"
#include "../mcs.h"

#define FUZZ_GCC_MAX_PAYLOAD (UINT16_MAX - 4u)

static const uint16_t fuzz_client_block_types[] = { CS_CORE,       CS_SECURITY, CS_NET,
	                                                CS_CLUSTER,    CS_MONITOR,  CS_MCS_MSGCHANNEL,
	                                                CS_MONITOR_EX, CS_UNUSED1,  CS_MULTITRANSPORT };

static const uint16_t fuzz_server_block_types[] = { SC_CORE, SC_SECURITY, SC_NET, SC_MCS_MSGCHANNEL,
	                                                SC_MULTITRANSPORT };

static void fuzz_mcs_free(rdpMcs* mcs)
{
	if (!mcs)
		return;

	rdpContext* context = mcs->context;
	mcs_free(mcs);

	if (context)
	{
		freerdp_settings_free(context->settings);
		free(context);
	}
}

static rdpSettings* fuzz_settings_template(BOOL serverMode)
{
	static rdpSettings* clientTemplate = nullptr;
	static rdpSettings* serverTemplate = nullptr;
	rdpSettings** settingsTemplate = serverMode ? &serverTemplate : &clientTemplate;

	/* Creating default settings costs several milliseconds with sanitizers
	 * enabled, which throttles this harness to a few dozen executions per
	 * second. Keep one process-lifetime template per mode and clone it instead.
	 * The templates remain reachable until process exit and are therefore not
	 * reported as leaks. */
	if (!*settingsTemplate)
	{
		const DWORD flags = serverMode ? FREERDP_SETTINGS_SERVER_MODE : 0;
		*settingsTemplate = freerdp_settings_new(flags);
	}

	return *settingsTemplate;
}

static rdpMcs* fuzz_mcs_new(BOOL serverMode)
{
	rdpSettings* settingsTemplate = fuzz_settings_template(serverMode);
	rdpSettings* settings = settingsTemplate ? freerdp_settings_clone(settingsTemplate) : nullptr;
	rdpContext* context = calloc(1, sizeof(rdpContext));

	if (!settings || !context)
	{
		freerdp_settings_free(settings);
		free(context);
		return nullptr;
	}

	context->settings = settings;
	rdpMcs* mcs = mcs_new(context);
	if (!mcs)
	{
		freerdp_settings_free(settings);
		free(context);
		return nullptr;
	}

	return mcs;
}

static size_t fuzz_client_minimum_payload(uint16_t type)
{
	switch (type)
	{
		case CS_CORE:
			return 128;
		case CS_SECURITY:
		case CS_CLUSTER:
		case CS_MONITOR:
			return 8;
		case CS_NET:
		case CS_MCS_MSGCHANNEL:
		case CS_MULTITRANSPORT:
			return 4;
		case CS_MONITOR_EX:
			return 12;
		case CS_UNUSED1:
			return 2;
		default:
			return 0;
	}
}

static size_t fuzz_server_minimum_payload(uint16_t type)
{
	switch (type)
	{
		case SC_CORE:
		case SC_NET:
		case SC_MULTITRANSPORT:
			return 4;
		case SC_SECURITY:
			return 8;
		case SC_MCS_MSGCHANNEL:
			return 2;
		default:
			return 0;
	}
}

static void fuzz_parse_user_data(wStream* userData, BOOL clientToServer)
{
	wStream input = WINPR_C_ARRAY_INIT;
	wStream* gcc = nullptr;
	rdpMcs* mcs = nullptr;

	if (!userData || (Stream_GetPosition(userData) > UINT16_MAX - 14u))
		return;

	mcs = fuzz_mcs_new(clientToServer);
	if (!mcs)
		return;

	gcc = Stream_New(nullptr, Stream_GetPosition(userData) + 128u);
	if (!gcc)
		goto out;

	if (clientToServer)
	{
		if (!gcc_write_conference_create_request(gcc, userData))
			goto out;
	}
	else
	{
		if (!gcc_write_conference_create_response(gcc, userData))
			goto out;
	}

	Stream_StaticConstInit(&input, Stream_Buffer(gcc), Stream_GetPosition(gcc));
	if (clientToServer)
		(void)gcc_read_conference_create_request(&input, mcs);
	else
		(void)gcc_read_conference_create_response(&input, mcs);

out:
	Stream_Free(gcc, TRUE);
	fuzz_mcs_free(mcs);
}

static void fuzz_parse_raw_user_data(const uint8_t* data, size_t size, BOOL clientToServer)
{
	if (size > UINT16_MAX - 14u)
		return;

	wStream* userData = Stream_New(nullptr, size ? size : 1u);
	if (!userData)
		return;

	Stream_Write(userData, data, size);
	fuzz_parse_user_data(userData, clientToServer);
	Stream_Free(userData, TRUE);
}

static void fuzz_parse_single_block(const uint8_t* data, size_t size, BOOL clientToServer)
{
	const uint16_t* types = clientToServer ? fuzz_client_block_types : fuzz_server_block_types;
	const size_t typeCount =
	    clientToServer ? ARRAYSIZE(fuzz_client_block_types) : ARRAYSIZE(fuzz_server_block_types);
	const uint16_t type = types[data[0] % typeCount];
	const size_t minimum =
	    clientToServer ? fuzz_client_minimum_payload(type) : fuzz_server_minimum_payload(type);
	size_t payloadSize = size - 1u;
	size_t copySize = payloadSize;
	uint8_t* payload = nullptr;
	wStream* userData = nullptr;

	if (payloadSize > FUZZ_GCC_MAX_PAYLOAD)
		payloadSize = FUZZ_GCC_MAX_PAYLOAD;
	if (copySize > payloadSize)
		copySize = payloadSize;
	if (payloadSize < minimum)
		payloadSize = minimum;
	if (copySize > payloadSize)
		copySize = payloadSize;

	payload = calloc(payloadSize ? payloadSize : 1u, 1u);
	if (!payload)
		return;
	memcpy(payload, data + 1u, copySize);

	userData = Stream_New(nullptr, payloadSize + 4u);
	if (userData)
	{
		Stream_Write_UINT16(userData, type);
		Stream_Write_UINT16(userData, (uint16_t)(payloadSize + 4u));
		Stream_Write(userData, payload, payloadSize);
		fuzz_parse_user_data(userData, clientToServer);
		Stream_Free(userData, TRUE);
	}

	free(payload);
}

int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size)
{
	static BOOL loggingInitialized = FALSE;

	if (!loggingInitialized)
	{
		(void)WLog_SetLogLevel(WLog_GetRoot(), WLOG_OFF);
		loggingInitialized = TRUE;
	}

	if ((size == 0) || (size > FUZZ_GCC_MAX_PAYLOAD + 1u))
		return 0;

	/* Interpret the input as a concatenation of GCC user-data blocks. */
	fuzz_parse_raw_user_data(data, size, TRUE);
	fuzz_parse_raw_user_data(data, size, FALSE);

	/* Also frame the input as one syntactically valid block. The first byte
	 * selects the block type and the rest is the attacker-controlled payload,
	 * zero-padded to the fixed minimum of small block types. This reaches the
	 * individual block parsers on nearly every input instead of rejecting most
	 * mutations in the outer PER envelope or block header. */
	fuzz_parse_single_block(data, size, TRUE);
	fuzz_parse_single_block(data, size, FALSE);

	return 0;
}
