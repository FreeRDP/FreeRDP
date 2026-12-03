/**
 * FreeRDP: A Remote Desktop Protocol Implementation
 * Regression test: ReleaseContext must complete while calls are queued for the context.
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
#include <winpr/synch.h>

#include <freerdp/freerdp.h>
#include <freerdp/addin.h>
#include <freerdp/client/channels.h>
#include <freerdp/channels/rdpdr.h>
#include <freerdp/channels/scard.h>
#include <freerdp/utils/smartcard_operations.h>
#include <freerdp/utils/smartcard_pack.h>

enum
{
	IRP_ESTABLISH,
	IRP_GET_STATUS_CHANGE,
	IRP_DISCONNECT,
	IRP_RELEASE,
	IRP_COUNT
};

static DEVICE* device = nullptr;
static IRP* completed[IRP_COUNT] = WINPR_C_ARRAY_INIT;
static HANDLE done[IRP_COUNT] = WINPR_C_ARRAY_INIT;

static UINT register_device(DEVMAN* devman, DEVICE* dev)
{
	WINPR_UNUSED(devman);
	device = dev;
	return CHANNEL_RC_OK;
}

static UINT irp_complete(IRP* irp)
{
	completed[irp->CompletionId] = irp;
	(void)SetEvent(done[irp->CompletionId]);
	return CHANNEL_RC_OK;
}

static UINT irp_discard(IRP* irp)
{
	Stream_Free(irp->input, TRUE);
	Stream_Free(irp->output, TRUE);
	free(irp);
	return CHANNEL_RC_OK;
}

static BOOL send_irp(UINT32 id, SMARTCARD_OPERATION* op)
{
	BOOL rc = FALSE;
	wStream* payload = Stream_New(nullptr, 1024);
	IRP* irp = calloc(1, sizeof(IRP));
	done[id] = CreateEvent(nullptr, TRUE, FALSE, nullptr);
	if (!payload || !irp || !done[id])
		goto fail;
	if (smartcard_irp_device_control_encode_request(payload, op) != SCARD_S_SUCCESS)
		goto fail;

	const size_t length = Stream_GetPosition(payload);
	irp->input = Stream_New(nullptr, RDPDR_DEVICE_IO_CONTROL_REQ_HDR_LENGTH + length);
	irp->output = Stream_New(nullptr, 2048);
	if (!irp->input || !irp->output)
		goto fail;

	Stream_Write_UINT32(irp->input, 2048);
	Stream_Write_UINT32(irp->input, (UINT32)length);
	Stream_Write_UINT32(irp->input, op->ioControlCode);
	Stream_Zero(irp->input, 20);
	Stream_Write(irp->input, Stream_Buffer(payload), length);
	Stream_SealLength(irp->input);
	Stream_SetPosition(irp->input, 0);
	Stream_Zero(irp->output, RDPDR_DEVICE_IO_RESPONSE_LENGTH);

	irp->device = device;
	irp->CompletionId = id;
	irp->MajorFunction = IRP_MJ_DEVICE_CONTROL;
	irp->Complete = irp_complete;
	irp->Discard = irp_discard;
	rc = device->IRPRequest(device, irp) == CHANNEL_RC_OK;
	irp = nullptr;

fail:
	if (irp)
		(void)irp_discard(irp);
	Stream_Free(payload, TRUE);
	return rc;
}

static LONG irp_result(UINT32 id, SMARTCARD_OPERATION* op)
{
	wStream* s = completed[id]->output;
	Stream_SetPosition(s, RDPDR_DEVICE_IO_RESPONSE_LENGTH);
	if (smartcard_irp_device_control_decode_response(s, op->ioControlCode, op) != SCARD_S_SUCCESS)
		return SCARD_F_INTERNAL_ERROR;
	return op->returnCode;
}

int TestSmartcardReleaseContext(int argc, char* argv[])
{
	WINPR_UNUSED(argc);
	WINPR_UNUSED(argv);

	PDEVICE_SERVICE_ENTRY entry =
	    WINPR_FUNC_PTR_CAST(freerdp_channels_load_static_addin_entry("smartcard", nullptr, nullptr,
	                                                                 FREERDP_ADDIN_CHANNEL_DEVICE),
	                        PDEVICE_SERVICE_ENTRY);
	if (!entry)
		return -1;

	freerdp* instance = freerdp_new();
	if (!instance || !freerdp_context_new(instance) ||
	    !freerdp_settings_set_bool(instance->context->settings, FreeRDP_SmartcardEmulation, TRUE))
		return -1;

	RDPDR_DEVICE rdpdrDevice = { .Type = RDPDR_DTYP_SMARTCARD };
	DEVICE_SERVICE_ENTRY_POINTS points = { .RegisterDevice = register_device,
		                                   .device = &rdpdrDevice,
		                                   .rdpcontext = instance->context };
	if (entry(&points) != CHANNEL_RC_OK || !device)
		return -1;

	SMARTCARD_OPERATION establish = { .ioControlCode = SCARD_IOCTL_ESTABLISHCONTEXT };
	establish.call.establishContext.dwScope = SCARD_SCOPE_SYSTEM;
	if (!send_irp(IRP_ESTABLISH, &establish) ||
	    WaitForSingleObject(done[IRP_ESTABLISH], 5000) != WAIT_OBJECT_0 ||
	    irp_result(IRP_ESTABLISH, &establish) != SCARD_S_SUCCESS)
		return -1;
	const REDIR_SCARDCONTEXT hContext = establish.ret.establishContext.hContext;

	WCHAR reader[] = { 'x', 0 };
	SCARD_READERSTATEW state = { .szReader = reader, .dwCurrentState = SCARD_STATE_UNAWARE };
	SMARTCARD_OPERATION statusChange = { .ioControlCode = SCARD_IOCTL_GETSTATUSCHANGEW };
	statusChange.call.getStatusChangeW.handles.hContext = hContext;
	statusChange.call.getStatusChangeW.dwTimeOut = INFINITE;
	statusChange.call.getStatusChangeW.cReaders = 1;
	statusChange.call.getStatusChangeW.rgReaderStates = &state;
	if (!send_irp(IRP_GET_STATUS_CHANGE, &statusChange))
		return -1;

	SMARTCARD_OPERATION disconnect = { .ioControlCode = SCARD_IOCTL_DISCONNECT };
	disconnect.call.hCardAndDisposition.handles.hContext = hContext;
	smartcard_scard_handle_native_to_redir(&disconnect.call.hCardAndDisposition.handles.hCard, 1);
	disconnect.call.hCardAndDisposition.dwDisposition = SCARD_LEAVE_CARD;
	if (!send_irp(IRP_DISCONNECT, &disconnect))
		return -1;

	SMARTCARD_OPERATION release = { .ioControlCode = SCARD_IOCTL_RELEASECONTEXT };
	release.call.context.handles.hContext = hContext;
	if (!send_irp(IRP_RELEASE, &release))
		return -1;

	if (WaitForSingleObject(done[IRP_RELEASE], 5000) != WAIT_OBJECT_0)
	{
		printf("ReleaseContext deadlocked with a call queued for the context\n");
		return -1;
	}
	if (irp_result(IRP_RELEASE, &release) != SCARD_S_SUCCESS)
		return -1;

	for (size_t x = 0; x < IRP_COUNT; x++)
	{
		if (completed[x])
			(void)irp_discard(completed[x]);
		(void)CloseHandle(done[x]);
	}
	(void)device->Free(device);
	freerdp_context_free(instance);
	freerdp_free(instance);
	return 0;
}
