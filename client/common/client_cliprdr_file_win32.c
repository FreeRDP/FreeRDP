/**
 * FreeRDP: A Remote Desktop Protocol Implementation
 * Clipboard file transfer, Windows OLE clipboard part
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

#include <freerdp/config.h>

#if defined(WITH_CLIPRDR_FILE_WIN32)

#define CINTERFACE
#define COBJMACROS

#include <windows.h>
#include <ole2.h>
#include <shlobj.h>

#include <winpr/assert.h>
#include <winpr/crt.h>
#include <winpr/interlocked.h>
#include <winpr/string.h>

#include <freerdp/freerdp.h>
#include <freerdp/settings.h>
#include <freerdp/log.h>
#include <freerdp/channels/cliprdr.h>
#include <freerdp/utils/cliprdr_utils.h>

#include "client_cliprdr_file_win32.h"

#define TAG CLIENT_TAG("common.cliprdr.file.win32")
#define WIN32_STREAM_CHUNK_MAX (16U * 1024U * 1024U)
#define WIN32_CFSTR_FILECONTENTS L"FileContents"

struct cliprdr_file_win32_transfer
{
	LONG ref;

	CRITICAL_SECTION lock;
	CRITICAL_SECTION request_lock;
	HANDLE contents_event;
	HANDLE idle_event;

	BOOL attached;
	BOOL cancelled;
	UINT32 generation;
	CliprdrClientContext* cliprdr;

	LONG active;
	UINT32 next_stream_id;
	BOOL contents_pending;
	UINT32 contents_stream_id;
	BOOL contents_success;
	BYTE* contents_data;
	UINT32 contents_size;
};

static void cliprdr_file_win32_transfer_ref(CliprdrFileWin32Transfer* transfer)
{
	if (transfer)
		InterlockedIncrement(&transfer->ref);
}

static void cliprdr_file_win32_transfer_release(CliprdrFileWin32Transfer* transfer)
{
	if (!transfer)
		return;

	if (InterlockedDecrement(&transfer->ref) == 0)
	{
		WINPR_ASSERT(transfer->active == 0);
		free(transfer->contents_data);
		if (transfer->contents_event)
			(void)CloseHandle(transfer->contents_event);
		if (transfer->idle_event)
			(void)CloseHandle(transfer->idle_event);
		DeleteCriticalSection(&transfer->request_lock);
		DeleteCriticalSection(&transfer->lock);
		free(transfer);
	}
}

CliprdrFileWin32Transfer* cliprdr_file_win32_transfer_new(void)
{
	CliprdrFileWin32Transfer* transfer = calloc(1, sizeof(*transfer));
	if (!transfer)
		return nullptr;

	transfer->ref = 1;
	if (!InitializeCriticalSectionAndSpinCount(&transfer->lock, 4000))
		goto fail;
	if (!InitializeCriticalSectionAndSpinCount(&transfer->request_lock, 4000))
	{
		DeleteCriticalSection(&transfer->lock);
		goto fail;
	}

	transfer->contents_event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
	transfer->idle_event = CreateEventW(nullptr, TRUE, TRUE, nullptr);
	if (!transfer->contents_event || !transfer->idle_event)
	{
		if (transfer->contents_event)
			(void)CloseHandle(transfer->contents_event);
		if (transfer->idle_event)
			(void)CloseHandle(transfer->idle_event);
		DeleteCriticalSection(&transfer->request_lock);
		DeleteCriticalSection(&transfer->lock);
		goto fail;
	}

	return transfer;

fail:
	free(transfer);
	return nullptr;
}

void cliprdr_file_win32_transfer_free(CliprdrFileWin32Transfer* transfer)
{
	cliprdr_file_win32_transfer_release(transfer);
}

BOOL cliprdr_file_win32_transfer_attach(CliprdrFileWin32Transfer* transfer,
                                        CliprdrClientContext* cliprdr)
{
	if (!transfer || !cliprdr)
		return FALSE;

	EnterCriticalSection(&transfer->lock);
	const BOOL rc = !transfer->attached && (transfer->active == 0);
	if (rc)
	{
		transfer->cliprdr = cliprdr;
		transfer->attached = TRUE;
		transfer->cancelled = FALSE;
		free(transfer->contents_data);
		transfer->contents_data = nullptr;
		transfer->contents_size = 0;
		transfer->contents_pending = FALSE;
	}
	LeaveCriticalSection(&transfer->lock);
	return rc;
}

static BOOL win32_transfer_begin(CliprdrFileWin32Transfer* transfer)
{
	BOOL rc = FALSE;
	EnterCriticalSection(&transfer->lock);
	if (transfer->attached && !transfer->cancelled)
	{
		if (transfer->active++ == 0)
			(void)ResetEvent(transfer->idle_event);
		rc = TRUE;
	}
	LeaveCriticalSection(&transfer->lock);
	return rc;
}

static void win32_transfer_end(CliprdrFileWin32Transfer* transfer)
{
	EnterCriticalSection(&transfer->lock);
	WINPR_ASSERT(transfer->active > 0);
	if (--transfer->active == 0)
		(void)SetEvent(transfer->idle_event);
	LeaveCriticalSection(&transfer->lock);
}

void cliprdr_file_win32_transfer_detach(CliprdrFileWin32Transfer* transfer)
{
	if (!transfer)
		return;

	EnterCriticalSection(&transfer->lock);
	transfer->cancelled = TRUE;
	transfer->attached = FALSE;
	transfer->generation++;
	(void)SetEvent(transfer->contents_event);
	LeaveCriticalSection(&transfer->lock);

	/* A request that already checked out the channel may still wait for its reply. The
	 * channel stays valid until it returned: cancelling above wakes it. */
	(void)WaitForSingleObject(transfer->idle_event, INFINITE);

	EnterCriticalSection(&transfer->lock);
	transfer->cliprdr = nullptr;
	transfer->contents_pending = FALSE;
	free(transfer->contents_data);
	transfer->contents_data = nullptr;
	transfer->contents_size = 0;
	LeaveCriticalSection(&transfer->lock);
}

void cliprdr_file_win32_transfer_new_generation(CliprdrFileWin32Transfer* transfer)
{
	if (!transfer)
		return;

	EnterCriticalSection(&transfer->lock);
	transfer->generation++;
	(void)SetEvent(transfer->contents_event);
	LeaveCriticalSection(&transfer->lock);
}

UINT32 cliprdr_file_win32_transfer_generation(CliprdrFileWin32Transfer* transfer)
{
	if (!transfer)
		return 0;

	EnterCriticalSection(&transfer->lock);
	const UINT32 generation = transfer->generation;
	LeaveCriticalSection(&transfer->lock);
	return generation;
}

UINT cliprdr_file_win32_transfer_contents_response(CliprdrFileWin32Transfer* transfer,
                                                   const CLIPRDR_FILE_CONTENTS_RESPONSE* response)
{
	if (!transfer || !response)
		return ERROR_INVALID_PARAMETER;

	EnterCriticalSection(&transfer->lock);
	if (!transfer->contents_pending || (response->streamId != transfer->contents_stream_id))
	{
		LeaveCriticalSection(&transfer->lock);
		return CHANNEL_RC_OK;
	}

	transfer->contents_pending = FALSE;
	BOOL success = (response->common.msgFlags & CB_RESPONSE_OK) &&
	               !(response->common.msgFlags & CB_RESPONSE_FAIL);
	if (success && response->requestedData && (response->cbRequested > 0))
	{
		transfer->contents_data = malloc(response->cbRequested);
		if (transfer->contents_data)
		{
			CopyMemory(transfer->contents_data, response->requestedData, response->cbRequested);
			transfer->contents_size = response->cbRequested;
		}
		else
			success = FALSE;
	}
	transfer->contents_success = success;
	(void)SetEvent(transfer->contents_event);
	LeaveCriticalSection(&transfer->lock);
	return CHANNEL_RC_OK;
}

static BOOL win32_transfer_request(CliprdrFileWin32Transfer* transfer, UINT32 generation,
                                   UINT32 list_index, UINT32 flags, UINT64 offset, UINT32 size,
                                   BYTE** pdata, UINT32* plen)
{
	if (!transfer || !pdata || !plen || (size == 0) || (size > WIN32_STREAM_CHUNK_MAX))
		return FALSE;

	*pdata = nullptr;
	*plen = 0;

	if (!win32_transfer_begin(transfer))
		return FALSE;

	BOOL rc = FALSE;
	EnterCriticalSection(&transfer->request_lock);

	CliprdrClientContext* cliprdr = nullptr;
	CLIPRDR_FILE_CONTENTS_REQUEST request = WINPR_C_ARRAY_INIT;

	EnterCriticalSection(&transfer->lock);
	if (transfer->attached && !transfer->cancelled && transfer->cliprdr &&
	    transfer->cliprdr->ClientFileContentsRequest && (generation == transfer->generation) &&
	    !transfer->contents_pending)
	{
		cliprdr = transfer->cliprdr;
		request.streamId = ++transfer->next_stream_id;
		transfer->contents_stream_id = request.streamId;
		transfer->contents_pending = TRUE;
		transfer->contents_success = FALSE;
		free(transfer->contents_data);
		transfer->contents_data = nullptr;
		transfer->contents_size = 0;
		(void)ResetEvent(transfer->contents_event);
		rc = TRUE;
	}
	LeaveCriticalSection(&transfer->lock);

	if (!rc)
		goto out;
	rc = FALSE;

	request.common.msgType = CB_FILECONTENTS_REQUEST;
	request.listIndex = list_index;
	request.dwFlags = flags;
	request.nPositionLow = (UINT32)(offset & 0xffffffffu);
	request.nPositionHigh = (UINT32)(offset >> 32);
	request.cbRequested = size;

	if (cliprdr->ClientFileContentsRequest(cliprdr, &request) != CHANNEL_RC_OK)
	{
		EnterCriticalSection(&transfer->lock);
		transfer->contents_pending = FALSE;
		LeaveCriticalSection(&transfer->lock);
		goto out;
	}

	rdpContext* context = cliprdr->rdpcontext;
	HANDLE abort_event = context ? freerdp_abort_event(context) : nullptr;
	HANDLE wait_handles[2] = { abort_event, transfer->contents_event };
	const DWORD wait_count = abort_event ? 2 : 1;
	const UINT32 timeout =
	    context ? freerdp_settings_get_uint32(context->settings, FreeRDP_TcpAckTimeout) : 10000;
	HANDLE* first = abort_event ? wait_handles : &wait_handles[1];
	const DWORD status = WaitForMultipleObjects(wait_count, first, FALSE, timeout);
	if ((wait_count == 2) && (status == WAIT_OBJECT_0))
		goto out;
	if (((wait_count == 2) && (status != WAIT_OBJECT_0 + 1)) ||
	    ((wait_count == 1) && (status != WAIT_OBJECT_0)))
		goto out;

	EnterCriticalSection(&transfer->lock);
	rc = transfer->contents_success && !transfer->cancelled && (generation == transfer->generation);
	if (rc)
	{
		*pdata = transfer->contents_data;
		*plen = transfer->contents_size;
		transfer->contents_data = nullptr;
		transfer->contents_size = 0;
	}
	transfer->contents_pending = FALSE;
	LeaveCriticalSection(&transfer->lock);

out:
	if (!rc)
	{
		EnterCriticalSection(&transfer->lock);
		transfer->contents_pending = FALSE;
		free(transfer->contents_data);
		transfer->contents_data = nullptr;
		transfer->contents_size = 0;
		LeaveCriticalSection(&transfer->lock);
	}
	LeaveCriticalSection(&transfer->request_lock);
	win32_transfer_end(transfer);
	return rc;
}

/* One server clipboard offer. The object owns the packed file list and a reference to the
 * transfer state, so clipboard readers can safely use it after the channel went away: the
 * transfer is then detached and all reads fail instead of touching freed channel state. */
typedef struct
{
	IDataObject iface;
	LONG ref;
	CliprdrFileWin32Transfer* transfer;
	UINT32 generation;
	LONG serial;
	BYTE* packed_list;
	size_t packed_list_size;
	FILEDESCRIPTORW* files;
	UINT32 file_count;
	FORMATETC* formats;
	ULONG format_count;
	BOOL text;
} Win32DataObject;

typedef struct
{
	IStream iface;
	LONG ref;
	IDataObject* parent;
	UINT32 index;
	UINT64 size;
	UINT64 offset;
	BOOL directory;
} Win32Stream;

typedef struct
{
	IEnumFORMATETC iface;
	LONG ref;
	ULONG index;
	ULONG count;
	FORMATETC* formats;
} Win32EnumFORMATETC;

static HRESULT STDMETHODCALLTYPE Win32Stream_QueryInterface(IStream* This, REFIID riid,
                                                            void** ppvObject)
{
	if (!ppvObject)
		return E_INVALIDARG;
	if (IsEqualIID(riid, &IID_IStream) || IsEqualIID(riid, &IID_IUnknown))
	{
		IStream_AddRef(This);
		*ppvObject = This;
		return S_OK;
	}
	*ppvObject = nullptr;
	return E_NOINTERFACE;
}

static ULONG STDMETHODCALLTYPE Win32Stream_AddRef(IStream* This)
{
	Win32Stream* stream = (Win32Stream*)This;
	return stream ? InterlockedIncrement(&stream->ref) : 0;
}

static void Win32Stream_Delete(Win32Stream* stream);

static ULONG STDMETHODCALLTYPE Win32Stream_Release(IStream* This)
{
	Win32Stream* stream = (Win32Stream*)This;
	if (!stream)
		return 0;
	const LONG count = InterlockedDecrement(&stream->ref);
	if (count == 0)
		Win32Stream_Delete(stream);
	return count;
}

static Win32DataObject* stream_parent(Win32Stream* stream)
{
	return (Win32DataObject*)stream->parent;
}

static HRESULT STDMETHODCALLTYPE Win32Stream_Read(IStream* This, void* pv, ULONG cb, ULONG* pcbRead)
{
	Win32Stream* stream = (Win32Stream*)This;
	if (!stream || !pv || !pcbRead)
		return E_INVALIDARG;

	*pcbRead = 0;
	if (stream->offset >= stream->size)
		return S_FALSE;

	const UINT64 remaining = stream->size - stream->offset;
	ULONG amount = cb;
	if (remaining < amount)
		amount = (ULONG)remaining;
	if (amount == 0)
		return S_FALSE;

	Win32DataObject* object = stream_parent(stream);
	BYTE* data = nullptr;
	UINT32 size = 0;
	if (!win32_transfer_request(object->transfer, object->generation, stream->index,
	                            FILECONTENTS_RANGE, stream->offset, amount, &data, &size) ||
	    !data || (size == 0) || (size > amount))
	{
		free(data);
		return STG_E_READFAULT;
	}

	CopyMemory(pv, data, size);
	free(data);
	*pcbRead = size;
	stream->offset += size;
	return (size < amount) ? S_FALSE : S_OK;
}

static HRESULT STDMETHODCALLTYPE Win32Stream_Write(IStream* This, const void* pv, ULONG cb,
                                                   ULONG* pcbWritten)
{
	WINPR_UNUSED(This);
	WINPR_UNUSED(pv);
	WINPR_UNUSED(cb);
	WINPR_UNUSED(pcbWritten);
	return STG_E_ACCESSDENIED;
}

static HRESULT STDMETHODCALLTYPE Win32Stream_Seek(IStream* This, LARGE_INTEGER move, DWORD origin,
                                                  ULARGE_INTEGER* new_position)
{
	Win32Stream* stream = (Win32Stream*)This;
	if (!stream)
		return E_INVALIDARG;

	UINT64 base = 0;
	switch (origin)
	{
		case STREAM_SEEK_SET:
			base = 0;
			break;
		case STREAM_SEEK_CUR:
			base = stream->offset;
			break;
		case STREAM_SEEK_END:
			base = stream->size;
			break;
		default:
			return STG_E_INVALIDFUNCTION;
	}

	UINT64 position = 0;
	if (move.QuadPart < 0)
	{
		const UINT64 magnitude = (UINT64)(-(move.QuadPart + 1)) + 1;
		if (magnitude > base)
			return STG_E_INVALIDFUNCTION;
		position = base - magnitude;
	}
	else
	{
		const UINT64 forward = (UINT64)move.QuadPart;
		if ((forward > UINT64_MAX - base) || (base + forward > stream->size))
			return STG_E_INVALIDFUNCTION;
		position = base + forward;
	}

	stream->offset = position;
	if (new_position)
		new_position->QuadPart = position;
	return S_OK;
}

static HRESULT STDMETHODCALLTYPE Win32Stream_SetSize(IStream* This, ULARGE_INTEGER new_size)
{
	WINPR_UNUSED(This);
	WINPR_UNUSED(new_size);
	return E_NOTIMPL;
}

static HRESULT STDMETHODCALLTYPE Win32Stream_CopyTo(IStream* This, IStream* stream,
                                                    ULARGE_INTEGER cb, ULARGE_INTEGER* read,
                                                    ULARGE_INTEGER* written)
{
	WINPR_UNUSED(This);
	WINPR_UNUSED(stream);
	WINPR_UNUSED(cb);
	WINPR_UNUSED(read);
	WINPR_UNUSED(written);
	return E_NOTIMPL;
}

static HRESULT STDMETHODCALLTYPE Win32Stream_Commit(IStream* This, DWORD commit_flags)
{
	WINPR_UNUSED(This);
	WINPR_UNUSED(commit_flags);
	return E_NOTIMPL;
}

static HRESULT STDMETHODCALLTYPE Win32Stream_Revert(IStream* This)
{
	WINPR_UNUSED(This);
	return E_NOTIMPL;
}

static HRESULT STDMETHODCALLTYPE Win32Stream_LockRegion(IStream* This, ULARGE_INTEGER offset,
                                                        ULARGE_INTEGER cb, DWORD lock_type)
{
	WINPR_UNUSED(This);
	WINPR_UNUSED(offset);
	WINPR_UNUSED(cb);
	WINPR_UNUSED(lock_type);
	return E_NOTIMPL;
}

static HRESULT STDMETHODCALLTYPE Win32Stream_UnlockRegion(IStream* This, ULARGE_INTEGER offset,
                                                          ULARGE_INTEGER cb, DWORD lock_type)
{
	WINPR_UNUSED(This);
	WINPR_UNUSED(offset);
	WINPR_UNUSED(cb);
	WINPR_UNUSED(lock_type);
	return E_NOTIMPL;
}

static HRESULT STDMETHODCALLTYPE Win32Stream_Stat(IStream* This, STATSTG* statstg, DWORD stat_flag)
{
	Win32Stream* stream = (Win32Stream*)This;
	if (!stream || !statstg)
		return E_INVALIDARG;
	if ((stat_flag != STATFLAG_NONAME) && (stat_flag != STATFLAG_DEFAULT))
		return STG_E_INVALIDFLAG;

	ZeroMemory(statstg, sizeof(*statstg));
	statstg->type = STGTY_STREAM;
	statstg->cbSize.QuadPart = stream->size;
	statstg->grfMode = GENERIC_READ;
	return S_OK;
}

static HRESULT Win32Stream_Create(IDataObject* parent, UINT32 index, UINT64 offset,
                                  IStream** stream);

static HRESULT STDMETHODCALLTYPE Win32Stream_Clone(IStream* This, IStream** clone)
{
	Win32Stream* stream = (Win32Stream*)This;
	if (!stream || !clone)
		return E_INVALIDARG;
	return Win32Stream_Create(stream->parent, stream->index, stream->offset, clone);
}

static const IStreamVtbl cWin32StreamVtbl = { Win32Stream_QueryInterface, Win32Stream_AddRef,
	                                          Win32Stream_Release,        Win32Stream_Read,
	                                          Win32Stream_Write,          Win32Stream_Seek,
	                                          Win32Stream_SetSize,        Win32Stream_CopyTo,
	                                          Win32Stream_Commit,         Win32Stream_Revert,
	                                          Win32Stream_LockRegion,     Win32Stream_UnlockRegion,
	                                          Win32Stream_Stat,           Win32Stream_Clone };

static void Win32Stream_Delete(Win32Stream* stream)
{
	if (!stream)
		return;
	if (stream->parent)
		IDataObject_Release(stream->parent);
	free(stream);
}

static HRESULT Win32Stream_Create(IDataObject* parent, UINT32 index, UINT64 offset,
                                  IStream** stream_out)
{
	if (!parent || !stream_out)
		return E_INVALIDARG;

	Win32DataObject* object = (Win32DataObject*)parent;
	if (index >= object->file_count)
		return E_INVALIDARG;

	Win32Stream* stream = calloc(1, sizeof(*stream));
	if (!stream)
		return E_OUTOFMEMORY;

	const FILEDESCRIPTORW* file = &object->files[index];
	stream->iface.lpVtbl = (IStreamVtbl*)&cWin32StreamVtbl;
	stream->ref = 1;
	stream->parent = parent;
	IDataObject_AddRef(parent);
	stream->index = index;
	stream->directory =
	    (file->dwFlags & FD_ATTRIBUTES) && (file->dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY);
	stream->size =
	    stream->directory ? 0 : (((UINT64)file->nFileSizeHigh << 32) | file->nFileSizeLow);
	stream->offset = offset;

	if (!(file->dwFlags & FD_FILESIZE) && !stream->directory && (offset == 0))
	{
		BYTE* data = nullptr;
		UINT32 size = 0;
		if (!win32_transfer_request(object->transfer, object->generation, index, FILECONTENTS_SIZE,
		                            0, sizeof(UINT64), &data, &size) ||
		    !data || (size < sizeof(UINT64)))
		{
			free(data);
			Win32Stream_Delete(stream);
			return E_FAIL;
		}
		UINT64 file_size = 0;
		CopyMemory(&file_size, data, sizeof(file_size));
		free(data);
		stream->size = file_size;
	}

	if (offset > stream->size)
	{
		Win32Stream_Delete(stream);
		return E_INVALIDARG;
	}

	*stream_out = (IStream*)stream;
	return S_OK;
}

static LONG find_format(Win32DataObject* object, const FORMATETC* format)
{
	if (!object || !format)
		return -1;

	for (ULONG x = 0; x < object->format_count; x++)
	{
		const FORMATETC* cur = &object->formats[x];
		if ((cur->cfFormat == format->cfFormat) && (cur->dwAspect & format->dwAspect) &&
		    (cur->tymed & format->tymed))
			return (LONG)x;
	}
	return -1;
}

static INIT_ONCE s_clipboard_init_once = INIT_ONCE_STATIC_INIT;
static CRITICAL_SECTION s_clipboard_lock;
static IDataObject* s_current_clipboard;
static cliprdr_file_context_data_fkt s_data_fkt;
static void* s_data_userdata;
static LONG s_serial_counter;
static LONG s_current_serial;

static BOOL CALLBACK clipboard_init_once(PINIT_ONCE once, PVOID parameter, PVOID* context)
{
	WINPR_UNUSED(once);
	WINPR_UNUSED(parameter);
	WINPR_UNUSED(context);
	InitializeCriticalSection(&s_clipboard_lock);
	return TRUE;
}

static void clipboard_lock(void)
{
	(void)InitOnceExecuteOnce(&s_clipboard_init_once, clipboard_init_once, nullptr, nullptr);
	EnterCriticalSection(&s_clipboard_lock);
}

static void clipboard_unlock(void)
{
	LeaveCriticalSection(&s_clipboard_lock);
}

static const void* provider_data(const Win32DataObject* object, const char* mime, size_t* size)
{
	cliprdr_file_context_data_fkt fkt = nullptr;
	void* userdata = nullptr;

	*size = 0;
	clipboard_lock();
	if (object && (object->serial == s_current_serial) && s_data_fkt)
	{
		fkt = s_data_fkt;
		userdata = s_data_userdata;
	}
	clipboard_unlock();

	if (!fkt)
		return nullptr;
	return fkt(userdata, mime, size);
}

static HRESULT data_object_text(Win32DataObject* object, STGMEDIUM* medium)
{
	size_t size = 0;
	const void* data = provider_data(object, "text/plain;charset=utf-8", &size);
	if (!data || (size == 0))
		return E_UNEXPECTED;

	size_t wlen = 0;
	WCHAR* wide = ConvertUtf8NToWCharAlloc((const char*)data, size, &wlen);
	if (!wide)
		return E_UNEXPECTED;

	const size_t bytes = (wlen + 1) * sizeof(WCHAR);
	HGLOBAL global = GlobalAlloc(GMEM_MOVEABLE, bytes);
	if (!global)
	{
		free(wide);
		return E_OUTOFMEMORY;
	}
	void* dst = GlobalLock(global);
	if (!dst)
	{
		GlobalFree(global);
		free(wide);
		return E_OUTOFMEMORY;
	}
	CopyMemory(dst, wide, bytes);
	GlobalUnlock(global);
	free(wide);

	medium->tymed = TYMED_HGLOBAL;
	medium->u.hGlobal = global;
	medium->pUnkForRelease = nullptr;
	return S_OK;
}

static HRESULT STDMETHODCALLTYPE Win32DataObject_QueryInterface(IDataObject* This, REFIID riid,
                                                                void** ppvObject)
{
	if (!ppvObject)
		return E_INVALIDARG;
	if (IsEqualIID(riid, &IID_IDataObject) || IsEqualIID(riid, &IID_IUnknown))
	{
		IDataObject_AddRef(This);
		*ppvObject = This;
		return S_OK;
	}
	*ppvObject = nullptr;
	return E_NOINTERFACE;
}

static ULONG STDMETHODCALLTYPE Win32DataObject_AddRef(IDataObject* This)
{
	Win32DataObject* object = (Win32DataObject*)This;
	return object ? InterlockedIncrement(&object->ref) : 0;
}

static void Win32DataObject_Delete(Win32DataObject* object);

static ULONG STDMETHODCALLTYPE Win32DataObject_Release(IDataObject* This)
{
	Win32DataObject* object = (Win32DataObject*)This;
	if (!object)
		return 0;
	const LONG count = InterlockedDecrement(&object->ref);
	if (count == 0)
		Win32DataObject_Delete(object);
	return count;
}

static HRESULT STDMETHODCALLTYPE Win32DataObject_GetData(IDataObject* This, FORMATETC* format,
                                                         STGMEDIUM* medium)
{
	Win32DataObject* object = (Win32DataObject*)This;
	if (!object || !format || !medium)
		return E_INVALIDARG;

	const LONG idx = find_format(object, format);
	if (idx < 0)
		return DV_E_FORMATETC;

	ZeroMemory(medium, sizeof(*medium));
	const UINT descriptor_format = RegisterClipboardFormatW(CFSTR_FILEDESCRIPTORW);
	const UINT contents_format = RegisterClipboardFormatW(WIN32_CFSTR_FILECONTENTS);

	if (format->cfFormat == descriptor_format)
	{
		if ((format->tymed & TYMED_HGLOBAL) == 0)
			return DV_E_TYMED;

		HGLOBAL global = GlobalAlloc(GMEM_MOVEABLE, object->packed_list_size);
		if (!global)
			return E_OUTOFMEMORY;
		void* dst = GlobalLock(global);
		if (!dst)
		{
			GlobalFree(global);
			return E_OUTOFMEMORY;
		}
		CopyMemory(dst, object->packed_list, object->packed_list_size);
		GlobalUnlock(global);
		medium->tymed = TYMED_HGLOBAL;
		medium->u.hGlobal = global;
		medium->pUnkForRelease = nullptr;
		return S_OK;
	}

	if (format->cfFormat == contents_format)
	{
		if ((format->tymed & TYMED_ISTREAM) == 0)
			return DV_E_TYMED;
		if ((format->lindex < 0) || ((UINT32)format->lindex >= object->file_count))
			return DV_E_LINDEX;

		IStream* stream = nullptr;
		const HRESULT rc = Win32Stream_Create(This, (UINT32)format->lindex, 0, &stream);
		if (FAILED(rc))
			return rc;
		medium->tymed = TYMED_ISTREAM;
		medium->u.pstm = stream;
		medium->pUnkForRelease = nullptr;
		return S_OK;
	}

	if ((format->cfFormat == CF_UNICODETEXT) && object->text)
		return data_object_text(object, medium);

	return E_UNEXPECTED;
}

static HRESULT STDMETHODCALLTYPE Win32DataObject_GetDataHere(IDataObject* This, FORMATETC* format,
                                                             STGMEDIUM* medium)
{
	WINPR_UNUSED(This);
	WINPR_UNUSED(format);
	WINPR_UNUSED(medium);
	return E_NOTIMPL;
}

static HRESULT STDMETHODCALLTYPE Win32DataObject_QueryGetData(IDataObject* This, FORMATETC* format)
{
	Win32DataObject* object = (Win32DataObject*)This;
	if (!object || !format)
		return E_INVALIDARG;
	return (find_format(object, format) >= 0) ? S_OK : DV_E_FORMATETC;
}

static HRESULT STDMETHODCALLTYPE Win32DataObject_GetCanonicalFormatEtc(IDataObject* This,
                                                                       FORMATETC* format_in,
                                                                       FORMATETC* format_out)
{
	WINPR_UNUSED(This);
	WINPR_UNUSED(format_in);
	if (!format_out)
		return E_INVALIDARG;
	format_out->ptd = nullptr;
	return E_NOTIMPL;
}

static HRESULT STDMETHODCALLTYPE Win32DataObject_SetData(IDataObject* This, FORMATETC* format,
                                                         STGMEDIUM* medium, BOOL release)
{
	WINPR_UNUSED(This);
	WINPR_UNUSED(format);
	WINPR_UNUSED(medium);
	WINPR_UNUSED(release);
	return E_NOTIMPL;
}

static HRESULT Win32Enum_Create(const FORMATETC* formats, ULONG count, ULONG index,
                                IEnumFORMATETC** enum_out);

static HRESULT STDMETHODCALLTYPE Win32DataObject_EnumFormatEtc(IDataObject* This, DWORD direction,
                                                               IEnumFORMATETC** enum_out)
{
	Win32DataObject* object = (Win32DataObject*)This;
	if (!object || !enum_out)
		return E_INVALIDARG;
	if (direction != DATADIR_GET)
		return E_NOTIMPL;
	return Win32Enum_Create(object->formats, object->format_count, 0, enum_out);
}

static HRESULT STDMETHODCALLTYPE Win32DataObject_DAdvise(IDataObject* This, FORMATETC* format,
                                                         DWORD advf, IAdviseSink* sink,
                                                         DWORD* connection)
{
	WINPR_UNUSED(This);
	WINPR_UNUSED(format);
	WINPR_UNUSED(advf);
	WINPR_UNUSED(sink);
	WINPR_UNUSED(connection);
	return OLE_E_ADVISENOTSUPPORTED;
}

static HRESULT STDMETHODCALLTYPE Win32DataObject_DUnadvise(IDataObject* This, DWORD connection)
{
	WINPR_UNUSED(This);
	WINPR_UNUSED(connection);
	return OLE_E_ADVISENOTSUPPORTED;
}

static HRESULT STDMETHODCALLTYPE Win32DataObject_EnumDAdvise(IDataObject* This,
                                                             IEnumSTATDATA** enum_out)
{
	WINPR_UNUSED(This);
	WINPR_UNUSED(enum_out);
	return OLE_E_ADVISENOTSUPPORTED;
}

static const IDataObjectVtbl cWin32DataObjectVtbl = { Win32DataObject_QueryInterface,
	                                                  Win32DataObject_AddRef,
	                                                  Win32DataObject_Release,
	                                                  Win32DataObject_GetData,
	                                                  Win32DataObject_GetDataHere,
	                                                  Win32DataObject_QueryGetData,
	                                                  Win32DataObject_GetCanonicalFormatEtc,
	                                                  Win32DataObject_SetData,
	                                                  Win32DataObject_EnumFormatEtc,
	                                                  Win32DataObject_DAdvise,
	                                                  Win32DataObject_DUnadvise,
	                                                  Win32DataObject_EnumDAdvise };

static void Win32DataObject_Delete(Win32DataObject* object)
{
	if (!object)
		return;
	cliprdr_file_win32_transfer_release(object->transfer);
	free(object->packed_list);
	free(object->files);
	free(object->formats);
	free(object);
}

static Win32DataObject* Win32DataObject_New(CliprdrFileWin32Transfer* transfer, UINT32 generation,
                                            const void* data, size_t size, BOOL text)
{
	if (!transfer || !data || (size == 0) || (size > UINT32_MAX))
		return nullptr;

	FILEDESCRIPTORW* files = nullptr;
	UINT32 count = 0;
	if (cliprdr_parse_file_list(data, (UINT32)size, &files, &count) != 0)
		return nullptr;
	if (!files || (count == 0))
	{
		free(files);
		return nullptr;
	}

	Win32DataObject* object = calloc(1, sizeof(*object));
	if (!object)
	{
		free(files);
		return nullptr;
	}

	object->packed_list = malloc(size);
	if (!object->packed_list)
		goto fail;
	CopyMemory(object->packed_list, data, size);
	object->packed_list_size = size;
	object->files = files;
	object->file_count = count;
	object->iface.lpVtbl = (IDataObjectVtbl*)&cWin32DataObjectVtbl;
	object->ref = 1;
	object->transfer = transfer;
	cliprdr_file_win32_transfer_ref(transfer);
	object->generation = generation;
	object->serial = InterlockedIncrement(&s_serial_counter);
	object->text = text;

	object->format_count = text ? 3 : 2;
	object->formats = calloc(object->format_count, sizeof(FORMATETC));
	if (!object->formats)
		goto fail;

	for (ULONG x = 0; x < object->format_count; x++)
	{
		object->formats[x].dwAspect = DVASPECT_CONTENT;
		object->formats[x].lindex = -1;
		object->formats[x].ptd = nullptr;
	}
	object->formats[0].cfFormat = RegisterClipboardFormatW(CFSTR_FILEDESCRIPTORW);
	object->formats[0].tymed = TYMED_HGLOBAL;
	object->formats[1].cfFormat = RegisterClipboardFormatW(WIN32_CFSTR_FILECONTENTS);
	object->formats[1].tymed = TYMED_ISTREAM;
	if (text)
	{
		object->formats[2].cfFormat = CF_UNICODETEXT;
		object->formats[2].tymed = TYMED_HGLOBAL;
	}
	return object;

fail:
	Win32DataObject_Delete(object);
	return nullptr;
}

static void enum_format_copy(FORMATETC* dst, const FORMATETC* src)
{
	*dst = *src;
	if (src->ptd)
	{
		dst->ptd = CoTaskMemAlloc(sizeof(DVTARGETDEVICE));
		if (dst->ptd)
			*dst->ptd = *src->ptd;
	}
}

static HRESULT STDMETHODCALLTYPE Win32Enum_QueryInterface(IEnumFORMATETC* This, REFIID riid,
                                                          void** ppvObject)
{
	if (!ppvObject)
		return E_INVALIDARG;
	if (IsEqualIID(riid, &IID_IEnumFORMATETC) || IsEqualIID(riid, &IID_IUnknown))
	{
		IEnumFORMATETC_AddRef(This);
		*ppvObject = This;
		return S_OK;
	}
	*ppvObject = nullptr;
	return E_NOINTERFACE;
}

static ULONG STDMETHODCALLTYPE Win32Enum_AddRef(IEnumFORMATETC* This)
{
	Win32EnumFORMATETC* instance = (Win32EnumFORMATETC*)This;
	return instance ? InterlockedIncrement(&instance->ref) : 0;
}

static void Win32Enum_Delete(Win32EnumFORMATETC* instance);

static ULONG STDMETHODCALLTYPE Win32Enum_Release(IEnumFORMATETC* This)
{
	Win32EnumFORMATETC* instance = (Win32EnumFORMATETC*)This;
	if (!instance)
		return 0;
	const LONG count = InterlockedDecrement(&instance->ref);
	if (count == 0)
		Win32Enum_Delete(instance);
	return count;
}

static HRESULT STDMETHODCALLTYPE Win32Enum_Next(IEnumFORMATETC* This, ULONG count,
                                                FORMATETC* elements, ULONG* fetched)
{
	Win32EnumFORMATETC* instance = (Win32EnumFORMATETC*)This;
	if (!instance || !elements || (count == 0))
		return E_INVALIDARG;

	ULONG copied = 0;
	while ((instance->index < instance->count) && (copied < count))
		enum_format_copy(&elements[copied++], &instance->formats[instance->index++]);
	if (fetched)
		*fetched = copied;
	return (copied == count) ? S_OK : S_FALSE;
}

static HRESULT STDMETHODCALLTYPE Win32Enum_Skip(IEnumFORMATETC* This, ULONG count)
{
	Win32EnumFORMATETC* instance = (Win32EnumFORMATETC*)This;
	if (!instance)
		return E_INVALIDARG;
	if (count > instance->count - instance->index)
		return S_FALSE;
	instance->index += count;
	return S_OK;
}

static HRESULT STDMETHODCALLTYPE Win32Enum_Reset(IEnumFORMATETC* This)
{
	Win32EnumFORMATETC* instance = (Win32EnumFORMATETC*)This;
	if (!instance)
		return E_INVALIDARG;
	instance->index = 0;
	return S_OK;
}

static HRESULT STDMETHODCALLTYPE Win32Enum_Clone(IEnumFORMATETC* This, IEnumFORMATETC** clone)
{
	Win32EnumFORMATETC* instance = (Win32EnumFORMATETC*)This;
	if (!instance || !clone)
		return E_INVALIDARG;
	return Win32Enum_Create(instance->formats, instance->count, instance->index, clone);
}

static const IEnumFORMATETCVtbl cWin32EnumVtbl = { Win32Enum_QueryInterface, Win32Enum_AddRef,
	                                               Win32Enum_Release,        Win32Enum_Next,
	                                               Win32Enum_Skip,           Win32Enum_Reset,
	                                               Win32Enum_Clone };

static void Win32Enum_Delete(Win32EnumFORMATETC* instance)
{
	if (!instance)
		return;
	for (ULONG x = 0; x < instance->count; x++)
	{
		if (instance->formats[x].ptd)
			CoTaskMemFree(instance->formats[x].ptd);
	}
	free(instance->formats);
	free(instance);
}

static HRESULT Win32Enum_Create(const FORMATETC* formats, ULONG count, ULONG index,
                                IEnumFORMATETC** enum_out)
{
	if (!formats || !enum_out)
		return E_INVALIDARG;

	Win32EnumFORMATETC* instance = calloc(1, sizeof(*instance));
	if (!instance)
		return E_OUTOFMEMORY;
	instance->formats = calloc(count, sizeof(FORMATETC));
	if (!instance->formats)
	{
		free(instance);
		return E_OUTOFMEMORY;
	}
	for (ULONG x = 0; x < count; x++)
		enum_format_copy(&instance->formats[x], &formats[x]);

	instance->iface.lpVtbl = (IEnumFORMATETCVtbl*)&cWin32EnumVtbl;
	instance->ref = 1;
	instance->count = count;
	instance->index = index;
	*enum_out = (IEnumFORMATETC*)instance;
	return S_OK;
}

static BOOL mime_is_uri_list(const char* mime)
{
	return mime && (strcmp(mime, "text/uri-list") == 0);
}

static BOOL mime_is_textual(const char* mime)
{
	return mime && (strncmp(mime, "text/", 5) == 0) && !mime_is_uri_list(mime);
}

BOOL cliprdr_file_win32_offer(CliprdrFileWin32Transfer* transfer, UINT32 generation,
                              const void* data, size_t size, const char** mime_types,
                              size_t mime_count, cliprdr_file_context_data_fkt data_fkt,
                              void* data_userdata)
{
	if (!transfer || !data || (size == 0))
		return FALSE;

	BOOL text = FALSE;
	for (size_t x = 0; x < mime_count; x++)
	{
		if (mime_is_textual(mime_types[x]))
		{
			text = TRUE;
			break;
		}
	}

	const HRESULT init = OleInitialize(nullptr);
	if (FAILED(init))
		return FALSE;

	Win32DataObject* object = Win32DataObject_New(transfer, generation, data, size, text);
	if (!object)
	{
		OleUninitialize();
		return FALSE;
	}

	IDataObject* iobject = (IDataObject*)object;
	if (OleSetClipboard(iobject) != S_OK)
	{
		IDataObject_Release(iobject);
		OleUninitialize();
		return FALSE;
	}

	/* Delayed rendering needs OLE on the clipboard thread. Keep the first initialization
	 * alive, but balance the extra reference when OLE was already initialized. */
	if (init == S_FALSE)
		OleUninitialize();

	IDataObject* old = nullptr;
	clipboard_lock();
	old = s_current_clipboard;
	s_current_clipboard = iobject; /* keep the object's initial reference here */
	s_data_fkt = data_fkt;
	s_data_userdata = data_userdata;
	s_current_serial = object->serial;
	clipboard_unlock();

	if (old)
		IDataObject_Release(old);

	WLog_Print(WLog_Get(TAG), WLOG_DEBUG, "offering %" PRIu32 " server files on the clipboard",
	           object->file_count);
	return TRUE;
}

BOOL cliprdr_file_win32_owns_clipboard(CliprdrFileWin32Transfer* transfer)
{
	if (!transfer)
		return FALSE;

	IDataObject* current = nullptr;
	clipboard_lock();
	if (s_current_clipboard && ((Win32DataObject*)s_current_clipboard)->transfer == transfer)
	{
		current = s_current_clipboard;
		IDataObject_AddRef(current);
	}
	clipboard_unlock();

	if (!current)
		return FALSE;

	const HRESULT rc = OleIsCurrentClipboard(current);
	if (rc == S_OK)
	{
		IDataObject_Release(current);
		return TRUE;
	}

	/* The cached object no longer owns the clipboard. Drop it like the offer path drops a
	 * replaced one (swap under the lock, release outside it), but only if it is still the
	 * cached object: a new offer may have replaced it while the lock was released. */
	IDataObject* stale = nullptr;
	clipboard_lock();
	if (s_current_clipboard == current)
	{
		stale = s_current_clipboard;
		s_current_clipboard = nullptr;
	}
	clipboard_unlock();

	IDataObject_Release(current);
	if (stale)
		IDataObject_Release(stale);
	return FALSE;
}

void cliprdr_file_win32_release_clipboard(CliprdrFileWin32Transfer* transfer)
{
	if (!transfer)
		return;

	clipboard_lock();
	if (s_current_clipboard && ((Win32DataObject*)s_current_clipboard)->transfer == transfer)
	{
		s_data_fkt = nullptr;
		s_data_userdata = nullptr;
		s_current_serial = 0;
	}
	clipboard_unlock();
}

typedef struct
{
	char* data;
	size_t length;
	size_t capacity;
} UriListBuilder;

static BOOL builder_append(UriListBuilder* builder, const char* data, size_t size)
{
	if (!builder || (!data && (size != 0)))
		return FALSE;

	if (builder->length + size + 1 > builder->capacity)
	{
		size_t capacity = builder->capacity ? builder->capacity : 1024;
		while (capacity < builder->length + size + 1)
			capacity *= 2;
		char* next = realloc(builder->data, capacity);
		if (!next)
			return FALSE;
		builder->data = next;
		builder->capacity = capacity;
	}

	if (size)
		CopyMemory(builder->data + builder->length, data, size);
	builder->length += size;
	builder->data[builder->length] = '\0';
	return TRUE;
}

static BOOL uri_unreserved(unsigned char c)
{
	if ((c >= 'a') && (c <= 'z'))
		return TRUE;
	if ((c >= 'A') && (c <= 'Z'))
		return TRUE;
	if ((c >= '0') && (c <= '9'))
		return TRUE;
	return (c == '-') || (c == '.') || (c == '_') || (c == '~');
}

static BOOL builder_append_uri_path(UriListBuilder* builder, const char* path)
{
	static const char hex[] = "0123456789ABCDEF";
	for (const unsigned char* cur = (const unsigned char*)path; *cur; cur++)
	{
		const unsigned char c = *cur;
		char encoded[3] = WINPR_C_ARRAY_INIT;
		const char* part = (const char*)cur;
		size_t partlen = 1;
		if (!uri_unreserved(c) && (c != '/') && (c != ':'))
		{
			encoded[0] = '%';
			encoded[1] = hex[c >> 4];
			encoded[2] = hex[c & 0x0f];
			part = encoded;
			partlen = sizeof(encoded);
		}
		if (!builder_append(builder, part, partlen))
			return FALSE;
	}
	return TRUE;
}

static char* normalize_windows_path(char* path)
{
	if (!path)
		return nullptr;

	/* Remove the extended-length prefix. UTF-8 conversion preserves these ASCII bytes. */
	if (strncmp(path, "\\\\?\\UNC\\", 8) == 0)
	{
		const size_t len = strlen(path);
		memmove(path + 2, path + 8, len - 8 + 1);
		path[0] = '\\';
		path[1] = '\\';
	}
	else if (strncmp(path, "\\\\?\\", 4) == 0)
		memmove(path, path + 4, strlen(path) - 4 + 1);

	for (char* cur = path; *cur; cur++)
	{
		if (*cur == '\\')
			*cur = '/';
	}
	return path;
}

static BOOL builder_append_file_uri(UriListBuilder* builder, const char* utf8_path)
{
	char* copy = _strdup(utf8_path);
	if (!copy)
		return FALSE;
	normalize_windows_path(copy);

	const char* prefix = "file:///";
	if ((copy[0] == '/') && (copy[1] == '/'))
		prefix = "file:";
	else if ((((copy[0] >= 'A') && (copy[0] <= 'Z')) || ((copy[0] >= 'a') && (copy[0] <= 'z'))) &&
	         (copy[1] == ':'))
		prefix = "file:///";

	BOOL rc = builder_append(builder, prefix, strlen(prefix)) &&
	          builder_append_uri_path(builder, copy) && builder_append(builder, "\r\n", 2);
	free(copy);
	return rc;
}

static BOOL open_clipboard_retry(void)
{
	for (size_t x = 0; x < 10; x++)
	{
		if (OpenClipboard(nullptr))
			return TRUE;
		Sleep(10);
	}
	return FALSE;
}

char* cliprdr_file_win32_get_uri_list(size_t* size)
{
	if (size)
		*size = 0;

	if (!open_clipboard_retry())
		return nullptr;

	char* result = nullptr;
	UriListBuilder builder = WINPR_C_ARRAY_INIT;
	do
	{
		if (!IsClipboardFormatAvailable(CF_HDROP))
			break;

		HDROP drop = (HDROP)GetClipboardData(CF_HDROP);
		if (!drop)
			break;

		const UINT count = DragQueryFileW(drop, 0xffffffffu, nullptr, 0);
		if (count == 0)
			break;

		for (UINT x = 0; x < count; x++)
		{
			const UINT len = DragQueryFileW(drop, x, nullptr, 0);
			if (len == 0)
				continue;
			WCHAR* path = calloc((size_t)len + 1, sizeof(WCHAR));
			if (!path)
				break;
			if (DragQueryFileW(drop, x, path, len + 1) == 0)
			{
				free(path);
				continue;
			}

			char* utf8 = ConvertWCharToUtf8Alloc(path, nullptr);
			free(path);
			if (!utf8)
				continue;
			if (!builder_append_file_uri(&builder, utf8))
			{
				free(utf8);
				break;
			}
			free(utf8);
		}

		if (builder.length)
		{
			result = builder.data;
			builder.data = nullptr;
			if (size)
				*size = builder.length;
		}
	} while (FALSE);

	free(builder.data);
	(void)CloseClipboard();
	return result;
}

#endif /* WITH_CLIPRDR_FILE_WIN32 */
