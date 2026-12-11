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

#ifndef FREERDP_CLIENT_CLIPRDR_FILE_WIN32_H
#define FREERDP_CLIENT_CLIPRDR_FILE_WIN32_H

#include <winpr/wtypes.h>

#include <freerdp/client/client_cliprdr_file.h>
#include <freerdp/client/cliprdr.h>

/* Windows can read local files from CF_HDROP and can offer server files to the
 * shell as CFSTR_FILEDESCRIPTORW/CFSTR_FILECONTENTS with an IDataObject. These
 * helpers isolate that OLE clipboard implementation from the platform independent
 * cliprdr file list and FILECONTENTS state machine. */

typedef struct cliprdr_file_win32_transfer CliprdrFileWin32Transfer;

#ifdef __cplusplus
extern "C"
{
#endif

	WINPR_ATTR_NODISCARD
	CliprdrFileWin32Transfer* cliprdr_file_win32_transfer_new(void);

	void cliprdr_file_win32_transfer_free(CliprdrFileWin32Transfer* transfer);

	WINPR_ATTR_NODISCARD
	BOOL cliprdr_file_win32_transfer_attach(CliprdrFileWin32Transfer* transfer,
	                                        CliprdrClientContext* cliprdr);

	void cliprdr_file_win32_transfer_detach(CliprdrFileWin32Transfer* transfer);

	void cliprdr_file_win32_transfer_new_generation(CliprdrFileWin32Transfer* transfer);

	WINPR_ATTR_NODISCARD
	UINT32 cliprdr_file_win32_transfer_generation(CliprdrFileWin32Transfer* transfer);

	UINT
	cliprdr_file_win32_transfer_contents_response(CliprdrFileWin32Transfer* transfer,
	                                              const CLIPRDR_FILE_CONTENTS_RESPONSE* response);

	/** \return the files on the Windows clipboard as a NUL terminated text/uri-list,
	 *  or nullptr. Free with free(). */
	WINPR_ATTR_NODISCARD
	char* cliprdr_file_win32_get_uri_list(size_t* size);

	/** Offer a packed CLIPRDR_FILELIST on the Windows clipboard. The file contents
	 *  are requested from the server only when a paste reads them. */
	WINPR_ATTR_NODISCARD
	BOOL cliprdr_file_win32_offer(CliprdrFileWin32Transfer* transfer, UINT32 generation,
	                              const void* data, size_t size, const char** mime_types,
	                              size_t mime_count, cliprdr_file_context_data_fkt data_fkt,
	                              void* data_userdata);

	/** \return TRUE if the current Windows clipboard is the offer created for \b transfer. */
	WINPR_ATTR_NODISCARD
	BOOL cliprdr_file_win32_owns_clipboard(CliprdrFileWin32Transfer* transfer);

	/** Stop answering non-file data for offers of \b transfer. File content requests are
	 *  stopped by cliprdr_file_win32_transfer_detach(). */
	void cliprdr_file_win32_release_clipboard(CliprdrFileWin32Transfer* transfer);

#ifdef __cplusplus
}
#endif

#endif /* FREERDP_CLIENT_CLIPRDR_FILE_WIN32_H */
