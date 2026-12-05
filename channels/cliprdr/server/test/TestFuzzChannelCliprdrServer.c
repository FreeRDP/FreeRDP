/**
 * FreeRDP: A Remote Desktop Protocol Implementation
 * libFuzzer harness for the cliprdr server PDU parser
 *
 * Input: [flags:4] followed by a sequence of wire-format clipboard PDUs.
 * Each PDU is framed by its 8 byte CLIPRDR_HEADER. The channel feature bits
 * are enabled up front so the parser reaches the optional lock and file
 * clipboard paths without requiring a particular capability sequence first.
 * flags bit 0 selects short/long format names. The flags field is 4 bytes
 * wide to preserve the wire format's WCHAR alignment relative to the start
 * of the input buffer.
 * Each complete PDU body is copied to a fresh allocation before dispatch,
 * matching the independently reassembled stream handed to the production
 * parser and avoiding artificial misalignment within concatenated inputs.
 */

#include <stddef.h>
#include <stdint.h>

#include <winpr/crt.h>
#include <winpr/stream.h>
#include <winpr/wlog.h>

#include <freerdp/server/cliprdr.h>

#include "../cliprdr_main.h"

#define CLIPRDR_FUZZ_MAX_PDUS 32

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

	CliprdrServerContext* context = cliprdr_server_context_new(nullptr);
	if (!context)
	{
		free(wire);
		return 0;
	}

	CliprdrServerPrivate* priv = (CliprdrServerPrivate*)context->handle;
	if (!priv)
		goto out;

	priv->capabilitiesComplete = TRUE;
	context->useLongFormatNames = (data[0] & 0x01) != 0;
	context->streamFileClipEnabled = TRUE;
	context->fileClipNoFilePaths = TRUE;
	context->canLockClipData = TRUE;
	context->hasHugeFileSupport = TRUE;

	wStream input = WINPR_C_ARRAY_INIT;
	if (!Stream_StaticConstInit(&input, wire, wireSize))
		goto out;

	for (size_t count = 0; count < CLIPRDR_FUZZ_MAX_PDUS; count++)
	{
		if (Stream_GetRemainingLength(&input) < CLIPRDR_HEADER_LENGTH)
			break;

		CLIPRDR_HEADER header = WINPR_C_ARRAY_INIT;
		Stream_Read_UINT16(&input, header.msgType);
		Stream_Read_UINT16(&input, header.msgFlags);
		Stream_Read_UINT32(&input, header.dataLen);

		if ((uint64_t)header.dataLen > Stream_GetRemainingLength(&input))
			break;

		const size_t bodyLength = header.dataLen;
		BYTE* bodyCopy = (BYTE*)malloc(bodyLength ? bodyLength : 1);
		if (!bodyCopy)
			break;
		memcpy(bodyCopy, Stream_Pointer(&input), bodyLength);
		Stream_Seek(&input, bodyLength);

		wStream bodyBuffer = WINPR_C_ARRAY_INIT;
		wStream* body = Stream_StaticConstInit(&bodyBuffer, bodyCopy, bodyLength);
		if (body)
			(void)cliprdr_server_receive_pdu(context, body, &header);
		free(bodyCopy);
	}

out:
	cliprdr_server_context_free(context);
	free(wire);
	return 0;
}
