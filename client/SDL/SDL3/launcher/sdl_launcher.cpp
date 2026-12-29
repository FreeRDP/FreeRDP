/**
 * FreeRDP: A Remote Desktop Protocol Implementation
 * SDL Client connection manager
 *
 * Copyright 2026 sphinxid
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

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <utility>

#include <SDL3_ttf/SDL_ttf.h>

#include <freerdp/config.h>

#include <filesystem.hpp>

#include <sdl_prefs.hpp>

#include "../dialogs/sdl_ui_dialog.hpp"
#include "sdl_launcher.hpp"

using sdl::ui::Align;
using sdl::ui::ButtonStyle;
using sdl::ui::DialogButton;
using sdl::ui::dialogButtonHeight;
using sdl::ui::dialogButtons;
using sdl::ui::dialogHeader;
using sdl::ui::dialogHeaderHeight;
using sdl::ui::FieldOptions;
using sdl::ui::Icon;
using sdl::ui::iconTile;
using sdl::ui::Id;
using sdl::ui::makeId;
using sdl::ui::mix;
using sdl::ui::setThemeMode;
using sdl::ui::TextStyle;
using sdl::ui::themeModeFromString;
using sdl::ui::Tone;
using sdl::ui::Ui;
using sdl::ui::Window;
using sdl::ui::withAlpha;
namespace metrics = sdl::ui::metrics;

namespace sdl::launcher
{
	namespace
	{
		constexpr float pad = metrics::padding;
		constexpr float headerHeight = 68.0f;
		constexpr float footerHeight = 68.0f;
		constexpr float fieldHeight = 36.0f;
		constexpr float labelGap = 6.0f;
		constexpr float rowGap = 16.0f;
		constexpr float checkHeight = 30.0f;
		constexpr float sectionGap = 28.0f;
		constexpr float formWidth = 580.0f;
		constexpr float tabsHeight = 46.0f;

		/* the devices this build of the client can redirect */
#if defined(CHANNEL_PRINTER_CLIENT)
		constexpr bool hasPrinters = true;
#else
		constexpr bool hasPrinters = false;
#endif
#if defined(CHANNEL_SMARTCARD_CLIENT)
		constexpr bool hasSmartcards = true;
#else
		constexpr bool hasSmartcards = false;
#endif
#if defined(CHANNEL_RDPEWA_CLIENT)
		constexpr bool hasWebAuthn = true;
#else
		constexpr bool hasWebAuthn = false;
#endif
#if defined(CHANNEL_RDPECAM_CLIENT)
		constexpr bool hasCameras = true;
#else
		constexpr bool hasCameras = false;
#endif
#if defined(CHANNEL_SERIAL_CLIENT) || defined(CHANNEL_PARALLEL_CLIENT)
		constexpr bool hasPorts = true;
#else
		constexpr bool hasPorts = false;
#endif
#if defined(CHANNEL_LOCATION_CLIENT)
		constexpr bool hasLocation = true;
#else
		constexpr bool hasLocation = false;
#endif

		enum Tab
		{
			TAB_GENERAL = 0,
			TAB_DISPLAY,
			TAB_EXPERIENCE,
			TAB_RESOURCES,
			TAB_ADVANCED,
			TAB_COUNT
		};
		constexpr float cardMinWidth = 216.0f;
		constexpr float cardHeight = 164.0f;
		constexpr float cardGap = 16.0f;
		constexpr float thumbHeight = 96.0f;
		constexpr Uint64 noticeMs = 4000;

		struct Size
		{
			int width;
			int height;
		};
		constexpr std::array<Size, 5> windowSizes = {
			{ { 1280, 720 }, { 1366, 768 }, { 1600, 900 }, { 1920, 1080 }, { 2560, 1440 } }
		};

		const std::array<SDL_Color, 6> hues = { { { 0x4a, 0x8e, 0xf5, 0xff },
			                                      { 0x2f, 0xb6, 0xa8, 0xff },
			                                      { 0x9b, 0x7b, 0xf0, 0xff },
			                                      { 0xf0, 0x88, 0x3e, 0xff },
			                                      { 0xe5, 0x67, 0x9c, 0xff },
			                                      { 0x58, 0xb8, 0x5c, 0xff } } };

		const SDL_DialogFileFilter fileFilters[] = { { "RDP files", "rdp;rdpw" } };
	} // namespace

	static std::string lower(std::string s)
	{
		std::transform(s.begin(), s.end(), s.begin(),
		               [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
		return s;
	}

	static std::string trimmed(const std::string& s)
	{
		const auto from = s.find_first_not_of(" \t\r\n");
		if (from == std::string::npos)
			return {};
		const auto to = s.find_last_not_of(" \t\r\n");
		return s.substr(from, to - from + 1);
	}

	/* digits only, -1 for anything else */
	static int number(const std::string& text)
	{
		const auto t = trimmed(text);
		if (t.empty() || (t.size() > 6) || (t.find_first_not_of("0123456789") != std::string::npos))
			return -1;
		return static_cast<int>(std::strtol(t.c_str(), nullptr, 10));
	}

	static bool inside(const SDL_FRect& r, SDL_FPoint p)
	{
		return (p.x >= r.x) && (p.x < r.x + r.w) && (p.y >= r.y) && (p.y < r.y + r.h);
	}

	static std::string sizeLabel(int width, int height)
	{
		return "Window, " + std::to_string(width) + " \xc3\x97 " + std::to_string(height);
	}

	/* a text field with its label above it. @return the height taken */
	static float field(Ui& ui, Id id, const SDL_FRect& where, const std::string& label,
	                   std::string& value, const std::string& placeholder = {})
	{
		auto& p = ui.painter();
		const float labelHeight = p.lineHeight(TextStyle::Caption);
		p.text(label, where.x, where.y, TextStyle::Caption, ui.theme().textSecondary, where.w);
		FieldOptions options;
		options.placeholder = placeholder;
		ui.textField(id, { where.x, where.y + labelHeight + labelGap, where.w, fieldHeight }, value,
		             options);
		return labelHeight + labelGap + fieldHeight;
	}

	Launcher::Launcher(std::string program, std::string directory)
	    : _program(std::move(program)), _store(std::move(directory))
	{
		/* started by name: the sessions are started from where this client is installed */
		if (_program.find_first_of("/\\") == std::string::npos)
		{
			const char* base = SDL_GetBasePath();
			if (base)
				_program = std::string(base) + _program;
		}
	}

	Launcher::~Launcher()
	{
		/* the sessions go on without the manager */
		for (auto& session : _sessions)
			SDL_DestroyProcess(session.process);
	}

	void Launcher::notice(const std::string& text)
	{
		_notice = text;
		_noticeSince = SDL_GetTicks();
	}

	bool Launcher::start(const std::vector<std::string>& args, const std::string& key)
	{
		std::vector<const char*> argv;
		argv.push_back(_program.c_str());
		for (const auto& arg : args)
			argv.push_back(arg.c_str());
		argv.push_back(nullptr);

		auto process = SDL_CreateProcess(argv.data(), false);
		if (!process)
		{
			notice(std::string("Could not start the session: ") + SDL_GetError());
			return false;
		}
		_sessions.push_back({ process, key });
		return true;
	}

	bool Launcher::running(const std::string& key) const
	{
		return std::any_of(_sessions.begin(), _sessions.end(),
		                   [&key](const Session& s) { return s.key == key; });
	}

	bool Launcher::reap()
	{
		bool ended = false;
		for (auto it = _sessions.begin(); it != _sessions.end();)
		{
			int code = 0;
			if (SDL_WaitProcess(it->process, false, &code))
			{
				SDL_DestroyProcess(it->process);
				it = _sessions.erase(it);
				ended = true;
			}
			else
				++it;
		}
		return ended;
	}

	void Launcher::connect(const Connection& connection)
	{
		if (connection.file.empty())
			return;
		/* the name of the connection is the title of its window */
		std::vector<std::string> args = { connection.file };
		if (!connection.name.empty())
			args.push_back("/title:" + connection.name);
		/* what no line of a .rdp file says comes after the file, as options */
		for (const auto& option : launchOptions(connection))
			args.push_back(option);
		std::ignore = start(args, connection.file);
	}

	void Launcher::quickConnect()
	{
		const auto host = trimmed(_quick);
		if (host.empty())
			return;

		/* a PC that is not saved is connected to with the default settings */
		std::vector<std::string> args;
		const auto file = _store.defaultsFile();
		if (!file.empty())
			args.push_back(file);
		args.push_back("/v:" + host);
		Connection defaults;
		if (!file.empty() && ConnectionStore::read(file, defaults))
		{
			for (const auto& option : launchOptions(defaults))
				args.push_back(option);
		}
		if (start(args, "quick:" + host))
			_quick.clear();
	}

	void SDLCALL Launcher::filePicked(void* userdata, const char* const* files,
	                                  [[maybe_unused]] int filter)
	{
		/* may be called from another thread */
		auto self = static_cast<Launcher*>(userdata);
		if (!files || !files[0])
			return;
		{
			std::scoped_lock lock(self->_pickedMutex);
			self->_picked = files[0];
		}
		SDL_Event wake = {};
		wake.type = SDL_EVENT_USER;
		std::ignore = SDL_PushEvent(&wake);
	}

	void Launcher::openFile()
	{
		SDL_ShowOpenFileDialog(&Launcher::filePicked, this, _window->handle(), fileFilters,
		                       SDL_arraysize(fileFilters), nullptr, false);
	}

	std::vector<size_t> Launcher::filtered() const
	{
		std::vector<size_t> out;
		const auto needle = lower(trimmed(_search));
		const auto& list = _store.list();
		for (size_t i = 0; i < list.size(); i++)
		{
			const auto& c = list.at(i);
			if (needle.empty() || (lower(c.title()).find(needle) != std::string::npos) ||
			    (lower(c.host).find(needle) != std::string::npos) ||
			    (lower(c.username).find(needle) != std::string::npos))
				out.push_back(i);
		}
		return out;
	}

	void Launcher::edit(const Connection* connection, bool defaults)
	{
		_editDefaults = defaults;
		_draftIsNew = (connection == nullptr) && !defaults;
		/* a new PC starts with the default settings */
		_draft = connection ? *connection : _store.defaults();
		_error.clear();
		_tab = 0;

		_draftDisplay = 0;
		_draftWidth = std::to_string(_draft.width);
		_draftHeight = std::to_string(_draft.height);
		if (!_draft.fullscreen)
		{
			/* a size that is not in the list is a size of its own */
			_draftDisplay = static_cast<int>(windowSizes.size()) + 1;
			for (size_t i = 0; i < windowSizes.size(); i++)
			{
				if ((windowSizes.at(i).width == _draft.width) &&
				    (windowSizes.at(i).height == _draft.height))
					_draftDisplay = static_cast<int>(i) + 1;
			}
		}
		_page = Page::Edit;
		if (_window && !defaults)
			_window->ui().setFocus(makeId("edit-host"), true);
	}

	bool Launcher::validate()
	{
		_draft.fullscreen = (_draftDisplay == 0);
		const auto index = static_cast<size_t>(std::max(_draftDisplay - 1, 0));
		if (!_draft.fullscreen && (index < windowSizes.size()))
		{
			_draft.width = windowSizes.at(index).width;
			_draft.height = windowSizes.at(index).height;
		}
		else if (!_draft.fullscreen)
		{
			const int width = number(_draftWidth);
			const int height = number(_draftHeight);
			if ((width < 200) || (width > 8192) || (height < 200) || (height > 8192))
			{
				_error = "Enter a width and a height between 200 and 8192.";
				_tab = TAB_DISPLAY;
				return false;
			}
			_draft.width = width;
			_draft.height = height;
		}
		/* more than one monitor needs the whole screen */
		if (!_draft.fullscreen)
			_draft.multimon = false;

		if (_draft.folders == Connection::FOLDERS_PATH)
		{
			const auto path = trimmed(_draft.folderPath);
			std::error_code ec;
			if (path.empty() || !fs::is_directory(path, ec))
			{
				_error = "The folder to share does not exist.";
				_tab = TAB_RESOURCES;
				return false;
			}
			const auto comma = path.find(',');
			if (comma != std::string::npos)
			{
				_error = "A folder with a comma in its name can not be shared.";
				_tab = TAB_RESOURCES;
				return false;
			}
		}

		for (const auto& option : splitOptions(_draft.options))
		{
			const char first = option.empty() ? ' ' : option.at(0);
			if ((first != '/') && (first != '+') && (first != '-'))
			{
				_error = "More options: \"" + option + "\" does not start with / + or -";
				_tab = TAB_ADVANCED;
				return false;
			}
		}
		return true;
	}

	void Launcher::save()
	{
		_error.clear();
		if (!validate())
			return;

		if (_editDefaults)
		{
			if (!_store.saveDefaults(_draft, _error))
				return;
			_page = Page::List;
			notice("Default settings saved");
			return;
		}

		if (!_store.save(_draft, _error))
			return;
		_page = Page::List;
		notice(_draftIsNew ? "PC added" : "Changes saved");
	}

	void Launcher::drawHeader(Ui& ui)
	{
		auto& p = ui.painter();
		const auto& t = ui.theme();
		const float w = ui.width();

		const SDL_FRect logo = { pad, (headerHeight - 36.0f) / 2.0f, 36.0f, 36.0f };
		p.fillRoundRect(logo, 9.0f, t.accent);
		p.icon(Icon::Monitor, { logo.x + 8.0f, logo.y + 8.0f, 20.0f, 20.0f }, t.onAccent);
		const float titleX = logo.x + logo.w + 12.0f;
		const float titleHeight = p.lineHeight(TextStyle::Subtitle);
		const float subHeight = p.lineHeight(TextStyle::Caption);
		const float titleY = (headerHeight - titleHeight - subHeight) / 2.0f;
		p.text("FreeRDP", titleX, titleY, TextStyle::Subtitle, t.text);
		p.text("Remote Desktop", titleX, titleY + titleHeight - 1.0f, TextStyle::Caption,
		       t.textSecondary);

		const float y = (headerHeight - metrics::controlHeight) / 2.0f;
		float x = w - pad;

		const float addWidth = 108.0f;
		x -= addWidth;
		if (ui.button(makeId("add"), { x, y, addWidth, metrics::controlHeight }, "Add PC",
		              ButtonStyle::Primary, Icon::Plus))
			edit(nullptr);

		const float openWidth = 122.0f;
		x -= openWidth + 10.0f;
		if (ui.button(makeId("open"), { x, y, openWidth, metrics::controlHeight }, "Open file",
		              ButtonStyle::Secondary, Icon::Folder))
			openFile();

		x -= 36.0f + 10.0f;
		if (ui.iconButton(makeId("defaults"), { x, y, 36.0f, metrics::controlHeight },
		                  Icon::Sliders, "Default settings"))
			edit(nullptr, true);

		const float searchWidth = std::clamp(x - 12.0f - (titleX + 150.0f), 120.0f, 260.0f);
		x -= searchWidth + 12.0f;
		FieldOptions search;
		search.placeholder = "Search";
		search.leading = Icon::Search;
		ui.textField(makeId("search"), { x, y, searchWidth, metrics::controlHeight }, _search,
		             search);

		p.fillRect({ 0.0f, headerHeight - 1.0f, w, 1.0f }, t.border);
	}

	void Launcher::drawEmpty(Ui& ui, const SDL_FRect& area, bool isFiltered)
	{
		auto& p = ui.painter();
		const auto& t = ui.theme();
		const float cx = area.x + area.w / 2.0f;
		float y = area.y + std::max((area.h - 240.0f) / 2.0f, 16.0f);

		const SDL_FRect tile = { cx - 36.0f, y, 72.0f, 72.0f };
		iconTile(ui, tile, isFiltered ? Icon::Search : Icon::Monitor, Tone::Accent);
		y += tile.h + 20.0f;

		const std::string heading = isFiltered ? "No PC matches your search" : "Add your first PC";
		const std::string text =
		    isFiltered ? "Check the spelling, or search for a part of the name or address."
		               : "Save the PCs you connect to and reach them with a double click.";
		p.text(heading, area.x, y, TextStyle::Title, t.text, area.w, Align::Center);
		y += p.lineHeight(TextStyle::Title) + 6.0f;
		p.text(text, area.x, y, TextStyle::Body, t.textSecondary, area.w, Align::Center);
		y += p.lineHeight(TextStyle::Body) + 22.0f;

		if (!isFiltered && ui.button(makeId("add-first"), { cx - 60.0f, y, 120.0f, 36.0f },
		                             "Add PC", ButtonStyle::Primary, Icon::Plus))
			edit(nullptr);
	}

	void Launcher::drawCard(Ui& ui, const SDL_FRect& rect, size_t index)
	{
		auto& p = ui.painter();
		const auto& t = ui.theme();
		const auto& c = _store.list().at(index);
		const Id id = makeId(c.file, makeId("card"));
		const bool focused = (ui.focus() == id);
		const bool over = inside(rect, ui.mouse());
		const bool isRunning = running(c.file);

		/* a color of its own, the same one every time */
		const auto hue = hues.at(makeId(lower(c.title())) % hues.size());
		const SDL_Color tint = mix(hue, t.surface, t.dark ? 0.20f : 0.16f);
		const SDL_Color ink = t.dark ? mix(hue, { 0xff, 0xff, 0xff, 0xff }, 0.85f)
		                             : mix(hue, { 0, 0, 0, 0xff }, 0.82f);

		if (over || focused)
			p.shadow(rect, metrics::cardRadius, 12.0f, 4.0f, t.shadow);
		p.fillRoundRect(rect, metrics::cardRadius, t.surface);
		p.fillRoundRect({ rect.x, rect.y, rect.w, thumbHeight }, metrics::cardRadius, tint);
		/* only the upper corners of the picture are round */
		p.fillRect(
		    { rect.x, rect.y + thumbHeight - metrics::cardRadius, rect.w, metrics::cardRadius },
		    tint);
		p.icon(Icon::Monitor, { rect.x + (rect.w - 44.0f) / 2.0f, rect.y + 26.0f, 44.0f, 44.0f },
		       ink);
		p.strokeRoundRect(rect, metrics::cardRadius, focused ? 2.0f : 1.0f,
		                  focused ? t.accent : (over ? t.borderStrong : t.border));

		if (isRunning)
		{
			const std::string label = "Connected";
			const float lw = p.textWidth(label, TextStyle::Caption);
			const SDL_FRect pill = { rect.x + 10.0f, rect.y + 10.0f, lw + 26.0f, 22.0f };
			p.fillRoundRect(pill, 11.0f, t.surface);
			p.fillRoundRect({ pill.x + 8.0f, pill.y + 7.0f, 8.0f, 8.0f }, 4.0f, t.success);
			p.textInRect(label, { pill.x + 20.0f, pill.y, lw, pill.h }, TextStyle::Caption, t.text);
		}

		/* the buttons are asked before the card, so a click on one is not a click on the card */
		bool wantConnect = false;
		bool wantEdit = false;
		bool wantDelete = false;
		if (over || focused)
		{
			const float size = 28.0f;
			float bx = rect.x + rect.w - 8.0f - size;
			const float by = rect.y + 8.0f;
			const SDL_FRect bar = { bx - 2.0f * (size + 2.0f) - 3.0f, by - 3.0f,
				                    3.0f * size + 4.0f + 6.0f, size + 6.0f };
			p.fillRoundRect(bar, 8.0f, t.surface);
			wantDelete = ui.iconButton(makeId("delete", id), { bx, by, size, size }, Icon::Trash,
			                           "Delete", true, false);
			bx -= size + 2.0f;
			wantEdit = ui.iconButton(makeId("edit", id), { bx, by, size, size }, Icon::Pencil,
			                         "Edit", true, false);
			bx -= size + 2.0f;
			wantConnect = ui.iconButton(makeId("connect", id), { bx, by, size, size },
			                            Icon::ArrowRight, "Connect", true, false);
		}

		const auto state = ui.interact(id, rect);
		if (state.pressed && state.doubleClicked)
			wantConnect = true;
		if (state.focused)
		{
			if (ui.takeKey(SDLK_RETURN) || ui.takeKey(SDLK_KP_ENTER))
				wantConnect = true;
			if (ui.takeKey(SDLK_F2))
				wantEdit = true;
			if (ui.takeKey(SDLK_DELETE))
				wantDelete = true;
		}

		const float tx = rect.x + 14.0f;
		const float tw = rect.w - 28.0f;
		float ty = rect.y + thumbHeight + 12.0f;
		p.text(c.title(), tx, ty, TextStyle::BodyStrong, t.text, tw);
		ty += p.lineHeight(TextStyle::BodyStrong) + 1.0f;
		std::string detail = c.name.empty() ? std::string{} : c.host;
		if (!c.username.empty())
			detail += (detail.empty() ? "" : " \xc2\xb7 ") + c.username;
		if (detail.empty())
			detail = "No saved account";
		p.text(detail, tx, ty, TextStyle::Caption, t.textSecondary, tw);

		if (wantConnect)
			connect(c);
		else if (wantEdit)
			edit(&c);
		else if (wantDelete)
		{
			_confirmFile = c.file;
			_confirmTitle = c.title();
		}
	}

	void Launcher::drawList(Ui& ui)
	{
		auto& p = ui.painter();
		const auto& t = ui.theme();
		const float w = ui.width();
		float y = headerHeight + 20.0f;

		/* connect without saving */
		const float connectWidth = 104.0f;
		const SDL_FRect quick = { pad, y, w - 2.0f * pad - connectWidth - 10.0f, 38.0f };
		const Id quickId = makeId("quick");
		FieldOptions options;
		options.placeholder = "Quick connect: enter a PC name or IP address";
		options.leading = Icon::Monitor;
		ui.textField(quickId, quick, _quick, options);
		const bool submit =
		    (ui.focus() == quickId) && (ui.takeKey(SDLK_RETURN) || ui.takeKey(SDLK_KP_ENTER));
		if (ui.button(makeId("quick-connect"),
		              { quick.x + quick.w + 10.0f, y, connectWidth, quick.h }, "Connect",
		              ButtonStyle::Secondary, Icon::None, !trimmed(_quick).empty()) ||
		    submit)
			quickConnect();
		y += quick.h + 26.0f;

		const auto shown = filtered();
		p.text("Saved PCs", pad, y, TextStyle::Subtitle, t.text);
		if (!_store.list().empty())
		{
			const auto count = std::to_string(shown.size());
			const float cw = p.textWidth(count, TextStyle::Caption) + 14.0f;
			const float sx = pad + p.textWidth("Saved PCs", TextStyle::Subtitle) + 10.0f;
			const SDL_FRect pill = { sx, y + 2.0f, cw, 20.0f };
			p.fillRoundRect(pill, 10.0f, t.surface);
			p.textInRect(count, pill, TextStyle::Caption, t.textSecondary, Align::Center);
		}
		y += p.lineHeight(TextStyle::Subtitle) + 14.0f;

		const SDL_FRect view = { 0.0f, y, w, ui.height() - y };
		if (shown.empty())
		{
			drawEmpty(ui, view, !_store.list().empty());
			return;
		}

		const float avail = w - 2.0f * pad;
		const int columns =
		    std::max(static_cast<int>((avail + cardGap) / (cardMinWidth + cardGap)), 1);
		const float cardWidth =
		    (avail - static_cast<float>(columns - 1) * cardGap) / static_cast<float>(columns);
		const int rows = (static_cast<int>(shown.size()) + columns - 1) / columns;
		const float content =
		    static_cast<float>(rows) * (cardHeight + cardGap) + pad - cardGap + 8.0f;

		const float offset = ui.beginScroll(makeId("cards"), view, content);
		for (size_t n = 0; n < shown.size(); n++)
		{
			const int col = static_cast<int>(n) % columns;
			const int row = static_cast<int>(n) / columns;
			const SDL_FRect card = { pad + static_cast<float>(col) * (cardWidth + cardGap),
				                     y + 4.0f - offset +
				                         static_cast<float>(row) * (cardHeight + cardGap),
				                     cardWidth, cardHeight };
			/* what is scrolled out of sight is not drawn */
			if ((card.y + card.h < view.y - 20.0f) || (card.y > view.y + view.h + 20.0f))
				continue;
			drawCard(ui, card, shown.at(n));
			if (_page != Page::List)
				break;
		}
		ui.endScroll();
	}

	void Launcher::drawEdit(Ui& ui)
	{
		auto& p = ui.painter();
		const auto& t = ui.theme();
		const float w = ui.width();
		const float h = ui.height();
		const bool modal = !_confirmFile.empty();

		bool leave = ui.iconButton(makeId("back"), { pad - 6.0f, 16.0f, 36.0f, 36.0f },
		                           Icon::ArrowLeft, "Back");
		const std::string title =
		    _editDefaults ? "Default settings" : (_draftIsNew ? "Add PC" : "Edit PC");
		const float titleHeight = p.lineHeight(TextStyle::Title);
		p.text(title, pad + 40.0f, (headerHeight - titleHeight) / 2.0f, TextStyle::Title, t.text);
		if (!_editDefaults && !_draftIsNew)
		{
			const float tx = pad + 40.0f + p.textWidth(title, TextStyle::Title) + 12.0f;
			p.text(_draft.title(), tx, (headerHeight - p.lineHeight(TextStyle::Body)) / 2.0f + 2.0f,
			       TextStyle::Body, t.textSecondary, std::max(w - tx - pad, 40.0f));
		}

		const float column = std::min(formWidth, w - 2.0f * pad);
		const float x = (w - column) / 2.0f;

		/* the pages of the form */
		{
			static const std::array<const char*, TAB_COUNT> names = {
				"General", "Display", "Experience", "Local resources", "Advanced"
			};
			float tx = x - 12.0f;
			for (int i = 0; i < TAB_COUNT; i++)
			{
				const float tw =
				    p.textWidth(names.at(static_cast<size_t>(i)), TextStyle::BodyStrong) + 24.0f;
				const SDL_FRect r = { tx, headerHeight + 6.0f, tw, 34.0f };
				if (ui.button(makeId(static_cast<size_t>(i), makeId("tab")), r,
				              names.at(static_cast<size_t>(i)), ButtonStyle::Subtle))
					_tab = i;
				if (_tab == i)
					p.fillRoundRect(
					    { r.x + 12.0f, headerHeight + tabsHeight - 3.0f, tw - 24.0f, 3.0f }, 1.5f,
					    t.accent);
				tx += tw + 4.0f;
			}
			p.fillRect({ 0.0f, headerHeight + tabsHeight - 1.0f, w, 1.0f }, t.border);
		}

		const float top = headerHeight + tabsHeight;
		const SDL_FRect view = { 0.0f, top, w, h - top - footerHeight };
		const auto tab = static_cast<size_t>(std::clamp(_tab, 0, TAB_COUNT - 1));
		const float offset = ui.beginScroll(makeId(tab, makeId("form")), view, _tabHeight.at(tab));
		float y = view.y + pad - offset;
		const float start = y;

		const float labelHeight = p.lineHeight(TextStyle::Caption);
		const float comboWidth = std::min(column, 340.0f);
		const Id scope = makeId(tab, makeId("edit"));

		auto heading = [&](const char* text)
		{
			if (y > start)
				y += sectionGap - rowGap;
			p.text(text, x, y, TextStyle::Subtitle, t.text, column);
			y += p.lineHeight(TextStyle::Subtitle) + 14.0f;
		};
		auto hint = [&](const std::string& text, SDL_Color color)
		{
			y -= rowGap - 6.0f;
			y += p.textWrapped(text, { x, y, column, 0.0f }, TextStyle::Caption, color) + rowGap;
		};
		auto text = [&](const char* name, const char* label, std::string& value,
		                const char* placeholder = "")
		{
			y += field(ui, makeId(name, scope), { x, y, column, 0.0f }, label, value, placeholder) +
			     rowGap;
		};
		auto choice = [&](const char* name, const char* label,
		                  const std::vector<std::string>& labels, const std::vector<int>& values,
		                  int& value) -> bool
		{
			p.text(label, x, y, TextStyle::Caption, t.textSecondary, column);
			int index = 0;
			for (size_t i = 0; i < values.size(); i++)
			{
				if (values.at(i) == value)
					index = static_cast<int>(i);
			}
			const bool changed =
			    ui.combo(makeId(name, scope),
			             { x, y + labelHeight + labelGap, comboWidth, fieldHeight }, labels, index);
			if (changed && (index >= 0) && (static_cast<size_t>(index) < values.size()))
				value = values.at(static_cast<size_t>(index));
			y += labelHeight + labelGap + fieldHeight + rowGap;
			return changed;
		};
		auto check = [&](const char* name, const char* label, bool& value, bool enabled = true)
		{
			const SDL_FRect r = { x, y, column, checkHeight };
			if (enabled)
				ui.checkbox(makeId(name, scope), r, label, value);
			else
			{
				/* drawn, pale, and not to be changed */
				bool off = false;
				ui.setInert(true);
				ui.checkbox(makeId(name, scope), r, label, off);
				ui.setInert(modal);
				p.fillRect(r, withAlpha(t.window, 0xa0));
			}
			y += checkHeight;
		};
		auto device = [&](const char* name, const std::string& label, bool& value, bool built)
		{
			const auto shown = built ? label : label + " (not in this build)";
			check(name, shown.c_str(), value, built);
		};
		auto checksEnd = [&]() { y += rowGap - 4.0f; };

		switch (_tab)
		{
			case TAB_GENERAL:
			default:
			{
				if (_editDefaults)
				{
					heading("Defaults");
					y -= 8.0f;
					y += p.textWrapped("A new PC starts with these settings, and a quick "
					                   "connection is made with them. PCs that are saved "
					                   "already keep their own.",
					                   { x, y, column, 0.0f }, TextStyle::Body, t.textSecondary) +
					     rowGap;
					heading("Account");
				}
				else
				{
					heading("PC");
					y += field(ui, makeId("edit-host"), { x, y, column, 0.0f }, "PC name",
					           _draft.host,
					           "Host name or IP address, with :port when it is not 3389") +
					     rowGap;
					text("name", "Friendly name (optional)", _draft.name,
					     "How this PC is shown in the list");
					heading("Account");
				}
				const float half = (column - 12.0f) / 2.0f;
				field(ui, makeId("user", scope), { x, y, half, 0.0f }, "User name (optional)",
				      _draft.username);
				y += field(ui, makeId("domain", scope), { x + half + 12.0f, y, half, 0.0f },
				           "Domain (optional)", _draft.domain) +
				     rowGap;
				hint("You are asked for the password when you connect. It is not saved.",
				     t.textSecondary);
				break;
			}
			case TAB_DISPLAY:
			{
				heading("Size");
				std::vector<std::string> sizes = { "Full screen" };
				std::vector<int> sizeValues = { 0 };
				for (size_t i = 0; i < windowSizes.size(); i++)
				{
					sizes.push_back(sizeLabel(windowSizes.at(i).width, windowSizes.at(i).height));
					sizeValues.push_back(static_cast<int>(i) + 1);
				}
				const int custom = static_cast<int>(windowSizes.size()) + 1;
				sizes.emplace_back("Window, custom size");
				sizeValues.push_back(custom);
				choice("display", "Session size", sizes, sizeValues, _draftDisplay);
				if (_draftDisplay == custom)
				{
					const float half = std::min((column - 12.0f) / 2.0f, 164.0f);
					field(ui, makeId("width", scope), { x, y, half, 0.0f }, "Width", _draftWidth);
					y += field(ui, makeId("height", scope), { x + half + 12.0f, y, half, 0.0f },
					           "Height", _draftHeight) +
					     rowGap;
				}
				check("multimon",
				      (_draftDisplay == 0) ? "Use all my monitors"
				                           : "Use all my monitors (full screen only)",
				      _draft.multimon, _draftDisplay == 0);
				checksEnd();
				choice(
				    "resize", "When the size of the window changes",
				    { "Change the resolution of the remote PC", "Scale the picture", "Do nothing" },
				    { Connection::RESIZE_DYNAMIC, Connection::RESIZE_SMART,
				      Connection::RESIZE_NONE },
				    _draft.resize);

				heading("Quality");
				choice("depth", "Colors",
				       { "Highest quality (32 bit)", "True color (24 bit)", "High color (16 bit)",
				         "High color (15 bit)" },
				       { 32, 24, 16, 15 }, _draft.colorDepth);
				std::vector<std::string> scales = { "Automatic" };
				std::vector<int> scaleValues = { 0 };
				bool listed = (_draft.desktopScale == 0);
				for (const int percent : { 100, 125, 150, 175, 200, 250, 300, 400, 500 })
				{
					scales.push_back(std::to_string(percent) + " %");
					scaleValues.push_back(percent);
					listed = listed || (percent == _draft.desktopScale);
				}
				if (!listed)
				{
					scales.push_back(std::to_string(_draft.desktopScale) + " %");
					scaleValues.push_back(_draft.desktopScale);
				}
				choice("scale", "Scale of the remote desktop", scales, scaleValues,
				       _draft.desktopScale);
				choice("device-scale", "Scale of touch optimized apps",
				       { "Automatic", "100 %", "140 %", "180 %" }, { 0, 100, 140, 180 },
				       _draft.deviceScale);
				hint("Text and windows of the remote PC get larger with a higher scale. "
				     "Automatic follows the screen of this computer.",
				     t.textSecondary);
				break;
			}
			case TAB_EXPERIENCE:
			{
				heading("Connection");
				if (choice("network", "Connection speed",
				           { "Detect automatically", "LAN (10 Mbit/s or more)",
				             "WAN (10 Mbit/s or more, with delay)",
				             "High speed broadband (2 to 10 Mbit/s)",
				             "Low speed broadband (up to 2 Mbit/s)", "Satellite (with long delay)",
				             "Modem (56 kbit/s)" },
				           { Connection::NETWORK_AUTO, Connection::NETWORK_LAN,
				             Connection::NETWORK_WAN, Connection::NETWORK_BROADBAND_HIGH,
				             Connection::NETWORK_BROADBAND_LOW, Connection::NETWORK_SATELLITE,
				             Connection::NETWORK_MODEM },
				           _draft.network))
					_draft.applyNetworkPreset();
				hint("Choosing a speed sets the visual effects below to what suits it.",
				     t.textSecondary);

				heading("Visual effects");
				check("wallpaper", "Desktop background", _draft.wallpaper);
				check("fonts", "Font smoothing", _draft.fontSmoothing);
				check("composition", "Desktop composition", _draft.composition);
				check("drag", "Show window contents while dragging", _draft.windowDrag);
				check("anims", "Menu and window animation", _draft.menuAnims);
				check("themes", "Visual styles", _draft.themes);
				checksEnd();

				heading("Performance");
				std::vector<std::string> codecs = { "Automatic" };
				std::vector<int> codecValues = { Connection::GRAPHICS_AUTO };
#if defined(WITH_GFX_H264)
				codecs.emplace_back("H.264, full color (AVC444)");
				codecValues.push_back(Connection::GRAPHICS_AVC444);
				codecs.emplace_back("H.264 (AVC420)");
				codecValues.push_back(Connection::GRAPHICS_AVC420);
#endif
				codecs.emplace_back("RemoteFX progressive");
				codecValues.push_back(Connection::GRAPHICS_PROGRESSIVE);
				codecs.emplace_back("RemoteFX");
				codecValues.push_back(Connection::GRAPHICS_RFX);
				codecs.emplace_back("Classic bitmaps (no graphics pipeline)");
				codecValues.push_back(Connection::GRAPHICS_CLASSIC);
				choice("graphics", "Graphics", codecs, codecValues, _draft.graphics);
				if ((_draft.graphics == Connection::GRAPHICS_CLASSIC) &&
				    (_draft.network == Connection::NETWORK_AUTO))
					hint("Detecting the speed switches the graphics pipeline on. Choose a "
					     "connection speed above to go without it.",
					     t.warning);
				check("compression", "Compress the data of the connection", _draft.compression);
				check("reconnect", "Reconnect when the connection is lost", _draft.reconnect);
				checksEnd();
				break;
			}
			case TAB_RESOURCES:
			{
				heading("Sound");
				choice("audio", "Sound of the remote PC",
				       { "Play on this computer", "Play on the remote PC", "Do not play" },
				       { Connection::AUDIO_LOCAL, Connection::AUDIO_REMOTE, Connection::AUDIO_OFF },
				       _draft.audio);
				check("mic", "Microphone", _draft.microphone);
				checksEnd();

				heading("Devices");
				check("clipboard", "Clipboard", _draft.clipboard);
				/* what this build of the client can not redirect is shown, and not offered */
				device("printers", "Printers", _draft.printers, hasPrinters);
				device("smartcards", "Smart cards", _draft.smartcards, hasSmartcards);
				device("webauthn", "Security keys and passkeys (WebAuthn)", _draft.webauthn,
				       hasWebAuthn);
				device("cameras", "Cameras", _draft.cameras, hasCameras);
				device("ports", "Serial and parallel ports", _draft.ports, hasPorts);
				device("location", "Location", _draft.location, hasLocation);
				checksEnd();

				heading("Folders");
				std::vector<std::string> folders = { "Do not share", "My home folder",
					                                 "All drives of this computer", "A folder" };
				std::vector<int> folderValues = { Connection::FOLDERS_NONE,
					                              Connection::FOLDERS_HOME, Connection::FOLDERS_ALL,
					                              Connection::FOLDERS_PATH };
				if (_draft.folders == Connection::FOLDERS_LIST)
				{
					folders.emplace_back("The drives named in the file");
					folderValues.push_back(Connection::FOLDERS_LIST);
				}
				choice("folders", "Folders the remote PC can open", folders, folderValues,
				       _draft.folders);
				if (_draft.folders == Connection::FOLDERS_PATH)
					text("folder", "Folder", _draft.folderPath, "/home/me/Documents");

				heading("Keyboard");
				choice("keyboard", "Key combinations such as Alt+Tab",
				       /* "in full screen only", what a file from another client may say, is
				        * the same as "on the remote PC" to this client */
				       { "On the remote PC", "On this computer" },
				       { Connection::KEYBOARD_REMOTE, Connection::KEYBOARD_LOCAL },
				       _draft.keyboard);
				break;
			}
			case TAB_ADVANCED:
			{
				heading("Security");
				choice("certificate", "When the certificate of the PC can not be verified",
				       { "Ask me", "Trust it on first use", "Connect without asking",
				         "Do not connect" },
				       { Connection::CERTIFICATE_ASK, Connection::CERTIFICATE_TOFU,
				         Connection::CERTIFICATE_IGNORE, Connection::CERTIFICATE_DENY },
				       _draft.certificate);
				if (_draft.certificate == Connection::CERTIFICATE_TOFU)
					hint("The certificate the PC shows the first time is trusted without "
					     "asking. If the PC shows another one later, you are asked.",
					     t.textSecondary);
				if (_draft.certificate == Connection::CERTIFICATE_IGNORE)
					hint("The PC is not verified at all: somebody between you and the PC can "
					     "read along. Only for a network you trust.",
					     t.warning);
				choice("security", "Security protocol",
				       { "Negotiate (recommended)", "Network Level Authentication (NLA)", "TLS",
				         "RDP" },
				       { Connection::SECURITY_NEGOTIATE, Connection::SECURITY_NLA,
				         Connection::SECURITY_TLS, Connection::SECURITY_RDP },
				       _draft.security);
				check("admin", "Connect to the administrative session", _draft.admin);
				checksEnd();

				heading("Gateway");
				text("gateway", "Remote Desktop Gateway (optional)", _draft.gateway,
				     "Connect directly, without a gateway");
				y -= rowGap - 4.0f;
				check("gateway-account", "Use my account for the gateway as well",
				      _draft.gatewaySameAccount, !trimmed(_draft.gateway).empty());
				checksEnd();

				heading("Start a program");
				text("program", "Program to start instead of the desktop (optional)",
				     _draft.program);
				text("program-dir", "Start it in this folder (optional)", _draft.programDirectory);

				heading("More options");
				text("options", "Options of the command line", _draft.options,
				     "/kbd:layout:0x409 +multitouch /log-level:DEBUG");
				hint("Any option of sdl-freerdp that has no control here, separated by blanks. "
				     "They are added when the session is started from this window.",
				     t.textSecondary);
				break;
			}
		}

		/* the height the page has is known when it is drawn: the next frame scrolls by it */
		const float used = (y - start) + 2.0f * pad;
		if (std::fabs(used - _tabHeight.at(tab)) > 0.5f)
		{
			_tabHeight.at(tab) = used;
			ui.animate();
		}
		ui.endScroll();

		/* the bar with the answers stays where it is */
		const float fy = h - footerHeight;
		p.fillRect({ 0.0f, fy, w, 1.0f }, t.border);
		const float by = fy + (footerHeight - 36.0f) / 2.0f;
		const bool complete = _editDefaults || !trimmed(_draft.host).empty();
		const float saveWidth = 104.0f;
		if (ui.button(makeId("cancel"),
		              { w - pad - 2.0f * saveWidth - 10.0f, by, saveWidth, 36.0f }, "Cancel"))
			leave = true;
		bool wantSave =
		    ui.button(makeId("save"), { w - pad - saveWidth, by, saveWidth, 36.0f },
		              _draftIsNew ? "Add" : "Save", ButtonStyle::Primary, Icon::None, complete);
		if (!_error.empty())
		{
			p.icon(Icon::Error, { pad, by, 16.0f, 36.0f }, t.danger);
			p.textInRect(_error,
			             { pad + 24.0f, by, w - 2.0f * pad - 2.0f * saveWidth - 60.0f, 36.0f },
			             TextStyle::Body, t.danger);
		}

		if (!modal && !ui.popupOpen())
		{
			if (ui.takeKey(SDLK_ESCAPE))
				leave = true;
			if (complete && (ui.takeKey(SDLK_RETURN) || ui.takeKey(SDLK_KP_ENTER)))
				wantSave = true;
		}

		if (wantSave)
			save();
		else if (leave)
			_page = Page::List;
	}

	void Launcher::drawConfirm(Ui& ui)
	{
		auto& p = ui.painter();
		const auto& t = ui.theme();
		p.fillRect({ 0.0f, 0.0f, ui.width(), ui.height() },
		           { 0, 0, 0, static_cast<Uint8>(t.dark ? 0x99 : 0x59) });

		const std::string heading = "Delete \xe2\x80\x9c" + _confirmTitle + "\xe2\x80\x9d?";
		const std::string message = "The saved connection is removed from this computer. "
		                            "Nothing changes on the PC it connects to.";
		const float width = std::min(420.0f, ui.width() - 2.0f * pad);
		const float inner = width - 2.0f * pad;
		const float height = pad + dialogHeaderHeight(ui, heading, message, inner) + 24.0f +
		                     dialogButtonHeight + pad;
		const SDL_FRect sheet = { (ui.width() - width) / 2.0f, (ui.height() - height) / 2.0f, width,
			                      height };
		p.shadow(sheet, 12.0f, 24.0f, 8.0f, t.shadow);
		p.fillRoundRect(sheet, 12.0f, t.dark ? t.surface : t.window);
		p.strokeRoundRect(sheet, 12.0f, 1.0f, t.border);

		float y = sheet.y + pad;
		y +=
		    dialogHeader(ui, sheet.x + pad, y, inner, Icon::Trash, Tone::Danger, heading, message) +
		    24.0f;
		const std::vector<DialogButton> buttons = { { 0, "Cancel", ButtonStyle::Secondary },
			                                        { 1, "Delete", ButtonStyle::Danger } };
		auto pressed = dialogButtons(ui, sheet.x + pad, y, inner, buttons);
		if (!pressed && ui.takeKey(SDLK_ESCAPE))
			pressed = 0;
		if (!pressed)
			return;

		if (*pressed == 1)
		{
			for (const auto& c : _store.list())
			{
				if (c.file == _confirmFile)
				{
					if (_store.remove(c))
						notice("PC deleted");
					else
						notice("Could not delete the saved connection");
					break;
				}
			}
		}
		_confirmFile.clear();
		_confirmTitle.clear();
	}

	void Launcher::drawNotice(Ui& ui)
	{
		if (_notice.empty())
			return;
		/* the clock of the frame may be behind a notice given while it was drawn */
		const Uint64 now = std::max<Uint64>(ui.now(), _noticeSince);
		const Uint64 age = now - _noticeSince;
		if (age >= noticeMs)
		{
			_notice.clear();
			return;
		}
		ui.wake(static_cast<int>(noticeMs - age));

		auto& p = ui.painter();
		const auto& t = ui.theme();
		const float w =
		    std::min(p.textWidth(_notice, TextStyle::Body) + 36.0f, ui.width() - 2.0f * pad);
		const SDL_FRect box = { (ui.width() - w) / 2.0f, ui.height() - 40.0f - 22.0f, w, 40.0f };
		const SDL_Color fill =
		    t.dark ? SDL_Color{ 0x48, 0x48, 0x4d, 0xff } : SDL_Color{ 0x2b, 0x2b, 0x30, 0xff };
		p.shadow(box, 20.0f, 16.0f, 4.0f, t.shadow);
		p.fillRoundRect(box, 20.0f, fill);
		p.textInRect(_notice, { box.x + 18.0f, box.y, box.w - 36.0f, box.h }, TextStyle::Body,
		             { 0xff, 0xff, 0xff, 0xff }, Align::Center);
	}

	void Launcher::draw(Ui& ui)
	{
		const bool modal = !_confirmFile.empty();
		ui.setInert(modal);
		if (_page == Page::List)
		{
			drawHeader(ui);
			if (_page == Page::List)
				drawList(ui);
		}
		else
			drawEdit(ui);
		ui.setInert(false);

		if (modal)
			drawConfirm(ui);
		drawNotice(ui);
	}

	int Launcher::run()
	{
		_store.load();
		_window = std::make_unique<Window>("FreeRDP", 1000.0f, 680.0f, SDL_WINDOW_RESIZABLE,
		                                   Window::Kind::Main);
		if (!_window->valid())
			return -1;
		_window->setMinimumSize(720.0f, 520.0f);
		_window->show();

		bool dirty = true;
		while (!_quit)
		{
			if (dirty)
				_window->frame([this](Ui& ui) { draw(ui); });

			const bool timed = _window->ui().timeout() >= 0;
			SDL_Event ev = {};
			if (_window->wait(ev, 500))
			{
				do
				{
					const bool mine = _window->dispatch(ev);
					switch (ev.type)
					{
						case SDL_EVENT_QUIT:
						case SDL_EVENT_TERMINATING:
							_quit = true;
							break;
						case SDL_EVENT_WINDOW_CLOSE_REQUESTED:
							if (mine)
								_quit = true;
							break;
						case SDL_EVENT_WINDOW_FOCUS_GAINED:
							/* files may have been put into the directory meanwhile */
							if (mine && (_page == Page::List))
								_store.load();
							break;
						default:
							break;
					}
				} while (SDL_PollEvent(&ev));
				dirty = true;
			}
			else
				dirty = timed;

			if (reap())
				dirty = true;

			std::string picked;
			{
				std::scoped_lock lock(_pickedMutex);
				picked.swap(_picked);
			}
			if (!picked.empty())
			{
				/* a file from elsewhere is started like a saved one: with what it says
				 * about the connection type and the visual effects as options */
				std::vector<std::string> args = { picked };
				Connection opened;
				if (ConnectionStore::read(picked, opened))
				{
					for (const auto& option : launchOptions(opened))
						args.push_back(option);
				}
				std::ignore = start(args, picked);
				dirty = true;
			}
		}
		return 0;
	}

	int run(const char* program)
	{
		SDL_SetAppMetadata("FreeRDP", nullptr, "com.freerdp.client.sdl3");
		/* A click on a button counts, also when it is the click that brings the window to
		 * the front. */
		SDL_SetHint(SDL_HINT_MOUSE_FOCUS_CLICKTHROUGH, "1");
		if (!SDL_Init(SDL_INIT_VIDEO | SDL_INIT_EVENTS))
		{
			SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "SDL_Init failed: %s", SDL_GetError());
			return -1;
		}
		if (!TTF_Init())
		{
			SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "TTF_Init failed: %s", SDL_GetError());
			SDL_Quit();
			return -1;
		}
		setThemeMode(themeModeFromString(SdlPref::instance()->get_string("SDL_Theme", "system")));

		int rc = -1;
		{
			Launcher launcher(program ? program : "sdl-freerdp");
			rc = launcher.run();
		}
		TTF_Quit();
		SDL_Quit();
		return rc;
	}
} // namespace sdl::launcher
