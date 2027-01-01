set(MODULE_NAME "TestCore")
set(MODULE_PREFIX "TEST_CORE")

disable_warnings_for_directory(${CMAKE_CURRENT_BINARY_DIR})

include_directories(${CMAKE_CURRENT_SOURCE_DIR})

set(DRIVER ${MODULE_NAME}.c)

set(TESTS TestVersion.c TestSettings.c TestUtils.c TestPluginServices.c TestPeerContextConfigure.c)

if(BUILD_TESTING_INTERNAL)
  list(
    APPEND
    TESTS
    TestStreamDump.c
    TestRdstls.c
    TestRdg.c
    TestServerChannels.c
    TestDisconnect.c
    TestMcs.c
    TestHttpCookies.c
    TestHttpResponse.c
    TestLicenseServer.c
    TestUpdateBitmap.c
    TestGlyphFragments.c
    TestRdpPacketLengths.c
    TestTransportWriteFail.c
    TestClientCodecs.c
    TestInputWriteFail.c
    TestInputDisconnect.c
    TestDvcInput.c
    TestRemoteSettings.c
    TestRemoteShadow.c
    TestTcp.c
    TestWebsocket.c
    TestTcpKeepsCancel.c
    TestProxyInvalidHostname.c
    TestClientChannelQueue.c
  )
  if(WITH_RDPEUDP)
    list(APPEND TESTS TestRdpUdp.c TestRdgUdp.c TestClientStaticBridge.c)
    if(WITH_LIBJUICE)
      list(APPEND TESTS TestIce.c)
    endif()
  endif()
  if(WITH_RDPEUDP_SERVER)
    list(APPEND TESTS TestServerTunnel.c TestUdpListener.c)
  endif()
endif()

set(FUZZERS TestFuzzCoreClient.c TestFuzzCoreServer.c TestFuzzCoreGateway.c TestFuzzCryptoCertificateDataSetPEM.c
            TestFuzzMcsGcc.c
)

# TestFuzzServer generates a live cert via winpr-tools (makecert).
if(NOT WIN32 AND WITH_WINPR_TOOLS)
  list(APPEND FUZZERS TestFuzzServer.c)
endif()

if(WITH_RDPEUDP_SERVER)
  list(APPEND FUZZERS TestFuzzRdpUdpServer.c TestFuzzRdpUdpTunnel.c)
endif()

# Test not compatible with package tests, disable
if(WITH_SAMPLE AND WITH_SERVER AND NOT WIN32 AND BUILD_TESTING_INTERNAL)
  add_compile_definitions(CMAKE_EXECUTABLE_SUFFIX="${CMAKE_EXECUTABLE_SUFFIX}")
  set(TESTS ${TESTS} TestConnect.c)
else()
  message("Skipping connection tests, requires BUILD_TESTING_INTERNAL, WITH_SAMPLE and WITH_SERVER set!")
endif()

# the interfaces of freerdp/wts_services.h between C and C++, when there is a
# C++ compiler
include(CheckLanguage)
check_language(CXX)
if(CMAKE_CXX_COMPILER)
  enable_language(CXX)
  list(APPEND TESTS TestWtsServicesC.c)
  set(CXX_SRCS TestWtsServicesCxx.cpp TestWtsServicesCxx.h)
endif()

create_test_sourcelist(SRCS ${DRIVER} ${TESTS})

add_executable(${MODULE_NAME} ${SRCS} ${CXX_SRCS})

if(WITH_RESOURCE_VERSIONING)
  target_compile_definitions(${MODULE_NAME} PRIVATE WITH_RESOURCE_VERSIONING)
endif()
if(FREERDP_USE_VENDOR_PRODUCT_CONFIG_DIR)
  target_compile_definitions(${MODULE_NAME} PRIVATE FREERDP_USE_VENDOR_PRODUCT_CONFIG_DIR)
endif()
if(WITH_FULL_CONFIG_PATH)
  add_compile_definitions(WITH_FULL_CONFIG_PATH)
endif()

add_compile_definitions(TESTING_OUTPUT_DIRECTORY="${PROJECT_BINARY_DIR}")
add_compile_definitions(TESTING_SRC_DIRECTORY="${PROJECT_SOURCE_DIR}")

# TestCore optionally uses winpr-tools: TestUdpListener requires makecert to create a
# certificate for its tunnel test; otherwise, that test is omitted.
target_link_libraries(${MODULE_NAME} PRIVATE freerdp-client ${OPENSSL_LIBRARIES})
if(WITH_LIBJUICE AND BUILD_TESTING_INTERNAL)
  # TestIce plays the host with a libjuice agent of its own
  if(TARGET freerdp-libjuice)
    target_link_libraries(${MODULE_NAME} PRIVATE freerdp-libjuice)
  else()
    target_link_libraries(${MODULE_NAME} PRIVATE LibJuice::LibJuice)
  endif()
endif()
if(WITH_WINPR_TOOLS AND WITH_RDPEUDP_SERVER AND BUILD_TESTING_INTERNAL)
  target_link_libraries(${MODULE_NAME} PRIVATE winpr-tools)
  target_compile_definitions(${MODULE_NAME} PRIVATE WITH_WINPR_TOOLS)
endif()
set(CORE_FUZZER_LIBS freerdp-client ${OPENSSL_LIBRARIES})
if(WITH_WINPR_TOOLS)
  list(APPEND CORE_FUZZER_LIBS winpr-tools)
endif()

include(AddFuzzerTest)
add_fuzzer_test("${FUZZERS}" "${CORE_FUZZER_LIBS}")

# Seed corpus generator for the test TestFuzzServer, used to (re)generate the
# seed corpus. Requires the client library, POSIX sockets, and winpr-tools
# (makecert).
if(NOT WIN32 AND WITH_WINPR_TOOLS AND (WITH_CLIENT_COMMON OR WITH_CLIENT))
  find_package(Threads REQUIRED)
  add_executable(TestFuzzServerSeedGen TestFuzzServerSeedGen.c)
  target_link_libraries(TestFuzzServerSeedGen freerdp-client winpr-tools Threads::Threads)
  set_target_properties(TestFuzzServerSeedGen PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${TESTING_OUTPUT_DIRECTORY}")
  set_property(TARGET TestFuzzServerSeedGen PROPERTY FOLDER "FreeRDP/Core/Test")
endif()

set_target_properties(${MODULE_NAME} PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${TESTING_OUTPUT_DIRECTORY}")

foreach(test ${TESTS})
  get_filename_component(TestName ${test} NAME_WE)
  add_test(NAME ${TestName} COMMAND ${MODULE_NAME} ${TestName})
endforeach()

set_property(TARGET ${MODULE_NAME} PROPERTY FOLDER "FreeRDP/Core/Test")
