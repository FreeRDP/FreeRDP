/**
 * FreeRDP: A Remote Desktop Protocol Implementation
 * SDL Client connection manager: the saved connections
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
#include <cstdlib>
#include <fstream>
#include <memory>
#include <sstream>
#include <string_view>
#include <tuple>

#include <SDL3/SDL.h>

#include <freerdp/utils/helpers.h>

#include <filesystem.hpp>

#include "sdl_connection_store.hpp"

namespace sdl::launcher
{
	namespace
	{
		const char* extension = ".rdp";
		/* not a line of a .rdp file: clients that do not know it skip it */
		const char* optionsKey = "freerdp options";
		const char* defaultsName = ".defaults.rdp";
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

	/* Windows writes .rdp files as UTF-16 with a byte order mark */
	static std::string toUtf8(const std::string& raw)
	{
		if ((raw.size() >= 2) && (static_cast<unsigned char>(raw.at(0)) == 0xFF) &&
		    (static_cast<unsigned char>(raw.at(1)) == 0xFE))
		{
			char* text = SDL_iconv_string("UTF-8", "UTF-16LE", raw.data() + 2, raw.size() - 2);
			if (!text)
				return {};
			std::string out(text);
			SDL_free(text);
			return out;
		}
		if ((raw.size() >= 3) && (static_cast<unsigned char>(raw.at(0)) == 0xEF) &&
		    (static_cast<unsigned char>(raw.at(1)) == 0xBB) &&
		    (static_cast<unsigned char>(raw.at(2)) == 0xBF))
			return raw.substr(3);
		return raw;
	}

	static RdpLine* find(std::vector<RdpLine>& lines, const char* name)
	{
		for (auto& line : lines)
		{
			if (lower(line.name) == name)
				return &line;
		}
		return nullptr;
	}

	static std::string getString(std::vector<RdpLine>& lines, const char* name)
	{
		const auto line = find(lines, name);
		return line ? line->value : std::string{};
	}

	static int getInt(std::vector<RdpLine>& lines, const char* name, int fallback)
	{
		const auto line = find(lines, name);
		if (!line || line->value.empty())
			return fallback;
		char* end = nullptr;
		const auto value = std::strtol(line->value.c_str(), &end, 10);
		if (!end || (*end != '\0'))
			return fallback;
		return static_cast<int>(value);
	}

	static void erase(std::vector<RdpLine>& lines, const char* name)
	{
		lines.erase(std::remove_if(lines.begin(), lines.end(), [name](const RdpLine& line)
		                           { return lower(line.name) == name; }),
		            lines.end());
	}

	static void setString(std::vector<RdpLine>& lines, const char* name, const std::string& value)
	{
		if (auto line = find(lines, name))
		{
			line->type = 's';
			line->value = value;
		}
		else
			lines.push_back({ name, 's', value });
	}

	/* an empty text is not written: a client reads "not set" from a missing line */
	static void setOptional(std::vector<RdpLine>& lines, const char* name, const std::string& value)
	{
		if (value.empty())
			erase(lines, name);
		else
			setString(lines, name, value);
	}

	static void setInt(std::vector<RdpLine>& lines, const char* name, int value)
	{
		if (auto line = find(lines, name))
		{
			line->type = 'i';
			line->value = std::to_string(value);
		}
		else
			lines.push_back({ name, 'i', std::to_string(value) });
	}

	/* A name is a file name: nothing a file system refuses, no path, not hidden */
	static std::string fileName(const std::string& name)
	{
		std::string out;
		for (const char c : name)
		{
			const auto u = static_cast<unsigned char>(c);
			if ((u < 0x20) || (c == '/') || (c == '\\') || (c == ':') || (c == '*') || (c == '?') ||
			    (c == '"') || (c == '<') || (c == '>') || (c == '|'))
				out += '_';
			else
				out += c;
		}
		out = trimmed(out);
		while (!out.empty() && (out.front() == '.'))
			out.erase(out.begin());
		while (!out.empty() && ((out.back() == '.') || (out.back() == ' ')))
			out.pop_back();
		if (out.size() > 120)
		{
			out.resize(120);
			/* not in the middle of a character */
			while (!out.empty() && ((static_cast<unsigned char>(out.back()) & 0x80) != 0))
				out.pop_back();
		}
		return out.empty() ? "connection" : out;
	}

	/* The name of a connection is the name of its file. A file that is named after the
	 * PC it connects to has no name of its own: the address is shown as it is. */
	static std::string nameOf(const std::string& file, const std::string& host)
	{
		auto name = fs::path(file).stem().string();
		if (name == fileName(host))
			name.clear();
		return name;
	}

	static bool startsWith(const std::string& text, std::string_view start)
	{
		return std::string_view(text).substr(0, start.size()) == start;
	}

	/* "/cert:tofu" and "+cert" are the option "cert" */
	static std::string optionName(const std::string& option)
	{
		if (option.empty())
			return {};
		const auto end = option.find(':');
		return lower(option.substr(1, (end == std::string::npos) ? end : end - 1));
	}

	/* The name a folder has on the remote PC: the last part of its path */
	static std::string driveName(const std::string& path)
	{
		std::string name;
		for (const char c : fs::path(path).filename().string())
		{
			if (std::isalnum(static_cast<unsigned char>(c)) || (c == '_') || (c == '-'))
				name += c;
		}
		return name.empty() ? "folder" : name;
	}

	std::string Connection::title() const
	{
		return name.empty() ? host : name;
	}

	std::vector<RdpLine> parseRdp(const std::string& text)
	{
		std::vector<RdpLine> lines;
		std::istringstream in(text);
		std::string raw;
		while (std::getline(in, raw))
		{
			while (!raw.empty() && ((raw.back() == '\r') || (raw.back() == '\n')))
				raw.pop_back();
			const auto first = raw.find(':');
			if ((first == std::string::npos) || (first == 0))
				continue;
			/* name:type:value, the value may hold colons of its own */
			if ((first + 2 >= raw.size()) || (raw.at(first + 2) != ':'))
				continue;
			RdpLine line;
			line.name = trimmed(raw.substr(0, first));
			line.type =
			    static_cast<char>(std::tolower(static_cast<unsigned char>(raw.at(first + 1))));
			line.value = raw.substr(first + 3);
			if (line.name.empty())
				continue;
			lines.push_back(line);
		}
		return lines;
	}

	std::string writeRdp(const std::vector<RdpLine>& lines)
	{
		std::string out;
		for (const auto& line : lines)
		{
			out += line.name;
			out += ':';
			out += line.type;
			out += ':';
			out += line.value;
			out += "\r\n";
		}
		return out;
	}

	void Connection::applyNetworkPreset()
	{
		/* what the client itself takes for a connection type when a file leaves it open */
		const bool fast = (network >= NETWORK_WAN);
		wallpaper = fast;
		fontSmoothing = fast;
		windowDrag = fast;
		menuAnims = fast;
		composition = (network >= NETWORK_SATELLITE);
		themes = (network != NETWORK_MODEM);
	}

	std::vector<std::string> splitOptions(const std::string& text)
	{
		std::vector<std::string> out;
		std::string cur;
		bool open = false;
		bool quoted = false;
		for (size_t i = 0; i < text.size(); i++)
		{
			const char c = text.at(i);
			if (quoted)
			{
				if ((c == '\\') && (i + 1 < text.size()) && (text.at(i + 1) == '"'))
					cur += text.at(++i);
				else if (c == '"')
					quoted = false;
				else
					cur += c;
			}
			else if (c == '"')
			{
				quoted = true;
				open = true;
			}
			else if ((c == ' ') || (c == '\t') || (c == '\r') || (c == '\n'))
			{
				if (open)
					out.push_back(cur);
				cur.clear();
				open = false;
			}
			else
			{
				cur += c;
				open = true;
			}
		}
		if (open)
			out.push_back(cur);
		return out;
	}

	std::string joinOptions(const std::vector<std::string>& options)
	{
		std::string out;
		for (const auto& option : options)
		{
			if (!out.empty())
				out += ' ';
			if (!option.empty() && (option.find_first_of(" \t\"") == std::string::npos))
			{
				out += option;
				continue;
			}
			out += '"';
			for (const char c : option)
			{
				if (c == '"')
					out += '\\';
				out += c;
			}
			out += '"';
		}
		return out;
	}

	std::vector<std::string> launchOptions(const Connection& c)
	{
		std::vector<std::string> saved;
		for (const auto& line : c.lines)
		{
			if (lower(line.name) == optionsKey)
				saved = splitOptions(line.value);
		}

		/* an option that is typed in is not given a second time */
		auto typed = [&saved](const std::string& name)
		{
			return std::any_of(saved.begin(), saved.end(), [&name](const std::string& option)
			                   { return optionName(option) == name; });
		};

		/* The client sets the connection type, and with it the visual effects, after it read
		 * the file: without the option it is "detect" with all effects, whatever the file says.
		 * So the file is not enough for these. */
		/* satellite has no name there, but its number is taken */
		static const std::array<const char*, 8> networks = {
			"auto", "modem", "broadband-low", "3", "broadband-high", "wan", "lan", "auto"
		};
		std::vector<std::string> options;
		auto add = [&](const std::string& name, const std::string& option)
		{
			if (!typed(name))
				options.push_back(option);
		};
		auto toggle = [&](const char* name, bool on)
		{ add(name, std::string(on ? "+" : "-") + name); };

		add("network", std::string("/network:") +
		                   networks.at(static_cast<size_t>(std::clamp(c.network, 0, 7))));
		toggle("wallpaper", c.wallpaper);
		toggle("fonts", c.fontSmoothing);
		toggle("aero", c.composition);
		toggle("window-drag", c.windowDrag);
		toggle("menu-anims", c.menuAnims);
		toggle("themes", c.themes);
		/* A scale that is only in the file is replaced by the one of the monitor when the
		 * session covers it. As an option it is kept. */
		if (c.desktopScale > 0)
			add("scale-desktop", "/scale-desktop:" + std::to_string(c.desktopScale));

		for (const auto& option : saved)
			options.push_back(option);
		return options;
	}

	void fromLines(Connection& c)
	{
		auto& l = c.lines;
		c.host = trimmed(getString(l, "full address"));
		c.username = getString(l, "username");
		c.domain = getString(l, "domain");

		/* 1 is a window, 2 is the whole screen, and so is a file that does not say */
		c.fullscreen = getInt(l, "screen mode id", 2) != 1;
		c.width = getInt(l, "desktopwidth", c.width);
		c.height = getInt(l, "desktopheight", c.height);
		c.multimon = getInt(l, "use multimon", 0) != 0;
		const bool smart = getInt(l, "smart sizing", 0) != 0;
		const bool dynamic = getInt(l, "dynamic resolution", smart ? 0 : 1) != 0;
		c.resize = dynamic ? Connection::RESIZE_DYNAMIC
		                   : (smart ? Connection::RESIZE_SMART : Connection::RESIZE_NONE);
		c.colorDepth = getInt(l, "session bpp", 32);
		if ((c.colorDepth != 15) && (c.colorDepth != 16) && (c.colorDepth != 24))
			c.colorDepth = 32;
		c.desktopScale = getInt(l, "desktopscalefactor", 0);
		if ((c.desktopScale < 100) || (c.desktopScale > 500))
			c.desktopScale = 0;

		/* the visual effects are those of the connection type, unless the file names them */
		c.network = getInt(l, "connection type", Connection::NETWORK_AUTO);
		if ((c.network < Connection::NETWORK_MODEM) || (c.network > Connection::NETWORK_AUTO))
			c.network = Connection::NETWORK_AUTO;
		c.applyNetworkPreset();
		c.wallpaper = getInt(l, "disable wallpaper", c.wallpaper ? 0 : 1) == 0;
		c.fontSmoothing = getInt(l, "allow font smoothing", c.fontSmoothing ? 1 : 0) != 0;
		c.composition = getInt(l, "allow desktop composition", c.composition ? 1 : 0) != 0;
		c.windowDrag = getInt(l, "disable full window drag", c.windowDrag ? 0 : 1) == 0;
		c.menuAnims = getInt(l, "disable menu anims", c.menuAnims ? 0 : 1) == 0;
		c.themes = getInt(l, "disable themes", c.themes ? 0 : 1) == 0;
		c.compression = getInt(l, "compression", 1) != 0;
		c.reconnect = getInt(l, "autoreconnection enabled", 1) != 0;

		c.audio = std::clamp(getInt(l, "audiomode", Connection::AUDIO_LOCAL), 0, 2);
		c.microphone = getInt(l, "audiocapturemode", 0) != 0;
		c.clipboard = getInt(l, "redirectclipboard", 1) != 0;
		const auto drives = trimmed(getString(l, "drivestoredirect"));
		c.folders = Connection::FOLDERS_NONE;
		c.folderPath.clear();
		if ((drives == "*") || (drives.empty() && (getInt(l, "redirectdrives", 0) != 0)))
			c.folders = Connection::FOLDERS_ALL;
		else if (!drives.empty())
			c.folders = Connection::FOLDERS_LIST;
		c.printers = getInt(l, "redirectprinters", 0) != 0;
		c.smartcards = getInt(l, "redirectsmartcards", 0) != 0;
		c.ports = getInt(l, "redirectcomports", 0) != 0;
		c.cameras = !trimmed(getString(l, "camerastoredirect")).empty();
		c.webauthn = getInt(l, "redirectwebauthn", 0) != 0;
		c.location = getInt(l, "redirectlocation", 0) != 0;
		c.keyboard = std::clamp(getInt(l, "keyboardhook", Connection::KEYBOARD_FULLSCREEN), 0, 2);

		c.admin = (getInt(l, "administrative session", 0) != 0) ||
		          (getInt(l, "connect to console", 0) != 0);
		c.gateway = trimmed(getString(l, "gatewayhostname"));
		/* a gateway that is named and switched off is no gateway */
		const int usage = getInt(l, "gatewayusagemethod", c.gateway.empty() ? 0 : 1);
		if ((usage == 0) || (usage == 4))
			c.gateway.clear();
		c.gatewaySameAccount = getInt(l, "promptcredentialonce", 1) != 0;
		c.program = getString(l, "alternate shell");
		c.programDirectory = getString(l, "shell working directory");

		/* The options for the command line: those this client has a control for are taken
		 * out, the last one of a kind counts as it does on the command line. */
		c.certificate = Connection::CERTIFICATE_ASK;
		c.security = Connection::SECURITY_NEGOTIATE;
		c.graphics = Connection::GRAPHICS_AUTO;
		c.deviceScale = 0;
		std::vector<std::string> rest;
		for (const auto& option : splitOptions(getString(l, optionsKey)))
		{
			const auto o = lower(option);
			const auto comma = option.find(',');
			if (o == "/cert:tofu")
				c.certificate = Connection::CERTIFICATE_TOFU;
			else if (o == "/cert:ignore")
				c.certificate = Connection::CERTIFICATE_IGNORE;
			else if (o == "/cert:deny")
				c.certificate = Connection::CERTIFICATE_DENY;
			else if (o == "/sec:nla")
				c.security = Connection::SECURITY_NLA;
			else if (o == "/sec:tls")
				c.security = Connection::SECURITY_TLS;
			else if (o == "/sec:rdp")
				c.security = Connection::SECURITY_RDP;
			else if (o == "/gfx:avc444")
				c.graphics = Connection::GRAPHICS_AVC444;
			else if (o == "/gfx:avc420")
				c.graphics = Connection::GRAPHICS_AVC420;
			else if (o == "/gfx:progressive")
				c.graphics = Connection::GRAPHICS_PROGRESSIVE;
			else if (o == "/gfx:rfx")
				c.graphics = Connection::GRAPHICS_RFX;
			else if ((o == "/bpp:32") || (o == "/bpp:24") || (o == "/bpp:16") || (o == "/bpp:15"))
			{
				/* the colors as an option: the client then leaves the graphics pipeline off */
				c.graphics = Connection::GRAPHICS_CLASSIC;
				c.colorDepth = static_cast<int>(std::strtol(o.c_str() + 5, nullptr, 10));
			}
			else if ((o == "/scale-device:100") || (o == "/scale-device:140") ||
			         (o == "/scale-device:180"))
				c.deviceScale = static_cast<int>(std::strtol(o.c_str() + 14, nullptr, 10));
			else if ((o == "+home-drive") && (c.folders == Connection::FOLDERS_NONE))
				c.folders = Connection::FOLDERS_HOME;
			else if (startsWith(o, "/drive:") && (c.folders == Connection::FOLDERS_NONE) &&
			         (comma != std::string::npos))
			{
				c.folders = Connection::FOLDERS_PATH;
				c.folderPath = option.substr(comma + 1);
			}
			else
				rest.push_back(option);
		}
		c.options = joinOptions(rest);
	}

	void toLines(Connection& c)
	{
		auto& l = c.lines;
		/* the defaults are a connection to no PC */
		setOptional(l, "full address", trimmed(c.host));
		setOptional(l, "username", trimmed(c.username));
		setOptional(l, "domain", trimmed(c.domain));

		setInt(l, "screen mode id", c.fullscreen ? 2 : 1);
		setInt(l, "desktopwidth", c.width);
		setInt(l, "desktopheight", c.height);
		setInt(l, "use multimon", c.multimon ? 1 : 0);
		setInt(l, "dynamic resolution", (c.resize == Connection::RESIZE_DYNAMIC) ? 1 : 0);
		setInt(l, "smart sizing", (c.resize == Connection::RESIZE_SMART) ? 1 : 0);
		setInt(l, "session bpp", c.colorDepth);
		if (c.desktopScale > 0)
			setInt(l, "desktopscalefactor", c.desktopScale);
		else
			erase(l, "desktopscalefactor");

		const bool detect = (c.network == Connection::NETWORK_AUTO);
		setInt(l, "connection type", c.network);
		setInt(l, "networkautodetect", detect ? 1 : 0);
		setInt(l, "bandwidthautodetect", detect ? 1 : 0);
		setInt(l, "disable wallpaper", c.wallpaper ? 0 : 1);
		setInt(l, "allow font smoothing", c.fontSmoothing ? 1 : 0);
		setInt(l, "allow desktop composition", c.composition ? 1 : 0);
		setInt(l, "disable full window drag", c.windowDrag ? 0 : 1);
		setInt(l, "disable menu anims", c.menuAnims ? 0 : 1);
		setInt(l, "disable themes", c.themes ? 0 : 1);
		setInt(l, "compression", c.compression ? 1 : 0);
		setInt(l, "autoreconnection enabled", c.reconnect ? 1 : 0);

		setInt(l, "audiomode", c.audio);
		setInt(l, "audiocapturemode", c.microphone ? 1 : 0);
		setInt(l, "redirectclipboard", c.clipboard ? 1 : 0);
		/* the list of drives a file came with is kept as long as it is the choice */
		if (c.folders == Connection::FOLDERS_ALL)
			setString(l, "drivestoredirect", "*");
		else if (c.folders != Connection::FOLDERS_LIST)
			erase(l, "drivestoredirect");
		if (c.folders != Connection::FOLDERS_LIST)
			erase(l, "redirectdrives");
		setInt(l, "redirectprinters", c.printers ? 1 : 0);
		setInt(l, "redirectsmartcards", c.smartcards ? 1 : 0);
		setInt(l, "redirectcomports", c.ports ? 1 : 0);
		if (!c.cameras)
			erase(l, "camerastoredirect");
		else if (trimmed(getString(l, "camerastoredirect")).empty())
			setString(l, "camerastoredirect", "*");
		setInt(l, "redirectwebauthn", c.webauthn ? 1 : 0);
		setInt(l, "redirectlocation", c.location ? 1 : 0);
		setInt(l, "keyboardhook", c.keyboard);

		setInt(l, "administrative session", c.admin ? 1 : 0);
		erase(l, "connect to console");
		const auto gateway = trimmed(c.gateway);
		if (gateway.empty())
		{
			erase(l, "gatewayhostname");
			erase(l, "gatewayusagemethod");
			erase(l, "gatewayprofileusagemethod");
			erase(l, "promptcredentialonce");
		}
		else
		{
			setString(l, "gatewayhostname", gateway);
			/* use the gateway always, and the one named here */
			setInt(l, "gatewayusagemethod", 1);
			setInt(l, "gatewayprofileusagemethod", 1);
			setInt(l, "promptcredentialonce", c.gatewaySameAccount ? 1 : 0);
		}
		setOptional(l, "alternate shell", trimmed(c.program));
		setOptional(l, "shell working directory", trimmed(c.programDirectory));

		std::vector<std::string> options;
		switch (c.certificate)
		{
			case Connection::CERTIFICATE_TOFU:
				options.emplace_back("/cert:tofu");
				break;
			case Connection::CERTIFICATE_IGNORE:
				options.emplace_back("/cert:ignore");
				break;
			case Connection::CERTIFICATE_DENY:
				options.emplace_back("/cert:deny");
				break;
			default:
				break;
		}
		switch (c.security)
		{
			case Connection::SECURITY_NLA:
				options.emplace_back("/sec:nla");
				break;
			case Connection::SECURITY_TLS:
				options.emplace_back("/sec:tls");
				break;
			case Connection::SECURITY_RDP:
				options.emplace_back("/sec:rdp");
				break;
			default:
				break;
		}
		switch (c.graphics)
		{
			case Connection::GRAPHICS_AVC444:
				options.emplace_back("/gfx:AVC444");
				break;
			case Connection::GRAPHICS_AVC420:
				options.emplace_back("/gfx:AVC420");
				break;
			case Connection::GRAPHICS_PROGRESSIVE:
				options.emplace_back("/gfx:progressive");
				break;
			case Connection::GRAPHICS_RFX:
				options.emplace_back("/gfx:RFX");
				break;
			case Connection::GRAPHICS_CLASSIC:
				options.push_back("/bpp:" + std::to_string(c.colorDepth));
				break;
			default:
				break;
		}
		if ((c.deviceScale == 100) || (c.deviceScale == 140) || (c.deviceScale == 180))
			options.push_back("/scale-device:" + std::to_string(c.deviceScale));
		const auto folder = trimmed(c.folderPath);
		if (c.folders == Connection::FOLDERS_HOME)
			options.emplace_back("+home-drive");
		else if ((c.folders == Connection::FOLDERS_PATH) && !folder.empty())
			options.push_back("/drive:" + driveName(folder) + "," + folder);
		for (const auto& option : splitOptions(c.options))
			options.push_back(option);
		setOptional(l, optionsKey, joinOptions(options));
	}

	ConnectionStore::ConnectionStore(std::string directory) : _directory(std::move(directory))
	{
		if (_directory.empty())
		{
			std::unique_ptr<char, decltype(&free)> path(
			    freerdp_GetConfigFilePath(FALSE, "connections"), free);
			if (path)
				_directory = path.get();
		}
	}

	const std::string& ConnectionStore::directory() const
	{
		return _directory;
	}

	const std::vector<Connection>& ConnectionStore::list() const
	{
		return _list;
	}

	bool ConnectionStore::read(const std::string& file, Connection& connection)
	{
		std::ifstream in(file, std::ios::binary);
		if (!in)
			return false;
		std::stringstream buffer;
		buffer << in.rdbuf();

		connection = {};
		connection.file = file;
		connection.lines = parseRdp(toUtf8(buffer.str()));
		fromLines(connection);
		connection.name = nameOf(file, connection.host);
		return true;
	}

	void ConnectionStore::load()
	{
		_list.clear();
		if (_directory.empty())
			return;

		std::error_code ec;
		for (const auto& entry : fs::directory_iterator(_directory, ec))
		{
			if (!entry.is_regular_file(ec))
				continue;
			if (lower(entry.path().extension().string()) != extension)
				continue;
			/* not a connection: the defaults */
			if (startsWith(entry.path().filename().string(), "."))
				continue;
			Connection c;
			if (read(entry.path().string(), c))
				_list.push_back(std::move(c));
		}
		std::sort(_list.begin(), _list.end(), [](const Connection& a, const Connection& b)
		          { return lower(a.title()) < lower(b.title()); });
	}

	std::string ConnectionStore::freeFile(const std::string& name, const std::string& keep) const
	{
		const auto base = fileName(name);
		for (int n = 1; n < 1000; n++)
		{
			auto candidate = base;
			if (n > 1)
				candidate += " (" + std::to_string(n) + ")";
			const auto path = (fs::path(_directory) / (candidate + extension)).string();
			std::error_code ec;
			if ((path == keep) || !fs::exists(path, ec))
				return path;
		}
		return {};
	}

	bool ConnectionStore::save(Connection& connection, std::string& error)
	{
		if (_directory.empty())
		{
			error = "There is no place to save connections.";
			return false;
		}
		if (trimmed(connection.host).empty())
		{
			error = "Enter the name or address of the PC.";
			return false;
		}

		std::error_code ec;
		fs::create_directories(_directory, ec);
		if (ec)
		{
			error = "Could not create " + _directory + ": " + ec.message();
			return false;
		}

		connection.name = trimmed(connection.name);
		const auto target = freeFile(connection.title(), connection.file);
		if (target.empty())
		{
			error = "Could not find a free file name for this connection.";
			return false;
		}

		toLines(connection);
		if (!write(target, connection, error))
			return false;

		/* the name changed: the old file is the same connection under its old name */
		if (!connection.file.empty() && (connection.file != target))
			std::ignore = fs::remove(connection.file, ec);
		connection.file = target;
		/* the file may have got a number to tell it from another one of the same name */
		connection.name = nameOf(target, trimmed(connection.host));
		load();
		return true;
	}

	bool ConnectionStore::write(const std::string& file, const Connection& connection,
	                            std::string& error)
	{
		{
			std::ofstream out(file, std::ios::binary | std::ios::trunc);
			if (!out)
			{
				error = "Could not write " + file;
				return false;
			}
			out << writeRdp(connection.lines);
			if (!out.good())
			{
				error = "Could not write " + file;
				return false;
			}
		}
		/* the account may be in there: nobody else has to read it */
		std::error_code ec;
		fs::permissions(file, fs::perms::owner_read | fs::perms::owner_write,
		                fs::perm_options::replace, ec);
		return true;
	}

	std::string ConnectionStore::defaultsPath() const
	{
		if (_directory.empty())
			return {};
		return (fs::path(_directory) / defaultsName).string();
	}

	Connection ConnectionStore::defaults() const
	{
		Connection connection;
		const auto path = defaultsPath();
		Connection saved;
		if (!path.empty() && read(path, saved))
		{
			connection = saved;
			connection.file.clear();
			connection.name.clear();
			connection.host.clear();
		}
		return connection;
	}

	bool ConnectionStore::saveDefaults(Connection& connection, std::string& error)
	{
		const auto path = defaultsPath();
		if (path.empty())
		{
			error = "There is no place to save the defaults.";
			return false;
		}
		std::error_code ec;
		fs::create_directories(_directory, ec);
		if (ec)
		{
			error = "Could not create " + _directory + ": " + ec.message();
			return false;
		}
		connection.host.clear();
		connection.name.clear();
		toLines(connection);
		return write(path, connection, error);
	}

	std::string ConnectionStore::defaultsFile()
	{
		auto path = defaultsPath();
		if (path.empty())
			return {};
		std::error_code ec;
		if (!fs::exists(path, ec))
		{
			Connection builtin;
			std::string error;
			if (!saveDefaults(builtin, error))
				return {};
		}
		return path;
	}

	bool ConnectionStore::remove(const Connection& connection)
	{
		if (connection.file.empty())
			return false;
		std::error_code ec;
		const bool removed = fs::remove(connection.file, ec);
		load();
		return removed && !ec;
	}
} // namespace sdl::launcher
