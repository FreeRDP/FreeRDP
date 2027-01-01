/**
 * FreeRDP: A Remote Desktop Protocol Implementation
 * SDL Client clipboard helper
 *
 * Copyright 2024 Armin Novak <armin.novak@thincast.com>
 * Copyright 2024 Thincast Technologies GmbH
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

#include <memory>
#include <string>
#include <sstream>
#include <mutex>
#include <iterator>
#include <algorithm>
#include <utility>
#include <cstring>

#include <winpr/wlog.h>
#include <winpr/image.h>

#include <string_view>
#include "sdl_clip.hpp"
#include "sdl_context.hpp"

#if defined(__EMSCRIPTEN__)
#include <mutex>
class sdlClip;
/* The clipboard the page talks to. s_web_lock keeps uninit() from tearing it down while an
 * offer from the page is being sent. */
static std::mutex s_web_lock;
static sdlClip* s_web_clip = nullptr;
#include <emscripten.h>
#include <emscripten/proxying.h>
#include <emscripten/threading.h>
#include <winpr/string.h>
#include <pthread.h>
#endif

#define TAG CLIENT_TAG("sdl.cliprdr")

#define mime_text_plain "text/plain"
const char mime_text_utf8[] = "text/plain;charset=utf-8";

static const char* first_announcement[] = {
	"sdl-clipboard-monitor-ready-4b8c7d9b-6d5c-4dcc-add1-21573ca564b0"
};

[[nodiscard]] static const std::vector<const char*>& s_mime_text()
{
	static std::vector<const char*> values;
	if (values.empty())
	{
		values = std::vector<const char*>(
		    { mime_text_utf8, "UTF8_STRING", mime_text_plain, "TEXT", "STRING" });
	}
	return values;
}

static const char s_mime_jxl[] = "image/jxl";
static const char s_mime_avif[] = "image/avif";
static const char s_mime_png[] = "image/png";
static const char s_mime_webp[] = "image/webp";
static const char s_mime_jpg[] = "image/jpeg";

static const char s_mime_tiff[] = "image/tiff";
static const char s_mime_uri_list[] = "text/uri-list";
/* SDL reports the native pasteboard types on macOS, Finder files have no MIME type */
static const char s_type_file_url[] = "public.file-url";
static const char s_mime_html[] = "text/html";

#define BMP_MIME_LIST "image/bmp", "image/x-bmp", "image/x-MS-bmp", "image/x-win-bitmap"

[[nodiscard]] static const std::vector<const char*>& s_mime_bitmap()
{
	static std::vector<const char*> values;
	if (values.empty())
	{
		values = std::vector<const char*>({ BMP_MIME_LIST });
	}
	return values;
}

[[nodiscard]] static const std::vector<const char*>& s_mime_image()
{
	static std::vector<const char*> values;
	if (values.empty())
	{
		if (winpr_image_format_is_supported(WINPR_IMAGE_WEBP))
			values.push_back(s_mime_webp);

		if (winpr_image_format_is_supported(WINPR_IMAGE_PNG))
			values.push_back(s_mime_png);

		if (winpr_image_format_is_supported(WINPR_IMAGE_JPEG))
			values.push_back(s_mime_jpg);

		auto bmp = std::vector<const char*>({ BMP_MIME_LIST });
		values.insert(values.end(), bmp.begin(), bmp.end());
	}
	return values;
}

/* Local image types winpr can turn into a CF_DIB, in order of preference: BMP only needs its
 * file header stripped, the others need the matching winpr image support compiled in. */
[[nodiscard]] static const std::vector<const char*>& s_mime_dib_sources()
{
	static const std::vector<const char*> values = []()
	{
		std::vector<const char*> v({ BMP_MIME_LIST });
		if (winpr_image_format_is_supported(WINPR_IMAGE_PNG))
			v.push_back(s_mime_png);
		if (winpr_image_format_is_supported(WINPR_IMAGE_WEBP))
			v.push_back(s_mime_webp);
		if (winpr_image_format_is_supported(WINPR_IMAGE_JPEG))
			v.push_back(s_mime_jpg);
		return v;
	}();
	return values;
}

/* Local image types an "HTML Format" request may be answered from */
[[nodiscard]] static const std::vector<const char*>& s_mime_html_image_sources()
{
	static const std::vector<const char*> values({ s_mime_jpg, s_mime_png, s_mime_webp, s_mime_avif,
	                                               s_mime_jxl, s_mime_tiff, BMP_MIME_LIST });
	return values;
}

/* The mime types SDL has cached for the current clipboard owner. Unlike SDL_HasClipboardData
 * this does no clipboard I/O: on X11, SDL_HasClipboardData transfers the data, and calls our
 * own ClipDataCb when we are the owner. */
[[nodiscard]] static std::vector<std::string> localMimeTypes()
{
	std::vector<std::string> list;
	size_t count = 0;
	auto mimes = SDL_GetClipboardMimeTypes(&count);
	for (size_t x = 0; mimes && (x < count); x++)
	{
		if (mimes[x])
			list.emplace_back(mimes[x]);
	}
	SDL_free(static_cast<void*>(mimes));
	return list;
}

[[nodiscard]] static bool hasMime(const std::vector<std::string>& list, const char* mime)
{
	return std::find(list.begin(), list.end(), mime) != list.end();
}

[[nodiscard]] static const char* firstOffered(const std::vector<std::string>& offered,
                                              const std::vector<const char*>& candidates)
{
	for (const auto& m : candidates)
	{
		if (hasMime(offered, m))
			return m;
	}
	return nullptr;
}

/* WinPR synthesizes text with its terminating '\0' included in the size, as the RDP
 * wire formats require. Local applications expect the bare string, so cut it at the
 * first '\0' (as the X11 client does). */
[[nodiscard]] static uint32_t textLength(const void* data, uint32_t size)
{
	const auto end = memchr(data, '\0', size);
	if (!end)
		return size;
	return WINPR_ASSERTING_INT_CAST(uint32_t,
	                                static_cast<const char*>(end) - static_cast<const char*>(data));
}

static const char s_mime_gnome_copied_files[] = "x-special/gnome-copied-files";
static const char s_mime_mate_copied_files[] = "x-special/mate-copied-files";

static const char s_mime_freerdp_update[] = "x-special/freerdp-clipboard-update";

static const char* s_type_HtmlFormat = "HTML Format";
static const char* s_type_FileGroupDescriptorW = "FileGroupDescriptorW";

class ClipboardLockGuard
{
  public:
	explicit ClipboardLockGuard(wClipboard* clipboard) : _clipboard(clipboard)
	{
		ClipboardLock(_clipboard);
	}
	ClipboardLockGuard(const ClipboardLockGuard& other) = delete;
	ClipboardLockGuard(ClipboardLockGuard&& other) = delete;

	ClipboardLockGuard& operator=(const ClipboardLockGuard& rhs) = delete;
	ClipboardLockGuard& operator=(ClipboardLockGuard&& rhs) = delete;

	~ClipboardLockGuard()
	{
		ClipboardUnlock(_clipboard);
	}

  private:
	wClipboard* _clipboard;
};

static bool operator<(const CLIPRDR_FORMAT& lhs, const CLIPRDR_FORMAT& rhs)
{
	return (lhs.formatId < rhs.formatId);
}

static bool operator==(const CLIPRDR_FORMAT& lhs, const CLIPRDR_FORMAT& rhs)
{
	return (lhs.formatId == rhs.formatId);
}

sdlClip::sdlClip(SdlContext* sdl)
    : _sdl(sdl), _log(WLog_Get(TAG)), _system(ClipboardCreate()),
      _event(CreateEventA(nullptr, TRUE, FALSE, nullptr)), _uuid(sdl::utils::generate_uuid_v4())
{
	WINPR_ASSERT(sdl);

	std::stringstream ss;
	ss << s_mime_freerdp_update << "-" << _uuid;
	_mime_uuid = ss.str();
}

sdlClip::~sdlClip()
{
#if defined(__EMSCRIPTEN__)
	{
		std::scoped_lock web(s_web_lock);
		if (s_web_clip == this)
			s_web_clip = nullptr;
	}
#endif
	cliprdr_file_context_free(_file);
	ClipboardDestroy(_system);
	std::ignore = CloseHandle(_event);
}

bool sdlClip::init(CliprdrClientContext* clip)
{
	WINPR_ASSERT(clip);
	ClipboardLockGuard systemlock(_system);
	std::scoped_lock lock(_lock);
	/* Not in the constructor: with FUSE this mounts a file system. Kept after uninit(), as offers
	 * on the local clipboard can still refer to it. */
	if (!_file)
	{
		_file = cliprdr_file_context_new(this);
		if (!_file)
			return false;
		std::ignore = cliprdr_file_context_set_locally_available(_file, TRUE);
	}
	_ctx = clip;
	clip->custom = this;
	_ctx->MonitorReady = sdlClip::MonitorReady;
	_ctx->ServerCapabilities = sdlClip::ReceiveServerCapabilities;
	_ctx->ServerFormatList = sdlClip::ReceiveServerFormatList;
	_ctx->ServerFormatListResponse = sdlClip::ReceiveFormatListResponse;
	_ctx->ServerFormatDataRequest = sdlClip::ReceiveFormatDataRequest;
	_ctx->ServerFormatDataResponse = sdlClip::ReceiveFormatDataResponse;
#if defined(__EMSCRIPTEN__)
	{
		std::scoped_lock web(s_web_lock);
		s_web_clip = this;
	}
#endif

	return cliprdr_file_context_init(_file, _ctx);
}

bool sdlClip::uninit(CliprdrClientContext* clip)
{
	WINPR_ASSERT(clip);
#if defined(__EMSCRIPTEN__)
	{
		std::scoped_lock web(s_web_lock);
		if (s_web_clip == this)
			s_web_clip = nullptr;
	}
#endif
	ClipboardLockGuard systemlock(_system);
	std::scoped_lock lock(_lock);
	/* The object outlives the channel: after a reconnect or redirect the new channel must see
	 * its Monitor Ready before we announce the local clipboard ([MS-RDPECLIP] 1.3.2.1). */
	_sync = false;
	if (!cliprdr_file_context_uninit(_file, _ctx))
		return false;
	_ctx = nullptr;
	clip->custom = nullptr;
	_server_requests.clear();
	return true;
}

bool sdlClip::contains(const char** mime_types, Sint32 count)
{
	for (Sint32 x = 0; x < count; x++)
	{
		const auto mime = mime_types[x];
		if (mime && (strcmp(_mime_uuid.c_str(), mime) == 0))
			return true;
	}
	return false;
}

bool sdlClip::ownsClipboard() const
{
	if (hasMime(localMimeTypes(), _mime_uuid.c_str()))
		return true;

	/* The Windows OLE clipboard can not report the private MIME type through SDL. Ask the
	 * native file backend whether the current clipboard is this session's offer. */
	return cliprdr_file_context_owns_local_clipboard(_file);
}

bool sdlClip::handleEvent(const SDL_ClipboardEvent& ev)
{
	std::unique_ptr<char*, decltype(&SDL_free)> current(nullptr, SDL_free);
	const char** mime_types = ev.mime_types;
	size_t nformats = WINPR_ASSERTING_INT_CAST(size_t, ev.num_mime_types);
	bool connected = false;
	{
		std::scoped_lock lock(_lock);
		connected = (_ctx != nullptr);
	}
	if (connected && _ctx && _sync && ev.owner && (ev.num_mime_types == 1))
	{
		if (strcmp(first_announcement[0], ev.mime_types[0]) == 0)
		{
			current.reset(SDL_GetClipboardMimeTypes(&nformats));
			mime_types = const_cast<const char**>(current.get());
			if (!mime_types)
				nformats = 0;
		}
	}
	else if (!connected || !_ctx || !_sync || ev.owner)
	{
		_last_timestamp = ev.timestamp;

		/* The channel thread replaces _current_mimetypes on every server format list, so take
		 * them under the lock instead of trusting pointers carried in the event. */
		std::vector<std::string> mimes;
		{
			ClipboardLockGuard systemlock(_system);
			std::scoped_lock lock(_lock);
			mimes.swap(_current_mimetypes);
			if (!mimes.empty())
				_cache_data.clear();
		}
		if (mimes.empty())
			return true;

		std::vector<const char*> cmimes;
		cmimes.reserve(mimes.size());
		for (const auto& m : mimes)
			cmimes.push_back(m.c_str());

		/* Server files need native clipboard items on some platforms (macOS), which only the
		 * file context can offer. It requests the data with ClipDataCb like SDL does. */
		if (cliprdr_file_context_set_local_clipboard_data(_file, sdlClip::ClipDataCb, this,
		                                                  cmimes.data(), cmimes.size()))
			return true;

		/* SDL copies the mime type strings */
		/* A paste here gets nothing then, but the session goes on */
		if (!SDL_SetClipboardData(sdlClip::ClipDataCb, sdlClip::ClipCleanCb, this, cmimes.data(),
		                          cmimes.size()))
			WLog_Print(_log, WLOG_WARN, "cannot offer the server's clipboard here: %s",
			           SDL_GetError());
		return true;
	}

	if (ev.timestamp == _last_timestamp)
		return true;

	if (contains(mime_types, WINPR_ASSERTING_INT_CAST(Sint32, nformats)))
		return true;

	/* SDL or the native file backend holds this session's server data right now, so this
	 * update was queued before our later SDL_SetClipboardData or OLE offer took effect:
	 * typically the selection a compositor re-sends on focus-in, racing a server format
	 * list. Announcing it would replace the fresh server clipboard with the stale local one
	 * (and the server would then ask us for data we no longer own). A genuine local change
	 * cancels our data before its update is queued. */
	if (ownsClipboard())
	{
		WLog_Print(_log, WLOG_DEBUG, "ignoring stale local clipboard update");
		return true;
	}

	{
		ClipboardLockGuard systemlock(_system);
		std::scoped_lock lock(_lock);
		clearServerFormats();
	}

	const std::string mime_html = s_mime_html;

	const std::vector<std::string> mime_bitmap = { BMP_MIME_LIST };
	const std::string mime_webp = s_mime_webp;
	const std::string mime_png = s_mime_png;
	const std::string mime_jpeg = s_mime_jpg;
	const std::string mime_tiff = s_mime_tiff;
	const std::vector<std::string> mime_images = { mime_webp, mime_png,    mime_jpeg,
		                                           mime_tiff, s_mime_avif, s_mime_jxl };

	std::vector<std::string> clientFormatNames;
	std::vector<CLIPRDR_FORMAT> clientFormats;

#if defined(_WIN32)
	/* SDL's Windows clipboard backend does not report CF_HDROP as a MIME type. The native
	 * file backend reads it directly; the actual URI list is read again when the server
	 * requests FileGroupDescriptorW. */
	size_t nativeFilesSize = 0;
	std::shared_ptr<void> nativeFiles(
	    cliprdr_file_context_get_local_uri_list(_file, &nativeFilesSize), free);
#endif

	const char** clipboard_mime_formats = mime_types;

	WLog_Print(_log, WLOG_TRACE, "SDL has %" PRIuz " formats", nformats);

	bool textPushed = false;
	bool imgPushed = false;
	bool filePushed = false;

	for (size_t i = 0; i < nformats; i++)
	{
		std::string local_mime = clipboard_mime_formats[i];
		WLog_Print(_log, WLOG_TRACE, " - %s", local_mime.c_str());

		if (std::find(s_mime_text().begin(), s_mime_text().end(), local_mime) !=
		    s_mime_text().end())
		{
			/* text formats */
			if (!textPushed)
			{
				clientFormats.push_back({ CF_TEXT, nullptr });
				clientFormats.push_back({ CF_OEMTEXT, nullptr });
				clientFormats.push_back({ CF_UNICODETEXT, nullptr });
				textPushed = true;
			}
		}
		else if (local_mime == mime_html)
			/* html */
			clientFormatNames.emplace_back(s_type_HtmlFormat);
		else if ((std::find(mime_bitmap.begin(), mime_bitmap.end(), local_mime) !=
		          mime_bitmap.end()) ||
		         (std::find(mime_images.begin(), mime_images.end(), local_mime) !=
		          mime_images.end()))
		{
			/* image formats */
			if (!imgPushed)
			{
				clientFormats.push_back({ CF_DIB, nullptr });
#if defined(WINPR_UTILS_IMAGE_DIBv5)
				clientFormats.push_back({ CF_DIBV5, nullptr });
#endif

				if (winpr_image_format_is_supported(WINPR_IMAGE_BITMAP))
				{
					for (auto& bmp : mime_bitmap)
						clientFormatNames.emplace_back(bmp);
				}

				if (winpr_image_format_is_supported(WINPR_IMAGE_JPEG))
					clientFormatNames.emplace_back(mime_jpeg);
				if (winpr_image_format_is_supported(WINPR_IMAGE_WEBP))
					clientFormatNames.emplace_back(mime_webp);
				if (winpr_image_format_is_supported(WINPR_IMAGE_PNG))
					clientFormatNames.emplace_back(mime_png);

				clientFormatNames.emplace_back(s_type_HtmlFormat);
				imgPushed = true;
			}
			clientFormatNames.emplace_back(local_mime);
		}
		else if (mime_is_file(local_mime) || (local_mime == s_type_file_url))
		{
			if (!filePushed)
			{
				clientFormatNames.emplace_back(s_type_FileGroupDescriptorW);
				filePushed = true;
			}
		}
	}

#if defined(_WIN32)
	sdl_clip_format_selection::appendWindowsFileFormats(clientFormatNames, nativeFiles != nullptr,
	                                                    filePushed);
#endif

	std::sort(clientFormatNames.begin(), clientFormatNames.end());
	clientFormatNames.erase(std::unique(clientFormatNames.begin(), clientFormatNames.end()),
	                        clientFormatNames.end());

	for (auto& name : clientFormatNames)
	{
		clientFormats.push_back({ ClipboardRegisterFormat(_system, name.c_str()), name.data() });
	}

	std::sort(clientFormats.begin(), clientFormats.end(),
	          [](const auto& a, const auto& b) { return a < b; });
	auto u = std::unique(clientFormats.begin(), clientFormats.end());
	clientFormats.erase(u, clientFormats.end());

	const CLIPRDR_FORMAT_LIST formatList = {
		{ CB_FORMAT_LIST, 0, 0 },
		static_cast<UINT32>(clientFormats.size()),
		clientFormats.data(),
	};

	WLog_Print(_log, WLOG_TRACE,
	           "-------------- client format list [%" PRIu32 "] ------------------",
	           formatList.numFormats);
	for (UINT32 x = 0; x < formatList.numFormats; x++)
	{
		auto format = &formatList.formats[x];
		WLog_Print(_log, WLOG_TRACE, "client announces %" PRIu32 " [%s][%s]", format->formatId,
		           ClipboardGetFormatIdString(format->formatId), format->formatName);
	}

	/* The RDP thread may have closed the channel since the check above (see uninit) */
	ClipboardLockGuard systemlock(_system);
	std::scoped_lock lock(_lock);
	if (!_ctx || !_sync)
		return true;

	if (cliprdr_file_context_notify_new_client_format_list(_file) != CHANNEL_RC_OK)
		return false;

	WINPR_ASSERT(_ctx);
	WINPR_ASSERT(_ctx->ClientFormatList);
	return _ctx->ClientFormatList(_ctx, &formatList) == CHANNEL_RC_OK;
}

UINT sdlClip::MonitorReady(CliprdrClientContext* context, const CLIPRDR_MONITOR_READY* monitorReady)
{
	WINPR_UNUSED(monitorReady);
	WINPR_ASSERT(context);
	WINPR_ASSERT(monitorReady);

	auto clipboard = static_cast<sdlClip*>(
	    cliprdr_file_context_get_context(static_cast<CliprdrFileContext*>(context->custom)));
	WINPR_ASSERT(clipboard);

	auto ret = clipboard->SendClientCapabilities();
	if (ret != CHANNEL_RC_OK)
		return ret;

	clipboard->_sync = true;
	SDL_Event ev = {};
	ev.clipboard.type = SDL_EVENT_CLIPBOARD_UPDATE;
	ev.clipboard.owner = true;
	ev.clipboard.timestamp = SDL_GetTicksNS();
	ev.clipboard.num_mime_types = ARRAYSIZE(first_announcement);
	ev.clipboard.mime_types = first_announcement;

	auto rc = SDL_PushEvent(&ev);
	if (rc != 1)
		return ERROR_INTERNAL_ERROR;

	return CHANNEL_RC_OK;
}

UINT sdlClip::SendClientCapabilities()
{
	CLIPRDR_GENERAL_CAPABILITY_SET generalCapabilitySet = {
		CB_CAPSTYPE_GENERAL, 12, CB_CAPS_VERSION_2,
		CB_USE_LONG_FORMAT_NAMES | cliprdr_file_context_current_flags(_file)
	};
	const CLIPRDR_CAPABILITIES capabilities = {
		{ CB_TYPE_NONE, 0, 0 }, 1, reinterpret_cast<CLIPRDR_CAPABILITY_SET*>(&generalCapabilitySet)
	};

	WINPR_ASSERT(_ctx);
	WINPR_ASSERT(_ctx->ClientCapabilities);
	return _ctx->ClientCapabilities(_ctx, &capabilities);
}

void sdlClip::clearServerFormats()
{
	{
		ClipboardLockGuard systemlock(_system);
		std::scoped_lock lock(_lock);
		_serverFormats.clear();
		_cache_data.clear();
		/* The WinPR clipboard may still hold local data converted for an earlier server request.
		 * ClipDataCb() would hand that out instead of requesting the new server data. */
		ClipboardEmpty(_system);
	}
	cliprdr_file_context_clear(_file);
}

UINT sdlClip::SendFormatListResponse(BOOL status)
{
	const CLIPRDR_FORMAT_LIST_RESPONSE formatListResponse = {
		{ CB_FORMAT_LIST_RESPONSE, static_cast<UINT16>(status ? CB_RESPONSE_OK : CB_RESPONSE_FAIL),
		  0 }
	};
	WINPR_ASSERT(_ctx);
	WINPR_ASSERT(_ctx->ClientFormatListResponse);
	return _ctx->ClientFormatListResponse(_ctx, &formatListResponse);
}

UINT sdlClip::SendDataResponse(const BYTE* data, size_t size)
{
	CLIPRDR_FORMAT_DATA_RESPONSE response = {};

	if (size > UINT32_MAX)
		return ERROR_INVALID_PARAMETER;

	response.common.msgFlags = (data) ? CB_RESPONSE_OK : CB_RESPONSE_FAIL;
	response.common.dataLen = static_cast<UINT32>(size);
	response.requestedFormatData = data;

	WINPR_ASSERT(_ctx);
	WINPR_ASSERT(_ctx->ClientFormatDataResponse);
	return _ctx->ClientFormatDataResponse(_ctx, &response);
}

UINT sdlClip::SendDataRequest(uint32_t formatID, const std::string& mime)
{
	const CLIPRDR_FORMAT_DATA_REQUEST request = { { CB_TYPE_NONE, 0, 0 }, formatID };

	_request_queue.emplace(formatID, mime);

	WINPR_ASSERT(_ctx);
	WINPR_ASSERT(_ctx->ClientFormatDataRequest);
	UINT ret = _ctx->ClientFormatDataRequest(_ctx, &request);
	if (ret != CHANNEL_RC_OK)
	{
		WLog_Print(_log, WLOG_ERROR, "error sending ClientFormatDataRequest, cancelling request");
		_request_queue.pop();
	}

	return ret;
}

std::string sdlClip::getServerFormat(uint32_t id)
{
	for (auto& fmt : _serverFormats)
	{
		if (fmt.formatId() == id)
		{
			if (fmt.formatName())
				return fmt.formatName();
			break;
		}
	}

	return "";
}

uint32_t sdlClip::serverIdForMime(const std::string& mime)
{
	std::string cmp = mime;
	if (mime_is_html(mime))
		cmp = s_type_HtmlFormat;
	if (mime_is_file(mime))
		cmp = s_type_FileGroupDescriptorW;

	if (const auto formatId = sdl_clip_format_selection::formatIdForName(_serverFormats, cmp))
		return formatId;

	if (mime_is_image(mime) || mime_is_bmp(mime))
	{
		/* not offered under this name: CF_DIB, or any other image format of the server; the
		 * WinPR clipboard converts it */
		uint32_t named = 0;
		for (auto& format : _serverFormats)
		{
			if ((format.formatId() == CF_DIB)
#if defined(WINPR_UTILS_IMAGE_DIBv5)
			    || (format.formatId() == CF_DIBV5)
#endif
			)
				return format.formatId();
			if (!named && format.formatName() &&
			    (mime_is_image(format.formatName()) || mime_is_bmp(format.formatName())))
				named = format.formatId();
		}
		return named;
	}
	if (mime_is_text(mime))
		return sdl_clip_format_selection::textFormat(_serverFormats);

	return 0;
}

UINT sdlClip::ReceiveServerCapabilities(CliprdrClientContext* context,
                                        const CLIPRDR_CAPABILITIES* capabilities)
{
	WINPR_ASSERT(context);
	WINPR_ASSERT(capabilities);

	auto capsPtr = reinterpret_cast<const BYTE*>(capabilities->capabilitySets);
	WINPR_ASSERT(capsPtr);

	auto clipboard = static_cast<sdlClip*>(
	    cliprdr_file_context_get_context(static_cast<CliprdrFileContext*>(context->custom)));
	WINPR_ASSERT(clipboard);

	if (!cliprdr_file_context_remote_set_flags(clipboard->_file, 0))
		return ERROR_INTERNAL_ERROR;

	for (UINT32 i = 0; i < capabilities->cCapabilitiesSets; i++)
	{
		auto caps = reinterpret_cast<const CLIPRDR_CAPABILITY_SET*>(capsPtr);

		if (caps->capabilitySetType == CB_CAPSTYPE_GENERAL)
		{
			auto generalCaps = reinterpret_cast<const CLIPRDR_GENERAL_CAPABILITY_SET*>(caps);

			if (!cliprdr_file_context_remote_set_flags(clipboard->_file, generalCaps->generalFlags))
				return ERROR_INTERNAL_ERROR;
		}

		capsPtr += caps->capabilitySetLength;
	}

	return CHANNEL_RC_OK;
}

UINT sdlClip::ReceiveServerFormatList(CliprdrClientContext* context,
                                      const CLIPRDR_FORMAT_LIST* formatList)
{
	BOOL html = FALSE;
	BOOL text = FALSE;
	BOOL image = FALSE;
	BOOL file = FALSE;

	if (!context || !context->custom)
		return ERROR_INVALID_PARAMETER;

	auto filecontext = static_cast<CliprdrFileContext*>(context->custom);
	auto clipboard = static_cast<sdlClip*>(cliprdr_file_context_get_context(filecontext));
	WINPR_ASSERT(clipboard);

	ClipboardLockGuard systemlock(clipboard->_system);
	std::scoped_lock lock(clipboard->_lock);

	clipboard->clearServerFormats();
	/* _system may still hold local clipboard data converted for an earlier server request.
	 * ClipDataCb converts from _system before asking the server, so left in place it would
	 * answer the next local paste with that stale local data instead of the new server data. */
	ClipboardEmpty(clipboard->_system);

	for (UINT32 i = 0; i < formatList->numFormats; i++)
	{
		const CLIPRDR_FORMAT* format = &formatList->formats[i];

		clipboard->_serverFormats.emplace_back(format->formatId, format->formatName);

		if (format->formatName)
		{
			if (strcmp(format->formatName, s_type_HtmlFormat) == 0)
				html = TRUE;
			else if (strcmp(format->formatName, s_type_FileGroupDescriptorW) == 0)
				file = TRUE;
			else if (mime_is_image(format->formatName) || mime_is_bmp(format->formatName))
			{
				/* e.g. GNOME Remote Desktop offers image/png alone for PNG-only sources */
				image = TRUE;
			}
		}
		else
		{
			switch (format->formatId)
			{
				case CF_TEXT:
				case CF_OEMTEXT:
				case CF_UNICODETEXT:
					text = TRUE;
					break;

				case CF_DIB:
					image = TRUE;
					break;

				default:
					break;
			}
		}
	}

	clipboard->_current_mimetypes.clear();

	{
		auto res = cliprdr_file_context_notify_new_server_format_list(filecontext);
		if (res != CHANNEL_RC_OK)
			return res;
	}

	if (text)
	{
		clipboard->_current_mimetypes.insert(clipboard->_current_mimetypes.end(),
		                                     s_mime_text().begin(), s_mime_text().end());
	}
	if (image)
	{
		clipboard->_current_mimetypes.insert(clipboard->_current_mimetypes.end(),
		                                     s_mime_bitmap().begin(), s_mime_bitmap().end());
		clipboard->_current_mimetypes.insert(clipboard->_current_mimetypes.end(),
		                                     s_mime_image().begin(), s_mime_image().end());
	}
	if (html)
	{
		clipboard->_current_mimetypes.emplace_back(s_mime_html);
	}
	if (file)
	{
		clipboard->_current_mimetypes.emplace_back(s_mime_uri_list);
		clipboard->_current_mimetypes.emplace_back(s_mime_gnome_copied_files);
		clipboard->_current_mimetypes.emplace_back(s_mime_mate_copied_files);
	}
	clipboard->_current_mimetypes.emplace_back(clipboard->_mime_uuid.c_str());

	auto& mime = clipboard->_current_mimetypes;
	mime.erase(std::unique(mime.begin(), mime.end()), mime.end());

	WLog_Print(clipboard->_log, WLOG_TRACE,
	           "-------------- server mime types [%" PRIuz "] ------------------", mime.size());
	for (const auto& m : mime)
	{
		WLog_Print(clipboard->_log, WLOG_TRACE, "server announces %s]", m.c_str());
	}

	/* handleEvent picks the mime types up from _current_mimetypes. Set every field: an
	 * initializer list only initializes the union's first member (type). */
	SDL_Event ev = {};
	ev.clipboard.type = SDL_EVENT_CLIPBOARD_UPDATE;
	ev.clipboard.owner = true;
	ev.clipboard.timestamp = SDL_GetTicksNS();
	ev.clipboard.num_mime_types = 0;
	ev.clipboard.mime_types = nullptr;

	auto rc = (SDL_PushEvent(&ev) == 1);
	const UINT ret = clipboard->SendFormatListResponse(rc);
#if defined(__EMSCRIPTEN__)
	clipboard->_web_offers.serverAnnounced();
	if (ret == CHANNEL_RC_OK)
		std::ignore = clipboard->webRequestServerText();
#endif
	return ret;
}

UINT sdlClip::ReceiveFormatListResponse(WINPR_ATTR_UNUSED CliprdrClientContext* context,
                                        const CLIPRDR_FORMAT_LIST_RESPONSE* formatListResponse)
{
	WINPR_ASSERT(context);
	WINPR_ASSERT(formatListResponse);

	if (formatListResponse->common.msgFlags & CB_RESPONSE_FAIL)
		WLog_WARN(TAG, "format list update failed");
	return CHANNEL_RC_OK;
}

std::shared_ptr<BYTE> sdlClip::getLocalData(uint32_t formatId, uint32_t& len)
{
	len = 0;

	const auto offered = localMimeTypes();

	/* The local clipboard still holds what this session received from the server (the
	 * server asked before our format list reached it). Reading it through SDL or the
	 * native file backend would call ClipDataCb and ask the server for its own data, so
	 * fail the request instead. ownsClipboard() also detects OLE-owned offers: their
	 * private MIME type is not visible to SDL. */
	if (ownsClipboard())
	{
		WLog_Print(_log, WLOG_DEBUG, "local clipboard holds server data, not answering request");
		return {};
	}

	UINT32 fileFormatId = 0;
	UINT32 htmlFormatId = 0;
	{
		ClipboardLockGuard systemlock(_system);
		std::scoped_lock lock(_lock);
		WLog_Print(_log, WLOG_DEBUG, "Requesting format %s [0x%08" PRIx32 "] [%s]",
		           ClipboardGetFormatIdString(formatId), formatId,
		           ClipboardGetFormatName(_system, formatId));
		fileFormatId = ClipboardGetFormatId(_system, s_type_FileGroupDescriptorW);
		htmlFormatId = ClipboardGetFormatId(_system, s_type_HtmlFormat);
	}

	/* Local mime types to try, in order, and the _system format each is stored as for winpr to
	 * convert: its registered format, the requested one, or a newly registered one. */
	enum class Store
	{
		Lookup,
		Requested,
		Register
	};
	struct Candidate
	{
		const char* mime;
		Store store;
	};
	std::vector<Candidate> candidates;

	switch (formatId)
	{
		case CF_TEXT:
		case CF_OEMTEXT:
		case CF_UNICODETEXT:
		{
			const char* mime = firstOffered(offered, s_mime_text());
			if (mime)
				candidates.push_back({ mime, Store::Lookup });
		}
		break;

		case CF_DIB:
		case CF_DIBV5:
			/* Every convertible type on offer (screenshot tools offer image/png only, never
			 * image/bmp), in case a decoder rejects one of them. */
			for (const auto& mime : s_mime_dib_sources())
			{
				if (hasMime(offered, mime))
					candidates.push_back({ mime, Store::Register });
			}
			break;

		case CF_TIFF:
			candidates.push_back({ s_mime_tiff, Store::Requested });
			break;

		default:
			if (formatId == fileFormatId)
				candidates.push_back({ s_mime_uri_list, Store::Lookup });
			else if (formatId == htmlFormatId)
			{
				/* In case HTML format was requested but we only have images in local clipboard */
				const char* mime = hasMime(offered, s_mime_html)
				                       ? s_mime_html
				                       : firstOffered(offered, s_mime_html_image_sources());
				if (mime)
					candidates.push_back({ mime, Store::Lookup });
			}
			else
			{
				ClipboardLockGuard systemlock(_system);
				std::scoped_lock lock(_lock);
				const char* formatName = ClipboardGetFormatName(_system, formatId);
				if (formatName && hasMime(offered, formatName))
				{
					/* the name is owned by _system and outlives this function */
					candidates.push_back({ formatName, Store::Lookup });
				}
				else if (formatName && (mime_is_image(formatName) || mime_is_bmp(formatName)))
				{
					/* We announce every image format WinPR can convert to, but the SDL backend
					 * may only provide some of them (Windows: image/bmp). Take the ones on
					 * offer and let the WinPR clipboard convert to the requested format. */
					for (const auto& mime : s_mime_dib_sources())
					{
						if (hasMime(offered, mime))
							candidates.push_back({ mime, Store::Register });
					}
				}
			}
			break;
	}

	std::shared_ptr<BYTE> data;
	for (const auto& candidate : candidates)
	{
		/* Read without holding our locks: on X11 this pumps events and can take a while, and
		 * the channel thread needs the locks to deliver server data. */
		size_t size = 0;
		std::shared_ptr<void> sdldata;
		if (formatId == fileFormatId)
			sdldata =
			    std::shared_ptr<void>(cliprdr_file_context_get_local_uri_list(_file, &size), free);
		if (!sdldata)
			sdldata = std::shared_ptr<void>(SDL_GetClipboardData(candidate.mime, &size), SDL_free);
		if (!sdldata || (size > UINT32_MAX))
			continue;

		ClipboardLockGuard systemlock(_system);
		std::scoped_lock lock(_lock);

		if (formatId == fileFormatId)
		{
			auto bdata = static_cast<const char*>(sdldata.get());
			if (!cliprdr_file_context_update_client_data(_file, bdata, size))
				continue;
		}

		UINT32 storeId = formatId;
		if (candidate.store == Store::Lookup)
			storeId = ClipboardGetFormatId(_system, candidate.mime);
		else if (candidate.store == Store::Register)
			storeId = ClipboardRegisterFormat(_system, candidate.mime);

		uint32_t ptrlen = 0;
		BYTE* ptr = nullptr;
		if (ClipboardSetData(_system, storeId, sdldata.get(), static_cast<uint32_t>(size)))
			ptr = static_cast<BYTE*>(ClipboardGetData(_system, formatId, &ptrlen));

		/* _system is also where ClipDataCb looks for server data: leave no local data behind,
		 * or a later local paste would be answered with it. */
		ClipboardEmpty(_system);

		if (!ptr)
		{
			WLog_Print(_log, WLOG_DEBUG, "could not convert local %s", candidate.mime);
			continue;
		}

		data = std::shared_ptr<BYTE>(ptr, free);
		len = ptrlen;

		if (formatId == fileFormatId)
		{
			BYTE* ddata = nullptr;
			UINT32 dsize = 0;
			const UINT32 flags = cliprdr_file_context_remote_get_flags(_file);
			const UINT32 error = cliprdr_serialize_file_list_ex(
			    flags, reinterpret_cast<const FILEDESCRIPTORW*>(data.get()),
			    ptrlen / sizeof(FILEDESCRIPTORW), &ddata, &dsize);
			data = std::shared_ptr<BYTE>(ddata, free);
			len = dsize;
			if (error)
			{
				data.reset();
				len = 0;
			}
		}
		break;
	}
	return data;
}

UINT sdlClip::ReceiveFormatDataRequest(CliprdrClientContext* context,
                                       const CLIPRDR_FORMAT_DATA_REQUEST* formatDataRequest)
{
	WINPR_ASSERT(context);
	WINPR_ASSERT(formatDataRequest);

	auto clipboard = static_cast<sdlClip*>(
	    cliprdr_file_context_get_context(static_cast<CliprdrFileContext*>(context->custom)));
	WINPR_ASSERT(clipboard);

#if defined(__EMSCRIPTEN__)
	/* In the browser, never fall through to the SDL path below: SDL has no browser clipboard,
	 * its internal one ends in ClipDataCb(), which requests the data from the server and waits
	 * for the reply on this very channel thread, so nothing can arrive (the server times out and
	 * all clipboard traffic stalls). Answer from the browser data, or fail at once. */
	if (!clipboard->webAnswerDataRequest(formatDataRequest))
		return clipboard->SendDataResponse(nullptr, 0);
	return CHANNEL_RC_OK;
#endif
	{
		std::scoped_lock lock(clipboard->_lock);
		const UINT32 mask = freerdp_settings_get_uint32(context->rdpcontext->settings,
		                                                FreeRDP_ClipboardFeatureMask);

		const UINT32 fileId =
		    ClipboardRegisterFormat(clipboard->_system, s_type_FileGroupDescriptorW);
		if (fileId == formatDataRequest->requestedFormatId)
		{
			if ((mask & CLIPRDR_FLAG_LOCAL_TO_REMOTE_FILES) == 0)
				return clipboard->SendDataResponse(nullptr, 0);
		}
		else
		{
			if ((mask & CLIPRDR_FLAG_LOCAL_TO_REMOTE) == 0)
				return clipboard->SendDataResponse(nullptr, 0);
		}

		/* ClipDataCb is waiting on the main thread for the server: a local application is
		 * reading our offer of server data, so the local clipboard holds no client data to
		 * give. Answer now. Queued for the main thread, the request would wait for the end of
		 * that read while the server may hold its reply until we answer (seen with Windows:
		 * a 9 s freeze until ClipDataCb timed out). */
		if (clipboard->_reading_server)
		{
			WLog_Print(clipboard->_log, WLOG_DEBUG,
			           "local read of server data in progress, failing server request");
			return clipboard->SendDataResponse(nullptr, 0);
		}
		clipboard->_server_requests.push_back(formatDataRequest->requestedFormatId);
	}

	/* This runs on the channel thread, but the SDL clipboard API is main-thread only: on
	 * Wayland, reading the selection offer here races the main thread replacing it. */
	if (!SDL_RunOnMainThread([](void* userdata)
	                         { static_cast<sdlClip*>(userdata)->handleDataRequests(); }, clipboard,
	                         false))
	{
		std::scoped_lock lock(clipboard->_lock);
		if (!clipboard->_server_requests.empty())
			clipboard->_server_requests.pop_back();
		return clipboard->SendDataResponse(nullptr, 0);
	}
	return CHANNEL_RC_OK;
}

void sdlClip::handleDataRequests()
{
	for (;;)
	{
		uint32_t formatId = 0;
		{
			std::scoped_lock lock(_lock);
			if (_server_requests.empty())
				return;
			formatId = _server_requests.front();
			_server_requests.pop_front();
			if (!_ctx)
				continue;
		}

		uint32_t len = 0;
		auto data = getLocalData(formatId, len);
		std::scoped_lock lock(_lock);
		if (!_ctx)
			continue;
		if (SendDataResponse(data.get(), len) != CHANNEL_RC_OK)
			WLog_Print(_log, WLOG_WARN, "failed to send clipboard data response");
	}
}

UINT sdlClip::ReceiveFormatDataResponse(CliprdrClientContext* context,
                                        const CLIPRDR_FORMAT_DATA_RESPONSE* formatDataResponse)
{
	WINPR_ASSERT(context);
	WINPR_ASSERT(formatDataResponse);

	const UINT32 size = formatDataResponse->common.dataLen;
	const BYTE* data = formatDataResponse->requestedFormatData;

	auto clipboard = static_cast<sdlClip*>(
	    cliprdr_file_context_get_context(static_cast<CliprdrFileContext*>(context->custom)));
	WINPR_ASSERT(clipboard);

#if defined(__EMSCRIPTEN__)
	if (clipboard->webTakeDataResponse(formatDataResponse))
		return CHANNEL_RC_OK;
#endif
	ClipboardLockGuard systemlock(clipboard->_system);
	std::scoped_lock lock(clipboard->_lock);
	if (clipboard->_request_queue.empty())
	{
		/* The matching request already timed out (see the wait below) and was
		 * popped, so this is a late reply on a slow/high-latency link. Dropping it
		 * is harmless; returning an error here would kill the cliprdr channel thread
		 * and tear down the whole session. Warn and continue instead. */
		WLog_Print(clipboard->_log, WLOG_WARN,
		           "format data response with no pending request (late reply?), ignoring");
		return CHANNEL_RC_OK;
	}

	do
	{
		UINT32 srcFormatId = 0;
		auto& request = clipboard->_request_queue.front();
		bool success = (formatDataResponse->common.msgFlags & CB_RESPONSE_OK) &&
		               !(formatDataResponse->common.msgFlags & CB_RESPONSE_FAIL);
		request.setSuccess(success);

		if (!success)
		{
			WLog_Print(clipboard->_log, WLOG_WARN,
			           "clipboard data request for format %" PRIu32 " [%s], mime %s failed",
			           request.format(), request.formatstr().c_str(), request.mime().c_str());
			break;
		}

		switch (request.format())
		{
			case CF_TEXT:
			case CF_OEMTEXT:
			case CF_UNICODETEXT:
				srcFormatId = request.format();
				break;

			case CF_DIB:
			case CF_DIBV5:
				srcFormatId = request.format();
				break;

			default:
			{
				auto name = clipboard->getServerFormat(request.format());
				if (!name.empty())
				{
					if (name == s_type_FileGroupDescriptorW)
					{
						srcFormatId =
						    ClipboardGetFormatId(clipboard->_system, s_type_FileGroupDescriptorW);

						if (cliprdr_file_context_has_local_support(clipboard->_file))
						{
							if (!cliprdr_file_context_update_server_data(
							        clipboard->_file, clipboard->_system, data, size))
							{
								WLog_Print(clipboard->_log, WLOG_WARN,
								           "File clipboard failed to update");
							}
						}
					}
					else if (name == s_type_HtmlFormat)
					{
						srcFormatId = ClipboardGetFormatId(clipboard->_system, s_type_HtmlFormat);
					}
					else if (mime_is_image(name) || mime_is_bmp(name))
					{
						srcFormatId = ClipboardGetFormatId(clipboard->_system, name.c_str());
					}
				}
			}
			break;
		}

		if (!ClipboardSetData(clipboard->_system, srcFormatId, data, size))
		{
			/* Fail this request only: an error return here would end the clipboard channel
			 * and, without auto-reconnect, the session. */
			WLog_Print(clipboard->_log, WLOG_ERROR, "error when setting clipboard data");
			request.setSuccess(false);
			break;
		}
		WLog_Print(clipboard->_log, WLOG_DEBUG, "updated clipboard data %s [0x%08" PRIx32 "]",
		           ClipboardGetFormatName(clipboard->_system, srcFormatId), srcFormatId);
	} while (false);

	if (!SetEvent(clipboard->_event))
	{
		WLog_Print(clipboard->_log, WLOG_ERROR, "error when setting clipboard event");
		return ERROR_INTERNAL_ERROR;
	}

	return CHANNEL_RC_OK;
}

const void* sdlClip::ClipDataCb(void* userdata, const char* mime_type, size_t* size)
{
	auto clip = static_cast<sdlClip*>(userdata);
	WINPR_ASSERT(clip);
	WINPR_ASSERT(size);
	WINPR_ASSERT(mime_type);

	*size = 0;
	uint32_t len = 0;

	if (mime_is_text(mime_type))
	{
		if (mime_is_utf8(mime_type))
			mime_type = mime_text_utf8;
		else
			mime_type = mime_text_plain;
	}

	{
		ClipboardLockGuard systemlock(clip->_system);
		std::scoped_lock lock(clip->_lock);

		if (!clip->_ctx)
			return nullptr;

		/* check if we already used this mime type */
		auto cache = clip->_cache_data.find(mime_type);
		if (cache != clip->_cache_data.end())
		{
			clip->_returned_data = cache->second.ptr;
			*size = cache->second.size;
			return cache->second.ptr.get();
		}

		auto formatID = clip->serverIdForMime(mime_type);
		if (formatID == 0)
		{
			WLog_Print(clip->_log, WLOG_DEBUG, "server did not announce a format for mime type %s",
			           mime_type);
			return nullptr;
		}

		/* Can we convert the data from existing formats in the clibpard? */
		uint32_t fsize = 0;
		auto mimeFormatID = ClipboardRegisterFormat(clip->_system, mime_type);
		auto fptr = ClipboardGetData(clip->_system, mimeFormatID, &fsize);
		if (fptr)
		{
			auto ptr = std::shared_ptr<void>(fptr, free);
			if (mime_is_text(mime_type))
				fsize = textLength(fptr, fsize);
			clip->_cache_data.emplace(mime_type, cache_entry{ fsize, ptr });

			auto fcache = clip->_cache_data.find(mime_type);
			if (fcache != clip->_cache_data.end())
			{
				clip->_returned_data = fcache->second.ptr;
				*size = fcache->second.size;
				return fcache->second.ptr.get();
			}
		}

		WLog_Print(clip->_log, WLOG_DEBUG, "requesting format %s [%s 0x%08" PRIx32 "]", mime_type,
		           ClipboardGetFormatName(clip->_system, formatID), formatID);

		/* From here until the reply, server data requests are answered on arrival (see
		 * ReceiveFormatDataRequest). Those already queued get the same answer now: a local
		 * application is reading our offer, so there is no client data to give. */
		clip->_reading_server = true;
		while (!clip->_server_requests.empty())
		{
			clip->_server_requests.pop_front();
			WLog_Print(clip->_log, WLOG_DEBUG,
			           "local read of server data in progress, failing queued server request");
			std::ignore = clip->SendDataResponse(nullptr, 0);
		}

		if (clip->SendDataRequest(formatID, mime_type))
		{
			clip->_reading_server = false;
			return nullptr;
		}
	}
	{
		HANDLE hdl[2] = { freerdp_abort_event(clip->_sdl->context()), clip->_event };

		const UINT32 timeout =
		    freerdp_settings_get_uint32(clip->_sdl->context()->settings, FreeRDP_TcpAckTimeout);
		DWORD status = WaitForMultipleObjects(ARRAYSIZE(hdl), hdl, FALSE, timeout);

		if (status != WAIT_OBJECT_0 + 1)
		{
			std::scoped_lock lock(clip->_lock);
			clip->_reading_server = false;
			if (!clip->_request_queue.empty())
				clip->_request_queue.pop();

			if (status == WAIT_TIMEOUT)
				WLog_Print(clip->_log, WLOG_ERROR,
				           "no reply in 10 seconds, returning empty content");

			return nullptr;
		}
	}

	{
		ClipboardLockGuard systemlock(clip->_system);
		std::scoped_lock lock(clip->_lock);
		clip->_reading_server = false;
		if (clip->_request_queue.empty())
			return nullptr;
		/* take the request out of the queue: pop() destroys the queued one */
		auto request = std::move(clip->_request_queue.front());
		clip->_request_queue.pop();

		if (clip->_request_queue.empty())
			std::ignore = ResetEvent(clip->_event);

		if (request.success())
		{
			auto formatID = ClipboardRegisterFormat(clip->_system, mime_type);
			auto data = ClipboardGetData(clip->_system, formatID, &len);
			if (!data)
			{
				WLog_Print(clip->_log, WLOG_ERROR, "error retrieving clipboard data");
				return nullptr;
			}

			auto ptr = std::shared_ptr<void>(data, free);
			if (mime_is_text(mime_type))
				len = textLength(data, len);
			clip->_cache_data.emplace(mime_type, cache_entry{ len, ptr });
			clip->_returned_data = ptr;
			*size = len;
			return ptr.get();
		}

		return nullptr;
	}
}

void sdlClip::ClipCleanCb(void* userdata)
{
	auto clip = static_cast<sdlClip*>(userdata);
	WINPR_ASSERT(clip);
	ClipboardLockGuard give_me_a_name(clip->_system);
	std::scoped_lock lock(clip->_lock);
	ClipboardEmpty(clip->_system);
	clip->_returned_data.reset();
}

bool sdlClip::mime_is_file(const std::string& mime)
{
	if (strncmp(s_mime_uri_list, mime.c_str(), sizeof(s_mime_uri_list)) == 0)
		return true;
	if (strncmp(s_mime_gnome_copied_files, mime.c_str(), sizeof(s_mime_gnome_copied_files)) == 0)
		return true;
	if (strncmp(s_mime_mate_copied_files, mime.c_str(), sizeof(s_mime_mate_copied_files)) == 0)
		return true;
	return false;
}

bool sdlClip::mime_is_text(const std::string& mime)
{
	for (const auto& tmime : s_mime_text())
	{
		assert(tmime != nullptr);
		if (mime == tmime)
			return true;
	}

	return false;
}

bool sdlClip::mime_is_utf8(const std::string& mime)
{
	if (mime == std::string(mime_text_utf8))
		return true;

	return mime == std::string("UTF8_STRING");
}

bool sdlClip::mime_is_image(const std::string& mime)
{
	for (const auto& imime : s_mime_image())
	{
		assert(imime != nullptr);
		if (mime == imime)
			return true;
	}

	return false;
}

bool sdlClip::mime_is_bmp(const std::string& mime)
{
	for (const auto& imime : s_mime_bitmap())
	{
		assert(imime != nullptr);
		if (mime == imime)
			return true;
	}

	return false;
}

bool sdlClip::mime_is_html(const std::string& mime)
{
	return mime.compare(s_mime_html) == 0;
}

ClipRequest::ClipRequest(UINT32 format, const std::string& mime)
    : _format(format), _mime(mime), _success(false)
{
}

uint32_t ClipRequest::format() const
{
	return _format;
}

std::string ClipRequest::formatstr() const
{
	return ClipboardGetFormatIdString(_format);
}

std::string ClipRequest::mime() const
{
	return _mime;
}

bool ClipRequest::success() const
{
	return _success;
}

void ClipRequest::setSuccess(bool status)
{
	_success = status;
}

#if defined(__EMSCRIPTEN__)
/* Browser clipboard (text and images). The page calls freerdp_web_clipboard_offer() with what
 * the browser clipboard holds (UTF-8 text and/or an image converted to CF_DIB); we announce the
 * formats and answer the server's requests from that data. When the server announces text or a
 * CF_DIB image, we fetch it at once and hand it to the page (Module.freerdpClipboardWrite /
 * freerdpClipboardWriteImage), which writes it with the async Clipboard API (images as PNG). */
static const char s_web_mime_text[] = "x-freerdp-web-text";
static const char s_web_mime_dib[] = "x-freerdp-web-dib";
static const char s_web_mime_png[] = "x-freerdp-web-png";

/* in sdl_clip_emscripten.js */
extern "C" void freerdp_web_clipboard_write_js(const char* utf8);
extern "C" void freerdp_web_clipboard_write_image_js(const BYTE* data, size_t size, int png);

typedef struct
{
	char* text;
	BYTE* dib;
	size_t size;
	bool png;
} web_write_job;

static void web_write_on_main(void* arg)
{
	auto job = static_cast<web_write_job*>(arg);
	if (job->text)
		freerdp_web_clipboard_write_js(job->text);
	if (job->dib)
		freerdp_web_clipboard_write_image_js(job->dib, job->size, job->png ? 1 : 0);
	free(job->text);
	free(job->dib);
	free(job);
}

static void web_write(char* text, BYTE* dib, size_t size, bool png = false)
{
	auto job = static_cast<web_write_job*>(calloc(1, sizeof(web_write_job)));
	if (!job)
	{
		free(text);
		free(dib);
		return;
	}
	job->text = text;
	job->dib = dib;
	job->size = size;
	job->png = png;
	if (emscripten_is_main_browser_thread())
		web_write_on_main(job);
	else if (!emscripten_proxy_async(emscripten_proxy_get_system_queue(),
	                                 emscripten_main_runtime_thread_id(), web_write_on_main, job))
	{
		free(text);
		free(dib);
		free(job);
	}
}

bool sdlClip::webOffer(const char* utf8, const BYTE* dib, size_t dibSize)
{
	std::scoped_lock web(s_web_lock);
	auto clip = s_web_clip;
	if (!clip || !clip->_ctx || !clip->_ctx->ClientFormatList)
		return false;
	std::vector<CLIPRDR_FORMAT> formats;
	{
		std::scoped_lock lock(clip->_lock);
		const std::string text = utf8 ? utf8 : "";
		if (!clip->_web_offers.offer(text, dib, dibSize))
			return true;
		clip->_web_local = text;
		clip->_web_local_dib.assign(dib, dib ? dib + dibSize : dib);
		/* remember what we offered: the server may announce it back much later */
		if (!clip->_web_local.empty())
			clip->_web_recent.push_back(std::hash<std::string>{}(clip->_web_local));
		if (dib && dibSize)
			clip->_web_recent.push_back(std::hash<std::string_view>{}(
			    std::string_view(reinterpret_cast<const char*>(dib), dibSize)));
		while (clip->_web_recent.size() > 16)
			clip->_web_recent.pop_front();
		if (!clip->_web_local.empty())
		{
			formats.push_back({ CF_UNICODETEXT, nullptr });
			formats.push_back({ CF_TEXT, nullptr });
		}
		if (!clip->_web_local_dib.empty())
			formats.push_back({ CF_DIB, nullptr });
	}
	if (formats.empty())
		return false;
	CLIPRDR_FORMAT_LIST list = {};
	list.common.msgType = CB_FORMAT_LIST;
	list.numFormats = static_cast<UINT32>(formats.size());
	list.formats = formats.data();
	return clip->_ctx->ClientFormatList(clip->_ctx, &list) == CHANNEL_RC_OK;
}

bool sdlClip::webRequestServerText()
{
	bool has_text = false;
	bool has_dib = false;
	UINT32 png_id = 0;
	std::scoped_lock lock(_lock);
	for (const auto& f : _serverFormats)
	{
		has_text |= (f.formatId() == CF_UNICODETEXT);
		has_dib |= (f.formatId() == CF_DIB);
		/* GNOME Remote Desktop announces a PNG-only clipboard as "image/png" alone */
		if (f.formatName() && (strcmp(f.formatName(), s_mime_png) == 0))
			png_id = f.formatId();
	}
	if (!has_text && !has_dib && !png_id)
		return false;
	/* Keep the browser data for now: servers often announce our own offer back (an echo, e.g.
	 * GNOME's clipboard handling). Clearing it here left nothing to answer the following data
	 * request with. webTakeDataResponse() compares and only then hands over ownership. */
	bool ok = true;
	if (has_text)
		ok &= (SendDataRequest(CF_UNICODETEXT, s_web_mime_text) == CHANNEL_RC_OK);
	if (has_dib)
		ok &= (SendDataRequest(CF_DIB, s_web_mime_dib) == CHANNEL_RC_OK);
	else if (png_id) /* browsers write PNG anyway: take it as it is */
		ok &= (SendDataRequest(png_id, s_web_mime_png) == CHANNEL_RC_OK);
	return ok;
}

bool sdlClip::webTakeDataResponse(const CLIPRDR_FORMAT_DATA_RESPONSE* response)
{
	std::string kind;
	{
		std::scoped_lock lock(_lock);
		if (_request_queue.empty())
			return false;
		kind = _request_queue.front().mime();
		if ((kind != s_web_mime_text) && (kind != s_web_mime_dib) && (kind != s_web_mime_png))
			return false;
		_request_queue.pop();
	}

	if (!(response->common.msgFlags & CB_RESPONSE_OK) || !response->requestedFormatData)
		return true;
	const BYTE* data = response->requestedFormatData;
	const size_t size = response->common.dataLen;
	if (kind == s_web_mime_text)
	{
		char* utf8 = ConvertWCharNToUtf8Alloc(reinterpret_cast<const WCHAR*>(data),
		                                      size / sizeof(WCHAR), nullptr);
		if (!utf8)
			return true;
		{
			std::scoped_lock lock(_lock);
			const auto hv = std::hash<std::string>{}(std::string(utf8));
			if (std::find(_web_recent.begin(), _web_recent.end(), hv) != _web_recent.end())
			{
				free(utf8); /* one of our own offers announced back: keep serving ours */
				return true;
			}
			_web_local.clear(); /* new content from the server: it owns the clipboard now */
			_web_local_dib.clear();
			_web_offers.serverSentText(utf8);
		}
		web_write(utf8, nullptr, 0);
	}
	else if ((kind == s_web_mime_png) ? (size > 8)
	                                  : (size > 40)) /* PNG signature, BITMAPINFOHEADER */
	{
		{
			std::scoped_lock lock(_lock);
			const auto hv = std::hash<std::string_view>{}(
			    std::string_view(reinterpret_cast<const char*>(data), size));
			if (std::find(_web_recent.begin(), _web_recent.end(), hv) != _web_recent.end())
				return true; /* one of our own images announced back */
			_web_local.clear();
			_web_local_dib.clear();
			_web_offers.serverSentImage();
		}
		auto copy = static_cast<BYTE*>(malloc(size));
		if (copy)
		{
			memcpy(copy, data, size);
			web_write(nullptr, copy, size, kind == s_web_mime_png);
		}
	}
	return true;
}

bool sdlClip::webAnswerDataRequest(const CLIPRDR_FORMAT_DATA_REQUEST* request)
{
	std::string text;
	std::vector<BYTE> dib;
	{
		std::scoped_lock lock(_lock);
		if (_web_local.empty() && _web_local_dib.empty())
			return false;
		text = _web_local;
		dib = _web_local_dib;
	}
	switch (request->requestedFormatId)
	{
		case CF_UNICODETEXT:
		{
			if (text.empty())
				return false;
			WCHAR* wstr = ConvertUtf8NToWCharAlloc(text.c_str(), text.size() + 1, nullptr);
			if (!wstr)
				return false;
			/* UTF-16 including the terminating NUL, as CF_UNICODETEXT requires */
			std::ignore = SendDataResponse(reinterpret_cast<const BYTE*>(wstr),
			                               (_wcslen(wstr) + 1) * sizeof(WCHAR));
			free(wstr);
			return true;
		}
		case CF_TEXT:
			if (text.empty())
				return false;
			std::ignore =
			    SendDataResponse(reinterpret_cast<const BYTE*>(text.c_str()), text.size() + 1);
			return true;
		case CF_DIB:
			if (dib.empty())
				return false;
			std::ignore = SendDataResponse(dib.data(), dib.size());
			return true;
		default:
			return false;
	}
}

/* Called by the page on the main browser thread. That thread also runs FreeRDP's main loop
 * under Asyncify: when it is suspended in the middle of a transport write (e.g. waiting inside
 * a TLS write), calling into the channel from here would re-enter the same TLS connection on the
 * same thread; the transport lock does not stop that (same owner), the records interleave and
 * the server fails the connection with "bad record mac". So copy the data and send the format
 * list from a separate thread. */
typedef struct
{
	char* text;
	BYTE* dib;
	size_t size;
} web_offer_job;

static void* web_offer_thread(void* arg)
{
	auto job = static_cast<web_offer_job*>(arg);
	std::ignore = sdlClip::webOffer(job->text, job->dib, job->size);
	free(job->text);
	free(job->dib);
	free(job);
	return nullptr;
}

extern "C" EMSCRIPTEN_KEEPALIVE int freerdp_web_clipboard_offer(const char* utf8, const BYTE* dib,
                                                                size_t dibSize)
{
	{
		std::scoped_lock web(s_web_lock);
		if (!s_web_clip)
			return 0;
	}
	auto job = static_cast<web_offer_job*>(calloc(1, sizeof(web_offer_job)));
	if (!job)
		return 0;
	job->text = utf8 ? _strdup(utf8) : nullptr;
	if (dib && dibSize)
	{
		job->dib = static_cast<BYTE*>(malloc(dibSize));
		if (job->dib)
		{
			memcpy(job->dib, dib, dibSize);
			job->size = dibSize;
		}
	}
	pthread_t tid = {};
	if (pthread_create(&tid, nullptr, web_offer_thread, job) != 0)
	{
		free(job->text);
		free(job->dib);
		free(job);
		return 0;
	}
	pthread_detach(tid);
	return 1;
}
#endif
