# WinPR: Windows Portable Runtime
# libwinpr-utils cmake build script
#
# Copyright 2012 Marc-Andre Moreau <marcandre.moreau@gmail.com>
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

include(CheckFunctionExists)
include(CMakeDependentOption)

winpr_include_directory_add(${CMAKE_CURRENT_SOURCE_DIR})

option(WITH_DEBUG_UTILS_CMDLINE_DUMP "build with excessive command line parser logging" OFF)
if(WITH_DEBUG_UTILS_CMDLINE_DUMP)
  winpr_definition_add(WITH_DEBUG_UTILS_CMDLINE_DUMP)
endif()

set(STREAMPOOL_SIZE_LIMIT "0x1000000"
    CACHE STRING "Size limit in bytes enforced for streams returned to the pool. Larger streams are shrunk"
)
winpr_definition_add(-DSTREAMPOOL_SIZE_LIMIT=${STREAMPOOL_SIZE_LIMIT})

option(WITH_DEBUG_STREAMPOOL "build with extensive streampool logging" OFF)
if(WITH_STREAMPOOL_DEBUG)
  message(WARNING "WITH_STREAMPOOL_DEBUG was renamed to WITH_DEBUG_STREAMPOOL")
  set(WITH_DEBUG_STREAMPOOL ON CACHE BOOL "" FORCE)
endif()

if(WITH_DEBUG_STREAMPOOL)
  winpr_definition_add(WITH_DEBUG_STREAMPOOL)
endif()

option(WITH_LODEPNG "build WinPR with PNG support" OFF)
if(WITH_LODEPNG)
  find_package(lodepng REQUIRED)

  winpr_definition_add(WITH_LODEPNG)
  set(WINPR_WITH_PNG ON CACHE BOOL "build cache")

  winpr_system_include_directory_add(${lodepng_INCLUDE_DIRS})
  winpr_library_add_private(${lodepng_LIBRARIES})
endif()

option(WINPR_UTILS_IMAGE_DIBv5 "[experimental] Add DIBv5 <--> BMP conversion support to clipboard" OFF)
option(WINPR_UTILS_IMAGE_PNG "Add PNG <--> BMP conversion support to clipboard" OFF)
if(WINPR_UTILS_IMAGE_PNG)
  find_package(PNG REQUIRED)
  winpr_pc_add_requires_private("libpng")

  set(WINPR_WITH_PNG ON CACHE BOOL "build cache")
  winpr_system_include_directory_add(${PNG_INCLUDE_DIRS})
  winpr_library_add_private(${PNG_LIBRARIES})
endif()

option(WINPR_UTILS_IMAGE_WEBP "Add WebP <--> BMP conversion support to clipboard" OFF)
if(WINPR_UTILS_IMAGE_WEBP)
  find_package(WebP)
  if(WebP_FOUND)
    set_target_properties(WebP::webp PROPERTIES IMPORTED_GLOBAL TRUE)
    winpr_library_add_private(WebP::webp)
  else()
    find_package(PkgConfig REQUIRED)
    pkg_check_modules(WebP REQUIRED IMPORTED_TARGET GLOBAL libwebp)

    winpr_library_add_private(PkgConfig::WebP)
  endif()
  winpr_pc_add_requires_private("libwebp")
endif()

option(WINPR_UTILS_IMAGE_JPEG "Add Jpeg <--> BMP conversion support to clipboard" OFF)
if(WINPR_UTILS_IMAGE_JPEG)
  find_package(libjpeg-turbo QUIET)
  if(libjpeg-turbo_FOUND)
    set_target_properties(libjpeg-turbo::jpeg PROPERTIES IMPORTED_GLOBAL TRUE)
    winpr_library_add_private(libjpeg-turbo::jpeg)
  else()
    find_package(PkgConfig REQUIRED)
    pkg_check_modules(jpeg REQUIRED IMPORTED_TARGET GLOBAL libjpeg)

    winpr_library_add_private(PkgConfig::jpeg)
  endif()
  winpr_pc_add_requires_private("libjpeg")
endif()

set(COLLECTIONS_SRCS
    collections/Object.c
    collections/Queue.c
    collections/Stack.c
    collections/PubSub.c
    collections/BitStream.c
    collections/ArrayList.c
    collections/LinkedList.c
    collections/HashTable.c
    collections/ListDictionary.c
    collections/CountdownEvent.c
    collections/BufferPool.c
    collections/ObjectPool.c
    collections/StreamPool.c
    collections/MessageQueue.c
    collections/MessagePipe.c
)

if(WINPR_HAVE_SYSLOG_H)
  set(SYSLOG_SRCS wlog/SyslogAppender.c wlog/SyslogAppender.h)
endif()

find_package(libsystemd)
option(WITH_SYSTEMD "allows to export wLog to systemd journal" ${libsystemd_FOUND})
if(WITH_SYSTEMD)
  find_package(libsystemd REQUIRED)
  winpr_pc_add_requires_private("libsystemd")
  winpr_definition_add(WINPR_HAVE_JOURNALD_H)
  set(JOURNALD_SRCS wlog/JournaldAppender.c wlog/JournaldAppender.h)
  winpr_system_include_directory_add(${LIBSYSTEMD_INCLUDE_DIR})
  winpr_library_add_private(${LIBSYSTEMD_LIBRARY})
endif()

set(WLOG_SRCS
    wlog/wlog.c
    wlog/wlog.h
    wlog/Layout.c
    wlog/Layout.h
    wlog/Message.c
    wlog/Message.h
    wlog/DataMessage.c
    wlog/DataMessage.h
    wlog/ImageMessage.c
    wlog/ImageMessage.h
    wlog/PacketMessage.c
    wlog/PacketMessage.h
    wlog/Appender.c
    wlog/Appender.h
    wlog/FileAppender.c
    wlog/FileAppender.h
    wlog/BinaryAppender.c
    wlog/BinaryAppender.h
    wlog/CallbackAppender.c
    wlog/CallbackAppender.h
    wlog/ConsoleAppender.c
    wlog/ConsoleAppender.h
    wlog/UdpAppender.c
    wlog/UdpAppender.h
    ${SYSLOG_SRCS}
    ${JOURNALD_SRCS}
)

set(ASN1_SRCS asn1/asn1.c)

set(SRCS
    atexit.c
    com.c
    i18n.c
    ini.c
    sam.c
    ntlm.c
    image.c
    print.c
    stream.h
    stream.c
    strlst.c
    debug.c
    winpr.c
    cmdline.c
    ssl.c
    config-readers.c
)

option(WITH_WINPR_I18N "Enable gettext localization support in WinPR" OFF)
if(WITH_WINPR_I18N)
  find_package(Intl REQUIRED)
  if(TARGET Intl::Intl)
    set_property(TARGET Intl::Intl PROPERTY IMPORTED_GLOBAL TRUE)
    winpr_library_add_public(Intl::Intl)
  else()
    winpr_system_include_directory_add(${Intl_INCLUDE_DIRS})
    winpr_library_add_public(${Intl_LIBRARIES})
  endif()
endif()

if(ANDROID)
  list(APPEND SRCS android.h android.c)
  include_directories(${CMAKE_CURRENT_SOURCE_DIR})
  if(NOT WINPR_HAVE_UNWIND_H)
    message("[backtrace] android NDK without unwind.h, falling back to corkscrew")
    set(WINPR_HAVE_CORKSCREW 1)
  endif()
endif()

if(WINPR_UTILS_IMAGE_DIBv5)
  list(APPEND SRCS dibv5.h dibv5.c)
endif()

if(WINPR_HAVE_CORKSCREW)
  list(APPEND SRCS corkscrew/debug.c corkscrew/debug.h)
endif()

if(WIN32)
  list(APPEND SRCS windows/debug.c windows/debug.h)
endif()

if(WINPR_HAVE_EXECINFO_H)
  option(USE_EXECINFO "Use execinfo.h to generate backtraces" ON)
  if(USE_EXECINFO)
    winpr_definition_add(USE_EXECINFO)
    list(APPEND SRCS execinfo/debug.c execinfo/debug.h)
  endif()
endif()

if(WINPR_HAVE_UNWIND_H)
  set(UNWIND_DEFAULT ON)
  if(WIN32)
    # clang-cl ships unwind.h even when the runtime does not provide _Unwind_Backtrace.
    check_symbol_exists(_Unwind_Backtrace "unwind.h" WINPR_HAVE_UNWIND_BACKTRACE)
    set(UNWIND_DEFAULT ${WINPR_HAVE_UNWIND_BACKTRACE})
  endif()
  option(USE_UNWIND "Use unwind.h to generate backtraces" ${UNWIND_DEFAULT})
  if(USE_UNWIND)
    winpr_definition_add(USE_UNWIND)
    list(APPEND SRCS unwind/debug.c unwind/debug.h)
  endif()
endif()

if(NOT WITH_JSON_DISABLED)
  if(jansson_FOUND)
    winpr_library_add_private(jansson::jansson)
    winpr_pc_add_requires_private("jansson")
    winpr_definition_add(WITH_JANSSON)
    winpr_module_add(json/jansson.c)
    set(WITH_WINPR_JSON ON CACHE INTERNAL "internal")
  elseif(json-c_FOUND)
    winpr_library_add_private(json-c::json-c)
    winpr_pc_add_requires_private("json-c")
    winpr_definition_add(WITH_JSONC)
    winpr_module_add(json/json-c.c)
    set(WITH_WINPR_JSON ON CACHE INTERNAL "internal")
  elseif(cJSON_FOUND)
    winpr_library_add_private(cjson)
    winpr_pc_add_requires_private("libcjson")
    winpr_definition_add(WITH_CJSON)
    winpr_module_add(json/c-json.c)
    set(WITH_WINPR_JSON ON CACHE INTERNAL "internal")
  else()
    winpr_module_add(json/json-stub.c)
  endif()
else()
  winpr_module_add(json/json-stub.c)
endif()

winpr_module_add(json/json.c)

winpr_module_add(${SRCS} ${COLLECTIONS_SRCS} ${WLOG_SRCS} ${ASN1_SRCS})

winpr_include_directory_add(".")

if(OPENSSL_FOUND)
  winpr_system_include_directory_add(${OPENSSL_INCLUDE_DIR})
  winpr_library_add_private(${OPENSSL_LIBRARIES})
endif()

if(MBEDTLS_FOUND)
  winpr_system_include_directory_add(${MBEDTLS_INCLUDE_DIR})
  winpr_library_add_private(${MBEDTLS_LIBRARIES})
endif()

if(UNIX)
  winpr_library_add_private(m)

  set(CMAKE_REQUIRED_INCLUDES backtrace.h)
  check_function_exists(backtrace BACKTRACE)
  if(NOT BACKTRACE)
    set(CMAKE_REQUIRED_LIBRARIES execinfo)
    check_function_exists(backtrace EXECINFO)
    if(EXECINFO)
      winpr_library_add_private(execinfo)
    endif()
  endif()
endif()

if(WIN32)
  winpr_library_add_public(dbghelp)
endif()

if(BUILD_TESTING)
  add_subdirectory(test)
endif()
