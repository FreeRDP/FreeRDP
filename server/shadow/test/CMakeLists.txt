set(MODULE_NAME "TestShadow")
set(MODULE_PREFIX "TEST_SHADOW")

disable_warnings_for_directory(${CMAKE_CURRENT_BINARY_DIR})

set(${MODULE_PREFIX}_DRIVER ${MODULE_NAME}.c)

set(${MODULE_PREFIX}_TESTS
    TestShadowCaptureCompare.c
    TestShadowCaptureGeometry.c
    TestShadowClipRange.c
    TestShadowCodecOptions.c
    TestShadowInputSync.c
    TestShadowInputKeys.c
    TestShadowMonitorLayout.c
    TestShadowServerOptions.c
    TestShadowWdsPort.c
    TestShadowBindAddress.c
)

if(WIN32)
  list(APPEND ${MODULE_PREFIX}_TESTS TestShadowClipBacking.c)
endif()

# the shared clipboard code is private to the library: its file is built in, a static library
# brings it itself
set(TEST_SHADOW_CLIPRDR_SRCS "")
if(CHANNEL_CLIPRDR_SERVER)
  list(APPEND ${MODULE_PREFIX}_TESTS TestShadowClipboardOwner.c)
  if(BUILD_SHARED_LIBS)
    set(TEST_SHADOW_CLIPRDR_SRCS ../shadow_cliprdr.c)
  endif()
endif()

if(WITH_GFX_AZURE)
  list(APPEND ${MODULE_PREFIX}_TESTS TestShadowEncoderHevc.c)
endif()

create_test_sourcelist(${MODULE_PREFIX}_SRCS ${${MODULE_PREFIX}_DRIVER} ${${MODULE_PREFIX}_TESTS})

# the bind-address parser is private to the library: its file is built in
add_executable(${MODULE_NAME} ${${MODULE_PREFIX}_SRCS} ../shadow_bind.c ${TEST_SHADOW_CLIPRDR_SRCS})

target_link_libraries(${MODULE_NAME} PRIVATE freerdp-shadow freerdp-server freerdp winpr)

set_target_properties(${MODULE_NAME} PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${TESTING_OUTPUT_DIRECTORY}")

foreach(test ${${MODULE_PREFIX}_TESTS})
  get_filename_component(TestName ${test} NAME_WE)
  add_test(NAME ${TestName} COMMAND ${MODULE_NAME} ${TestName})
endforeach()

set_property(TARGET ${MODULE_NAME} PROPERTY FOLDER "Server/shadow/Test")
