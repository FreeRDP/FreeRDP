# FreeRDP: A Remote Desktop Protocol Implementation
# FreeRDP SDL Client
#
# Copyright 2024 Armin Novak <anovak@thincast.com>
# Copyright 2024 Thincast Technologies GmbH
#
# Licensed under the Apache License, Version 2.0 (the "License");
# you may not use this file except in compliance with the License.
# You may obtain a copy of the License at
#
#     http://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing, software
# distributed under the License is distributed on an "AS IS" BASIS,
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
# See the License for the specific language governing permissions and
# limitations under the License.
cmake_minimum_required(VERSION 3.13)

if(POLICY CMP0091)
  cmake_policy(SET CMP0091 NEW)
endif()
if(NOT FREERDP_DEFAULT_PROJECT_VERSION)
  set(FREERDP_DEFAULT_PROJECT_VERSION "1.0.0.0")
endif()

project(sdl-freerdp LANGUAGES CXX VERSION ${FREERDP_DEFAULT_PROJECT_VERSION})

message("project ${PROJECT_NAME} is using version ${PROJECT_VERSION}")

list(APPEND CMAKE_MODULE_PATH ${CMAKE_CURRENT_SOURCE_DIR}/../../cmake/)
include(ProjectCXXStandard)
include(CommonConfigOptions)
include(DetectCXXFilesystem)

include(ConfigureFreeRDP)
include(CXXCompilerFlags)

option(WITH_DEBUG_SDL_KBD_EVENTS "[dangerous, not for release builds!] Debug SDL keyboard events"
       ${DEFAULT_DEBUG_OPTION}
)
option(WITH_WIN_CONSOLE "Build ${PROJECT_NAME} with console support" ON)
option(WITH_SDL_LINK_SHARED "link SDL dynamic or static" ON)

# Avoid a second SDL copy in the process: the sound channels are in libfreerdp-client, the windows in
# the client. Only a static FreeRDP puts both in one executable, with one static SDL.
if(WITH_SDL_AUDIO AND NOT WITH_SDL_LINK_SHARED AND BUILD_SHARED_LIBS)
  message(FATAL_ERROR "-DWITH_SDL_AUDIO=ON requires -DWITH_SDL_LINK_SHARED=ON, or -DBUILD_SHARED_LIBS=OFF")
endif()

if(WITH_WIN_CONSOLE)
  add_compile_definitions("WITH_WIN_CONSOLE")
  set(WIN32_GUI_FLAG "TRUE")
else()
  set(WIN32_GUI_FLAG "WIN32")
endif()

if(WITH_DEBUG_SDL_KBD_EVENTS)
  add_compile_definitions(WITH_DEBUG_SDL_KBD_EVENTS)
endif()

include(CMakeDependentOption)

find_package(SDL3)

cmake_dependent_option(WITH_CLIENT_SDL_VERSIONED "append sdl version to client binaries" OFF WITH_CLIENT_SDL OFF)
if(NOT WITHOUT_FREERDP_3x_DEPRECATED)
  # Require 2.0.20 for ubuntu 22.04.
  # older versions do not have the SDL2::SDL2 et al targets
  find_package(SDL2 2.0.20)
  cmake_dependent_option(
    WITH_CLIENT_SDL2 "[deprecated,experimental] build deprecated,experimental SDL2 client" ${SDL2_FOUND}
    WITH_CLIENT_SDL OFF
  )
endif()
cmake_dependent_option(WITH_CLIENT_SDL3 "build SDL3 client" ${SDL3_FOUND} WITH_CLIENT_SDL OFF)

if(WITH_CLIENT_SDL2 AND WITH_CLIENT_SDL3)
  message("Building both, SDL2 and SDL3 clients, forcing WITH_CLIENT_SDL_VERSIONED=ON")
  set(WITH_CLIENT_SDL_VERSIONED ON)
endif()

if(NOT SDL2_FOUND AND NOT SDL3_FOUND)
  message(WARNING "No SDL library detected, giving up. Install SDL2 or SDL3 development package to fix")
endif()

if((WITH_CLIENT_SDL2 AND SDL2_FOUND) OR (WITH_CLIENT_SDL3 AND SDL3_FOUND))
  add_subdirectory(common)
  include_directories(common)
endif()

if(NOT WITHOUT_FREERDP_3x_DEPRECATED)
  if(WITH_CLIENT_SDL2)
    if(SDL2_FOUND)
      add_subdirectory(SDL2)
    else()
      message(WARNING "SDL2 requested but not found, continuing build without SDL2 client")
    endif()
  endif()
endif()

if(WITH_CLIENT_SDL3)
  if(SDL3_FOUND)
    add_subdirectory(SDL3)
  else()
    message(WARNING "SDL3 requested but not found, continuing build without SDL3 client")
  endif()
endif()

if(CMAKE_SYSTEM_NAME STREQUAL "Darwin")
  foreach(_sdl_major RANGE 2 3)
    set(_sdl_target "sdl${_sdl_major}-freerdp")
    if(TARGET ${_sdl_target})
      get_target_property(_sdl_binary_dir ${_sdl_target} BINARY_DIR)
      get_target_property(SDL_CLIENT_BINARY_NAME ${_sdl_target} OUTPUT_NAME)
      set(SDL_CLIENT_UUID "com.freerdp.client.sdl${_sdl_major}")
      configure_file(${CMAKE_CURRENT_SOURCE_DIR}/Info.plist.in ${_sdl_binary_dir}/Info.plist @ONLY)
      set_target_properties(${_sdl_target} PROPERTIES MACOSX_BUNDLE_INFO_PLIST ${_sdl_binary_dir}/Info.plist)

      # Standalone executables need an embedded plist for macOS privacy descriptions.
      # MACOSX_BUNDLE_INFO_PLIST alone only applies when building an app bundle.
      target_link_options(${_sdl_target} PRIVATE "LINKER:-sectcreate,__TEXT,__info_plist,${_sdl_binary_dir}/Info.plist")
      set_property(TARGET ${_sdl_target} APPEND PROPERTY LINK_DEPENDS ${_sdl_binary_dir}/Info.plist)
    endif()
  endforeach()
endif()
