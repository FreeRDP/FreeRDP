/**
 * FreeRDP: A Remote Desktop Protocol Implementation
 * Windows clipboard OLE initialization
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
#include <freerdp/client/client_cliprdr_file.h>
#include <ole2.h>
#include <stdio.h>
#include <string.h>

static const void* empty_list(void* userdata, const char* format, size_t* size)
{
	static const UINT32 count = 0;
	BOOL* called = userdata;
	*called = strcmp(format, "FileGroupDescriptorW") == 0;
	/* No descriptors: the offer fails before OleSetClipboard. */
	*size = sizeof(count);
	return &count;
}

static BOOL offer_fails(CliprdrFileContext* file)
{
	BOOL called = FALSE;
	const char* types[] = { "text/uri-list" };
	return !cliprdr_file_context_set_local_clipboard_data(file, empty_list, &called, types, 1) &&
	       called;
}

static DWORD WINAPI test_ole(LPVOID arg)
{
	CliprdrFileContext* file = arg;
	/* A failed first offer must leave the thread uninitialized. */
	if (!offer_fails(file))
		return 1;
	const HRESULT first = OleInitialize(nullptr);
	if (FAILED(first))
		return 1;

	/* A failed offer on a toolkit's OLE thread must leave the toolkit's reference intact. */
	const BOOL rejected = offer_fails(file);
	const HRESULT again = OleInitialize(nullptr);
	if (SUCCEEDED(again))
		OleUninitialize(); /* Probe */
	if (again == S_FALSE)
		OleUninitialize(); /* Toolkit */

	/* A leaked STA reference would prevent this thread from entering the MTA. */
	const HRESULT mta = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
	if (SUCCEEDED(mta))
		CoUninitialize();
	if ((first != S_OK) || !rejected || (again != S_FALSE) || FAILED(mta))
	{
		(void)fprintf(stderr, "Unexpected OLE state: first=%ld, repeated=%ld, MTA=%ld\n",
		              (long)first, (long)again, (long)mta);
		return 1;
	}
	return 0;
}

int TestClientClipboardOle(int argc, char* argv[])
{
	WINPR_UNUSED(argc);
	WINPR_UNUSED(argv);
	CliprdrClientContext channel = { 0 };
	CliprdrFileContext* file = cliprdr_file_context_new(nullptr);
	if (!file)
		return -1;

	DWORD rc = 1;
	if (cliprdr_file_context_init(file, &channel))
	{
		/* Use a fresh apartment, independent of the test runner. */
		HANDLE thread = CreateThread(nullptr, 0, test_ole, file, 0, nullptr);
		if (thread)
		{
			if ((WaitForSingleObject(thread, INFINITE) != WAIT_OBJECT_0) ||
			    !GetExitCodeThread(thread, &rc))
				rc = 1;
			CloseHandle(thread);
		}
	}
	if (!cliprdr_file_context_uninit(file, &channel))
		rc = 1;
	cliprdr_file_context_free(file);
	return (rc == 0) ? 0 : -1;
}
