/**
 * FreeRDP: A Remote Desktop Protocol Implementation
 * SDL Client clipboard format selection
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

#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include <winpr/user.h>

class CliprdrFormat
{
  public:
	CliprdrFormat(uint32_t formatID, const char* formatName) : _formatID(formatID)
	{
		if (formatName)
			_formatName = formatName;
	}

	[[nodiscard]] uint32_t formatId() const
	{
		return _formatID;
	}

	[[nodiscard]] const char* formatName() const
	{
		if (_formatName.empty())
			return nullptr;
		return _formatName.c_str();
	}

  private:
	uint32_t _formatID;
	std::string _formatName;
};

namespace sdl_clip_format_selection
{
	[[nodiscard]] inline bool advertised(const std::vector<CliprdrFormat>& formats,
	                                     uint32_t formatId)
	{
		for (const auto& format : formats)
		{
			if (format.formatId() == formatId)
				return true;
		}
		return false;
	}

	[[nodiscard]] inline uint32_t formatIdForName(const std::vector<CliprdrFormat>& formats,
	                                              const std::string& name)
	{
		for (const auto& format : formats)
		{
			if (format.formatName() && (name == format.formatName()))
				return format.formatId();
		}
		return 0;
	}

	/* Windows OLE exposes file copies as a pair of clipboard formats. Advertise both when a
	 * native file copy is present; FileContents is required by Windows shells even though the
	 * payload itself is transferred with cliprdr file-contents PDUs. */
	inline void appendWindowsFileFormats(std::vector<std::string>& names, bool filesPresent,
	                                     bool filesAlreadyAdvertised)
	{
		if (!filesPresent || filesAlreadyAdvertised)
			return;
		names.emplace_back("FileGroupDescriptorW");
		names.emplace_back("FileContents");
	}

	/* All text formats can be converted locally. Prefer Unicode for lossless conversion, but
	 * never select a format the server did not announce. */
	[[nodiscard]] inline uint32_t textFormat(const std::vector<CliprdrFormat>& formats)
	{
		constexpr uint32_t preference[] = { CF_UNICODETEXT, CF_TEXT, CF_OEMTEXT };
		for (const auto formatId : preference)
		{
			if (advertised(formats, formatId))
				return formatId;
		}
		return 0;
	}
}
