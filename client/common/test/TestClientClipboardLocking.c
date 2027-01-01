/**
 * FreeRDP: A Remote Desktop Protocol Implementation
 * Clipboard locking must follow the negotiated capabilities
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

#include <winpr/clipboard.h>
#include <winpr/crt.h>
#include <winpr/string.h>

#include <freerdp/channels/cliprdr.h>
#include <freerdp/client/client_cliprdr_file.h>
#include <freerdp/utils/cliprdr_utils.h>

#define FORMAT_LISTS 3

typedef struct
{
	UINT32 locks;
	UINT32 unlocks;
} LockCounter;

static UINT count_lock(CliprdrClientContext* context,
                       WINPR_ATTR_UNUSED const CLIPRDR_LOCK_CLIPBOARD_DATA* data)
{
	LockCounter* counter = context->handle;
	counter->locks++;
	return CHANNEL_RC_OK;
}

static UINT count_unlock(CliprdrClientContext* context,
                         WINPR_ATTR_UNUSED const CLIPRDR_UNLOCK_CLIPBOARD_DATA* data)
{
	LockCounter* counter = context->handle;
	counter->unlocks++;
	return CHANNEL_RC_OK;
}

static BOOL test_locking(BOOL available, UINT32 serverFlags)
{
	BOOL rc = FALSE;
	LockCounter counter = WINPR_C_ARRAY_INIT;
	CliprdrClientContext context = WINPR_C_ARRAY_INIT;
	context.handle = &counter;
	context.ClientLockClipboardData = count_lock;
	context.ClientUnlockClipboardData = count_unlock;

	CliprdrFileContext* file = cliprdr_file_context_new(nullptr);
	if (!file)
		return FALSE;

	if (!cliprdr_file_context_set_locally_available(file, available))
		goto fail;
	if (!cliprdr_file_context_init(file, &context))
		goto fail;
	if (!cliprdr_file_context_remote_set_flags(file, serverFlags))
		goto fail;

	{
		/* The clients announce these flags in their capabilities */
		const UINT32 clientFlags = cliprdr_file_context_current_flags(file);
		const BOOL negotiated = (serverFlags & clientFlags & CB_CAN_LOCK_CLIPDATA) != 0;
		const UINT32 expected = negotiated ? FORMAT_LISTS : 0;

		for (size_t x = 0; x < FORMAT_LISTS; x++)
		{
			if (cliprdr_file_context_notify_new_server_format_list(file) != CHANNEL_RC_OK)
				goto fail;
		}
		if (cliprdr_file_context_notify_new_client_format_list(file) != CHANNEL_RC_OK)
			goto fail;

		rc = (counter.locks == expected) && (counter.unlocks == expected);
		if (!rc)
			(void)fprintf(stderr,
			              "server flags 0x%08" PRIx32 ", client flags 0x%08" PRIx32
			              ": expected %" PRIu32 " locks, got %" PRIu32 " locks, %" PRIu32
			              " unlocks\n",
			              serverFlags, clientFlags, expected, counter.locks, counter.unlocks);
	}

fail:
	if (!cliprdr_file_context_uninit(file, &context))
		rc = FALSE;
	cliprdr_file_context_free(file);
	return rc;
}

/* Every copy needs a directory of its own: otherwise the path of an earlier copy leads to a file
 * with the same name in a later one. */
static BOOL test_directories(UINT32 serverFlags)
{
	BOOL rc = FALSE;
	BYTE* list = nullptr;
	UINT32 size = 0;
	char* paths[FORMAT_LISTS] = WINPR_C_ARRAY_INIT;
	LockCounter counter = WINPR_C_ARRAY_INIT;
	CliprdrClientContext context = WINPR_C_ARRAY_INIT;
	context.handle = &counter;
	context.ClientLockClipboardData = count_lock;
	context.ClientUnlockClipboardData = count_unlock;

	FILEDESCRIPTORW descriptor = WINPR_C_ARRAY_INIT;
	descriptor.dwFlags = FD_ATTRIBUTES;
	descriptor.dwFileAttributes = FILE_ATTRIBUTE_NORMAL;

	wClipboard* clipboard = ClipboardCreate();
	CliprdrFileContext* file = cliprdr_file_context_new(nullptr);
	if (!clipboard || !file)
		goto fail;
	if (ConvertUtf8ToWChar("test.txt", descriptor.cFileName, ARRAYSIZE(descriptor.cFileName)) < 0)
		goto fail;
	if (cliprdr_serialize_file_list(&descriptor, 1, &list, &size) != CHANNEL_RC_OK)
		goto fail;
	if (!cliprdr_file_context_set_locally_available(file, TRUE))
		goto fail;
	if (!cliprdr_file_context_init(file, &context))
		goto fail;
	if (!cliprdr_file_context_remote_set_flags(file, serverFlags))
		goto fail;

	for (size_t x = 0; x < FORMAT_LISTS; x++)
	{
		if (cliprdr_file_context_notify_new_server_format_list(file) != CHANNEL_RC_OK)
			goto fail;
		if (!cliprdr_file_context_update_server_data(file, clipboard, list, size))
		{
			/* Without a FUSE mount there are no paths to compare */
			rc = !cliprdr_file_context_has_local_support(file);
			goto fail;
		}

		const char* path = ClipboardGetDelegate(clipboard)->basePath;
		for (size_t y = 0; y < x; y++)
		{
			if (strcmp(paths[y], path) == 0)
			{
				(void)fprintf(stderr, "server flags 0x%08" PRIx32 ": two copies share '%s'\n",
				              serverFlags, path);
				goto fail;
			}
		}
		paths[x] = _strdup(path);
		if (!paths[x])
			goto fail;
	}

	rc = TRUE;

fail:
	if (file && !cliprdr_file_context_uninit(file, &context))
		rc = FALSE;
	cliprdr_file_context_free(file);
	ClipboardDestroy(clipboard);
	for (size_t x = 0; x < ARRAYSIZE(paths); x++)
		free(paths[x]);
	free(list);
	return rc;
}

int TestClientClipboardLocking(int argc, char* argv[])
{
	const UINT32 fileFlags =
	    CB_STREAM_FILECLIP_ENABLED | CB_FILECLIP_NO_FILE_PATHS | CB_HUGE_FILE_SUPPORT_ENABLED;
	int rc = 0;

	WINPR_UNUSED(argc);
	WINPR_UNUSED(argv);

	for (UINT32 x = 0; x < 8; x++)
	{
		const BOOL available = (x & 1) != 0;
		const UINT32 file = (x & 2) ? fileFlags : 0;
		const UINT32 lock = (x & 4) ? CB_CAN_LOCK_CLIPDATA : 0;

		if (!test_locking(available, file | lock))
			rc = -1;
	}

	if (!test_directories(fileFlags))
		rc = -1;
	if (!test_directories(fileFlags | CB_CAN_LOCK_CLIPDATA))
		rc = -1;

	return rc;
}
