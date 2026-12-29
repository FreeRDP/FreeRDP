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

#pragma once

#include <string>
#include <vector>

namespace sdl::launcher
{
	/** One line of a .rdp file: "name:type:value" */
	struct RdpLine
	{
		std::string name;
		char type = 's';
		std::string value;
	};

	/** A saved connection. It is a standard .rdp file, the name of the file is the name of
	 * the connection, so a file from another client can simply be put next to the others.
	 *
	 * What a .rdp file has a line for is saved as that line. What only the command line of
	 * this client knows is saved as the line "freerdp options": the options the client is
	 * started with after the file. Other clients skip that line. */
	struct Connection
	{
		enum Audio
		{
			AUDIO_LOCAL = 0,  /**< play on this computer */
			AUDIO_REMOTE = 1, /**< play on the remote computer */
			AUDIO_OFF = 2
		};

		/** What happens to the session when its window gets another size */
		enum Resize
		{
			RESIZE_DYNAMIC = 0, /**< the remote PC changes its resolution */
			RESIZE_SMART = 1,   /**< the picture is scaled */
			RESIZE_NONE = 2
		};

		/** The connection type, numbered as in the .rdp file */
		enum Network
		{
			NETWORK_MODEM = 1,
			NETWORK_BROADBAND_LOW = 2,
			NETWORK_SATELLITE = 3,
			NETWORK_BROADBAND_HIGH = 4,
			NETWORK_WAN = 5,
			NETWORK_LAN = 6,
			NETWORK_AUTO = 7
		};

		enum Graphics
		{
			GRAPHICS_AUTO = 0,
			GRAPHICS_AVC444 = 1,
			GRAPHICS_AVC420 = 2,
			GRAPHICS_PROGRESSIVE = 3,
			GRAPHICS_RFX = 4,
			GRAPHICS_CLASSIC = 5 /**< bitmaps, without the graphics pipeline */
		};

		enum Folders
		{
			FOLDERS_NONE = 0,
			FOLDERS_HOME = 1,
			FOLDERS_ALL = 2,
			FOLDERS_PATH = 3, /**< the one in folderPath */
			FOLDERS_LIST = 4  /**< the drives the file came with */
		};

		/** Where key combinations such as Alt+Tab go, numbered as in the .rdp file */
		enum Keyboard
		{
			KEYBOARD_LOCAL = 0,
			KEYBOARD_REMOTE = 1,
			KEYBOARD_FULLSCREEN = 2
		};

		/** What to do with a certificate that can not be verified */
		enum Certificate
		{
			CERTIFICATE_ASK = 0,
			CERTIFICATE_TOFU = 1, /**< accept the first one seen, refuse another one later */
			CERTIFICATE_IGNORE = 2,
			CERTIFICATE_DENY = 3
		};

		enum Security
		{
			SECURITY_NEGOTIATE = 0,
			SECURITY_NLA = 1,
			SECURITY_TLS = 2,
			SECURITY_RDP = 3
		};

		std::string file; /**< where it is saved, empty when it is new */
		std::string name;
		std::string host; /**< host or host:port */
		std::string username;
		std::string domain;

		/* display */
		bool fullscreen = true;
		int width = 1280;
		int height = 720;
		bool multimon = false;
		int resize = RESIZE_DYNAMIC;
		int colorDepth = 32;
		int desktopScale = 0; /**< percent, 0 leaves it to the client */
		int deviceScale = 0;  /**< 100, 140 or 180, 0 leaves it to the client */

		/* experience */
		int network = NETWORK_AUTO;
		bool wallpaper = true;
		bool fontSmoothing = true;
		bool composition = true;
		bool windowDrag = true;
		bool menuAnims = true;
		bool themes = true;
		bool compression = true;
		bool reconnect = true;
		int graphics = GRAPHICS_AUTO;

		/* local resources */
		int audio = AUDIO_LOCAL;
		bool microphone = false;
		bool clipboard = true;
		int folders = FOLDERS_NONE;
		std::string folderPath;
		bool printers = false;
		bool smartcards = false;
		bool ports = false;
		bool cameras = false;
		bool webauthn = false;
		bool location = false;
		int keyboard = KEYBOARD_FULLSCREEN;

		/* advanced */
		int certificate = CERTIFICATE_ASK;
		int security = SECURITY_NEGOTIATE;
		bool admin = false;
		std::string gateway;
		bool gatewaySameAccount = true;
		std::string program;
		std::string programDirectory;
		/** More options for the command line of the client, as they are typed there */
		std::string options;

		/** Everything the file holds, also what this client has no control for */
		std::vector<RdpLine> lines;

		/** The name to show: the name given, the host without one */
		[[nodiscard]] std::string title() const;

		/** Set the visual effects to what suits the connection type */
		void applyNetworkPreset();
	};

	/** Split a command line into its options, and put options together to one. An option
	 * with a blank in it is put in double quotes. */
	[[nodiscard]] std::vector<std::string> splitOptions(const std::string& text);
	[[nodiscard]] std::string joinOptions(const std::vector<std::string>& options);

	/** The options the client is started with after the file of a connection that was read
	 * or saved: what no line of the file says, and what the client takes from its options
	 * only. */
	[[nodiscard]] std::vector<std::string> launchOptions(const Connection& connection);

	/** Parse and write the text of a .rdp file */
	[[nodiscard]] std::vector<RdpLine> parseRdp(const std::string& text);
	[[nodiscard]] std::string writeRdp(const std::vector<RdpLine>& lines);

	/** Take a connection's settings from lines, and put them back */
	void fromLines(Connection& connection);
	void toLines(Connection& connection);

	class ConnectionStore
	{
	  public:
		/** @param directory where the connections are, the client's configuration by default */
		explicit ConnectionStore(std::string directory = {});

		[[nodiscard]] const std::string& directory() const;
		[[nodiscard]] const std::vector<Connection>& list() const;

		/** Read the directory again */
		void load();

		/** Write a connection, as a new file when it has none. Its file follows its name.
		 * @return false with a reason in error */
		[[nodiscard]] bool save(Connection& connection, std::string& error);
		[[nodiscard]] bool remove(const Connection& connection);

		[[nodiscard]] static bool read(const std::string& file, Connection& connection);

		/** What a new connection starts with, and what a connection that is not saved is
		 * made with: the settings the user saved as defaults, the built in ones without. */
		[[nodiscard]] Connection defaults() const;
		[[nodiscard]] bool saveDefaults(Connection& connection, std::string& error);
		/** The file with the defaults, written if there is none yet. Empty on failure. */
		[[nodiscard]] std::string defaultsFile();

	  private:
		[[nodiscard]] std::string freeFile(const std::string& name, const std::string& keep) const;
		[[nodiscard]] std::string defaultsPath() const;
		[[nodiscard]] static bool write(const std::string& file, const Connection& connection,
		                                std::string& error);

		std::string _directory;
		std::vector<Connection> _list;
	};
} // namespace sdl::launcher
