/**
 * FreeRDP: A Remote Desktop Protocol Implementation
 * Windows clipboard file format selection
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

#include <winpr/crt.h>
#include <string.h>

#include <freerdp/client/client_cliprdr_file.h>

static const void* request_list(void* userdata, const char* format, size_t* size)
{
	int* calls = userdata;
	if (strcmp(format, "FileGroupDescriptorW") == 0)
		(*calls)++;
	else
		*calls = -1;

	/* Stop before OleSetClipboard so the test never replaces the user's clipboard. */
	*size = 0;
	return nullptr;
}

int TestClientClipboardFile(int argc, char* argv[])
{
	WINPR_UNUSED(argc);
	WINPR_UNUSED(argv);
	CliprdrClientContext channel = { 0 };
	CliprdrFileContext* file = cliprdr_file_context_new(nullptr);
	if (!file)
		return -1;

	int rc = -1;
	int calls = 0;
	const char* other[] = { "text/plain", "FileContents" };
	const char* files[] = { "FileGroupDescriptorW", "text/uri-list" };
	if (!cliprdr_file_context_init(file, &channel))
		goto out;

	if (cliprdr_file_context_set_local_clipboard_data(file, request_list, &calls, other, 2) ||
	    (calls != 0))
		goto out;
	if (cliprdr_file_context_set_local_clipboard_data(file, request_list, &calls, files, 1) ||
	    (calls != 1))
		goto out;
	if (cliprdr_file_context_set_local_clipboard_data(file, request_list, &calls, &files[1], 1) ||
	    (calls != 2))
		goto out;
	if (cliprdr_file_context_set_local_clipboard_data(file, request_list, &calls, files, 2) ||
	    (calls != 3))
		goto out;
	rc = 0;
out:
	if (!cliprdr_file_context_uninit(file, &channel))
		rc = -1;
	cliprdr_file_context_free(file);
	return rc;
}
