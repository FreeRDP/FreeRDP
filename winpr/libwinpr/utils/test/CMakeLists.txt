set(MODULE_NAME "TestWinPRUtils")
set(MODULE_PREFIX "TEST_WINPR_UTILS")

disable_warnings_for_directory(${CMAKE_CURRENT_BINARY_DIR})

set(${MODULE_PREFIX}_DRIVER ${MODULE_NAME}.c)

set(${MODULE_PREFIX}_TESTS
    TestIni.c
    TestNTLM.c
    TestVersion.c
    TestImage.c
    TestBacktrace.c
    TestQueue.c
    TestPrint.c
    TestPubSub.c
    TestStream.c
    TestBitStream.c
    TestArrayList.c
    TestLinkedList.c
    TestListDictionary.c
    TestCmdLine.c
    TestASN1.c
    TestSAM.c
    TestWLog.c
    TestWLogCallback.c
    TestWLogTags.c
    TestWLogConsoleFlush.c
    TestHashTable.c
    TestBufferPool.c
    TestStreamPool.c
    TestMessageQueue.c
    TestMessagePipe.c
    TestI18n.c
    TestCom.c
)

if(WINPR_UTILS_IMAGE_DIBv5 AND BUILD_TESTING_INTERNAL)
  list(APPEND ${MODULE_PREFIX}_TESTS TestDIBv5.c)
endif()

if(WITH_WINPR_JSON)
  list(APPEND ${MODULE_PREFIX}_TESTS TestCommandLineToCommaSeparatedValues.c TestJson.c)
endif()

if(WITH_LODEPNG)
  list(APPEND ${MODULES_PREFIX}_TESTS TestImage.c)
endif()

create_test_sourcelist(${MODULE_PREFIX}_SRCS ${${MODULE_PREFIX}_DRIVER} ${${MODULE_PREFIX}_TESTS})

set(FUZZERS TestFuzzCredSSP_Asn1.c TestFuzzImage.c)

add_compile_definitions(TEST_SOURCE_PATH="${CMAKE_CURRENT_SOURCE_DIR}")
add_compile_definitions(TEST_BINARY_PATH="${CMAKE_CURRENT_BINARY_DIR}")

add_executable(${MODULE_NAME} ${${MODULE_PREFIX}_SRCS})

target_link_libraries(${MODULE_NAME} PRIVATE winpr)

include(AddFuzzerTest)
add_fuzzer_test("${FUZZERS}" "winpr")

target_compile_definitions(
  ${MODULE_NAME} PRIVATE TEST_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}"
                         TEST_STREAMPOOL_SIZE_LIMIT=${STREAMPOOL_SIZE_LIMIT}
)
set_target_properties(${MODULE_NAME} PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${TESTING_OUTPUT_DIRECTORY}")

foreach(test ${${MODULE_PREFIX}_TESTS})
  get_filename_component(TestName ${test} NAME_WE)
  add_test(NAME ${TestName} COMMAND ${MODULE_NAME} ${TestName})
endforeach()

set_property(TARGET ${MODULE_NAME} PROPERTY FOLDER "WinPR/Test")

add_executable(img-cnv img-cnv.c)
target_link_libraries(img-cnv PRIVATE winpr)
