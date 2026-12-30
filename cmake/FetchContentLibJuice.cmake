# libjuice for WITH_LIBJUICE: an installed copy if there is one, otherwise the release below,
# downloaded and built into libfreerdp. Debian and Ubuntu do not package libjuice.
#
# Without an installed copy, the target freerdp-libjuice is an object library: libfreerdp takes its
# objects, so nothing new is installed or exported, and a test can link it for an agent of its own.

set(LIBJUICE_FETCH_VERSION 1.7.6)
set(LIBJUICE_FETCH_SHA256 eeff67ebd5c163e219d93dc1957ec0c60bf9d9e3df5fcf4e7560fdd71d4db062)

# 1.7.1 keeps the agent alive when many datagrams arrive at once, 1.7.3 fixes the lookup of TURN
# channels. An older installed copy is not used.
set(LIBJUICE_MIN_VERSION 1.7.3)

find_package(LibJuice ${LIBJUICE_MIN_VERSION} CONFIG QUIET)
if(LibJuice_FOUND)
  message(STATUS "libjuice: using the installed ${LibJuice_VERSION} (${LibJuice_DIR})")
  set_target_properties(LibJuice::LibJuice PROPERTIES IMPORTED_GLOBAL TRUE)
  freerdp_library_add(LibJuice::LibJuice)
  freerdp_pc_add_library_private("juice")
elseif(WITH_LIBJUICE_FETCH)
  if(CMAKE_VERSION VERSION_LESS 3.18)
    message(FATAL_ERROR "libjuice ${LIBJUICE_MIN_VERSION} or later is not installed and building it in place needs "
                        "CMake 3.18: install libjuice, set LibJuice_DIR, or turn off WITH_LIBJUICE"
    )
  endif()
  message(STATUS "libjuice: no installed ${LIBJUICE_MIN_VERSION} or later, building ${LIBJUICE_FETCH_VERSION} in place")

  if(POLICY CMP0135)
    cmake_policy(SET CMP0135 NEW)
  endif()
  include(FetchContent)
  # A SOURCE_SUBDIR without a CMakeLists.txt: FetchContent only unpacks, libjuice's own project,
  # with its shared library and its install rules, is not added.
  FetchContent_Declare(
    libjuice URL https://github.com/paullouisageneau/libjuice/archive/refs/tags/v${LIBJUICE_FETCH_VERSION}.tar.gz
    URL_HASH SHA256=${LIBJUICE_FETCH_SHA256} SOURCE_SUBDIR "no-project"
  )
  FetchContent_MakeAvailable(libjuice)
  # FETCHCONTENT_FULLY_DISCONNECTED, as distribution builds set it, downloads nothing and reports nothing
  if(NOT EXISTS "${libjuice_SOURCE_DIR}/src/juice.c")
    message(FATAL_ERROR "no libjuice sources in '${libjuice_SOURCE_DIR}': install libjuice ${LIBJUICE_MIN_VERSION} "
                        "or later, set FETCHCONTENT_SOURCE_DIR_LIBJUICE to its sources, or turn off WITH_LIBJUICE"
    )
  endif()

  file(GLOB LIBJUICE_FETCH_SOURCES "${libjuice_SOURCE_DIR}/src/*.c")
  add_library(freerdp-libjuice OBJECT ${LIBJUICE_FETCH_SOURCES})
  set_target_properties(
    freerdp-libjuice PROPERTIES C_STANDARD 11 POSITION_INDEPENDENT_CODE ON C_VISIBILITY_PRESET hidden C_CLANG_TIDY ""
  )
  target_include_directories(freerdp-libjuice SYSTEM PUBLIC "${libjuice_SOURCE_DIR}/include")
  target_include_directories(
    freerdp-libjuice PRIVATE "${libjuice_SOURCE_DIR}/include/juice" "${libjuice_SOURCE_DIR}/src"
  )
  # As libjuice's CMakeLists.txt builds its static library, without the TURN/STUN server
  target_compile_definitions(freerdp-libjuice PUBLIC JUICE_STATIC)
  target_compile_definitions(freerdp-libjuice PRIVATE JUICE_EXPORTS NO_SERVER USE_NETTLE=0)
  if(WIN32)
    target_compile_definitions(freerdp-libjuice PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX _CRT_SECURE_NO_WARNINGS)
  endif()
  # libjuice's code, not ours: no warnings from it
  if(MSVC)
    target_compile_options(freerdp-libjuice PRIVATE /w)
  else()
    target_compile_options(freerdp-libjuice PRIVATE -w)
  endif()
  find_package(Threads REQUIRED)
  target_link_libraries(freerdp-libjuice PUBLIC Threads::Threads)
  if(WIN32)
    target_link_libraries(freerdp-libjuice PUBLIC ws2_32 bcrypt)
  endif()

  # libjuice is under the MPL-2.0: who gets a libfreerdp with its objects is told where the source is
  file(READ "${libjuice_SOURCE_DIR}/LICENSE" LIBJUICE_LICENSE)
  file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/LICENSE.libjuice.txt"
       "libfreerdp contains libjuice ${LIBJUICE_FETCH_VERSION}, unmodified. Its source code is available at\n"
       "https://github.com/paullouisageneau/libjuice/tree/v${LIBJUICE_FETCH_VERSION}\n"
       "under the terms of the Mozilla Public License 2.0:\n\n" "${LIBJUICE_LICENSE}"
  )
  install(FILES "${CMAKE_CURRENT_BINARY_DIR}/LICENSE.libjuice.txt" DESTINATION ${CMAKE_INSTALL_DOCDIR})

  freerdp_object_library_add(freerdp-libjuice)
  freerdp_include_directory_add("${libjuice_SOURCE_DIR}/include")
  freerdp_definition_add(JUICE_STATIC)
  freerdp_library_add(Threads::Threads)
  if(WIN32)
    freerdp_library_add(ws2_32 bcrypt)
  endif()
else()
  message(
    FATAL_ERROR
      "libjuice ${LIBJUICE_MIN_VERSION} or later not found: install it, set LibJuice_DIR, turn on WITH_LIBJUICE_FETCH "
      "to build it in place, or turn off WITH_LIBJUICE"
  )
endif()
