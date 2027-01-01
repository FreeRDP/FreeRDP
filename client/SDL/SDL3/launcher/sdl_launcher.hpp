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

#pragma once

#include <array>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include <SDL3/SDL.h>

#include "../dialogs/sdl_ui.hpp"
#include "sdl_connection_store.hpp"

namespace sdl::launcher
{
	/** The window the client opens with /sdl-connection-manager, or without arguments when
	 * SDL_ConnectionManager is set in the configuration: the saved connections, to connect
	 * to, add, change and delete.
	 *
	 * A connection runs as a process of its own, started with the connection's .rdp file. The
	 * manager stays open next to it, so several sessions can run at once and a session that
	 * crashes takes nothing else with it. */
	class Launcher
	{
	  public:
		/** @param program how this client was started, to start sessions with
		 *  @param directory where the connections are, the client's configuration by default */
		explicit Launcher(std::string program, std::string directory = {});
		Launcher(const Launcher& other) = delete;
		Launcher(Launcher&& other) = delete;
		~Launcher();
		Launcher& operator=(const Launcher& other) = delete;
		Launcher& operator=(Launcher&& other) = delete;

		/** Show the window until it is closed.
		 * @return the exit code of the client */
		[[nodiscard]] int run();

	  private:
		enum class Page
		{
			List,
			Edit
		};

		struct Session
		{
			SDL_Process* process = nullptr;
			std::string key;
		};

		void draw(ui::Ui& ui);
		void drawHeader(ui::Ui& ui);
		void drawList(ui::Ui& ui);
		void drawCard(ui::Ui& ui, const SDL_FRect& rect, size_t index);
		void drawEmpty(ui::Ui& ui, const SDL_FRect& area, bool filtered);
		void drawEdit(ui::Ui& ui);
		void drawConfirm(ui::Ui& ui);
		void drawNotice(ui::Ui& ui);

		/** Open the form: for a saved connection, for a new one, or for the defaults */
		void edit(const Connection* connection, bool defaults = false);
		[[nodiscard]] bool validate();
		void save();
		void connect(const Connection& connection);
		void quickConnect();
		void openFile();
		[[nodiscard]] bool start(const std::vector<std::string>& args, const std::string& key);
		[[nodiscard]] bool running(const std::string& key) const;
		/** @return true when a session ended */
		[[nodiscard]] bool reap();
		void notice(const std::string& text);
		[[nodiscard]] std::vector<size_t> filtered() const;

		static void SDLCALL filePicked(void* userdata, const char* const* files, int filter);

		std::string _program;
		ConnectionStore _store;
		std::unique_ptr<ui::Window> _window;
		std::vector<Session> _sessions;

		Page _page = Page::List;
		std::string _search;
		std::string _quick;

		/* the connection in the form */
		Connection _draft;
		bool _draftIsNew = true;
		bool _editDefaults = false;
		int _draftDisplay = 0;
		std::string _draftWidth;
		std::string _draftHeight;
		int _tab = 0;
		/* how high each page of the form was when it was drawn last */
		std::array<float, 5> _tabHeight = { 600.0f, 600.0f, 600.0f, 600.0f, 600.0f };
		std::string _error;

		/* the connection asked to be deleted */
		std::string _confirmFile;
		std::string _confirmTitle;

		std::string _notice;
		Uint64 _noticeSince = 0;

		std::mutex _pickedMutex;
		std::string _picked;
		bool _quit = false;
	};

	/** Run the connection manager.
	 * @param program how this client was started
	 * @return the exit code of the client */
	[[nodiscard]] int run(const char* program);
} // namespace sdl::launcher
