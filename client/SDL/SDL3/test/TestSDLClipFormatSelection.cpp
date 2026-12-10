/**
 * FreeRDP: A Remote Desktop Protocol Implementation
 * SDL Client clipboard format selection tests
 *
 * Copyright 2026 FreeRDP contributors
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

#include "../sdl_clip_format_selection.hpp"

#include <cstdio>
#include <cstring>
#include <vector>

[[nodiscard]]
static bool expect(bool value, const char* message)
{
	if (!value)
		(void)fprintf(stderr, "FAIL: %s\n", message);
	return value;
}

int main()
{
	using sdl_clip_format_selection::advertised;
	using sdl_clip_format_selection::formatIdForName;
	using sdl_clip_format_selection::textFormat;

	const std::vector<CliprdrFormat> filesOnly{
		{ 0xc0bd, "FileGroupDescriptorW" },
		{ 0xc06a, "FileContents" },
		{ 0xc0cc, "Preferred DropEffect" },
	};

	bool rc = expect(!advertised(filesOnly, CF_UNICODETEXT),
	                 "a file-only list does not contain CF_UNICODETEXT");
	rc &= expect(textFormat(filesOnly) == 0, "a file-only list selects no text format");
	rc &= expect(advertised(filesOnly, 0xc0bd), "the file list keeps FileGroupDescriptorW");
	rc &= expect(formatIdForName(filesOnly, "FileGroupDescriptorW") == 0xc0bd,
	             "FileGroupDescriptorW is selected for file MIME types");
	rc &= expect(formatIdForName(filesOnly, "text/plain") == 0,
	             "a file-only list has no text/plain format");

	const std::vector<CliprdrFormat> ansiOnly{ { CF_TEXT, nullptr } };
	rc &=
	    expect(textFormat(ansiOnly) == CF_TEXT, "CF_TEXT is used when it is the only text format");

	const std::vector<CliprdrFormat> oemOnly{ { CF_OEMTEXT, nullptr } };
	rc &= expect(textFormat(oemOnly) == CF_OEMTEXT,
	             "CF_OEMTEXT is used when it is the only text format");

	const std::vector<CliprdrFormat> allText{
		{ CF_TEXT, nullptr },
		{ CF_OEMTEXT, nullptr },
		{ CF_UNICODETEXT, nullptr },
	};
	rc &= expect(textFormat(allText) == CF_UNICODETEXT,
	             "CF_UNICODETEXT is preferred when several text formats exist");

	const std::vector<CliprdrFormat> empty;
	rc &= expect(textFormat(empty) == 0, "an empty list selects no text format");

	std::vector<std::string> advertisedFiles;
	sdl_clip_format_selection::appendWindowsFileFormats(advertisedFiles, true, false);
	rc &= expect(advertisedFiles.size() == 2,
	             "a native Windows file copy advertises two OLE file formats");
	rc &= expect((advertisedFiles.size() == 2) &&
	                 (std::strcmp(advertisedFiles.at(0).c_str(), "FileGroupDescriptorW") == 0) &&
	                 (std::strcmp(advertisedFiles.at(1).c_str(), "FileContents") == 0),
	             "a native Windows file copy advertises descriptor and contents formats");

	std::vector<std::string> noFiles;
	sdl_clip_format_selection::appendWindowsFileFormats(noFiles, false, false);
	rc &= expect(noFiles.empty(), "no OLE file formats are advertised without a native file copy");

	std::vector<std::string> alreadyAdvertised{ "FileGroupDescriptorW" };
	sdl_clip_format_selection::appendWindowsFileFormats(alreadyAdvertised, true, true);
	rc &= expect(alreadyAdvertised.size() == 1,
	             "native file formats are not duplicated when SDL already exposed a URI list");

	return rc ? 0 : 1;
}
