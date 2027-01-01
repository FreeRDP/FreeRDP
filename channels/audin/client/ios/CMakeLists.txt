# FreeRDP: A Remote Desktop Protocol Implementation
# FreeRDP cmake build script
#
# Copyright (c) 2015 Armin Novak <armin.novak@thincast.com>
# Copyright (c) 2015 Thincast Technologies GmbH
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

define_channel_client_subsystem("audin" "ios" "")
find_library(CORE_AUDIO CoreAudio)
find_library(AVFOUNDATION AVFoundation)
find_library(AUDIO_TOOL AudioToolbox)
find_library(FOUNDATION Foundation)
find_library(CORE_FOUNDATION CoreFoundation)

set(${MODULE_PREFIX}_SRCS audin_ios.m)

set(${MODULE_PREFIX}_LIBS
    winpr
    freerdp
    ${AVFOUNDATION}
    ${CORE_AUDIO}
    ${AUDIO_TOOL}
    ${FOUNDATION}
    ${CORE_FOUNDATION}
)

include_directories(..)
include_directories(SYSTEM ${MAC_INCLUDE_DIRS})

add_channel_client_subsystem_library(${MODULE_PREFIX} ${MODULE_NAME} ${CHANNEL_NAME} "" TRUE "")
# Keep manual retain/release even when the iOS toolchain or parent project enables ARC.
set_source_files_properties(audin_ios.m PROPERTIES COMPILE_OPTIONS "-fno-objc-arc")
