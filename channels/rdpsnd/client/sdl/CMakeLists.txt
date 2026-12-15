# FreeRDP: A Remote Desktop Protocol Implementation
# FreeRDP cmake build script
#
# Copyright 2026 Ibrahim Sevinc <ibrahim.sevinc.mail@gmail.com>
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

define_channel_client_subsystem("rdpsnd" "sdl" "")

# The client's own choice (client/SDL/CMakeLists.txt): one executable with FreeRDP and SDL in it
# (iOS) holds one static SDL
set(SDL_AUDIO_COMPONENT SDL3-shared)
if(DEFINED WITH_SDL_LINK_SHARED AND NOT WITH_SDL_LINK_SHARED)
  set(SDL_AUDIO_COMPONENT SDL3-static)
endif()
find_package(SDL3 REQUIRED COMPONENTS ${SDL_AUDIO_COMPONENT})
freerdp_client_pc_add_requires_private("sdl3")

set(${MODULE_PREFIX}_SRCS rdpsnd_sdl.c)

set(${MODULE_PREFIX}_LIBS winpr freerdp SDL3::${SDL_AUDIO_COMPONENT})

include_directories(..)

add_channel_client_subsystem_library(${MODULE_PREFIX} ${MODULE_NAME} ${CHANNEL_NAME} "" TRUE "")
