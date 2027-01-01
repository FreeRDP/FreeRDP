/**
 * FreeRDP: A Remote Desktop Protocol Implementation
 * SDL Client connection manager: test of the saved connections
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

#include "../launcher/sdl_connection_store.hpp"

#include <cstdio>
#include <fstream>
#include <random>
#include <sstream>
#include <algorithm>
#include <string>
#include <tuple>
#include <vector>

#include <freerdp/client.h>
#include <freerdp/client/cmdline.h>
#include <freerdp/config.h>
#include <freerdp/settings.h>

#include <filesystem.hpp>

using sdl::launcher::Connection;
using sdl::launcher::ConnectionStore;
using sdl::launcher::fromLines;
using sdl::launcher::joinOptions;
using sdl::launcher::launchOptions;
using sdl::launcher::parseRdp;
using sdl::launcher::RdpLine;
using sdl::launcher::splitOptions;
using sdl::launcher::toLines;
using sdl::launcher::writeRdp;

#define CHECK(cond)                                                          \
	do                                                                       \
	{                                                                        \
		if (!(cond))                                                         \
		{                                                                    \
			(void)fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #cond); \
			return false;                                                    \
		}                                                                    \
	} while (0)

[[nodiscard]] static std::string slurp(const std::string& file)
{
	std::ifstream in(file, std::ios::binary);
	std::stringstream buffer;
	buffer << in.rdbuf();
	return buffer.str();
}

[[nodiscard]] static const RdpLine* line(const Connection& c, const std::string& name)
{
	for (const auto& l : c.lines)
	{
		if (l.name == name)
			return &l;
	}
	return nullptr;
}

/* name:type:value, a value keeps its colons, what is not a line is skipped */
[[nodiscard]] static bool testParse()
{
	const auto lines = parseRdp("full address:s:host.example.com:3390\r\n"
	                            "screen mode id:i:1\r\n"
	                            "\r\n"
	                            "garbage\r\n"
	                            "alternate shell:s:\r\n"
	                            "kdcproxyname:S:proxy\n");
	CHECK(lines.size() == 4);
	CHECK(lines.at(0).name == "full address");
	CHECK(lines.at(0).type == 's');
	CHECK(lines.at(0).value == "host.example.com:3390");
	CHECK(lines.at(1).type == 'i');
	CHECK(lines.at(1).value == "1");
	CHECK(lines.at(2).value.empty());
	CHECK(lines.at(3).type == 's');

	CHECK(writeRdp(lines) == "full address:s:host.example.com:3390\r\n"
	                         "screen mode id:i:1\r\n"
	                         "alternate shell:s:\r\n"
	                         "kdcproxyname:s:proxy\r\n");
	return true;
}

[[nodiscard]] static bool testSettings()
{
	Connection c;
	c.lines = parseRdp("full address:s: pc.example.com \r\n"
	                   "username:s:CORP\\me\r\n"
	                   "screen mode id:i:1\r\n"
	                   "desktopwidth:i:1920\r\n"
	                   "desktopheight:i:1080\r\n"
	                   "gatewayhostname:s:gw.example.com\r\n"
	                   "gatewayusagemethod:i:4\r\n"
	                   "audiomode:i:2\r\n"
	                   "drivestoredirect:s:C:\\;D:\\\r\n"
	                   "redirectclipboard:i:0\r\n"
	                   "smart sizing:i:1\r\n"
	                   "session bpp:i:16\r\n"
	                   "desktopscalefactor:i:150\r\n"
	                   "connection type:i:1\r\n"
	                   "disable themes:i:0\r\n"
	                   "keyboardhook:i:1\r\n");
	fromLines(c);
	CHECK(c.host == "pc.example.com");
	CHECK(c.username == "CORP\\me");
	CHECK(!c.fullscreen);
	CHECK(c.width == 1920);
	CHECK(c.height == 1080);
	/* a gateway that is switched off is no gateway */
	CHECK(c.gateway.empty());
	CHECK(c.audio == Connection::AUDIO_OFF);
	CHECK(c.folders == Connection::FOLDERS_LIST);
	CHECK(!c.clipboard);
	CHECK(c.resize == Connection::RESIZE_SMART);
	CHECK(c.colorDepth == 16);
	CHECK(c.desktopScale == 150);
	CHECK(c.keyboard == Connection::KEYBOARD_REMOTE);
	/* the visual effects of a modem, but for the one the file names */
	CHECK(c.network == Connection::NETWORK_MODEM);
	CHECK(!(c.wallpaper || c.fontSmoothing || c.composition || c.windowDrag || c.menuAnims));
	CHECK(c.themes);

	/* a file that says nothing: the whole screen, sound here, the clipboard, all effects */
	Connection d;
	d.lines = parseRdp("full address:s:pc\r\n");
	fromLines(d);
	CHECK(d.fullscreen);
	CHECK(d.audio == Connection::AUDIO_LOCAL);
	CHECK(d.clipboard);
	CHECK(d.folders == Connection::FOLDERS_NONE);
	CHECK(d.gateway.empty());
	CHECK(d.resize == Connection::RESIZE_DYNAMIC);
	CHECK(d.colorDepth == 32);
	CHECK(d.desktopScale == 0);
	CHECK(d.deviceScale == 0);
	CHECK(d.network == Connection::NETWORK_AUTO);
	CHECK(d.wallpaper && d.fontSmoothing && d.composition && d.windowDrag && d.menuAnims);
	CHECK(d.certificate == Connection::CERTIFICATE_ASK);
	CHECK(d.options.empty());

	/* the list of drives a file came with is kept, all drives are a list of their own */
	toLines(c);
	CHECK(line(c, "drivestoredirect") && (line(c, "drivestoredirect")->value == "C:\\;D:\\"));
	CHECK(line(c, "gatewayhostname") == nullptr);
	d.folders = Connection::FOLDERS_ALL;
	d.gateway = "gw";
	toLines(d);
	CHECK(line(d, "drivestoredirect") && (line(d, "drivestoredirect")->value == "*"));
	CHECK(line(d, "gatewayhostname") && (line(d, "gatewayhostname")->value == "gw"));
	CHECK(line(d, "gatewayusagemethod") && (line(d, "gatewayusagemethod")->value == "1"));
	CHECK(line(d, "username") == nullptr);
	CHECK(line(d, "freerdp options") == nullptr);
	d.folders = Connection::FOLDERS_NONE;
	toLines(d);
	CHECK(line(d, "drivestoredirect") == nullptr);
	return true;
}

/* what no .rdp line says is kept as options of the command line */
[[nodiscard]] static bool testOptions()
{
	const auto split = splitOptions("  /cert:tofu  \"/drive:My Docs,/home/me/My Docs\" +fonts ");
	CHECK(split.size() == 3);
	CHECK(split.at(0) == "/cert:tofu");
	CHECK(split.at(1) == "/drive:My Docs,/home/me/My Docs");
	CHECK(split.at(2) == "+fonts");
	CHECK(joinOptions(split) == "/cert:tofu \"/drive:My Docs,/home/me/My Docs\" +fonts");
	CHECK(splitOptions(joinOptions({ "a \"b\"", "" })).size() == 2);
	CHECK(splitOptions(joinOptions({ "a \"b\"", "" })).at(0) == "a \"b\"");

	Connection c;
	c.host = "pc";
	c.certificate = Connection::CERTIFICATE_TOFU;
	c.security = Connection::SECURITY_NLA;
	c.graphics = Connection::GRAPHICS_PROGRESSIVE;
	c.deviceScale = 140;
	c.folders = Connection::FOLDERS_HOME;
	c.options = "/kbd:layout:0x409  +multitouch";
	toLines(c);
	CHECK(line(c, "freerdp options"));
	CHECK(line(c, "freerdp options")->value ==
	      "/cert:tofu /sec:nla /gfx:progressive /scale-device:140 "
	      "+home-drive /kbd:layout:0x409 +multitouch");
	/* the connection type and the visual effects are options as well: see launchOptions */
	const auto launch = launchOptions(c);
	CHECK(launch.size() == 14);
	CHECK(launch.at(0) == "/network:auto");
	CHECK(launch.at(1) == "+wallpaper");
	CHECK(launch.at(7) == "/cert:tofu");
	CHECK(launch.at(13) == "+multitouch");

	/* and read back: the ones with a control go to it, the others stay as they were typed */
	Connection r;
	r.lines = c.lines;
	fromLines(r);
	CHECK(r.certificate == Connection::CERTIFICATE_TOFU);
	CHECK(r.security == Connection::SECURITY_NLA);
	CHECK(r.graphics == Connection::GRAPHICS_PROGRESSIVE);
	CHECK(r.deviceScale == 140);
	CHECK(r.folders == Connection::FOLDERS_HOME);
	CHECK(r.options == "/kbd:layout:0x409 +multitouch");

	/* typed by hand where a control is: the last one counts, as on the command line */
	Connection t;
	t.host = "pc";
	t.certificate = Connection::CERTIFICATE_TOFU;
	t.options = "/cert:ignore /drive:docs,/tmp";
	toLines(t);
	Connection u;
	u.lines = t.lines;
	fromLines(u);
	CHECK(u.certificate == Connection::CERTIFICATE_IGNORE);
	CHECK(u.folders == Connection::FOLDERS_PATH);
	CHECK(u.folderPath == "/tmp");
	CHECK(u.options.empty());

	/* an option that is typed in is the one that counts */
	Connection v;
	v.host = "pc";
	v.network = Connection::NETWORK_LAN;
	v.options = "/network:wan -wallpaper";
	toLines(v);
	const auto typed = launchOptions(v);
	CHECK(std::count(typed.begin(), typed.end(), "/network:lan") == 0);
	CHECK(std::count(typed.begin(), typed.end(), "+wallpaper") == 0);
	CHECK(std::count(typed.begin(), typed.end(), "/network:wan") == 1);
	CHECK(std::count(typed.begin(), typed.end(), "-wallpaper") == 1);
	CHECK(std::count(typed.begin(), typed.end(), "+fonts") == 1);

	/* the colors as an option: bitmaps instead of the graphics pipeline */
	Connection w;
	w.host = "pc";
	w.graphics = Connection::GRAPHICS_CLASSIC;
	w.colorDepth = 24;
	toLines(w);
	CHECK(line(w, "freerdp options")->value == "/bpp:24");
	Connection x;
	x.lines = w.lines;
	fromLines(x);
	CHECK(x.graphics == Connection::GRAPHICS_CLASSIC);
	CHECK(x.colorDepth == 24);
	CHECK(x.options.empty());
	return true;
}

struct Parsed
{
	rdpSettings* settings = nullptr;
	Parsed() = default;
	Parsed(const Parsed&) = delete;
	Parsed& operator=(const Parsed&) = delete;
	Parsed(Parsed&&) = delete;
	Parsed& operator=(Parsed&&) = delete;
	~Parsed()
	{
		freerdp_settings_free(settings);
	}
	[[nodiscard]] bool flag(FreeRDP_Settings_Keys_Bool id) const
	{
		return freerdp_settings_get_bool(settings, id) != FALSE;
	}
	[[nodiscard]] UINT32 number(FreeRDP_Settings_Keys_UInt32 id) const
	{
		return freerdp_settings_get_uint32(settings, id);
	}
};

/* Start the client the way the connection manager does, as far as its settings */
[[nodiscard]] static bool parse(const Connection& connection, Parsed& parsed,
                                const std::vector<std::string>& more = {})
{
	std::vector<std::string> args = { "sdl-freerdp", connection.file };
	for (const auto& option : more)
		args.push_back(option);
	for (const auto& option : launchOptions(connection))
		args.push_back(option);
	std::vector<char*> argv;
	argv.reserve(args.size());
	for (auto& arg : args)
		argv.push_back(arg.data());

	parsed.settings = freerdp_settings_new(0);
	CHECK(parsed.settings);
	const int rc = freerdp_client_settings_parse_command_line(
	    parsed.settings, static_cast<int>(argv.size()), argv.data(), FALSE);
	if (rc < 0)
		(void)fprintf(stderr, "the client refuses: %s (%d)\n", joinOptions(args).c_str(), rc);
	CHECK(rc >= 0);
	return true;
}

/* What is set in the form is what the client connects with */
[[nodiscard]] static bool testClient(const std::string& dir)
{
	ConnectionStore store(dir);
	std::string error;

	/* /dynamic-resolution /scale-desktop:125 /scale-device:140 /bpp:32 /network:lan +fonts
	 * +themes +wallpaper +window-drag +menu-anims +aero /cert:tofu */
	Connection a;
	a.host = "pc.example.com:3390";
	a.name = "Mine";
	a.username = "me";
	a.resize = Connection::RESIZE_DYNAMIC;
	a.desktopScale = 125;
	a.deviceScale = 140;
	a.colorDepth = 32;
	a.network = Connection::NETWORK_LAN;
	a.certificate = Connection::CERTIFICATE_TOFU;
	/* /bpp on the command line leaves the graphics pipeline off */
	a.graphics = Connection::GRAPHICS_CLASSIC;
	CHECK(store.save(a, error));
	{
		Parsed p;
		CHECK(parse(a, p));
		CHECK(std::string(freerdp_settings_get_string(p.settings, FreeRDP_ServerHostname)) ==
		      "pc.example.com");
		CHECK(p.number(FreeRDP_ServerPort) == 3390);
		CHECK(std::string(freerdp_settings_get_string(p.settings, FreeRDP_Username)) == "me");
		CHECK(p.flag(FreeRDP_Fullscreen));
		CHECK(p.flag(FreeRDP_DynamicResolutionUpdate));
		CHECK(!p.flag(FreeRDP_SmartSizing));
		CHECK(p.number(FreeRDP_DesktopScaleFactor) == 125);
		CHECK(p.number(FreeRDP_DeviceScaleFactor) == 140);
		/* both are kept when the session covers a monitor with a scale of its own */
		const UINT64 both =
		    FREERDP_MONITOR_OVERRIDE_DESKTOP_SCALE | FREERDP_MONITOR_OVERRIDE_DEVICE_SCALE;
		CHECK((freerdp_settings_get_uint64(p.settings, FreeRDP_MonitorOverrideFlags) & both) ==
		      both);
		CHECK(p.number(FreeRDP_ColorDepth) == 32);
		CHECK(p.number(FreeRDP_ConnectionType) == CONNECTION_TYPE_LAN);
		CHECK(p.flag(FreeRDP_AllowFontSmoothing));
		CHECK(p.flag(FreeRDP_AllowDesktopComposition));
		CHECK(!p.flag(FreeRDP_DisableWallpaper));
		CHECK(!p.flag(FreeRDP_DisableFullWindowDrag));
		CHECK(!p.flag(FreeRDP_DisableMenuAnims));
		CHECK(!p.flag(FreeRDP_DisableThemes));
		CHECK(p.flag(FreeRDP_AutoAcceptCertificate));
		CHECK(!p.flag(FreeRDP_IgnoreCertificate));
		CHECK(!p.flag(FreeRDP_SupportGraphicsPipeline));
		CHECK(p.flag(FreeRDP_CompressionEnabled));
		CHECK(p.flag(FreeRDP_AutoReconnectionEnabled));
		CHECK(p.flag(FreeRDP_RedirectClipboard));
		CHECK(p.flag(FreeRDP_AudioPlayback));
		CHECK(!p.flag(FreeRDP_ConsoleSession));
	}

	/* everything the other way round */
	Connection b;
	b.host = "other";
	b.fullscreen = false;
	b.width = 1600;
	b.height = 900;
	b.resize = Connection::RESIZE_SMART;
	b.colorDepth = 16;
	b.network = Connection::NETWORK_LAN;
	b.wallpaper = false;
	b.fontSmoothing = false;
	b.composition = false;
	b.windowDrag = false;
	b.menuAnims = false;
	b.themes = false;
	b.compression = false;
	b.reconnect = false;
	b.graphics = Connection::GRAPHICS_PROGRESSIVE;
	b.audio = Connection::AUDIO_OFF;
	b.microphone = true;
	b.clipboard = false;
	b.printers = true;
	b.smartcards = true;
	b.folders = Connection::FOLDERS_PATH;
	b.folderPath = dir;
	b.keyboard = Connection::KEYBOARD_LOCAL;
	b.certificate = Connection::CERTIFICATE_IGNORE;
	b.security = Connection::SECURITY_TLS;
	b.admin = true;
	b.gateway = "gw.example.com";
	b.program = "notepad.exe";
	b.options = "/timeout:5000";
	CHECK(store.save(b, error));
	{
		Parsed p;
		CHECK(parse(b, p));
		CHECK(!p.flag(FreeRDP_Fullscreen));
		CHECK(p.number(FreeRDP_DesktopWidth) == 1600);
		CHECK(p.number(FreeRDP_DesktopHeight) == 900);
		CHECK(p.flag(FreeRDP_SmartSizing));
		CHECK(!p.flag(FreeRDP_DynamicResolutionUpdate));
		CHECK(p.number(FreeRDP_ColorDepth) == 16);
		/* the connection type does not bring back what is switched off */
		CHECK(!p.flag(FreeRDP_AllowFontSmoothing));
		CHECK(!p.flag(FreeRDP_AllowDesktopComposition));
		CHECK(p.flag(FreeRDP_DisableWallpaper));
		CHECK(p.flag(FreeRDP_DisableFullWindowDrag));
		CHECK(p.flag(FreeRDP_DisableMenuAnims));
		CHECK(p.flag(FreeRDP_DisableThemes));
		CHECK(!p.flag(FreeRDP_CompressionEnabled));
		CHECK(!p.flag(FreeRDP_AutoReconnectionEnabled));
		CHECK(p.flag(FreeRDP_SupportGraphicsPipeline));
		CHECK(p.flag(FreeRDP_GfxProgressive));
		CHECK(!p.flag(FreeRDP_AudioPlayback));
		CHECK(p.flag(FreeRDP_AudioCapture));
		CHECK(!p.flag(FreeRDP_RedirectClipboard));
		CHECK(p.flag(FreeRDP_RedirectPrinters));
		CHECK(p.flag(FreeRDP_RedirectSmartCards));
		CHECK(p.flag(FreeRDP_DeviceRedirection));
		CHECK(!p.flag(FreeRDP_GrabKeyboard));
		CHECK(p.flag(FreeRDP_IgnoreCertificate));
		CHECK(p.flag(FreeRDP_TlsSecurity));
		CHECK(!p.flag(FreeRDP_NlaSecurity));
		CHECK(p.flag(FreeRDP_ConsoleSession));
		CHECK(std::string(freerdp_settings_get_string(p.settings, FreeRDP_GatewayHostname)) ==
		      "gw.example.com");
		CHECK(p.flag(FreeRDP_GatewayEnabled));
		CHECK(std::string(freerdp_settings_get_string(p.settings, FreeRDP_AlternateShell)) ==
		      "notepad.exe");
		CHECK(p.number(FreeRDP_TcpConnectTimeout) == 5000);
	}

	/* every choice of a list is one the client takes */
	for (const int graphics : { Connection::GRAPHICS_AUTO,
#if defined(WITH_GFX_H264)
	                            Connection::GRAPHICS_AVC444, Connection::GRAPHICS_AVC420,
#endif
	                            Connection::GRAPHICS_PROGRESSIVE, Connection::GRAPHICS_RFX,
	                            Connection::GRAPHICS_CLASSIC })
	{
		for (const int security : { Connection::SECURITY_NEGOTIATE, Connection::SECURITY_NLA,
		                            Connection::SECURITY_TLS, Connection::SECURITY_RDP })
		{
			Connection c;
			c.host = "choices";
			c.graphics = graphics;
			c.security = security;
			c.certificate = (security == Connection::SECURITY_RDP) ? Connection::CERTIFICATE_DENY
			                                                       : Connection::CERTIFICATE_ASK;
			c.network = Connection::NETWORK_MODEM + (graphics + security) % 7;
			c.deviceScale = (security % 2) ? 180 : 100;
			c.folders = (security % 2) ? Connection::FOLDERS_HOME : Connection::FOLDERS_ALL;
			c.ports = true;
			c.location = true;
			CHECK(store.save(c, error));
			Parsed p;
			CHECK(parse(c, p));
			CHECK(p.number(FreeRDP_ConnectionType) == static_cast<UINT32>(c.network));
			CHECK(p.flag(FreeRDP_AutoDenyCertificate) == (security == Connection::SECURITY_RDP));
			/* detecting the speed brings the graphics pipeline with it */
			CHECK(p.flag(FreeRDP_SupportGraphicsPipeline) ==
			      ((graphics != Connection::GRAPHICS_CLASSIC) ||
			       (c.network == Connection::NETWORK_AUTO)));
			CHECK(store.remove(c));
		}
	}

	/* the defaults: what a PC that is not saved is connected to with */
	Connection defaults = store.defaults();
	CHECK(defaults.host.empty());
	defaults.username = "everywhere";
	defaults.desktopScale = 150;
	defaults.certificate = Connection::CERTIFICATE_TOFU;
	CHECK(store.saveDefaults(defaults, error));
	const auto file = store.defaultsFile();
	CHECK(!file.empty());
	Connection quick;
	CHECK(ConnectionStore::read(file, quick));
	{
		Parsed p;
		CHECK(parse(quick, p, { "/v:quick.example.com" }));
		CHECK(std::string(freerdp_settings_get_string(p.settings, FreeRDP_ServerHostname)) ==
		      "quick.example.com");
		CHECK(std::string(freerdp_settings_get_string(p.settings, FreeRDP_Username)) ==
		      "everywhere");
		CHECK(p.number(FreeRDP_DesktopScaleFactor) == 150);
		CHECK(p.flag(FreeRDP_AutoAcceptCertificate));
	}
	/* they are not a PC in the list, and a new PC starts with them */
	store.load();
	for (const auto& entry : store.list())
		CHECK(entry.file != file);
	const auto fresh = store.defaults();
	CHECK(fresh.username == "everywhere");
	CHECK(fresh.desktopScale == 150);
	CHECK(fresh.certificate == Connection::CERTIFICATE_TOFU);
	CHECK(fresh.file.empty());
	return true;
}

[[nodiscard]] static bool testStore(const std::string& dir)
{
	ConnectionStore store(dir);
	store.load();
	CHECK(store.list().empty());

	std::string error;
	Connection nohost;
	CHECK(!store.save(nohost, error));
	CHECK(!error.empty());

	/* without a name the file is named after the PC, and the PC is what is shown */
	Connection a;
	a.host = "10.0.0.7:3390";
	CHECK(store.save(a, error));
	CHECK(fs::path(a.file).filename().string() == "10.0.0.7_3390.rdp");
	CHECK(a.name.empty());
	CHECK(a.title() == "10.0.0.7:3390");

	/* a name no file can have */
	Connection b;
	b.host = "pc.example.com";
	b.name = " ../Sales: \"Q4\"? ";
	b.username = "me";
	b.lines.push_back({ "kdcproxyname", 's', "proxy.example.com" });
	CHECK(store.save(b, error));
	CHECK(fs::path(b.file).parent_path() == fs::path(dir));
	CHECK(fs::path(b.file).filename().string() == "_Sales_ _Q4__.rdp");

	/* the same name once more: another file, not the same one again */
	Connection c;
	c.host = "other.example.com";
	c.name = b.name;
	CHECK(store.save(c, error));
	CHECK(c.file != b.file);
	CHECK(store.list().size() == 3);

	/* what this client has no control for stays in the file */
	Connection read;
	CHECK(ConnectionStore::read(b.file, read));
	CHECK(read.host == "pc.example.com");
	CHECK(read.username == "me");
	CHECK(read.name == b.name);
	CHECK(line(read, "kdcproxyname") && (line(read, "kdcproxyname")->value == "proxy.example.com"));

	/* a new name moves the file */
	const auto before = b.file;
	b.name = "Sales";
	CHECK(store.save(b, error));
	CHECK(fs::path(b.file).filename().string() == "Sales.rdp");
	CHECK(!fs::exists(before));
	CHECK(store.list().size() == 3);

	/* saved again under its name: the same file */
	const auto same = b.file;
	b.username = "you";
	CHECK(store.save(b, error));
	CHECK(b.file == same);
	CHECK(store.list().size() == 3);

	/* a file as Windows writes it: UTF-16 with a byte order mark */
	{
		const std::string text = "full address:s:win.example.com\r\nusername:s:j\xc3\xb6rg\r\n";
		std::string wide = "\xff\xfe";
		for (size_t i = 0; i < text.size();)
		{
			const auto ch = static_cast<unsigned char>(text.at(i));
			unsigned code = ch;
			if ((ch & 0xe0) == 0xc0)
			{
				code = ((ch & 0x1fu) << 6) | (static_cast<unsigned char>(text.at(i + 1)) & 0x3fu);
				i += 2;
			}
			else
				i++;
			wide += static_cast<char>(code & 0xff);
			wide += static_cast<char>((code >> 8) & 0xff);
		}
		std::ofstream out((fs::path(dir) / "Windows.rdp").string(), std::ios::binary);
		out << wide;
	}
	store.load();
	CHECK(store.list().size() == 4);
	bool found = false;
	for (const auto& entry : store.list())
	{
		if (entry.name != "Windows")
			continue;
		found = true;
		CHECK(entry.host == "win.example.com");
		CHECK(entry.username == "j\xc3\xb6rg");
	}
	CHECK(found);

	/* the password is not something this client writes */
	const auto password = slurp(b.file).find("password");
	CHECK(password == std::string::npos);

	CHECK(store.remove(b));
	CHECK(!fs::exists(b.file));
	CHECK(store.list().size() == 3);
	return true;
}

int main()
{
	if (!testParse() || !testSettings() || !testOptions())
		return 1;

	std::error_code ec;
	std::random_device random;
	const auto dir =
	    fs::temp_directory_path(ec) / ("TestSDLConnectionStore." + std::to_string(random()));
	std::ignore = fs::remove_all(dir, ec);
	bool ok = testStore(dir.string());
	std::ignore = fs::remove_all(dir, ec);
	ok = ok && testClient(dir.string());
	std::ignore = fs::remove_all(dir, ec);
	return ok ? 0 : 1;
}
