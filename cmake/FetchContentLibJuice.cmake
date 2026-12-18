# libjuice for WITH_LIBJUICE: an installed copy if there is one, otherwise the release below,
# downloaded and built into libfreerdp. Debian and Ubuntu do not package libjuice.
#
# Without an installed copy, the target freerdp-libjuice is an object library: libfreerdp takes its
# objects, so nothing new is installed or exported, and a test can link it for an agent of its own.

set(LIBJUICE_FETCH_VERSION 1.7.6)
set(LIBJUICE_FETCH_SHA256 eeff67ebd5c163e219d93dc1957ec0c60bf9d9e3df5fcf4e7560fdd71d4db062)

find_package(LibJuice CONFIG QUIET)
if(LibJuice_FOUND)
  message(STATUS "libjuice: using the installed ${LibJuice_VERSION} (${LibJuice_DIR})")
  set_target_properties(LibJuice::LibJuice PROPERTIES IMPORTED_GLOBAL TRUE)
  freerdp_library_add(LibJuice::LibJuice)
  freerdp_pc_add_library_private("juice")
elseif(WITH_LIBJUICE_FETCH)
  if(CMAKE_VERSION VERSION_LESS 3.18)
    message(FATAL_ERROR "libjuice is not installed and building it in place needs CMake 3.18: "
                        "install libjuice, set LibJuice_DIR, or turn off WITH_LIBJUICE"
    )
  endif()
  message(STATUS "libjuice: not installed, building ${LIBJUICE_FETCH_VERSION} in place")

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

  freerdp_object_library_add(freerdp-libjuice)
  freerdp_include_directory_add("${libjuice_SOURCE_DIR}/include")
  freerdp_definition_add(JUICE_STATIC)
  freerdp_library_add(Threads::Threads)
  if(WIN32)
    freerdp_library_add(ws2_32 bcrypt)
  endif()
else()
  message(FATAL_ERROR "libjuice not found: install it, set LibJuice_DIR, turn on WITH_LIBJUICE_FETCH "
                      "to build it in place, or turn off WITH_LIBJUICE"
  )
endif()
