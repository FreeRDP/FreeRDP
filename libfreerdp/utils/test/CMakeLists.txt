set(MODULE_NAME "TestFreeRDPUtils")
set(MODULE_PREFIX "TEST_FREERDP_UTILS")

disable_warnings_for_directory(${CMAKE_CURRENT_BINARY_DIR})

set(${MODULE_PREFIX}_DRIVER ${MODULE_NAME}.c)

set(${MODULE_PREFIX}_TESTS
    TestRingBuffer.c
    TestPodArrays.c
    TestEncodedTypes.c
    TestSmartcardPack.c
    TestSmartcardOperations.c
    TestSignalCleanupHandlers.c
    TestSignalEarlyTerm.c
)

set(FUZZERS TestFuzzSmartcardOperations.c)

create_test_sourcelist(${MODULE_PREFIX}_SRCS ${${MODULE_PREFIX}_DRIVER} ${${MODULE_PREFIX}_TESTS})

add_executable(${MODULE_NAME} ${${MODULE_PREFIX}_SRCS})

target_link_libraries(${MODULE_NAME} PRIVATE freerdp winpr)
if(NOT WIN32)
  target_link_libraries(${MODULE_NAME} PRIVATE m)
endif()

include(AddFuzzerTest)
add_fuzzer_test("${FUZZERS}" "freerdp winpr")

set_target_properties(${MODULE_NAME} PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${TESTING_OUTPUT_DIRECTORY}")

foreach(test ${${MODULE_PREFIX}_TESTS})
  get_filename_component(TestName ${test} NAME_WE)
  add_test(NAME ${TestName} COMMAND ${MODULE_NAME} ${TestName})
endforeach()
set_tests_properties(TestSmartcardOperations PROPERTIES TIMEOUT 30)

set_property(TARGET ${MODULE_NAME} PROPERTY FOLDER "FreeRDP/Test")
