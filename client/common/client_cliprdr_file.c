/**
 * FreeRDP: A Remote Desktop Protocol Implementation
 * X11 Clipboard Redirection
 *
 * Copyright 2010-2011 Vic Lee
 * Copyright 2015 Thincast Technologies GmbH
 * Copyright 2015 DI (FH) Martin Haimberger <martin.haimberger@thincast.com>
 * Copyright 2023 Armin Novak <armin.novak@thincast.com>
 * Copyright 2023 Pascal Nowack <Pascal.Nowack@gmx.de>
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

#include <stdlib.h>
#include <errno.h>

#ifdef WITH_FUSE
#define FUSE_USE_VERSION 30
#include <fuse_lowlevel.h>
#endif

#if defined(WITH_FUSE)
#include <sys/mount.h>
#include <sys/stat.h>
#include <errno.h>
#include <time.h>
#endif

#include <winpr/crt.h>
#include <winpr/string.h>
#include <winpr/assert.h>
#include <winpr/interlocked.h>
#include <winpr/image.h>
#include <winpr/stream.h>
#include <winpr/clipboard.h>
#include <winpr/path.h>

#include <freerdp/utils/helpers.h>
#include <freerdp/utils/signal.h>
#include <freerdp/log.h>
#include <freerdp/client/cliprdr.h>
#include <freerdp/channels/channels.h>
#include <freerdp/channels/cliprdr.h>

#include <freerdp/client/client_cliprdr_file.h>

#if defined(WITH_CLIPRDR_FILE_APPLE)
#include <sys/time.h>

#include <winpr/file.h>

#include <freerdp/freerdp.h>
#include <freerdp/settings.h>
#include <freerdp/utils/cliprdr_utils.h>

#include "client_cliprdr_file_apple.h"
#endif

#if defined(WITH_CLIPRDR_FILE_WIN32)
#include <freerdp/utils/cliprdr_utils.h>

#include "client_cliprdr_file_win32.h"
#endif

#if defined(WITH_FUSE)
#define NO_CLIP_DATA_ID (UINT64_C(1) << 32)
#endif

#if defined(WITH_FUSE) || defined(WITH_CLIPRDR_FILE_APPLE)
#define WIN32_FILETIME_TO_UNIX_EPOCH INT64_C(11644473600)
#endif

#if defined(WITH_FUSE)
typedef enum eFuseLowlevelOperationType
{
	FUSE_LL_OPERATION_NONE,
	FUSE_LL_OPERATION_LOOKUP,
	FUSE_LL_OPERATION_GETATTR,
	FUSE_LL_OPERATION_READ,
} FuseLowlevelOperationType;

typedef struct sCliprdrFuseFile CliprdrFuseFile;

struct sCliprdrFuseFile
{
	CliprdrFuseFile* parent;
	wArrayList* children;

	size_t filename_len;
	const char* filename;

	size_t filename_with_root_len;
	char* filename_with_root;
	UINT32 list_idx;
	fuse_ino_t ino;

	BOOL is_directory;
	BOOL is_readonly;

	BOOL has_size;
	UINT64 size;

	BOOL has_last_write_time;
	INT64 last_write_time_unix;

	BOOL has_clip_data_id;
	UINT32 clip_data_id;
	UINT64 nlookup;
	UINT64 open_count;
};

typedef struct
{
	CliprdrFileContext* file_context;

	CliprdrFuseFile* clip_data_dir;

	BOOL has_clip_data_id;
	UINT32 clip_data_id;
	UINT64 references;
	BOOL retired;
} CliprdrFuseClipDataEntry;

typedef struct
{
	CliprdrFileContext* file_context;

	wArrayList* fuse_files;

	BOOL all_files;
	BOOL has_clip_data_id;
	UINT32 clip_data_id;
} FuseFileClearContext;

typedef struct
{
	FuseLowlevelOperationType operation_type;
	CliprdrFileContext* file_context;
	CliprdrFuseFile* fuse_file;
	fuse_req_t fuse_req;
	UINT32 stream_id;
} CliprdrFuseRequest;
#endif

typedef struct
{
	char* name;
	FILE* fp;
	INT64 size;
	BOOL is_directory;
	CliprdrFileContext* context;
} CliprdrLocalFile;

typedef struct
{
	UINT32 lockId;
	BOOL locked;
	size_t count;
	CliprdrLocalFile* files;
	CliprdrFileContext* context;
} CliprdrLocalStream;

struct cliprdr_file_context
{
#if defined(WITH_FUSE)
	/* FUSE related**/
	HANDLE fuse_start_sync;
	HANDLE fuse_stop_sync;
	HANDLE fuse_thread;
	LONG fuse_failed; /* no mount: what the server copies cannot be pasted here */
	struct fuse_session* fuse_sess;
#if FUSE_USE_VERSION < 30
	struct fuse_chan* ch;
#endif

	wHashTable* inode_table;
	wHashTable* dir_table;
	wHashTable* clip_data_table;
	wHashTable* request_table;

	CliprdrFuseClipDataEntry* clip_data_entry_without_id;
	UINT32 current_clip_data_id;

	fuse_ino_t next_ino;
	UINT32 next_clip_data_id;
	UINT32 next_stream_id;
#endif

#if defined(WITH_CLIPRDR_FILE_APPLE)
	/* The pending FILECONTENTS request of the download queue, answered on the channel
	 * thread */
	CRITICAL_SECTION apple_lock;
	BOOL apple_cancelled;
	UINT32 apple_generation; /* changes with the server clipboard, see apple_lock */
	HANDLE apple_contents_event;
	UINT32 apple_stream_id;
	BOOL apple_contents_pending; /* apple_stream_id was requested and has no reply yet */
	BOOL apple_contents_success;
	BYTE* apple_contents_data;
	UINT32 apple_contents_size;
#endif

#if defined(WITH_CLIPRDR_FILE_WIN32)
	CliprdrFileWin32Transfer* win32_transfer;
#endif

	/* File clipping */
	BOOL file_formats_registered;
	UINT32 file_capability_flags;

	UINT32 local_lock_id;

	wHashTable* local_streams;
	wLog* log;
	void* clipboard;
	CliprdrClientContext* context;
	char* path;
	char* exposed_path;
	BYTE server_data_hash[WINPR_SHA256_DIGEST_LENGTH];
	BYTE client_data_hash[WINPR_SHA256_DIGEST_LENGTH];
};

#if defined(WITH_FUSE)
static CliprdrFuseFile* get_fuse_file_by_ino(CliprdrFileContext* file_context, fuse_ino_t fuse_ino);

static void fuse_file_free(void* data)
{
	CliprdrFuseFile* fuse_file = data;

	if (!fuse_file)
		return;

	ArrayList_Free(fuse_file->children);
	free(fuse_file->filename_with_root);

	free(fuse_file);
}

WINPR_ATTR_FORMAT_ARG(1, 2)
WINPR_ATTR_MALLOC(fuse_file_free, 1)
WINPR_ATTR_NODISCARD
static CliprdrFuseFile* fuse_file_new(WINPR_FORMAT_ARG const char* fmt, ...)
{
	CliprdrFuseFile* file = calloc(1, sizeof(CliprdrFuseFile));
	if (!file)
		return nullptr;

	file->children = ArrayList_New(FALSE);
	if (!file->children)
		goto fail;

	WINPR_ASSERT(fmt);

	{
		va_list ap = WINPR_C_ARRAY_INIT;
		va_start(ap, fmt);
		const int rc =
		    winpr_vasprintf(&file->filename_with_root, &file->filename_with_root_len, fmt, ap);
		va_end(ap);

		if (rc < 0)
			goto fail;
	}

	if (file->filename_with_root && (file->filename_with_root_len > 0))
	{
		file->filename_len = 0;
		file->filename = strrchr(file->filename_with_root, '/') + 1;
		if (file->filename)
			file->filename_len = strnlen(file->filename, file->filename_with_root_len);
	}
	return file;
fail:
	fuse_file_free(file);
	return nullptr;
}

static void clip_data_entry_free(void* data)
{
	CliprdrFuseClipDataEntry* clip_data_entry = data;

	if (!clip_data_entry)
		return;

	if (clip_data_entry->has_clip_data_id)
	{
		CliprdrFileContext* file_context = clip_data_entry->file_context;
		CLIPRDR_UNLOCK_CLIPBOARD_DATA unlock_clipboard_data = WINPR_C_ARRAY_INIT;

		WINPR_ASSERT(file_context);

		unlock_clipboard_data.common.msgType = CB_UNLOCK_CLIPDATA;
		unlock_clipboard_data.clipDataId = clip_data_entry->clip_data_id;

		const UINT rc = file_context->context->ClientUnlockClipboardData(file_context->context,
		                                                                 &unlock_clipboard_data);
		if (rc != CHANNEL_RC_OK)
			WLog_Print(file_context->log, WLOG_DEBUG,
			           "ClientUnlockClipboardData failed with %" PRIu32, rc);

		clip_data_entry->has_clip_data_id = FALSE;

		WLog_Print(file_context->log, WLOG_DEBUG, "Destroyed ClipDataEntry with id %u",
		           clip_data_entry->clip_data_id);
	}

	free(clip_data_entry);
}

static BOOL does_server_support_clipdata_locking(CliprdrFileContext* file_context)
{
	WINPR_ASSERT(file_context);

	return (cliprdr_file_context_remote_get_flags(file_context) & CB_CAN_LOCK_CLIPDATA) != 0;
}

/* The inode table lock protects both the files and their clipboard references. */
static CliprdrFuseClipDataEntry* entry_for_file(CliprdrFileContext* context,
                                                const CliprdrFuseFile* file)
{
	if (!file->has_clip_data_id)
		return nullptr;
	return HashTable_GetItemValue(context->clip_data_table, (void*)(uintptr_t)file->clip_data_id);
}

static void reference_file(CliprdrFileContext* context, CliprdrFuseFile* file, UINT64 count)
{
	CliprdrFuseClipDataEntry* entry = entry_for_file(context, file);
	if (entry)
		entry->references += count;
}

static void unreference_file(CliprdrFileContext* context, CliprdrFuseFile* file, UINT64 count)
{
	CliprdrFuseClipDataEntry* entry = entry_for_file(context, file);
	if (entry)
	{
		WINPR_ASSERT(entry->references >= count);
		entry->references -= count;
	}
}

static void cliprdr_fuse_request_free(void* data)
{
	CliprdrFuseRequest* request = data;
	if (!request)
		return;
	unreference_file(request->file_context, request->fuse_file, 1);
	free(request);
}

static UINT32 get_next_free_clip_data_id(CliprdrFileContext* file_context)
{
	UINT32 clip_data_id = 0;

	WINPR_ASSERT(file_context);

	HashTable_Lock(file_context->inode_table);
	clip_data_id = file_context->next_clip_data_id;
	while (clip_data_id == 0 ||
	       HashTable_GetItemValue(file_context->clip_data_table, (void*)(uintptr_t)clip_data_id))
		++clip_data_id;

	file_context->next_clip_data_id = clip_data_id + 1;
	HashTable_Unlock(file_context->inode_table);

	return clip_data_id;
}

static CliprdrFuseClipDataEntry* clip_data_entry_new(CliprdrFileContext* file_context,
                                                     BOOL needs_clip_data_id)
{
	CliprdrFuseClipDataEntry* clip_data_entry = nullptr;
	CLIPRDR_LOCK_CLIPBOARD_DATA lock_clipboard_data = WINPR_C_ARRAY_INIT;

	WINPR_ASSERT(file_context);

	clip_data_entry = calloc(1, sizeof(CliprdrFuseClipDataEntry));
	if (!clip_data_entry)
		return nullptr;

	clip_data_entry->file_context = file_context;
	clip_data_entry->clip_data_id = get_next_free_clip_data_id(file_context);

	if (!needs_clip_data_id)
		return clip_data_entry;

	lock_clipboard_data.common.msgType = CB_LOCK_CLIPDATA;
	lock_clipboard_data.clipDataId = clip_data_entry->clip_data_id;

	if (file_context->context->ClientLockClipboardData(file_context->context, &lock_clipboard_data))
	{
		HashTable_Lock(file_context->inode_table);
		clip_data_entry_free(clip_data_entry);
		HashTable_Unlock(file_context->inode_table);
		return nullptr;
	}
	clip_data_entry->has_clip_data_id = TRUE;

	WLog_Print(file_context->log, WLOG_DEBUG, "Created ClipDataEntry with id %u",
	           clip_data_entry->clip_data_id);

	return clip_data_entry;
}

static BOOL should_remove_fuse_file(CliprdrFuseFile* fuse_file, BOOL all_files,
                                    BOOL has_clip_data_id, UINT32 clip_data_id)
{
	if (all_files)
		return TRUE;

	if (fuse_file->ino == FUSE_ROOT_ID)
		return FALSE;
	if (!fuse_file->has_clip_data_id && !has_clip_data_id)
		return TRUE;
	if (fuse_file->has_clip_data_id && has_clip_data_id &&
	    (fuse_file->clip_data_id == clip_data_id))
		return TRUE;

	return FALSE;
}

static BOOL maybe_clear_fuse_request(const void* key, void* value, void* arg)
{
	CliprdrFuseRequest* fuse_request = value;
	FuseFileClearContext* clear_context = arg;
	CliprdrFileContext* file_context = clear_context->file_context;
	CliprdrFuseFile* fuse_file = fuse_request->fuse_file;

	WINPR_ASSERT(file_context);

	if (!should_remove_fuse_file(fuse_file, clear_context->all_files,
	                             clear_context->has_clip_data_id, clear_context->clip_data_id))
		return TRUE;

	WLog_Print(file_context->log, WLOG_TRACE, "Clearing FileContentsRequest for file \"%s\"",
	           fuse_file->filename_with_root);

	fuse_reply_err(fuse_request->fuse_req, EIO);
	HashTable_Remove(file_context->request_table, key);

	return TRUE;
}

static BOOL maybe_steal_inode(const void* key, void* value, void* arg)
{
	CliprdrFuseFile* fuse_file = value;
	FuseFileClearContext* clear_context = arg;
	CliprdrFileContext* file_context = clear_context->file_context;

	WINPR_ASSERT(file_context);

	if (should_remove_fuse_file(fuse_file, clear_context->all_files,
	                            clear_context->has_clip_data_id, clear_context->clip_data_id))
	{
		if (!ArrayList_Append(clear_context->fuse_files, fuse_file))
			WLog_Print(file_context->log, WLOG_ERROR,
			           "Failed to append FUSE file to list for deletion");

		if (!clear_context->all_files && fuse_file->is_directory)
		{
			HashTable_Remove(file_context->dir_table, fuse_file->filename_with_root);
		}
		HashTable_Remove(file_context->inode_table, key);
	}

	return TRUE;
}

static BOOL notify_delete_child(void* data, WINPR_ATTR_UNUSED size_t index, va_list ap)
{
	CliprdrFuseFile* child = data;

	WINPR_ASSERT(child);

	CliprdrFileContext* file_context = va_arg(ap, CliprdrFileContext*);
	CliprdrFuseFile* parent = va_arg(ap, CliprdrFuseFile*);

	WINPR_ASSERT(file_context);
	WINPR_ASSERT(parent);

	WINPR_ASSERT(file_context->fuse_sess);
	fuse_lowlevel_notify_delete(file_context->fuse_sess, parent->ino, child->ino, child->filename,
	                            child->filename_len);

	return TRUE;
}

static BOOL invalidate_inode(void* data, WINPR_ATTR_UNUSED size_t index, va_list ap)
{
	CliprdrFuseFile* fuse_file = data;

	WINPR_ASSERT(fuse_file);

	CliprdrFileContext* file_context = va_arg(ap, CliprdrFileContext*);
	WINPR_ASSERT(file_context);
	WINPR_ASSERT(file_context->fuse_sess);

	const BOOL res =
	    ArrayList_ForEach(fuse_file->children, notify_delete_child, file_context, fuse_file);

	WLog_Print(file_context->log, WLOG_TRACE, "Invalidating inode %lu for file \"%s\"",
	           fuse_file->ino, fuse_file->filename);
	fuse_lowlevel_notify_inval_inode(file_context->fuse_sess, fuse_file->ino, 0, 0);
	WLog_Print(file_context->log, WLOG_DEBUG, "Inode %lu invalidated", fuse_file->ino);

	return res;
}

WINPR_ATTR_NODISCARD
static bool clear_selection(CliprdrFileContext* file_context, BOOL all_selections,
                            CliprdrFuseClipDataEntry* clip_data_entry, BOOL notify)
{
	bool res = true;
	FuseFileClearContext clear_context = WINPR_C_ARRAY_INIT;
	CliprdrFuseFile* clip_data_dir = nullptr;

	WINPR_ASSERT(file_context);

	clear_context.file_context = file_context;
	clear_context.fuse_files = ArrayList_New(FALSE);
	WINPR_ASSERT(clear_context.fuse_files);

	wObject* aobj = ArrayList_Object(clear_context.fuse_files);
	WINPR_ASSERT(aobj);
	aobj->fnObjectFree = fuse_file_free;

	if (clip_data_entry)
	{
		clip_data_dir = clip_data_entry->clip_data_dir;
		clip_data_entry->clip_data_dir = nullptr;

		WINPR_ASSERT(clip_data_dir);

		CliprdrFuseFile* root_dir = get_fuse_file_by_ino(file_context, FUSE_ROOT_ID);
		if (root_dir)
			ArrayList_Remove(root_dir->children, clip_data_dir);

		clear_context.has_clip_data_id = clip_data_dir->has_clip_data_id;
		clear_context.clip_data_id = clip_data_dir->clip_data_id;
	}
	clear_context.all_files = all_selections;

	if (clip_data_entry && clip_data_entry->has_clip_data_id)
		WLog_Print(file_context->log, WLOG_DEBUG, "Clearing selection for clipDataId %u",
		           clip_data_entry->clip_data_id);
	else
		WLog_Print(file_context->log, WLOG_DEBUG, "Clearing selection%s",
		           all_selections ? "s" : "");

	if (!HashTable_Foreach(file_context->request_table, maybe_clear_fuse_request, &clear_context))
		res = false;
	if (all_selections)
	{
		HashTable_Clear(file_context->dir_table);
	}
	if (!HashTable_Foreach(file_context->inode_table, maybe_steal_inode, &clear_context))
		res = false;
	if (notify)
		HashTable_Unlock(file_context->inode_table);

	if (notify && file_context->fuse_sess)
	{
		/*
		 * fuse_lowlevel_notify_inval_inode() is a blocking operation. If we receive a
		 * FUSE request (e.g. read()), then FUSE would block in read(), since the
		 * mutex of the inode_table would still be locked, if we wouldn't unlock it
		 * here.
		 * So, to avoid a deadlock here, unlock the mutex and reply all incoming
		 * operations with -ENOENT until the invalidation process is complete.
		 */
		if (!ArrayList_ForEach(clear_context.fuse_files, invalidate_inode, file_context))
			res = false;
		CliprdrFuseFile* root_dir = get_fuse_file_by_ino(file_context, FUSE_ROOT_ID);
		if (clip_data_dir && root_dir)
		{
			fuse_lowlevel_notify_delete(file_context->fuse_sess, root_dir->ino, clip_data_dir->ino,
			                            clip_data_dir->filename, clip_data_dir->filename_len);
		}
	}
	ArrayList_Free(clear_context.fuse_files);

	if (notify)
		HashTable_Lock(file_context->inode_table);
	if (clip_data_entry && clip_data_entry->has_clip_data_id)
		WLog_Print(file_context->log, WLOG_DEBUG, "Selection cleared for clipDataId %u",
		           clip_data_entry->clip_data_id);
	else
		WLog_Print(file_context->log, WLOG_DEBUG, "Selection%s cleared", all_selections ? "s" : "");
	return res;
}

WINPR_ATTR_NODISCARD
static bool clear_entry_selection(CliprdrFuseClipDataEntry* clip_data_entry)
{
	WINPR_ASSERT(clip_data_entry);

	if (!clip_data_entry->clip_data_dir)
		return true;

	return clear_selection(clip_data_entry->file_context, FALSE, clip_data_entry, TRUE);
}

WINPR_ATTR_NODISCARD
static bool clear_no_cdi_entry(CliprdrFileContext* file_context)
{
	BOOL res = true;
	WINPR_ASSERT(file_context);

	WINPR_ASSERT(file_context->inode_table);
	HashTable_Lock(file_context->inode_table);
	if (file_context->clip_data_entry_without_id)
	{
		res = clear_entry_selection(file_context->clip_data_entry_without_id);

		clip_data_entry_free(file_context->clip_data_entry_without_id);
		file_context->clip_data_entry_without_id = nullptr;
	}
	HashTable_Unlock(file_context->inode_table);
	return res;
}

static BOOL prune_clip_data_entry(const void* key, void* value, void* arg)
{
	CliprdrFuseClipDataEntry* entry = value;
	CliprdrFileContext* context = arg;
	if (!entry->retired || entry->references)
		return TRUE;

	/* No kernel references or pending requests remain, so invalidation is unnecessary.
	 * In particular, do not send blocking FUSE notifications from a FUSE callback. */
	if (entry->clip_data_dir && !clear_selection(context, FALSE, entry, FALSE))
		return FALSE;
	return HashTable_Remove(context->clip_data_table, key);
}

static BOOL prune_clip_data_entries(CliprdrFileContext* context)
{
	return HashTable_Foreach(context->clip_data_table, prune_clip_data_entry, context);
}

static UINT retire_current_clip_data(CliprdrFileContext* context)
{
	HashTable_Lock(context->inode_table);
	CliprdrFuseClipDataEntry* entry = HashTable_GetItemValue(
	    context->clip_data_table, (void*)(uintptr_t)context->current_clip_data_id);
	if (entry)
		entry->retired = TRUE;
	context->current_clip_data_id = 0;
	const BOOL rc = prune_clip_data_entries(context);
	HashTable_Unlock(context->inode_table);
	return rc ? CHANNEL_RC_OK : ERROR_INTERNAL_ERROR;
}

static UINT prepare_clip_data_entry_with_id(CliprdrFileContext* file_context)
{
	CliprdrFuseClipDataEntry* clip_data_entry = nullptr;

	WINPR_ASSERT(file_context);

	clip_data_entry = clip_data_entry_new(file_context, TRUE);
	if (!clip_data_entry)
	{
		WLog_Print(file_context->log, WLOG_ERROR, "Failed to create clipDataEntry");
		return ERROR_INTERNAL_ERROR;
	}

	HashTable_Lock(file_context->inode_table);
	if (!HashTable_Insert(file_context->clip_data_table,
	                      (void*)(uintptr_t)clip_data_entry->clip_data_id, clip_data_entry))
	{
		WLog_Print(file_context->log, WLOG_ERROR, "Failed to insert clipDataEntry");
		clip_data_entry_free(clip_data_entry);
		HashTable_Unlock(file_context->inode_table);
		return ERROR_INTERNAL_ERROR;
	}
	HashTable_Unlock(file_context->inode_table);

	// HashTable_Insert owns clip_data_entry
	// NOLINTNEXTLINE(clang-analyzer-unix.Malloc)
	file_context->current_clip_data_id = clip_data_entry->clip_data_id;

	return CHANNEL_RC_OK;
}

static UINT prepare_clip_data_entry_without_id(CliprdrFileContext* file_context)
{
	WINPR_ASSERT(file_context);
	WINPR_ASSERT(!file_context->clip_data_entry_without_id);

	file_context->clip_data_entry_without_id = clip_data_entry_new(file_context, FALSE);
	if (!file_context->clip_data_entry_without_id)
	{
		WLog_Print(file_context->log, WLOG_ERROR, "Failed to create clipDataEntry");
		return ERROR_INTERNAL_ERROR;
	}

	return CHANNEL_RC_OK;
}
#endif

#if defined(WITH_CLIPRDR_FILE_APPLE)
/* The clipboard the server files were offered from is gone: their list indices would address
 * the files of another copy now. Fail the pending FILECONTENTS request of such an offer and
 * every later one. */
static void apple_new_generation(CliprdrFileContext* file)
{
	WINPR_ASSERT(file);

	EnterCriticalSection(&file->apple_lock);
	file->apple_generation++;
	(void)SetEvent(file->apple_contents_event);
	LeaveCriticalSection(&file->apple_lock);
}
#endif

UINT cliprdr_file_context_notify_new_server_format_list(CliprdrFileContext* file_context)
{
	UINT rc = CHANNEL_RC_OK;
	WINPR_ASSERT(file_context);
	WINPR_ASSERT(file_context->context);

#if defined(WITH_FUSE)
	if (!clear_no_cdi_entry(file_context))
		return ERROR_INTERNAL_ERROR;
	rc = retire_current_clip_data(file_context);
	if (rc != CHANNEL_RC_OK)
		return rc;

	if (does_server_support_clipdata_locking(file_context))
		rc = prepare_clip_data_entry_with_id(file_context);
	else
		rc = prepare_clip_data_entry_without_id(file_context);
#endif
#if defined(WITH_CLIPRDR_FILE_APPLE)
	apple_new_generation(file_context);
#endif
#if defined(WITH_CLIPRDR_FILE_WIN32)
	cliprdr_file_win32_transfer_new_generation(file_context->win32_transfer);
#endif
	return rc;
}

UINT cliprdr_file_context_notify_new_client_format_list(CliprdrFileContext* file_context)
{
	WINPR_ASSERT(file_context);
	WINPR_ASSERT(file_context->context);

#if defined(WITH_CLIPRDR_FILE_APPLE)
	apple_new_generation(file_context);
#endif
#if defined(WITH_CLIPRDR_FILE_WIN32)
	cliprdr_file_win32_transfer_new_generation(file_context->win32_transfer);
#endif
#if defined(WITH_FUSE)
	if (!clear_no_cdi_entry(file_context))
		return ERROR_INTERNAL_ERROR;
	return retire_current_clip_data(file_context);
#endif

	return CHANNEL_RC_OK;
}

static CliprdrLocalStream* cliprdr_local_stream_new(CliprdrFileContext* context, UINT32 streamID,
                                                    const char* data, size_t size);
#if defined(WITH_FUSE)
static void cliprdr_file_session_terminate(CliprdrFileContext* file, BOOL stop_thread);
#endif
static BOOL local_stream_discard(const void* key, void* value, void* arg);

WINPR_ATTR_FORMAT_ARG(6, 7)
static void writelog(wLog* log, DWORD level, const char* fname, const char* fkt, size_t line,
                     WINPR_FORMAT_ARG const char* fmt, ...)
{
	if (!WLog_IsLevelActive(log, level))
		return;

	va_list ap = WINPR_C_ARRAY_INIT;
	va_start(ap, fmt);
	WLog_PrintTextMessageVA(log, level, line, fname, fkt, fmt, ap);
	va_end(ap);
}

#if defined(WITH_FUSE)
static CliprdrFuseFile* fuse_file_new_root(CliprdrFileContext* file_context);
static void cliprdr_file_fuse_lookup(fuse_req_t req, fuse_ino_t parent, const char* name);
static void cliprdr_file_fuse_getattr(fuse_req_t req, fuse_ino_t ino, struct fuse_file_info* fi);
static void cliprdr_file_fuse_readdir(fuse_req_t req, fuse_ino_t ino, size_t size, off_t off,
                                      struct fuse_file_info* fi);
static void cliprdr_file_fuse_read(fuse_req_t req, fuse_ino_t ino, size_t size, off_t off,
                                   struct fuse_file_info* fi);
static void cliprdr_file_fuse_open(fuse_req_t req, fuse_ino_t ino, struct fuse_file_info* fi);
static void cliprdr_file_fuse_opendir(fuse_req_t req, fuse_ino_t ino, struct fuse_file_info* fi);

static void cliprdr_file_fuse_forget(fuse_req_t req, fuse_ino_t ino, uint64_t nlookup)
{
	CliprdrFileContext* context = fuse_req_userdata(req);
	HashTable_Lock(context->inode_table);
	CliprdrFuseFile* file = get_fuse_file_by_ino(context, ino);
	if (file)
	{
		const UINT64 count = MIN(nlookup, file->nlookup);
		file->nlookup -= count;
		unreference_file(context, file, count);
	}
	if (!prune_clip_data_entries(context))
		WLog_Print(context->log, WLOG_WARN, "Failed to release retired clipboard data");
	HashTable_Unlock(context->inode_table);
	fuse_reply_none(req);
}

static void cliprdr_file_fuse_release(fuse_req_t req, fuse_ino_t ino,
                                      WINPR_ATTR_UNUSED struct fuse_file_info* info)
{
	CliprdrFileContext* context = fuse_req_userdata(req);
	HashTable_Lock(context->inode_table);
	CliprdrFuseFile* file = get_fuse_file_by_ino(context, ino);
	if (file && file->open_count)
	{
		file->open_count--;
		unreference_file(context, file, 1);
	}
	if (!prune_clip_data_entries(context))
		WLog_Print(context->log, WLOG_WARN, "Failed to release retired clipboard data");
	HashTable_Unlock(context->inode_table);
	fuse_reply_err(req, 0);
}

static const struct fuse_lowlevel_ops cliprdr_file_fuse_oper = {
	.lookup = cliprdr_file_fuse_lookup,
	.forget = cliprdr_file_fuse_forget,
	.release = cliprdr_file_fuse_release,
	.releasedir = cliprdr_file_fuse_release,
	.getattr = cliprdr_file_fuse_getattr,
	.readdir = cliprdr_file_fuse_readdir,
	.open = cliprdr_file_fuse_open,
	.read = cliprdr_file_fuse_read,
	.opendir = cliprdr_file_fuse_opendir,
};

CliprdrFuseFile* get_fuse_file_by_ino(CliprdrFileContext* file_context, fuse_ino_t fuse_ino)
{
	WINPR_ASSERT(file_context);

	return HashTable_GetItemValue(file_context->inode_table, (void*)(uintptr_t)fuse_ino);
}

static CliprdrFuseFile*
get_fuse_file_by_name_from_parent(WINPR_ATTR_UNUSED CliprdrFileContext* file_context,
                                  CliprdrFuseFile* parent, const char* name)
{
	WINPR_ASSERT(file_context);
	WINPR_ASSERT(parent);

	for (size_t i = 0; i < ArrayList_Count(parent->children); ++i)
	{
		CliprdrFuseFile* child = ArrayList_GetItem(parent->children, i);

		WINPR_ASSERT(child);

		if (strncmp(name, child->filename, child->filename_len + 1) == 0)
			return child;
	}

	WLog_Print(file_context->log, WLOG_TRACE,
	           "Requested file \"%s\" in directory \"%s\" does not exist", name, parent->filename);

	return nullptr;
}

static CliprdrFuseRequest* cliprdr_fuse_request_new(CliprdrFileContext* file_context,
                                                    CliprdrFuseFile* fuse_file, fuse_req_t fuse_req,
                                                    FuseLowlevelOperationType operation_type)
{
	CliprdrFuseRequest* fuse_request = nullptr;
	UINT32 stream_id = file_context->next_stream_id;

	WINPR_ASSERT(file_context);
	WINPR_ASSERT(fuse_file);

	fuse_request = calloc(1, sizeof(CliprdrFuseRequest));
	if (!fuse_request)
	{
		WLog_Print(file_context->log, WLOG_ERROR, "Failed to allocate FUSE request for file \"%s\"",
		           fuse_file->filename_with_root);
		return nullptr;
	}

	fuse_request->file_context = file_context;
	fuse_request->fuse_file = fuse_file;
	fuse_request->fuse_req = fuse_req;
	fuse_request->operation_type = operation_type;

	while (stream_id == 0 ||
	       HashTable_GetItemValue(file_context->request_table, (void*)(uintptr_t)stream_id))
		++stream_id;
	fuse_request->stream_id = stream_id;

	file_context->next_stream_id = stream_id + 1;

	if (!HashTable_Insert(file_context->request_table, (void*)(uintptr_t)fuse_request->stream_id,
	                      fuse_request))
	{
		WLog_Print(file_context->log, WLOG_ERROR, "Failed to track FUSE request for file \"%s\"",
		           fuse_file->filename_with_root);
		free(fuse_request);
		return nullptr;
	}

	reference_file(file_context, fuse_file, 1);
	return fuse_request;
}

static BOOL request_file_size_async(CliprdrFileContext* file_context, CliprdrFuseFile* fuse_file,
                                    fuse_req_t fuse_req, FuseLowlevelOperationType operation_type)
{
	CliprdrFuseRequest* fuse_request = nullptr;
	CLIPRDR_FILE_CONTENTS_REQUEST file_contents_request = WINPR_C_ARRAY_INIT;

	WINPR_ASSERT(file_context);
	WINPR_ASSERT(fuse_file);

	fuse_request = cliprdr_fuse_request_new(file_context, fuse_file, fuse_req, operation_type);
	if (!fuse_request)
		return FALSE;

	file_contents_request.common.msgType = CB_FILECONTENTS_REQUEST;
	file_contents_request.streamId = fuse_request->stream_id;
	file_contents_request.listIndex = fuse_file->list_idx;
	file_contents_request.dwFlags = FILECONTENTS_SIZE;
	file_contents_request.cbRequested = 0x8;
	file_contents_request.haveClipDataId = fuse_file->has_clip_data_id;
	file_contents_request.clipDataId = fuse_file->clip_data_id;

	if (file_context->context->ClientFileContentsRequest(file_context->context,
	                                                     &file_contents_request))
	{
		WLog_Print(file_context->log, WLOG_ERROR,
		           "Failed to send FileContentsRequest for file \"%s\"",
		           fuse_file->filename_with_root);
		HashTable_Remove(file_context->request_table, (void*)(uintptr_t)fuse_request->stream_id);
		return FALSE;
	}
	// NOLINTNEXTLINE(clang-analyzer-unix.Malloc)
	WLog_Print(file_context->log, WLOG_TRACE,
	           "Requested file size for file \"%s\" with stream id %u", fuse_file->filename,
	           fuse_request->stream_id);

	// NOLINTNEXTLINE(clang-analyzer-unix.Malloc)
	return TRUE;
}

WINPR_ATTR_NODISCARD
static BOOL write_file_attributes(CliprdrFuseFile* fuse_file, struct stat* attr)
{
	memset(attr, 0, sizeof(struct stat));

	if (!fuse_file || (fuse_file->size > INT64_MAX))
		return FALSE;

	attr->st_ino = fuse_file->ino;
	if (fuse_file->is_directory)
	{
		attr->st_mode = S_IFDIR | (fuse_file->is_readonly ? 0555 : 0755);
		attr->st_nlink = 2;
	}
	else
	{
		attr->st_mode = S_IFREG | (fuse_file->is_readonly ? 0444 : 0644);
		attr->st_nlink = 1;
		attr->st_size = WINPR_ASSERTING_INT_CAST(off_t, fuse_file->size);
	}
	attr->st_uid = getuid();
	attr->st_gid = getgid();
	attr->st_atime = attr->st_mtime = attr->st_ctime =
	    (fuse_file->has_last_write_time ? fuse_file->last_write_time_unix : time(nullptr));
	return TRUE;
}

static void cliprdr_file_fuse_lookup(fuse_req_t fuse_req, fuse_ino_t parent_ino, const char* name)
{
	CliprdrFileContext* file_context = fuse_req_userdata(fuse_req);
	CliprdrFuseFile* parent = nullptr;
	CliprdrFuseFile* fuse_file = nullptr;
	struct fuse_entry_param entry = WINPR_C_ARRAY_INIT;

	WINPR_ASSERT(file_context);

	HashTable_Lock(file_context->inode_table);
	if (!(parent = get_fuse_file_by_ino(file_context, parent_ino)) || !parent->is_directory)
	{
		HashTable_Unlock(file_context->inode_table);
		fuse_reply_err(fuse_req, ENOENT);
		return;
	}
	if (!(fuse_file = get_fuse_file_by_name_from_parent(file_context, parent, name)))
	{
		HashTable_Unlock(file_context->inode_table);
		fuse_reply_err(fuse_req, ENOENT);
		return;
	}

	WLog_Print(file_context->log, WLOG_TRACE, "lookup() has been called for \"%s\"", name);
	WLog_Print(file_context->log, WLOG_TRACE, "Parent is \"%s\", child is \"%s\"",
	           parent->filename_with_root, fuse_file->filename_with_root);

	if (!fuse_file->is_directory && !fuse_file->has_size)
	{
		BOOL result = 0;

		result =
		    request_file_size_async(file_context, fuse_file, fuse_req, FUSE_LL_OPERATION_LOOKUP);
		HashTable_Unlock(file_context->inode_table);

		if (!result)
			fuse_reply_err(fuse_req, EIO);

		return;
	}

	entry.ino = fuse_file->ino;
	if (!write_file_attributes(fuse_file, &entry.attr))
	{
		HashTable_Unlock(file_context->inode_table);
		fuse_reply_err(fuse_req, ERANGE);
		return;
	}
	entry.attr_timeout = 1.0;
	entry.entry_timeout = 1.0;
	fuse_file->nlookup++;
	reference_file(file_context, fuse_file, 1);
	if (fuse_reply_entry(fuse_req, &entry) != 0)
	{
		fuse_file->nlookup--;
		unreference_file(file_context, fuse_file, 1);
	}
	HashTable_Unlock(file_context->inode_table);
}

static void cliprdr_file_fuse_getattr(fuse_req_t fuse_req, fuse_ino_t fuse_ino,
                                      WINPR_ATTR_UNUSED struct fuse_file_info* file_info)
{
	CliprdrFileContext* file_context = fuse_req_userdata(fuse_req);
	CliprdrFuseFile* fuse_file = nullptr;
	struct stat attr = WINPR_C_ARRAY_INIT;

	WINPR_ASSERT(file_context);

	HashTable_Lock(file_context->inode_table);
	if (!(fuse_file = get_fuse_file_by_ino(file_context, fuse_ino)))
	{
		HashTable_Unlock(file_context->inode_table);
		fuse_reply_err(fuse_req, ENOENT);
		return;
	}

	WLog_Print(file_context->log, WLOG_TRACE, "getattr() has been called for file \"%s\"",
	           fuse_file->filename_with_root);

	if (!fuse_file->is_directory && !fuse_file->has_size)
	{
		BOOL result = 0;

		result =
		    request_file_size_async(file_context, fuse_file, fuse_req, FUSE_LL_OPERATION_GETATTR);
		HashTable_Unlock(file_context->inode_table);

		if (!result)
			fuse_reply_err(fuse_req, EIO);

		return;
	}

	if (!write_file_attributes(fuse_file, &attr))
	{
		fuse_reply_err(fuse_req, ERANGE);
		HashTable_Unlock(file_context->inode_table);
		return;
	}
	HashTable_Unlock(file_context->inode_table);

	fuse_reply_attr(fuse_req, &attr, 1.0);
}

static void cliprdr_file_fuse_open(fuse_req_t fuse_req, fuse_ino_t fuse_ino,
                                   struct fuse_file_info* file_info)
{
	CliprdrFileContext* file_context = fuse_req_userdata(fuse_req);
	CliprdrFuseFile* fuse_file = nullptr;

	WINPR_ASSERT(file_context);

	HashTable_Lock(file_context->inode_table);
	if (!(fuse_file = get_fuse_file_by_ino(file_context, fuse_ino)))
	{
		HashTable_Unlock(file_context->inode_table);
		fuse_reply_err(fuse_req, ENOENT);
		return;
	}
	if (fuse_file->is_directory)
	{
		HashTable_Unlock(file_context->inode_table);
		fuse_reply_err(fuse_req, EISDIR);
		return;
	}

	if ((file_info->flags & O_ACCMODE) != O_RDONLY)
	{
		HashTable_Unlock(file_context->inode_table);
		fuse_reply_err(fuse_req, EACCES);
		return;
	}

	/* Important for KDE to get file correctly */
	file_info->direct_io = 1;

	fuse_file->open_count++;
	reference_file(file_context, fuse_file, 1);
	if (fuse_reply_open(fuse_req, file_info) != 0)
	{
		fuse_file->open_count--;
		unreference_file(file_context, fuse_file, 1);
	}
	HashTable_Unlock(file_context->inode_table);
}

static BOOL request_file_range_async(CliprdrFileContext* file_context, CliprdrFuseFile* fuse_file,
                                     fuse_req_t fuse_req, off_t offset, size_t requested_size)
{
	CLIPRDR_FILE_CONTENTS_REQUEST file_contents_request = WINPR_C_ARRAY_INIT;

	WINPR_ASSERT(file_context);
	WINPR_ASSERT(fuse_file);

	if (requested_size > UINT32_MAX)
		return FALSE;

	CliprdrFuseRequest* fuse_request =
	    cliprdr_fuse_request_new(file_context, fuse_file, fuse_req, FUSE_LL_OPERATION_READ);
	if (!fuse_request)
		return FALSE;

	file_contents_request.common.msgType = CB_FILECONTENTS_REQUEST;
	file_contents_request.streamId = fuse_request->stream_id;
	file_contents_request.listIndex = fuse_file->list_idx;
	file_contents_request.dwFlags = FILECONTENTS_RANGE;
	file_contents_request.nPositionLow = (UINT32)(offset & 0xFFFFFFFF);
	file_contents_request.nPositionHigh = (UINT32)((offset >> 32) & 0xFFFFFFFF);
	file_contents_request.cbRequested = (UINT32)requested_size;
	file_contents_request.haveClipDataId = fuse_file->has_clip_data_id;
	file_contents_request.clipDataId = fuse_file->clip_data_id;

	if (file_context->context->ClientFileContentsRequest(file_context->context,
	                                                     &file_contents_request))
	{
		WLog_Print(file_context->log, WLOG_ERROR,
		           "Failed to send FileContentsRequest for file \"%s\"",
		           fuse_file->filename_with_root);
		HashTable_Remove(file_context->request_table, (void*)(uintptr_t)fuse_request->stream_id);
		return FALSE;
	}

	// file_context->request_table owns fuse_request
	// NOLINTBEGIN(clang-analyzer-unix.Malloc)
	WLog_Print(file_context->log, WLOG_TRACE,
	           "Requested file range (%zu Bytes at offset %ld) for file \"%s\" with stream id %u",
	           requested_size, offset, fuse_file->filename, fuse_request->stream_id);

	return TRUE;
	// NOLINTEND(clang-analyzer-unix.Malloc)
}

static void cliprdr_file_fuse_read(fuse_req_t fuse_req, fuse_ino_t fuse_ino, size_t size,
                                   off_t offset, WINPR_ATTR_UNUSED struct fuse_file_info* file_info)
{
	CliprdrFileContext* file_context = fuse_req_userdata(fuse_req);
	CliprdrFuseFile* fuse_file = nullptr;
	BOOL result = 0;

	WINPR_ASSERT(file_context);

	HashTable_Lock(file_context->inode_table);
	if (!(fuse_file = get_fuse_file_by_ino(file_context, fuse_ino)))
	{
		HashTable_Unlock(file_context->inode_table);
		fuse_reply_err(fuse_req, ENOENT);
		return;
	}
	if (fuse_file->is_directory)
	{
		HashTable_Unlock(file_context->inode_table);
		fuse_reply_err(fuse_req, EISDIR);
		return;
	}
	if (!fuse_file->has_size || (offset < 0) || ((size_t)offset > fuse_file->size))
	{
		HashTable_Unlock(file_context->inode_table);
		fuse_reply_err(fuse_req, EINVAL);
		return;
	}

	size = MIN(size, 8ULL * 1024ULL * 1024ULL);

	result = request_file_range_async(file_context, fuse_file, fuse_req, offset, size);
	HashTable_Unlock(file_context->inode_table);

	if (!result)
		fuse_reply_err(fuse_req, EIO);
}

static void cliprdr_file_fuse_opendir(fuse_req_t fuse_req, fuse_ino_t fuse_ino,
                                      struct fuse_file_info* file_info)
{
	CliprdrFileContext* file_context = fuse_req_userdata(fuse_req);
	CliprdrFuseFile* fuse_file = nullptr;

	WINPR_ASSERT(file_context);

	HashTable_Lock(file_context->inode_table);
	if (!(fuse_file = get_fuse_file_by_ino(file_context, fuse_ino)))
	{
		HashTable_Unlock(file_context->inode_table);
		fuse_reply_err(fuse_req, ENOENT);
		return;
	}
	if (!fuse_file->is_directory)
	{
		HashTable_Unlock(file_context->inode_table);
		fuse_reply_err(fuse_req, ENOTDIR);
		return;
	}

	if ((file_info->flags & O_ACCMODE) != O_RDONLY)
	{
		HashTable_Unlock(file_context->inode_table);
		fuse_reply_err(fuse_req, EACCES);
		return;
	}

	fuse_file->open_count++;
	reference_file(file_context, fuse_file, 1);
	if (fuse_reply_open(fuse_req, file_info) != 0)
	{
		fuse_file->open_count--;
		unreference_file(file_context, fuse_file, 1);
	}
	HashTable_Unlock(file_context->inode_table);
}

static void cliprdr_file_fuse_readdir(fuse_req_t fuse_req, fuse_ino_t fuse_ino, size_t max_size,
                                      off_t offset,
                                      WINPR_ATTR_UNUSED struct fuse_file_info* file_info)
{
	CliprdrFileContext* file_context = fuse_req_userdata(fuse_req);
	CliprdrFuseFile* fuse_file = nullptr;
	CliprdrFuseFile* child = nullptr;
	struct stat attr = WINPR_C_ARRAY_INIT;
	size_t written_size = 0;
	size_t entry_size = 0;
	char* filename = nullptr;
	char* buf = nullptr;

	WINPR_ASSERT(file_context);

	HashTable_Lock(file_context->inode_table);
	if (!(fuse_file = get_fuse_file_by_ino(file_context, fuse_ino)))
	{
		HashTable_Unlock(file_context->inode_table);
		fuse_reply_err(fuse_req, ENOENT);
		return;
	}
	if (!fuse_file->is_directory)
	{
		HashTable_Unlock(file_context->inode_table);
		fuse_reply_err(fuse_req, ENOTDIR);
		return;
	}

	WLog_Print(file_context->log, WLOG_TRACE, "Reading directory \"%s\" at offset %ld",
	           fuse_file->filename_with_root, offset);

	if ((offset < 0) || ((size_t)offset >= ArrayList_Count(fuse_file->children)))
	{
		HashTable_Unlock(file_context->inode_table);
		fuse_reply_buf(fuse_req, nullptr, 0);
		return;
	}

	buf = calloc(max_size, sizeof(char));
	if (!buf)
	{
		HashTable_Unlock(file_context->inode_table);
		fuse_reply_err(fuse_req, ENOMEM);
		return;
	}
	written_size = 0;

	for (off_t i = offset; i < 2; ++i)
	{
		if (i == 0)
		{
			if (!write_file_attributes(fuse_file, &attr))
			{
				HashTable_Unlock(file_context->inode_table);
				fuse_reply_err(fuse_req, ERANGE);
				free(buf);
				return;
			}

			filename = ".";
		}
		else if (i == 1)
		{
			if (!write_file_attributes(fuse_file->parent, &attr))
			{
				HashTable_Unlock(file_context->inode_table);
				fuse_reply_err(fuse_req, ERANGE);
				free(buf);
				return;
			}
			attr.st_ino = fuse_file->parent ? attr.st_ino : FUSE_ROOT_ID;
			attr.st_mode = fuse_file->parent ? attr.st_mode : 0555;
			filename = "..";
		}
		else
		{
			WINPR_ASSERT(FALSE);
		}

		/**
		 * buf needs to be large enough to hold the entry. If it's not, then the
		 * entry is not filled in but the size of the entry is still returned.
		 */
		entry_size = fuse_add_direntry(fuse_req, buf + written_size, max_size - written_size,
		                               filename, &attr, i + 1);
		if (entry_size > max_size - written_size)
			break;

		written_size += entry_size;
	}

	for (size_t j = 0, i = 2; j < ArrayList_Count(fuse_file->children); ++j, ++i)
	{
		if (i < (size_t)offset)
			continue;

		child = ArrayList_GetItem(fuse_file->children, j);

		if (!write_file_attributes(child, &attr))
		{
			HashTable_Unlock(file_context->inode_table);
			fuse_reply_err(fuse_req, ERANGE);
			free(buf);
			return;
		}

		entry_size =
		    fuse_add_direntry(fuse_req, buf + written_size, max_size - written_size,
		                      child->filename, &attr, WINPR_ASSERTING_INT_CAST(off_t, i + 1));
		if (entry_size > max_size - written_size)
			break;

		written_size += entry_size;
	}
	HashTable_Unlock(file_context->inode_table);

	fuse_reply_buf(fuse_req, buf, written_size);
	free(buf);
}

static void fuse_abort(int sig, const char* signame, void* context)
{
	CliprdrFileContext* file = (CliprdrFileContext*)context;

	if (file)
	{
		WLog_Print(file->log, WLOG_INFO, "signal %s [%d] aborting session", signame, sig);
		cliprdr_file_session_terminate(file, FALSE);
	}
}

static DWORD WINAPI cliprdr_file_fuse_thread(LPVOID arg)
{
	CliprdrFileContext* file = (CliprdrFileContext*)arg;

	WINPR_ASSERT(file);

	WLog_Print(file->log, WLOG_TRACE, "Starting fuse with mountpoint '%s'", file->path);

	struct fuse_args args = FUSE_ARGS_INIT(0, nullptr);
	fuse_opt_add_arg(&args, file->path);
#if defined(__linux__)
	/* fusermount3 releases the mount point if this process dies without unmounting it (SIGKILL,
	 * a crash): otherwise it stays behind, and every access to it fails with ENOTCONN.
	 * Only libfuse's Linux mount code knows the option: elsewhere (mount_bsd.c) it would stay in
	 * the arguments and fuse_session_new would refuse them. */
	fuse_opt_add_arg(&args, "-oauto_unmount");
#endif
	file->fuse_sess = fuse_session_new(&args, &cliprdr_file_fuse_oper,
	                                   sizeof(cliprdr_file_fuse_oper), (void*)file);
	(void)SetEvent(file->fuse_start_sync);

	if (file->fuse_sess != nullptr)
	{
		if (freerdp_add_signal_cleanup_handler(file, fuse_abort))
		{
			if (0 == fuse_session_mount(file->fuse_sess, file->path))
			{
				fuse_session_loop(file->fuse_sess);
				fuse_session_unmount(file->fuse_sess);
			}
			else
			{
				const LONG old = InterlockedExchange(&file->fuse_failed, 1);
				WLog_Print(
				    file->log, WLOG_WARN,
				    "cannot mount '%s': files from the server cannot be pasted here (%" PRId32 ")",
				    file->path, old);
			}
			freerdp_del_signal_cleanup_handler(file, fuse_abort);
		}

		WLog_Print(file->log, WLOG_DEBUG, "Waiting for FUSE stop sync");
		if (WaitForSingleObject(file->fuse_stop_sync, INFINITE) == WAIT_FAILED)
			WLog_Print(file->log, WLOG_ERROR, "Failed to wait for stop sync");
		fuse_session_destroy(file->fuse_sess);
	}
	fuse_opt_free_args(&args);

	WLog_Print(file->log, WLOG_TRACE, "Quitting fuse with mountpoint '%s'", file->path);

	ExitThread(0);
	return 0;
}

WINPR_ATTR_NODISCARD
WINPR_ATTR_FORMAT_ARG(4, 5)
static UINT cliprdr_fail_content_reponse(CliprdrFileContext* file_context,
                                         CliprdrFuseRequest* fuse_request, UINT32 streamID,
                                         WINPR_FORMAT_ARG const char* format, ...)
{
	WINPR_ASSERT(file_context);
	WINPR_ASSERT(fuse_request);
	WINPR_ASSERT(format);

	const DWORD level = WLOG_WARN;
	if (WLog_IsLevelActive(file_context->log, level))
	{
		va_list ap;
		va_start(ap, format);
		WLog_PrintVA(file_context->log, WLOG_WARN, format, ap);
		va_end(ap);
	}

	fuse_reply_err(fuse_request->fuse_req, EIO);
	HashTable_Remove(file_context->request_table, (void*)(uintptr_t)streamID);
	const BOOL rc = prune_clip_data_entries(file_context);
	HashTable_Unlock(file_context->inode_table);
	return rc ? CHANNEL_RC_OK : ERROR_INTERNAL_ERROR;
}

static UINT cliprdr_file_context_server_file_contents_response(
    CliprdrClientContext* cliprdr_context,
    const CLIPRDR_FILE_CONTENTS_RESPONSE* file_contents_response)
{
	CliprdrFileContext* file_context = nullptr;
	CliprdrFuseRequest* fuse_request = nullptr;
	struct fuse_entry_param entry = WINPR_C_ARRAY_INIT;

	WINPR_ASSERT(cliprdr_context);
	WINPR_ASSERT(file_contents_response);

	file_context = cliprdr_context->custom;
	WINPR_ASSERT(file_context);

	HashTable_Lock(file_context->inode_table);
	fuse_request = HashTable_GetItemValue(file_context->request_table,
	                                      (void*)(uintptr_t)file_contents_response->streamId);
	if (!fuse_request)
	{
		HashTable_Unlock(file_context->inode_table);
		return CHANNEL_RC_OK;
	}

	if (!(file_contents_response->common.msgFlags & CB_RESPONSE_OK))
	{
		return cliprdr_fail_content_reponse(file_context, fuse_request,
		                                    file_contents_response->streamId,
		                                    "FileContentsRequests for file \"%s\" was unsuccessful",
		                                    fuse_request->fuse_file->filename);
	}

	if ((fuse_request->operation_type == FUSE_LL_OPERATION_LOOKUP ||
	     fuse_request->operation_type == FUSE_LL_OPERATION_GETATTR) &&
	    file_contents_response->cbRequested != sizeof(UINT64))
	{
		return cliprdr_fail_content_reponse(
		    file_context, fuse_request, file_contents_response->streamId,
		    "Received invalid file size for file \"%s\" from the client",
		    fuse_request->fuse_file->filename);
	}

	if (fuse_request->operation_type == FUSE_LL_OPERATION_LOOKUP ||
	    fuse_request->operation_type == FUSE_LL_OPERATION_GETATTR)
	{
		WLog_Print(file_context->log, WLOG_TRACE,
		           "Received file size for file \"%s\" with stream id %u",
		           fuse_request->fuse_file->filename, file_contents_response->streamId);

		fuse_request->fuse_file->size =
		    winpr_Data_Get_UINT64(file_contents_response->requestedData);
		fuse_request->fuse_file->has_size = TRUE;

		entry.ino = fuse_request->fuse_file->ino;
		if (!write_file_attributes(fuse_request->fuse_file, &entry.attr))
		{
			return cliprdr_fail_content_reponse(
			    file_context, fuse_request, file_contents_response->streamId,
			    "Received invalid file size for file \"%s\" from the client",
			    fuse_request->fuse_file->filename);
		}
		entry.attr_timeout = 1.0;
		entry.entry_timeout = 1.0;
	}
	else if (fuse_request->operation_type == FUSE_LL_OPERATION_READ)
	{
		WLog_Print(file_context->log, WLOG_TRACE,
		           "Received file range for file \"%s\" with stream id %u",
		           fuse_request->fuse_file->filename, file_contents_response->streamId);
	}

	/* request_table owns fuse_request. Keep the reply inputs before removing it. */
	const FuseLowlevelOperationType operation_type = fuse_request->operation_type;
	CliprdrFuseFile* fuse_file = fuse_request->fuse_file;
	fuse_req_t fuse_req = fuse_request->fuse_req;
	if (operation_type == FUSE_LL_OPERATION_LOOKUP)
	{
		fuse_file->nlookup++;
		reference_file(file_context, fuse_file, 1);
	}
	HashTable_Remove(file_context->request_table,
	                 (void*)(uintptr_t)file_contents_response->streamId);
	HashTable_Unlock(file_context->inode_table);

	switch (operation_type)
	{
		case FUSE_LL_OPERATION_NONE:
			break;
		case FUSE_LL_OPERATION_LOOKUP:
			if (fuse_reply_entry(fuse_req, &entry) != 0)
			{
				HashTable_Lock(file_context->inode_table);
				fuse_file->nlookup--;
				unreference_file(file_context, fuse_file, 1);
				if (!prune_clip_data_entries(file_context))
					WLog_Print(file_context->log, WLOG_WARN,
					           "Failed to release retired clipboard data");
				HashTable_Unlock(file_context->inode_table);
			}
			break;
		case FUSE_LL_OPERATION_GETATTR:
			fuse_reply_attr(fuse_req, &entry.attr, entry.attr_timeout);
			break;
		case FUSE_LL_OPERATION_READ:
			fuse_reply_buf(fuse_req, (const char*)file_contents_response->requestedData,
			               file_contents_response->cbRequested);
			break;
		default:
			break;
	}

	return CHANNEL_RC_OK;
}
#endif

#if defined(WITH_CLIPRDR_FILE_APPLE)
/* The files of one server copy. Empty placeholders for them are on the pasteboard, the
 * contents are downloaded when an application (the Finder) starts to read one of them.
 * Owned by the pasteboard part, which calls apple_download() on its download queue only. */
typedef struct
{
	CliprdrFileContext* file;
	UINT32 generation; /* the server clipboard the files are from */
	FILEDESCRIPTORW* files;
	UINT32 count;
	char** paths; /* the local path of every entry, nullptr if it can not be offered */
	BYTE* done;   /* the entries downloaded already */
} AppleOffer;

static void apple_offer_free(void* userdata)
{
	AppleOffer* offer = userdata;
	if (!offer)
		return;

	for (UINT32 x = 0; offer->paths && (x < offer->count); x++)
		free(offer->paths[x]);
	free(offer->paths);
	free(offer->done);
	free(offer->files);
	free(offer);
}

static char* apple_descriptor_name(const FILEDESCRIPTORW* descriptor)
{
	WINPR_ASSERT(descriptor);
	return ConvertWCharNToUtf8Alloc(descriptor->cFileName, ARRAYSIZE(descriptor->cFileName),
	                                nullptr);
}

static BOOL apple_is_directory(const FILEDESCRIPTORW* descriptor)
{
	WINPR_ASSERT(descriptor);
	return (descriptor->dwFlags & FD_ATTRIBUTES) &&
	       (descriptor->dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY);
}

/* Map a server relative path (dir\file) to a local relative path (dir/file) */
static char* apple_local_relative_path(const char* name)
{
	WINPR_ASSERT(name);

	const size_t len = strlen(name);
	if (len == 0)
		return nullptr;

	char* path = _strdup(name);
	if (!path)
		return nullptr;

	size_t start = 0;
	for (size_t x = 0; x <= len; x++)
	{
		if ((x < len) && (name[x] == '/'))
			goto fail;
		if ((x < len) && (name[x] != '\\'))
			continue;

		const char* component = &name[start];
		const size_t clen = x - start;
		if ((clen == 0) || ((clen == 1) && (component[0] == '.')) ||
		    ((clen == 2) && (strncmp(component, "..", 2) == 0)))
			goto fail;
		if (x < len)
			path[x] = '/';
		start = x + 1;
	}
	return path;

fail:
	free(path);
	return nullptr;
}

static BOOL apple_request_file_contents(CliprdrFileContext* file, UINT32 generation,
                                        UINT32 listIndex, UINT32 flags, UINT64 offset, UINT32 size,
                                        BYTE** pdata, UINT32* plen)
{
	WINPR_ASSERT(file);
	WINPR_ASSERT(pdata);
	WINPR_ASSERT(plen);

	*pdata = nullptr;
	*plen = 0;

	CLIPRDR_FILE_CONTENTS_REQUEST request = WINPR_C_ARRAY_INIT;
	request.common.msgType = CB_FILECONTENTS_REQUEST;
	request.listIndex = listIndex;
	request.dwFlags = flags;
	request.nPositionLow = (UINT32)(offset & 0xFFFFFFFF);
	request.nPositionHigh = (UINT32)(offset >> 32);
	request.cbRequested = size;

	/* cliprdr_file_context_uninit() cancels under this lock and then waits for the download
	 * queue, so the channel is valid for as long as this request is not cancelled. */
	EnterCriticalSection(&file->apple_lock);
	CliprdrClientContext* cliprdr = file->apple_cancelled ? nullptr : file->context;
	if (!cliprdr || !cliprdr->ClientFileContentsRequest || (generation != file->apple_generation))
	{
		LeaveCriticalSection(&file->apple_lock);
		return FALSE;
	}
	request.streamId = ++file->apple_stream_id;
	file->apple_contents_pending = TRUE;
	file->apple_contents_success = FALSE;
	free(file->apple_contents_data);
	file->apple_contents_data = nullptr;
	file->apple_contents_size = 0;
	(void)ResetEvent(file->apple_contents_event);
	LeaveCriticalSection(&file->apple_lock);

	if (cliprdr->ClientFileContentsRequest(cliprdr, &request) != CHANNEL_RC_OK)
		return FALSE;

	rdpContext* context = cliprdr->rdpcontext;
	WINPR_ASSERT(context);

	HANDLE hdl[2] = { freerdp_abort_event(context), file->apple_contents_event };
	const UINT32 timeout = freerdp_settings_get_uint32(context->settings, FreeRDP_TcpAckTimeout);
	if (WaitForMultipleObjects(ARRAYSIZE(hdl), hdl, FALSE, timeout) != WAIT_OBJECT_0 + 1)
	{
		WLog_Print(file->log, WLOG_ERROR, "no file contents reply for stream %" PRIu32,
		           request.streamId);
		return FALSE;
	}

	EnterCriticalSection(&file->apple_lock);
	const BOOL rc = file->apple_contents_success && !file->apple_cancelled &&
	                (generation == file->apple_generation);
	if (rc)
	{
		*pdata = file->apple_contents_data;
		*plen = file->apple_contents_size;
		file->apple_contents_data = nullptr;
		file->apple_contents_size = 0;
	}
	LeaveCriticalSection(&file->apple_lock);
	return rc;
}

/* Fail the pending FILECONTENTS request and every later one */
static void apple_cancel_downloads(CliprdrFileContext* file)
{
	WINPR_ASSERT(file);

	EnterCriticalSection(&file->apple_lock);
	file->apple_cancelled = TRUE;
	file->apple_generation++;
	(void)SetEvent(file->apple_contents_event);
	LeaveCriticalSection(&file->apple_lock);
}

static UINT
cliprdr_file_context_apple_contents_response(CliprdrClientContext* cliprdr_context,
                                             const CLIPRDR_FILE_CONTENTS_RESPONSE* response)
{
	WINPR_ASSERT(cliprdr_context);
	WINPR_ASSERT(response);

	CliprdrFileContext* file = cliprdr_context->custom;
	WINPR_ASSERT(file);

	EnterCriticalSection(&file->apple_lock);
	if (!file->apple_contents_pending || (response->streamId != file->apple_stream_id))
	{
		/* A late reply to a request that already timed out, a second reply to the same
		 * request or a reply nobody asked for */
		WLog_Print(file->log, WLOG_WARN,
		           "file contents response for stale stream %" PRIu32 ", ignoring",
		           response->streamId);
		LeaveCriticalSection(&file->apple_lock);
		return CHANNEL_RC_OK;
	}
	file->apple_contents_pending = FALSE;

	BOOL success = (response->common.msgFlags & CB_RESPONSE_OK) &&
	               !(response->common.msgFlags & CB_RESPONSE_FAIL);
	if (success && response->requestedData && (response->cbRequested > 0))
	{
		file->apple_contents_data = malloc(response->cbRequested);
		if (file->apple_contents_data)
		{
			memcpy(file->apple_contents_data, response->requestedData, response->cbRequested);
			file->apple_contents_size = response->cbRequested;
		}
		else
			success = FALSE;
	}
	file->apple_contents_success = success;
	(void)SetEvent(file->apple_contents_event);
	LeaveCriticalSection(&file->apple_lock);
	return CHANNEL_RC_OK;
}

/* An application that copies the file (the Finder) keeps its modification time */
static BOOL apple_set_write_time(const FILEDESCRIPTORW* descriptor, const char* path)
{
	WINPR_ASSERT(descriptor);
	WINPR_ASSERT(path);

	if ((descriptor->dwFlags & FD_WRITESTIME) == 0)
		return TRUE;

	const UINT64 filetime = ((1ull * descriptor->ftLastWriteTime.dwHighDateTime) << 32u) |
	                        descriptor->ftLastWriteTime.dwLowDateTime;
	UINT64 seconds = filetime / (10ULL * 1000ULL * 1000ULL);
	const int32_t usec = (filetime % (10ll * 1000ll * 1000ll)) / 10ll;

	if (seconds < WIN32_FILETIME_TO_UNIX_EPOCH)
		seconds = 0;
	else
		seconds -= WIN32_FILETIME_TO_UNIX_EPOCH;

	struct timeval times[2] = { { .tv_sec = (time_t)seconds, .tv_usec = usec },
		                        { .tv_sec = (time_t)seconds, .tv_usec = usec } };
	return utimes(path, times) == 0;
}

static BOOL apple_download_file(CliprdrFileContext* file, UINT32 generation, UINT32 listIndex,
                                const FILEDESCRIPTORW* descriptor, const char* path)
{
	WINPR_ASSERT(file);
	WINPR_ASSERT(descriptor);
	WINPR_ASSERT(path);

	UINT64 size = 0;
	if (descriptor->dwFlags & FD_FILESIZE)
		size = ((UINT64)descriptor->nFileSizeHigh << 32) | descriptor->nFileSizeLow;
	else
	{
		BYTE* data = nullptr;
		UINT32 len = 0;
		const BOOL rc = apple_request_file_contents(file, generation, listIndex, FILECONTENTS_SIZE,
		                                            0, sizeof(UINT64), &data, &len);
		if (rc && (len >= sizeof(UINT64)))
			memcpy(&size, data, sizeof(size));
		free(data);
		if (!rc || (len < sizeof(UINT64)))
			return FALSE;
	}

	FILE* fp = winpr_fopen(path, "wb");
	if (!fp)
		return FALSE;

	BOOL rc = TRUE;
	const UINT32 chunk = 1024 * 1024;
	for (UINT64 offset = 0; offset < size;)
	{
		const UINT32 requested = (size - offset < chunk) ? (UINT32)(size - offset) : chunk;
		BYTE* data = nullptr;
		UINT32 len = 0;
		if (!apple_request_file_contents(file, generation, listIndex, FILECONTENTS_RANGE, offset,
		                                 requested, &data, &len) ||
		    (len == 0) || (len > requested) || (fwrite(data, 1, len, fp) != len))
		{
			free(data);
			rc = FALSE;
			break;
		}
		free(data);
		offset += len;
	}

	if (fclose(fp) != 0)
		rc = FALSE;
	if (!rc)
		(void)winpr_DeleteFile(path);
	else if (!apple_set_write_time(descriptor, path))
		WLog_Print(file->log, WLOG_WARN, "failed to set the modification time of %s", path);
	return rc;
}

/* Download file x unless that was done already. A file that is not complete is removed:
 * better no file than an empty one. A later read creates and downloads it again. */
static BOOL apple_download_entry(AppleOffer* offer, UINT32 x)
{
	WINPR_ASSERT(offer);

	if (offer->done[x])
		return TRUE;

	if (!apple_download_file(offer->file, offer->generation, x, &offer->files[x], offer->paths[x]))
	{
		WLog_Print(offer->file->log, WLOG_ERROR, "failed to download %s", offer->paths[x]);
		(void)winpr_DeleteFile(offer->paths[x]);
		return FALSE;
	}
	offer->done[x] = 1;
	return TRUE;
}

/* Called on the download queue when an application starts to read entry index: download
 * the file, or every file below the directory. The reader waits until this returns. */
static BOOL apple_download(void* userdata, size_t index)
{
	AppleOffer* offer = userdata;
	WINPR_ASSERT(offer);

	if ((index >= offer->count) || !offer->paths[index])
		return FALSE;

	if (!apple_is_directory(&offer->files[index]))
		return apple_download_entry(offer, (UINT32)index);

	const char* top = offer->paths[index];
	const size_t toplen = strlen(top);

	BOOL rc = TRUE;
	for (UINT32 x = 0; x < offer->count; x++)
	{
		const char* path = offer->paths[x];
		if (!path || apple_is_directory(&offer->files[x]) || (strncmp(path, top, toplen) != 0) ||
		    (path[toplen] != '/'))
			continue;

		/* After a failure keep what was downloaded, but leave no empty files behind */
		if (rc)
			rc = apple_download_entry(offer, x);
		else if (!offer->done[x])
			(void)winpr_DeleteFile(path);
	}
	return rc;
}

/* Create the directory, or an empty placeholder for the file */
static BOOL apple_create_placeholder(const FILEDESCRIPTORW* descriptor, char* path)
{
	WINPR_ASSERT(descriptor);
	WINPR_ASSERT(path);

	if (apple_is_directory(descriptor))
		return winpr_PathMakePath(path, nullptr);

	char* slash = strrchr(path, '/');
	WINPR_ASSERT(slash);
	*slash = '\0';
	const BOOL parent = winpr_PathMakePath(path, nullptr);
	*slash = '/';
	if (!parent)
		return FALSE;

	FILE* fp = winpr_fopen(path, "wb");
	if (!fp)
		return FALSE;
	if (fclose(fp) != 0)
		return FALSE;
	/* The Finder may read the attributes of the files below a directory before their
	 * contents: the placeholder already has the modification time of the server file */
	(void)apple_set_write_time(descriptor, path);
	return TRUE;
}

/* Parse the server file list and create the placeholders below dir */
static AppleOffer* apple_offer_new(CliprdrFileContext* file, UINT32 generation, const void* data,
                                   size_t size, const char* dir)
{
	WINPR_ASSERT(file);
	WINPR_ASSERT(dir);

	if (size > UINT32_MAX)
		return nullptr;

	AppleOffer* offer = calloc(1, sizeof(AppleOffer));
	if (!offer)
		return nullptr;
	offer->file = file;
	offer->generation = generation;

	if (cliprdr_parse_file_list(data, (UINT32)size, &offer->files, &offer->count) != 0)
		goto fail;
	if (offer->count == 0)
		goto fail;

	offer->paths = calloc(offer->count, sizeof(char*));
	offer->done = calloc(offer->count, sizeof(BYTE));
	if (!offer->paths || !offer->done)
		goto fail;

	for (UINT32 x = 0; x < offer->count; x++)
	{
		char* name = apple_descriptor_name(&offer->files[x]);
		char* relative = name ? apple_local_relative_path(name) : nullptr;
		if (!relative)
		{
			WLog_Print(file->log, WLOG_WARN, "skipping invalid server file name %s",
			           name ? name : "(null)");
			free(name);
			continue;
		}
		free(name);

		size_t pathlen = 0;
		const int rc = winpr_asprintf(&offer->paths[x], &pathlen, "%s/%s", dir, relative);
		free(relative);
		if (rc < 0)
		{
			offer->paths[x] = nullptr;
			goto fail;
		}
		if (!apple_create_placeholder(&offer->files[x], offer->paths[x]))
		{
			/* e.g. a name that is too long here: offer the other files */
			WLog_Print(file->log, WLOG_WARN, "skipping %s, failed to create it", offer->paths[x]);
			free(offer->paths[x]);
			offer->paths[x] = nullptr;
		}
	}
	return offer;

fail:
	apple_offer_free(offer);
	return nullptr;
}

/* Put the server files on the pasteboard, the pasteboard part takes the offer */
static BOOL apple_offer_server_files(CliprdrFileContext* file, UINT32 generation, const void* data,
                                     size_t size, const char** mime_types, size_t mime_count,
                                     cliprdr_file_context_data_fkt fkt, void* userdata)
{
	WINPR_ASSERT(file);

	char* dir = cliprdr_file_apple_new_download_dir();
	if (!dir)
		return FALSE;

	BOOL rc = FALSE;
	BOOL taken = FALSE;
	size_t* top_level = nullptr;
	BOOL* present = nullptr;
	size_t top_level_count = 0;
	AppleOffer* offer = apple_offer_new(file, generation, data, size, dir);
	if (!offer)
		goto fail;

	top_level = calloc(offer->count, sizeof(size_t));
	present = calloc(offer->count, sizeof(BOOL));
	if (!top_level || !present)
		goto fail;

	for (UINT32 x = 0; x < offer->count; x++)
	{
		if (!offer->paths[x])
			continue;

		/* Only the top level entries are on the pasteboard. An application reading a
		 * directory might announce that for the directory or for the files in it. */
		const BOOL top = (strchr(offer->paths[x] + strlen(dir) + 1, '/') == nullptr);
		if (top)
			top_level[top_level_count++] = x;
		present[x] = top || !apple_is_directory(&offer->files[x]);
	}
	if (top_level_count == 0)
		goto fail;

	WLog_Print(file->log, WLOG_DEBUG, "offering %" PRIuz " server files (%" PRIu32 " entries)",
	           top_level_count, offer->count);
	taken = TRUE;
	rc = cliprdr_file_apple_offer(dir, (const char* const*)offer->paths, present, offer->count,
	                              top_level, top_level_count, apple_download, apple_offer_free,
	                              offer, mime_types, mime_count, fkt, userdata);
	offer = nullptr;

fail:
	if (!taken)
		(void)winpr_RemoveDirectory_RecursiveA(dir);
	apple_offer_free(offer);
	free(top_level);
	free(present);
	free(dir);
	return rc;
}
#endif

static UINT cliprdr_file_context_send_file_contents_failure(
    CliprdrFileContext* file, const CLIPRDR_FILE_CONTENTS_REQUEST* fileContentsRequest)
{
	CLIPRDR_FILE_CONTENTS_RESPONSE response = WINPR_C_ARRAY_INIT;

	WINPR_ASSERT(file);
	WINPR_ASSERT(fileContentsRequest);

	const UINT64 offset = (((UINT64)fileContentsRequest->nPositionHigh) << 32) |
	                      ((UINT64)fileContentsRequest->nPositionLow);
	writelog(file->log, WLOG_WARN, __FILE__, __func__, __LINE__,
	         "server file contents request [lockID %" PRIu32 ", streamID %" PRIu32
	         ", index %" PRIu32 "] offset %" PRIu64 ", size %" PRIu32 " failed",
	         fileContentsRequest->clipDataId, fileContentsRequest->streamId,
	         fileContentsRequest->listIndex, offset, fileContentsRequest->cbRequested);

	response.common.msgFlags = CB_RESPONSE_FAIL;
	response.streamId = fileContentsRequest->streamId;

	WINPR_ASSERT(file->context);
	WINPR_ASSERT(file->context->ClientFileContentsResponse);
	return file->context->ClientFileContentsResponse(file->context, &response);
}

static UINT
cliprdr_file_context_send_contents_response(CliprdrFileContext* file,
                                            const CLIPRDR_FILE_CONTENTS_REQUEST* request,
                                            const void* data, size_t size)
{
	if (size > UINT32_MAX)
		return ERROR_INVALID_PARAMETER;

	CLIPRDR_FILE_CONTENTS_RESPONSE response = { .streamId = request->streamId,
		                                        .requestedData = data,
		                                        .cbRequested = (UINT32)size,
		                                        .common.msgFlags = CB_RESPONSE_OK };

	WINPR_ASSERT(request);
	WINPR_ASSERT(file);

	WLog_Print(file->log, WLOG_DEBUG, "send contents response streamID=%" PRIu32 ", size=%" PRIu32,
	           response.streamId, response.cbRequested);
	WINPR_ASSERT(file->context);
	WINPR_ASSERT(file->context->ClientFileContentsResponse);
	return file->context->ClientFileContentsResponse(file->context, &response);
}

static BOOL dump_streams(const void* key, void* value, WINPR_ATTR_UNUSED void* arg)
{
	const UINT32* ukey = key;
	CliprdrLocalStream* cur = value;

	writelog(cur->context->log, WLOG_WARN, __FILE__, __func__, __LINE__,
	         "[key %" PRIu32 "] lockID %" PRIu32 ", count %" PRIuz ", locked %d", *ukey,
	         cur->lockId, cur->count, cur->locked);
	for (size_t x = 0; x < cur->count; x++)
	{
		const CliprdrLocalFile* file = &cur->files[x];
		writelog(cur->context->log, WLOG_WARN, __FILE__, __func__, __LINE__,
		         "file [%" PRIuz "] %s: %" PRId64, x, file->name, file->size);
	}
	return TRUE;
}

static CliprdrLocalFile* file_info_for_request(CliprdrFileContext* file, UINT32 lockId,
                                               UINT32 listIndex)
{
	WINPR_ASSERT(file);

	CliprdrLocalStream* cur = HashTable_GetItemValue(file->local_streams, &lockId);
	if (cur)
	{
		if (listIndex < cur->count)
		{
			CliprdrLocalFile* f = &cur->files[listIndex];
			return f;
		}
		else
		{
			writelog(file->log, WLOG_WARN, __FILE__, __func__, __LINE__,
			         "invalid entry index for lockID %" PRIu32 ", index %" PRIu32 " [count %" PRIuz
			         "] [locked %d]",
			         lockId, listIndex, cur->count, cur->locked);
		}
	}
	else
	{
		writelog(file->log, WLOG_WARN, __FILE__, __func__, __LINE__,
		         "missing entry for lockID %" PRIu32 ", index %" PRIu32, lockId, listIndex);
		if (!HashTable_Foreach(file->local_streams, dump_streams, file))
			writelog(file->log, WLOG_WARN, __FILE__, __func__, __LINE__,
			         "HashTable_Foreach failed");
	}

	return nullptr;
}

static CliprdrLocalFile* file_for_request(CliprdrFileContext* file, UINT32 lockId, UINT32 listIndex)
{
	CliprdrLocalFile* f = file_info_for_request(file, lockId, listIndex);
	if (f && !f->is_directory)
	{
		if (!f->fp)
		{
			const char* name = f->name;
			f->fp = winpr_fopen(name, "rb");
		}
		if (!f->fp)
		{
			char ebuffer[256] = WINPR_C_ARRAY_INIT;
			writelog(file->log, WLOG_WARN, __FILE__, __func__, __LINE__,
			         "[lockID %" PRIu32 ", index %" PRIu32
			         "] failed to open file '%s' [size %" PRId64 "] %s [%d]",
			         lockId, listIndex, f->name, f->size,
			         winpr_strerror(errno, ebuffer, sizeof(ebuffer)), errno);
			return nullptr;
		}
	}

	return f;
}

static void cliprdr_local_file_try_close(CliprdrLocalFile* file, UINT res, UINT64 offset,
                                         UINT64 size)
{
	WINPR_ASSERT(file);

	if (res != 0)
	{
		WINPR_ASSERT(file->context);
		WLog_Print(file->context->log, WLOG_DEBUG, "closing file %s after error %" PRIu32,
		           file->name, res);
	}
	else if (((file->size > 0) && (offset + size >= (UINT64)file->size)))
	{
		WINPR_ASSERT(file->context);
		WLog_Print(file->context->log, WLOG_DEBUG, "closing file %s after read", file->name);
	}
	else
	{
		// TODO: we need to keep track of open files to avoid running out of file descriptors
		// TODO: for the time being just close again.
	}
	if (file->fp)
		(void)fclose(file->fp);
	file->fp = nullptr;
}

static UINT cliprdr_file_context_server_file_size_request(
    CliprdrFileContext* file, const CLIPRDR_FILE_CONTENTS_REQUEST* fileContentsRequest)
{
	WINPR_ASSERT(fileContentsRequest);

	if (fileContentsRequest->cbRequested != sizeof(UINT64))
	{
		WLog_Print(file->log, WLOG_WARN, "unexpected FILECONTENTS_SIZE request: %" PRIu32 " bytes",
		           fileContentsRequest->cbRequested);
	}

	HashTable_Lock(file->local_streams);

	UINT res = CHANNEL_RC_OK;
	CliprdrLocalFile* rfile =
	    file_for_request(file, fileContentsRequest->clipDataId, fileContentsRequest->listIndex);
	if (!rfile)
		res = cliprdr_file_context_send_file_contents_failure(file, fileContentsRequest);
	else if (rfile->is_directory)
	{
		/* Directories have no contents; answer a zero size instead of
		 * trying to open one as a file. */
		const INT64 size = 0;
		rfile->size = size;
		res = cliprdr_file_context_send_contents_response(file, fileContentsRequest, &size,
		                                                  sizeof(size));
	}
	else
	{
		if (_fseeki64(rfile->fp, 0, SEEK_END) < 0)
			res = cliprdr_file_context_send_file_contents_failure(file, fileContentsRequest);
		else
		{
			const INT64 size = _ftelli64(rfile->fp);
			rfile->size = size;
			cliprdr_local_file_try_close(rfile, res, 0, 0);

			res = cliprdr_file_context_send_contents_response(file, fileContentsRequest, &size,
			                                                  sizeof(size));
		}
	}

	HashTable_Unlock(file->local_streams);
	return res;
}

static UINT cliprdr_file_context_server_file_range_request(
    CliprdrFileContext* file, const CLIPRDR_FILE_CONTENTS_REQUEST* fileContentsRequest)
{
	BYTE* data = nullptr;

	WINPR_ASSERT(fileContentsRequest);

	const UINT64 offset = ((1ull * fileContentsRequest->nPositionHigh) << 32) |
	                      (1ull * fileContentsRequest->nPositionLow);
	if (offset > INT64_MAX)
		return ERROR_INVALID_DATA;

	HashTable_Lock(file->local_streams);
	CliprdrLocalFile* rfile =
	    file_for_request(file, fileContentsRequest->clipDataId, fileContentsRequest->listIndex);
	if (!rfile)
		goto fail;

	if (rfile->is_directory)
	{
		/* Directories have no contents; answer an empty successful response
		 * instead of failing the request. */
		const UINT rc =
		    cliprdr_file_context_send_contents_response(file, fileContentsRequest, nullptr, 0);
		HashTable_Unlock(file->local_streams);
		return rc;
	}

	if (_fseeki64(rfile->fp, WINPR_ASSERTING_INT_CAST(int64_t, offset), SEEK_SET) < 0)
		goto fail;

	data = malloc(fileContentsRequest->cbRequested);
	if (!data)
		goto fail;

	{
		const size_t r = fread(data, 1, fileContentsRequest->cbRequested, rfile->fp);
		const UINT rc =
		    cliprdr_file_context_send_contents_response(file, fileContentsRequest, data, r);
		free(data);

		cliprdr_local_file_try_close(rfile, rc, offset, fileContentsRequest->cbRequested);
		HashTable_Unlock(file->local_streams);
		return rc;
	}
fail:
	if (rfile)
		cliprdr_local_file_try_close(rfile, ERROR_INTERNAL_ERROR, offset,
		                             fileContentsRequest->cbRequested);
	free(data);
	HashTable_Unlock(file->local_streams);
	return cliprdr_file_context_send_file_contents_failure(file, fileContentsRequest);
}

static void cliprdr_local_stream_free(void* obj);

static UINT change_lock(CliprdrFileContext* file, UINT32 lockId, BOOL lock)
{
	UINT rc = CHANNEL_RC_OK;

	WINPR_ASSERT(file);

	HashTable_Lock(file->local_streams);

	{
		CliprdrLocalStream* stream = HashTable_GetItemValue(file->local_streams, &lockId);
		if (lock && !stream)
		{
			stream = cliprdr_local_stream_new(file, lockId, nullptr, 0);
			if (!HashTable_Insert(file->local_streams, &lockId, stream))
			{
				rc = ERROR_INTERNAL_ERROR;
				cliprdr_local_stream_free(stream);
				stream = nullptr;
			}
			file->local_lock_id = lockId;
		}
		if (stream)
		{
			stream->locked = lock;
			stream->lockId = lockId;
		}
	}

	// NOLINTNEXTLINE(clang-analyzer-unix.Malloc): HashTable_Insert ownership stream
	if (!lock)
	{
		if (!HashTable_Foreach(file->local_streams, local_stream_discard, file))
			rc = ERROR_INTERNAL_ERROR;
	}

	HashTable_Unlock(file->local_streams);
	return rc;
}

static UINT cliprdr_file_context_lock(CliprdrClientContext* context,
                                      const CLIPRDR_LOCK_CLIPBOARD_DATA* lockClipboardData)
{
	WINPR_ASSERT(context);
	WINPR_ASSERT(lockClipboardData);
	CliprdrFileContext* file = (context->custom);
	return change_lock(file, lockClipboardData->clipDataId, TRUE);
}

static UINT cliprdr_file_context_unlock(CliprdrClientContext* context,
                                        const CLIPRDR_UNLOCK_CLIPBOARD_DATA* unlockClipboardData)
{
	WINPR_ASSERT(context);
	WINPR_ASSERT(unlockClipboardData);
	CliprdrFileContext* file = (context->custom);
	return change_lock(file, unlockClipboardData->clipDataId, FALSE);
}

static UINT cliprdr_file_context_server_file_contents_request(
    CliprdrClientContext* context, const CLIPRDR_FILE_CONTENTS_REQUEST* fileContentsRequest)
{
	UINT error = NO_ERROR;

	WINPR_ASSERT(context);
	WINPR_ASSERT(fileContentsRequest);

	CliprdrFileContext* file = (context->custom);
	WINPR_ASSERT(file);

	/*
	 * MS-RDPECLIP 2.2.5.3 File Contents Request PDU (CLIPRDR_FILECONTENTS_REQUEST):
	 * The FILECONTENTS_SIZE and FILECONTENTS_RANGE flags MUST NOT be set at the same time.
	 */
	if ((fileContentsRequest->dwFlags & (FILECONTENTS_SIZE | FILECONTENTS_RANGE)) ==
	    (FILECONTENTS_SIZE | FILECONTENTS_RANGE))
	{
		WLog_Print(file->log, WLOG_ERROR, "invalid CLIPRDR_FILECONTENTS_REQUEST.dwFlags");
		return cliprdr_file_context_send_file_contents_failure(file, fileContentsRequest);
	}

	if (fileContentsRequest->dwFlags & FILECONTENTS_SIZE)
		error = cliprdr_file_context_server_file_size_request(file, fileContentsRequest);

	if (fileContentsRequest->dwFlags & FILECONTENTS_RANGE)
		error = cliprdr_file_context_server_file_range_request(file, fileContentsRequest);

	if (error)
	{
		WLog_Print(file->log, WLOG_ERROR, "failed to handle CLIPRDR_FILECONTENTS_REQUEST: 0x%08X",
		           error);
		return cliprdr_file_context_send_file_contents_failure(file, fileContentsRequest);
	}

	return CHANNEL_RC_OK;
}

#if defined(WITH_CLIPRDR_FILE_WIN32)
static UINT
cliprdr_file_context_win32_contents_response(CliprdrClientContext* cliprdr_context,
                                             const CLIPRDR_FILE_CONTENTS_RESPONSE* response)
{
	WINPR_ASSERT(cliprdr_context);
	CliprdrFileContext* file = cliprdr_context->custom;
	WINPR_ASSERT(file);
	return cliprdr_file_win32_transfer_contents_response(file->win32_transfer, response);
}
#endif

BOOL cliprdr_file_context_init(CliprdrFileContext* file, CliprdrClientContext* cliprdr)
{
	WINPR_ASSERT(file);
	WINPR_ASSERT(cliprdr);

	cliprdr->custom = file;
	file->context = cliprdr;

	cliprdr->ServerLockClipboardData = cliprdr_file_context_lock;
	cliprdr->ServerUnlockClipboardData = cliprdr_file_context_unlock;
	cliprdr->ServerFileContentsRequest = cliprdr_file_context_server_file_contents_request;
#if defined(WITH_FUSE)
	cliprdr->ServerFileContentsResponse = cliprdr_file_context_server_file_contents_response;

	CliprdrFuseFile* root_dir = fuse_file_new_root(file);
	return root_dir != nullptr;
#elif defined(WITH_CLIPRDR_FILE_APPLE)
	cliprdr->ServerFileContentsResponse = cliprdr_file_context_apple_contents_response;
	EnterCriticalSection(&file->apple_lock);
	file->apple_cancelled = FALSE;
	LeaveCriticalSection(&file->apple_lock);
	return TRUE;
#elif defined(WITH_CLIPRDR_FILE_WIN32)
	if (!file->win32_transfer)
		file->win32_transfer = cliprdr_file_win32_transfer_new();
	if (!file->win32_transfer)
		return FALSE;
	if (!cliprdr_file_win32_transfer_attach(file->win32_transfer, cliprdr))
		return FALSE;
	cliprdr->ServerFileContentsResponse = cliprdr_file_context_win32_contents_response;
	return TRUE;
#else
	return TRUE;
#endif
}

#if defined(WITH_FUSE)
WINPR_ATTR_NODISCARD
static bool clear_all_selections(CliprdrFileContext* file_context)
{
	WINPR_ASSERT(file_context);
	WINPR_ASSERT(file_context->inode_table);

	HashTable_Lock(file_context->inode_table);
	const bool rc = clear_selection(file_context, TRUE, nullptr, TRUE);

	HashTable_Clear(file_context->clip_data_table);
	HashTable_Unlock(file_context->inode_table);
	return rc;
}
#endif

BOOL cliprdr_file_context_uninit(CliprdrFileContext* file, CliprdrClientContext* cliprdr)
{

	// Clear all data before the channel is closed
	// the cleanup handlers are dependent on a working channel.
	if (file)
	{
#if defined(WITH_FUSE)
	if (file->inode_table)
	{
		if (!clear_no_cdi_entry(file))
			return FALSE;
		if (!clear_all_selections(file))
			return FALSE;
	}
#endif
#if defined(WITH_CLIPRDR_FILE_APPLE)
	/* A download uses the channel: fail it, then wait until the download queue is idle */
	apple_cancel_downloads(file);
	cliprdr_file_apple_detach();
#endif
#if defined(WITH_CLIPRDR_FILE_WIN32)
	/* Clipboard readers use the channel: fail current and later requests, wait for the
	 * current one, then drop this session's transfer state. Readers keeping the OLE object
	 * hold their own reference and fail cleanly. */
	cliprdr_file_win32_release_clipboard(file->win32_transfer);
	cliprdr_file_win32_transfer_detach(file->win32_transfer);
	cliprdr_file_win32_transfer_free(file->win32_transfer);
	file->win32_transfer = nullptr;
#endif

	HashTable_Clear(file->local_streams);

	file->context = nullptr;
	}

	if (cliprdr)
	{
#if defined(WITH_FUSE) || defined(WITH_CLIPRDR_FILE_APPLE) || defined(WITH_CLIPRDR_FILE_WIN32)
		cliprdr->ServerFileContentsResponse = nullptr;
#endif
	}

	return TRUE;
}

static BOOL cliprdr_file_content_changed_and_update(void* ihash, size_t hsize, const void* data,
                                                    size_t size)
{

	BYTE hash[WINPR_SHA256_DIGEST_LENGTH] = WINPR_C_ARRAY_INIT;

	if (hsize < sizeof(hash))
		return FALSE;

	if (!winpr_Digest(WINPR_MD_SHA256, data, size, hash, sizeof(hash)))
		return FALSE;

	const BOOL changed = memcmp(hash, ihash, sizeof(hash)) != 0;
	if (changed)
		memcpy(ihash, hash, sizeof(hash));
	return changed;
}

static BOOL cliprdr_file_client_content_changed_and_update(CliprdrFileContext* file,
                                                           const void* data, size_t size)
{
	WINPR_ASSERT(file);
	return cliprdr_file_content_changed_and_update(file->client_data_hash,
	                                               sizeof(file->client_data_hash), data, size);
}

#if defined(WITH_FUSE)
static fuse_ino_t get_next_free_inode(CliprdrFileContext* file_context)
{
	fuse_ino_t ino = 0;

	WINPR_ASSERT(file_context);

	ino = file_context->next_ino;
	while (ino == 0 || ino == FUSE_ROOT_ID ||
	       HashTable_GetItemValue(file_context->inode_table, (void*)(uintptr_t)ino))
		++ino;

	file_context->next_ino = ino + 1;

	return ino;
}

static CliprdrFuseFile* clip_data_dir_new(CliprdrFileContext* file_context, BOOL has_clip_data_id,
                                          UINT32 clip_data_id)
{
	WINPR_ASSERT(file_context);

	UINT64 data_id = clip_data_id;
	if (!has_clip_data_id)
		data_id = NO_CLIP_DATA_ID;

	CliprdrFuseFile* clip_data_dir = fuse_file_new("/%" PRIu64, data_id);
	if (!clip_data_dir)
		return nullptr;

	clip_data_dir->ino = get_next_free_inode(file_context);
	clip_data_dir->is_directory = TRUE;
	clip_data_dir->is_readonly = TRUE;
	clip_data_dir->has_clip_data_id = has_clip_data_id;
	clip_data_dir->clip_data_id = clip_data_id;

	CliprdrFuseFile* root_dir = get_fuse_file_by_ino(file_context, FUSE_ROOT_ID);
	if (!root_dir)
	{
		WLog_Print(file_context->log, WLOG_ERROR, "FUSE root directory missing");
		fuse_file_free(clip_data_dir);
		return nullptr;
	}
	if (!ArrayList_Append(root_dir->children, clip_data_dir))
	{
		WLog_Print(file_context->log, WLOG_ERROR, "Failed to append FUSE file");
		fuse_file_free(clip_data_dir);
		return nullptr;
	}
	clip_data_dir->parent = root_dir;

	if (!HashTable_Insert(file_context->inode_table, (void*)(uintptr_t)clip_data_dir->ino,
	                      clip_data_dir))
	{
		WLog_Print(file_context->log, WLOG_ERROR, "Failed to insert inode into inode table");
		ArrayList_Remove(root_dir->children, clip_data_dir);
		fuse_file_free(clip_data_dir);
		return nullptr;
	}

	if (!HashTable_Insert(file_context->dir_table, clip_data_dir->filename_with_root,
	                      clip_data_dir))
	{
		WLog_Print(file_context->log, WLOG_ERROR, "Failed to insert inode into dir table");
		ArrayList_Remove(root_dir->children, clip_data_dir);
		fuse_file_free(clip_data_dir);
		return nullptr;
	}

	return clip_data_dir;
}

static char* get_parent_path(const char* filepath)
{
	const char* base = strrchr(filepath, '/');
	WINPR_ASSERT(base);

	while ((base > filepath) && (*base == '/'))
		--base;

	WINPR_ASSERT(base >= filepath);
	const size_t parent_path_length = 1ULL + (size_t)(base - filepath);
	char* parent_path = calloc(parent_path_length + 1, sizeof(char));
	if (!parent_path)
		return nullptr;

	memcpy(parent_path, filepath, parent_path_length);

	return parent_path;
}

static CliprdrFuseFile* get_parent_directory(CliprdrFileContext* file_context, const char* path)
{

	WINPR_ASSERT(file_context);
	WINPR_ASSERT(path);

	char* parent_path = get_parent_path(path);
	if (!parent_path)
		return nullptr;

	CliprdrFuseFile* parent = HashTable_GetItemValue(file_context->dir_table, parent_path);
	free(parent_path);
	return parent;
}

// NOLINTBEGIN(clang-analyzer-unix.Malloc) HashTable_Insert owns fuse_file
static BOOL selection_handle_file(CliprdrFileContext* file_context,
                                  CliprdrFuseClipDataEntry* clip_data_entry, uint32_t index,
                                  const FILEDESCRIPTORW* file)
{

	WINPR_ASSERT(file_context);
	WINPR_ASSERT(clip_data_entry);
	WINPR_ASSERT(file);

	CliprdrFuseFile* clip_data_dir = clip_data_entry->clip_data_dir;
	WINPR_ASSERT(clip_data_dir);

	char filename[ARRAYSIZE(file->cFileName) * 8] = WINPR_C_ARRAY_INIT;
	const SSIZE_T filenamelen = ConvertWCharNToUtf8(file->cFileName, ARRAYSIZE(file->cFileName),
	                                                filename, ARRAYSIZE(filename) - 1);
	if (filenamelen < 0)
	{
		WLog_Print(file_context->log, WLOG_ERROR, "Failed to convert filename");
		return FALSE;
	}

	for (size_t j = 0; filename[j]; ++j)
	{
		if (filename[j] == '\\')
			filename[j] = '/';
	}

	BOOL crc = FALSE;
	CliprdrFuseFile* fuse_file = fuse_file_new(
	    "%.*s/%s", WINPR_ASSERTING_INT_CAST(int, clip_data_dir->filename_with_root_len),
	    clip_data_dir->filename_with_root, filename);
	if (!fuse_file)
	{
		WLog_Print(file_context->log, WLOG_ERROR, "Failed to create FUSE file");
		goto end;
	}

	fuse_file->parent = get_parent_directory(file_context, fuse_file->filename_with_root);
	if (!fuse_file->parent)
	{
		WLog_Print(file_context->log, WLOG_ERROR, "Found no parent for FUSE file");
		goto end;
	}

	if (!ArrayList_Append(fuse_file->parent->children, fuse_file))
	{
		WLog_Print(file_context->log, WLOG_ERROR, "Failed to append FUSE file");
		goto end;
	}

	fuse_file->list_idx = index;
	fuse_file->ino = get_next_free_inode(file_context);
	fuse_file->has_clip_data_id = clip_data_entry->has_clip_data_id;
	fuse_file->clip_data_id = clip_data_entry->clip_data_id;
	if (file->dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
		fuse_file->is_directory = TRUE;
	if (file->dwFileAttributes & FILE_ATTRIBUTE_READONLY)
		fuse_file->is_readonly = TRUE;
	if (file->dwFlags & FD_FILESIZE)
	{
		fuse_file->size = (1ull * file->nFileSizeHigh << 32) + 1ull * file->nFileSizeLow;
		fuse_file->has_size = TRUE;
	}
	if (file->dwFlags & FD_WRITESTIME)
	{
		INT64 filetime = 0;

		filetime = file->ftLastWriteTime.dwHighDateTime;
		filetime <<= 32;
		filetime += file->ftLastWriteTime.dwLowDateTime;

		fuse_file->last_write_time_unix =
		    1LL * filetime / (10LL * 1000LL * 1000LL) - WIN32_FILETIME_TO_UNIX_EPOCH;
		fuse_file->has_last_write_time = TRUE;
	}

	if (!HashTable_Insert(file_context->inode_table, (void*)(uintptr_t)fuse_file->ino, fuse_file))
	{
		WLog_Print(file_context->log, WLOG_ERROR, "Failed to insert inode into inode table");
		goto end;
	}

	if (fuse_file->is_directory)
	{

		if (!HashTable_Insert(file_context->dir_table, fuse_file->filename_with_root, fuse_file))
		{
			WLog_Print(file_context->log, WLOG_ERROR, "Failed to insert inode into dir table");
			goto end;
		}
	}

	crc = TRUE;

end:
	if (!crc)
	{
		fuse_file_free(fuse_file);
		if (!clear_entry_selection(clip_data_entry))
			WLog_Print(file_context->log, WLOG_WARN, "failed to clear selection");
		return FALSE;
	}
	return TRUE;
}
// NOLINTEND(clang-analyzer-unix.Malloc) HashTable_Insert owns fuse_file

static BOOL set_selection_for_clip_data_entry(CliprdrFileContext* file_context,
                                              CliprdrFuseClipDataEntry* clip_data_entry,
                                              const FILEDESCRIPTORW* files, UINT32 n_files)
{
	WINPR_ASSERT(file_context);
	WINPR_ASSERT(clip_data_entry);
	WINPR_ASSERT(files);

	if (clip_data_entry->has_clip_data_id)
		WLog_Print(file_context->log, WLOG_DEBUG, "Setting selection for clipDataId %u",
		           clip_data_entry->clip_data_id);
	else
		WLog_Print(file_context->log, WLOG_DEBUG, "Setting selection");

	for (UINT32 i = 0; i < n_files; ++i)
	{
		const FILEDESCRIPTORW* file = &files[i];
		if (!selection_handle_file(file_context, clip_data_entry, i, file))
			return FALSE;
	}

	if (clip_data_entry->has_clip_data_id)
		WLog_Print(file_context->log, WLOG_DEBUG, "Selection set for clipDataId %u",
		           clip_data_entry->clip_data_id);
	else
		WLog_Print(file_context->log, WLOG_DEBUG, "Selection set");

	return TRUE;
}

static BOOL update_exposed_path(CliprdrFileContext* file_context, wClipboard* clip,
                                CliprdrFuseClipDataEntry* clip_data_entry)
{
	wClipboardDelegate* delegate = nullptr;
	CliprdrFuseFile* clip_data_dir = nullptr;

	WINPR_ASSERT(file_context);
	WINPR_ASSERT(clip);
	WINPR_ASSERT(clip_data_entry);

	delegate = ClipboardGetDelegate(clip);
	WINPR_ASSERT(delegate);

	clip_data_dir = clip_data_entry->clip_data_dir;
	WINPR_ASSERT(clip_data_dir);

	free(file_context->exposed_path);
	file_context->exposed_path = GetCombinedPath(file_context->path, clip_data_dir->filename);
	if (file_context->exposed_path)
		WLog_Print(file_context->log, WLOG_DEBUG, "Updated exposed path to \"%s\"",
		           file_context->exposed_path);

	delegate->basePath = file_context->exposed_path;

	return delegate->basePath != nullptr;
}
#endif

BOOL cliprdr_file_context_update_server_data(WINPR_ATTR_UNUSED CliprdrFileContext* file_context,
                                             WINPR_ATTR_UNUSED wClipboard* clip,
                                             WINPR_ATTR_UNUSED const void* data,
                                             WINPR_ATTR_UNUSED size_t size)
{
#if defined(WITH_FUSE)
	CliprdrFuseClipDataEntry* clip_data_entry = nullptr;
	FILEDESCRIPTORW* files = nullptr;
	UINT32 n_files = 0;
	BOOL rc = FALSE;

	WINPR_ASSERT(file_context);
	WINPR_ASSERT(clip);
	if (size > UINT32_MAX)
		return FALSE;

	/* paths below the mount point would lead nowhere: without a base there are none */
	if (InterlockedCompareExchange(&file_context->fuse_failed, 0, 0) != 0)
	{
		wClipboardDelegate* delegate = ClipboardGetDelegate(clip);
		WINPR_ASSERT(delegate);
		delegate->basePath = nullptr;
		return FALSE;
	}

	if (cliprdr_parse_file_list(data, (UINT32)size, &files, &n_files))
	{
		WLog_Print(file_context->log, WLOG_ERROR, "Failed to parse file list");
		return FALSE;
	}

	HashTable_Lock(file_context->inode_table);
	HashTable_Lock(file_context->clip_data_table);
	if (does_server_support_clipdata_locking(file_context))
		clip_data_entry = HashTable_GetItemValue(
		    file_context->clip_data_table, (void*)(uintptr_t)file_context->current_clip_data_id);
	else
		clip_data_entry = file_context->clip_data_entry_without_id;

	/* The entry is prepared when the server format list arrives. It is gone if the clipboard
	 * owner or the server capabilities changed since then. */
	if (!clip_data_entry)
	{
		WLog_Print(file_context->log, WLOG_WARN, "No clipDataEntry for the server file list");
		goto fail;
	}
	if (clip_data_entry->has_clip_data_id && clip_data_entry->clip_data_dir)
	{
		rc = update_exposed_path(file_context, clip, clip_data_entry);
		goto fail;
	}

	if (!clear_entry_selection(clip_data_entry))
		goto fail;
	WINPR_ASSERT(!clip_data_entry->clip_data_dir);

	clip_data_entry->clip_data_dir =
	    clip_data_dir_new(file_context, does_server_support_clipdata_locking(file_context),
	                      file_context->current_clip_data_id);
	if (!clip_data_entry->clip_data_dir)
		goto fail;
	if (!update_exposed_path(file_context, clip, clip_data_entry))
		goto fail;
	if (!set_selection_for_clip_data_entry(file_context, clip_data_entry, files, n_files))
		goto fail;

	rc = TRUE;

fail:
	HashTable_Unlock(file_context->clip_data_table);
	HashTable_Unlock(file_context->inode_table);
	free(files);
	return rc;
#elif defined(WITH_CLIPRDR_FILE_WIN32)
	/* The OLE backend keeps the packed list it was offered with; no mounted or extracted
	 * local copy needs to be updated here. Validate the list once, so malformed server data
	 * is still rejected at this common boundary. */
	FILEDESCRIPTORW* files = nullptr;
	UINT32 count = 0;
	if (size > UINT32_MAX)
		return FALSE;
	const UINT rc = cliprdr_parse_file_list(data, (UINT32)size, &files, &count);
	free(files);
	return rc == 0;
#else
	return FALSE;
#endif
}

void* cliprdr_file_context_get_context(CliprdrFileContext* file)
{
	WINPR_ASSERT(file);
	return file->clipboard;
}

#if defined(WITH_FUSE)
void cliprdr_file_session_terminate(CliprdrFileContext* file, BOOL stop_thread)
{
	if (!file)
		return;

	WINPR_ASSERT(file->fuse_stop_sync);

	WLog_Print(file->log, WLOG_DEBUG, "Setting FUSE exit flag");
	if (file->fuse_sess)
		fuse_session_exit(file->fuse_sess);

	if (stop_thread)
	{
		WLog_Print(file->log, WLOG_DEBUG, "Setting FUSE stop event");
		(void)SetEvent(file->fuse_stop_sync);
	}
	/* 	not elegant but works for umounting FUSE
	    fuse_chan must receive an oper buf to unblock fuse_session_receive_buf function.
	*/
	WLog_Print(file->log, WLOG_DEBUG, "Forcing FUSE to check exit flag");
	if (winpr_PathFileExists(file->path))
		WLog_Print(file->log, WLOG_WARN, "winpr_PathFileExists(%s) failed", file->path);
}
#endif

void cliprdr_file_context_free(CliprdrFileContext* file)
{
	if (!file)
		return;

#if defined(WITH_FUSE)
	if (file->fuse_thread)
	{
		WINPR_ASSERT(file->fuse_stop_sync);

		WLog_Print(file->log, WLOG_DEBUG, "Stopping FUSE thread");
		cliprdr_file_session_terminate(file, TRUE);

		WLog_Print(file->log, WLOG_DEBUG, "Waiting on FUSE thread");
		(void)WaitForSingleObject(file->fuse_thread, INFINITE);
		(void)CloseHandle(file->fuse_thread);
	}
	if (file->fuse_stop_sync)
		(void)CloseHandle(file->fuse_stop_sync);
	if (file->fuse_start_sync)
		(void)CloseHandle(file->fuse_start_sync);

	HashTable_Free(file->request_table);
	HashTable_Free(file->clip_data_table);
	HashTable_Free(file->dir_table);
	HashTable_Free(file->inode_table);

#endif
#if defined(WITH_CLIPRDR_FILE_APPLE)
	if (file->apple_contents_event)
	{
		/* An offer made after cliprdr_file_context_uninit() still refers to this context */
		apple_cancel_downloads(file);
		cliprdr_file_apple_detach();
	}
	free(file->apple_contents_data);
	if (file->apple_contents_event)
	{
		(void)CloseHandle(file->apple_contents_event);
		DeleteCriticalSection(&file->apple_lock);
	}
#endif
#if defined(WITH_CLIPRDR_FILE_WIN32)
	if (file->win32_transfer)
	{
		cliprdr_file_win32_release_clipboard(file->win32_transfer);
		cliprdr_file_win32_transfer_detach(file->win32_transfer);
		cliprdr_file_win32_transfer_free(file->win32_transfer);
		file->win32_transfer = nullptr;
	}
#endif
	HashTable_Free(file->local_streams);
	winpr_RemoveDirectory(file->path);
	free(file->path);
	free(file->exposed_path);
	free(file);
}

static BOOL create_base_path(CliprdrFileContext* file)
{
	WINPR_ASSERT(file);

	const char* details = freerdp_getApplicationDetailsString();
	WINPR_ASSERT(details);

	/* Multiple RDP sessions can share a process, so include the clipboard
	 * context address to keep their FUSE mount points separate. */
	char* base = nullptr;
	size_t blen = 0;
	winpr_asprintf(&base, &blen, "%s.%" PRIu32 ".%p", details, GetCurrentProcessId(), (void*)file);
	if (!base)
		return FALSE;

	file->path = GetKnownSubPath(KNOWN_PATH_TEMP, base);
	winpr_znfree(base, blen);
	if (!file->path)
		return FALSE;

	if (!winpr_PathFileExists(file->path) && !winpr_PathMakePath(file->path, nullptr))
	{
		WLog_Print(file->log, WLOG_ERROR, "Failed to create directory '%s'", file->path);
		return FALSE;
	}
	return TRUE;
}

static void cliprdr_local_file_free(CliprdrLocalFile* file)
{
	const CliprdrLocalFile empty = WINPR_C_ARRAY_INIT;
	if (!file)
		return;
	if (file->fp)
	{
		WLog_Print(file->context->log, WLOG_DEBUG, "closing file %s, discarding entry", file->name);
		(void)fclose(file->fp);
	}
	free(file->name);
	*file = empty;
}

static BOOL cliprdr_local_file_new(CliprdrFileContext* context, CliprdrLocalFile* f,
                                   const char* path)
{
	const CliprdrLocalFile empty = WINPR_C_ARRAY_INIT;
	WINPR_ASSERT(f);
	WINPR_ASSERT(context);
	WINPR_ASSERT(path);

	*f = empty;
	f->context = context;
	f->name = _strdup(path);
	if (!f->name)
		goto fail;

	return TRUE;
fail:
	cliprdr_local_file_free(f);
	return FALSE;
}

static void cliprdr_local_files_free(CliprdrLocalStream* stream)
{
	WINPR_ASSERT(stream);

	for (size_t x = 0; x < stream->count; x++)
		cliprdr_local_file_free(&stream->files[x]);
	free(stream->files);

	stream->files = nullptr;
	stream->count = 0;
}

static void cliprdr_local_stream_free(void* obj)
{
	CliprdrLocalStream* stream = (CliprdrLocalStream*)obj;
	if (stream)
		cliprdr_local_files_free(stream);

	free(stream);
}

static BOOL append_entry(CliprdrLocalStream* stream, const char* path)
{
	CliprdrLocalFile* tmp = realloc(stream->files, sizeof(CliprdrLocalFile) * (stream->count + 1));
	if (!tmp)
		return FALSE;
	stream->files = tmp;
	CliprdrLocalFile* f = &stream->files[stream->count++];

	return cliprdr_local_file_new(stream->context, f, path);
}

static BOOL is_directory(const char* path)
{
	WCHAR* wpath = ConvertUtf8ToWCharAlloc(path, nullptr);
	if (!wpath)
		return FALSE;

	HANDLE hFile = CreateFileW(wpath, 0, FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
	                           FILE_ATTRIBUTE_NORMAL | FILE_FLAG_BACKUP_SEMANTICS, nullptr);
	free(wpath);

	if (hFile == INVALID_HANDLE_VALUE)
		return FALSE;

	BY_HANDLE_FILE_INFORMATION fileInformation = WINPR_C_ARRAY_INIT;
	const BOOL status = GetFileInformationByHandle(hFile, &fileInformation);
	(void)CloseHandle(hFile);
	if (!status)
		return FALSE;

	return (fileInformation.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
}

static BOOL add_directory(CliprdrLocalStream* stream, const char* path)
{
	char* wildcardpath = GetCombinedPath(path, "*");
	if (!wildcardpath)
		return FALSE;
	WCHAR* wpath = ConvertUtf8ToWCharAlloc(wildcardpath, nullptr);
	free(wildcardpath);
	if (!wpath)
		return FALSE;

	WIN32_FIND_DATAW FindFileData = WINPR_C_ARRAY_INIT;
	HANDLE hFind = FindFirstFileW(wpath, &FindFileData);
	free(wpath);

	if (hFind == INVALID_HANDLE_VALUE)
		return FALSE;

	BOOL rc = FALSE;
	BOOL isdir = FALSE;
	char* next = nullptr;

	WCHAR dotbuffer[6] = WINPR_C_ARRAY_INIT;
	WCHAR dotdotbuffer[6] = WINPR_C_ARRAY_INIT;
	const WCHAR* dot = InitializeConstWCharFromUtf8(".", dotbuffer, ARRAYSIZE(dotbuffer));
	const WCHAR* dotdot = InitializeConstWCharFromUtf8("..", dotdotbuffer, ARRAYSIZE(dotdotbuffer));
	do
	{
		if (_wcscmp(FindFileData.cFileName, dot) == 0)
			continue;
		if (_wcscmp(FindFileData.cFileName, dotdot) == 0)
			continue;

		char cFileName[MAX_PATH] = WINPR_C_ARRAY_INIT;
		(void)ConvertWCharNToUtf8(FindFileData.cFileName, ARRAYSIZE(FindFileData.cFileName),
		                          cFileName, ARRAYSIZE(cFileName));

		free(next);
		next = GetCombinedPath(path, cFileName);
		if (!next)
			goto fail;

		if (!append_entry(stream, next))
			goto fail;
		isdir = is_directory(next);
		stream->files[stream->count - 1].is_directory = isdir;
		if (isdir)
		{
			if (!add_directory(stream, next))
				goto fail;
		}
	} while (FindNextFileW(hFind, &FindFileData));

	rc = TRUE;
fail:
	free(next);
	FindClose(hFind);

	return rc;
}

static BOOL cliprdr_local_stream_update(CliprdrLocalStream* stream, const char* data, size_t size)
{
	BOOL rc = FALSE;
	WINPR_ASSERT(stream);
	if (size == 0)
		return TRUE;

	cliprdr_local_files_free(stream);

	stream->files = calloc(size, sizeof(CliprdrLocalFile));
	if (!stream->files)
		return FALSE;

	char* copy = strndup(data, size);
	if (!copy)
		return FALSE;

	char* dname = nullptr;
	char* saveptr = nullptr;
	BOOL isdir = FALSE;
	char* ptr = strtok_s(copy, "\r\n", &saveptr);
	while (ptr)
	{
		const size_t nLen = strnlen(ptr, size);
		dname = parse_uri_to_local_file(ptr, nLen);
		if (!dname)
			goto fail;
		if (!append_entry(stream, dname))
			goto fail;
		isdir = is_directory(dname);
		stream->files[stream->count - 1].is_directory = isdir;
		if (isdir)
		{
			const BOOL res = add_directory(stream, dname);
			if (!res)
				goto fail;
		}
		ptr = strtok_s(nullptr, "\r\n", &saveptr);
	}

	rc = TRUE;
fail:
	free(dname);
	free(copy);
	return rc;
}

CliprdrLocalStream* cliprdr_local_stream_new(CliprdrFileContext* context, UINT32 streamID,
                                             const char* data, size_t size)
{
	WINPR_ASSERT(context);
	CliprdrLocalStream* stream = calloc(1, sizeof(CliprdrLocalStream));
	if (!stream)
		return nullptr;

	stream->context = context;
	if (!cliprdr_local_stream_update(stream, data, size))
		goto fail;

	stream->lockId = streamID;
	return stream;

fail:
	cliprdr_local_stream_free(stream);
	return nullptr;
}

static UINT32 UINTPointerHash(const void* id)
{
	WINPR_ASSERT(id);
	return *((const UINT32*)id);
}

static BOOL UINTPointerCompare(const void* pointer1, const void* pointer2)
{
	if (!pointer1 || !pointer2)
		return pointer1 == pointer2;

	const UINT32* a = pointer1;
	const UINT32* b = pointer2;
	return *a == *b;
}

static void* UINTPointerClone(const void* other)
{
	const UINT32* src = other;
	if (!src)
		return nullptr;

	UINT32* copy = calloc(1, sizeof(UINT32));
	if (!copy)
		return nullptr;

	*copy = *src;
	return copy;
}

#if defined(WITH_FUSE)
CliprdrFuseFile* fuse_file_new_root(CliprdrFileContext* file_context)
{
	CliprdrFuseFile* root_dir = fuse_file_new("/");
	if (!root_dir)
		return nullptr;

	root_dir->ino = FUSE_ROOT_ID;
	root_dir->is_directory = TRUE;
	root_dir->is_readonly = TRUE;

	if (!HashTable_Insert(file_context->inode_table, (void*)(uintptr_t)root_dir->ino, root_dir))
	{
		fuse_file_free(root_dir);
		return nullptr;
	}

	if (!HashTable_Insert(file_context->dir_table, root_dir->filename_with_root, root_dir))
	{
		fuse_file_free(root_dir);
		return nullptr;
	}

	return root_dir;
}
#endif

CliprdrFileContext* cliprdr_file_context_new(void* context)
{
	CliprdrFileContext* file = calloc(1, sizeof(CliprdrFileContext));
	if (!file)
		return nullptr;

	file->log = WLog_Get(CLIENT_TAG("common.cliprdr.file"));
	file->clipboard = context;

	file->local_streams = HashTable_New(FALSE);
	if (!file->local_streams)
		goto fail;

	if (!HashTable_SetHashFunction(file->local_streams, UINTPointerHash))
		goto fail;

	{
		wObject* hkobj = HashTable_KeyObject(file->local_streams);
		WINPR_ASSERT(hkobj);
		hkobj->fnObjectEquals = UINTPointerCompare;
		hkobj->fnObjectFree = free;
		hkobj->fnObjectNew = UINTPointerClone;
	}

	{
		wObject* hobj = HashTable_ValueObject(file->local_streams);
		WINPR_ASSERT(hobj);
		hobj->fnObjectFree = cliprdr_local_stream_free;
	}

#if defined(WITH_FUSE)
	file->inode_table = HashTable_New(FALSE);
	file->dir_table = HashTable_New(FALSE);
	file->clip_data_table = HashTable_New(FALSE);
	file->request_table = HashTable_New(FALSE);
	if (!file->inode_table || !file->dir_table || !file->clip_data_table || !file->request_table)
		goto fail;

	{
		wObject* ctobj = HashTable_ValueObject(file->request_table);
		WINPR_ASSERT(ctobj);
		ctobj->fnObjectFree = cliprdr_fuse_request_free;
	}
	{
		wObject* ctobj = HashTable_ValueObject(file->clip_data_table);
		WINPR_ASSERT(ctobj);
		ctobj->fnObjectFree = clip_data_entry_free;
	}
	{
		if (!HashTable_SetHashFunction(file->dir_table, HashTable_StringHash))
			goto fail;
		wObject* kobj = HashTable_KeyObject(file->dir_table);
		WINPR_ASSERT(kobj);
		kobj->fnObjectEquals = HashTable_StringCompare;
	}
#endif

	if (!create_base_path(file))
		goto fail;

#if defined(WITH_CLIPRDR_FILE_APPLE)
	if (!InitializeCriticalSectionAndSpinCount(&file->apple_lock, 4000))
		goto fail;
	if (!(file->apple_contents_event = CreateEvent(nullptr, TRUE, FALSE, nullptr)))
	{
		DeleteCriticalSection(&file->apple_lock);
		goto fail;
	}
#endif

#if defined(WITH_FUSE)
	if (!(file->fuse_start_sync = CreateEvent(nullptr, TRUE, FALSE, nullptr)))
		goto fail;
	if (!(file->fuse_stop_sync = CreateEvent(nullptr, TRUE, FALSE, nullptr)))
		goto fail;
	if (!(file->fuse_thread = CreateThread(nullptr, 0, cliprdr_file_fuse_thread, file, 0, nullptr)))
		goto fail;

	if (WaitForSingleObject(file->fuse_start_sync, INFINITE) == WAIT_FAILED)
		WLog_Print(file->log, WLOG_ERROR, "Failed to wait for start sync");
#endif
	return file;

fail:
	WINPR_PRAGMA_DIAG_PUSH
	WINPR_PRAGMA_DIAG_IGNORED_MISMATCHED_DEALLOC
	cliprdr_file_context_free(file);
	WINPR_PRAGMA_DIAG_POP
	return nullptr;
}

BOOL local_stream_discard(const void* key, void* value, void* arg)
{
	CliprdrFileContext* file = arg;
	CliprdrLocalStream* stream = value;
	WINPR_ASSERT(file);
	WINPR_ASSERT(stream);

	if (!stream->locked)
		HashTable_Remove(file->local_streams, key);
	return TRUE;
}

BOOL cliprdr_file_context_clear(CliprdrFileContext* file)
{
	WINPR_ASSERT(file);

	WLog_Print(file->log, WLOG_DEBUG, "clear file clipboard...");

	HashTable_Lock(file->local_streams);
	const BOOL res = HashTable_Foreach(file->local_streams, local_stream_discard, file);
	HashTable_Unlock(file->local_streams);

	memset(file->server_data_hash, 0, sizeof(file->server_data_hash));
	memset(file->client_data_hash, 0, sizeof(file->client_data_hash));
	return res;
}

BOOL cliprdr_file_context_update_client_data(CliprdrFileContext* file, const char* data,
                                             size_t size)
{
	BOOL rc = FALSE;

	WINPR_ASSERT(file);
	if (!cliprdr_file_client_content_changed_and_update(file, data, size))
		return TRUE;

	if (!cliprdr_file_context_clear(file))
		return FALSE;

	UINT32 lockId = file->local_lock_id;

	HashTable_Lock(file->local_streams);
	CliprdrLocalStream* stream = HashTable_GetItemValue(file->local_streams, &lockId);

	WLog_Print(file->log, WLOG_DEBUG, "update client file list (stream=%p)...", (void*)stream);
	if (stream)
		rc = cliprdr_local_stream_update(stream, data, size);
	else
	{
		stream = cliprdr_local_stream_new(file, lockId, data, size);
		rc = HashTable_Insert(file->local_streams, &stream->lockId, stream);
		if (!rc)
			cliprdr_local_stream_free(stream);
	}
	// HashTable_Insert owns stream
	// NOLINTNEXTLINE(clang-analyzer-unix.Malloc)
	HashTable_Unlock(file->local_streams);
	return rc;
}

UINT32 cliprdr_file_context_current_flags(CliprdrFileContext* file)
{
	WINPR_ASSERT(file);

	if ((file->file_capability_flags & CB_STREAM_FILECLIP_ENABLED) == 0)
		return 0;

	if (!file->file_formats_registered)
		return 0;

	return CB_STREAM_FILECLIP_ENABLED | CB_FILECLIP_NO_FILE_PATHS |
	       CB_HUGE_FILE_SUPPORT_ENABLED; // |	       CB_CAN_LOCK_CLIPDATA;
}

BOOL cliprdr_file_context_set_locally_available(CliprdrFileContext* file, BOOL available)
{
	WINPR_ASSERT(file);
	file->file_formats_registered = available;
	return TRUE;
}

BOOL cliprdr_file_context_remote_set_flags(CliprdrFileContext* file, UINT32 flags)
{
	WINPR_ASSERT(file);
	file->file_capability_flags = flags;
	return TRUE;
}

UINT32 cliprdr_file_context_remote_get_flags(CliprdrFileContext* file)
{
	WINPR_ASSERT(file);
	return file->file_capability_flags;
}

BOOL cliprdr_file_context_has_local_support(CliprdrFileContext* file)
{
#if defined(WITH_FUSE)
	WINPR_ASSERT(file);
	return InterlockedCompareExchange(&file->fuse_failed, 0, 0) == 0;
#elif defined(WITH_CLIPRDR_FILE_WIN32)
	WINPR_ASSERT(file);
	return file->win32_transfer != nullptr;
#else
	WINPR_UNUSED(file);
	return FALSE;
#endif
}

BOOL cliprdr_file_context_set_local_clipboard_data(CliprdrFileContext* file,
                                                   cliprdr_file_context_data_fkt fkt,
                                                   void* userdata, const char** mime_types,
                                                   size_t count)
{
	WINPR_ASSERT(file);
	WINPR_ASSERT(fkt);
	WINPR_ASSERT(mime_types || (count == 0));

#if defined(WITH_CLIPRDR_FILE_APPLE)
	if (!file->context)
		return FALSE;

	BOOL files = FALSE;
	for (size_t x = 0; x < count; x++)
	{
		if (mime_types[x] && (strcmp(mime_types[x], "text/uri-list") == 0))
			files = TRUE;
	}
	if (!files)
		return FALSE;

	/* Taken before the file list: if the server clipboard changes meanwhile, the offer is
	 * outdated and must not download anything */
	EnterCriticalSection(&file->apple_lock);
	const UINT32 generation = file->apple_generation;
	LeaveCriticalSection(&file->apple_lock);

	/* Only the file list is fetched now, the contents follow when the files are read */
	size_t size = 0;
	const void* data = fkt(userdata, "FileGroupDescriptorW", &size);
	if (!data)
		return FALSE;

	return apple_offer_server_files(file, generation, data, size, mime_types, count, fkt, userdata);
#elif defined(WITH_CLIPRDR_FILE_WIN32)
	if (!file->context || !file->win32_transfer)
		return FALSE;

	BOOL files = FALSE;
	for (size_t x = 0; x < count; x++)
	{
		if (mime_types[x] && (strcmp(mime_types[x], "text/uri-list") == 0))
			files = TRUE;
	}
	if (!files)
		return FALSE;

	/* Only the file list is fetched now. CFSTR_FILECONTENTS stays a lazy IDataObject
	 * stream and requests FILECONTENTS_RANGE only when a paste reads it. */
	const UINT32 generation = cliprdr_file_win32_transfer_generation(file->win32_transfer);
	size_t size = 0;
	const void* data = fkt(userdata, "FileGroupDescriptorW", &size);
	if (!data)
		return FALSE;

	return cliprdr_file_win32_offer(file->win32_transfer, generation, data, size, mime_types, count,
	                                fkt, userdata);
#else
	WINPR_UNUSED(file);
	WINPR_UNUSED(fkt);
	WINPR_UNUSED(userdata);
	WINPR_UNUSED(mime_types);
	WINPR_UNUSED(count);
	return FALSE;
#endif
}

char* cliprdr_file_context_get_local_uri_list(CliprdrFileContext* file, size_t* size)
{
	WINPR_ASSERT(file);
	WINPR_ASSERT(size);

	*size = 0;
#if defined(WITH_CLIPRDR_FILE_APPLE)
	return cliprdr_file_apple_get_uri_list(size);
#elif defined(WITH_CLIPRDR_FILE_WIN32)
	WINPR_UNUSED(file);
	return cliprdr_file_win32_get_uri_list(size);
#else
	WINPR_UNUSED(file);
	return nullptr;
#endif
}

BOOL cliprdr_file_context_owns_local_clipboard(CliprdrFileContext* file)
{
#if defined(WITH_CLIPRDR_FILE_WIN32)
	WINPR_ASSERT(file);
	return file->win32_transfer && cliprdr_file_win32_owns_clipboard(file->win32_transfer);
#else
	WINPR_UNUSED(file);
	return FALSE;
#endif
}
