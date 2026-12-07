/**
 * FreeRDP: A Remote Desktop Protocol Implementation
 * libFuzzer harness for the rail server PDU parser
 *
 * Input: [channelFlags:4 LE] followed by a sequence of wire-format RAIL PDUs.
 * Each PDU is framed by its 4 byte order header. The RAIL handshake flags are
 * controlled directly so both legacy and extended system parameter parser
 * variants are reachable. The flags field is 4 bytes wide to preserve the
 * wire format's WCHAR alignment relative to the start of the input buffer.
 * Each complete PDU body is copied to a fresh allocation before dispatch,
 * matching the independently reassembled stream handed to the production
 * parser and avoiding artificial misalignment within concatenated inputs.
 */

#include <stddef.h>
#include <stdint.h>

#include <winpr/crt.h>
#include <winpr/stream.h>
#include <winpr/wlog.h>

#include <freerdp/server/rail.h>

#include "../rail_main.h"

#define RAIL_FUZZ_MAX_PDUS 32

static void fuzz_logging_once(void)
{
	static BOOL initialized = FALSE;
	if (!initialized)
	{
		initialized = TRUE;
		(void)WLog_SetLogLevel(WLog_GetRoot(), WLOG_OFF);
	}
}

int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size)
{
	if ((size < 5) || (size > (1u << 20)))
		return 0;

	fuzz_logging_once();

	const size_t wireSize = size - 4;
	BYTE* wire = (BYTE*)malloc(wireSize);
	if (!wire)
		return 0;
	memcpy(wire, data + 4, wireSize);

	RailServerContext* context = rail_server_context_new(nullptr);
	if (!context)
	{
		free(wire);
		return 0;
	}

	context->priv = (RailServerPrivate*)calloc(1, sizeof(RailServerPrivate));
	if (!context->priv)
		goto out;
	context->priv->channelFlags = (UINT32)data[0] | ((UINT32)data[1] << 8) |
	                              ((UINT32)data[2] << 16) | ((UINT32)data[3] << 24);

	wStream input = WINPR_C_ARRAY_INIT;
	if (!Stream_StaticConstInit(&input, wire, wireSize))
		goto out;

	for (size_t count = 0; count < RAIL_FUZZ_MAX_PDUS; count++)
	{
		if (Stream_GetRemainingLength(&input) < RAIL_PDU_HEADER_LENGTH)
			break;

		UINT16 orderType = 0;
		UINT16 orderLength = 0;
		Stream_Read_UINT16(&input, orderType);
		Stream_Read_UINT16(&input, orderLength);

		if (orderLength < RAIL_PDU_HEADER_LENGTH)
			break;

		const size_t bodyLength = (size_t)orderLength - RAIL_PDU_HEADER_LENGTH;
		if (bodyLength > Stream_GetRemainingLength(&input))
			break;

		BYTE* bodyCopy = (BYTE*)malloc(bodyLength ? bodyLength : 1);
		if (!bodyCopy)
			break;
		memcpy(bodyCopy, Stream_Pointer(&input), bodyLength);
		Stream_Seek(&input, bodyLength);

		wStream bodyBuffer = WINPR_C_ARRAY_INIT;
		wStream* body = Stream_StaticConstInit(&bodyBuffer, bodyCopy, bodyLength);
		if (body)
			(void)rail_server_handle_message_completed(context, body, orderType, orderLength);
		free(bodyCopy);
	}

out:
	free(context->priv);
	context->priv = nullptr;
	rail_server_context_free(context);
	free(wire);
	return 0;
}
