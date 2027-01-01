if(BUILD_TESTING)
  set(MODULE_NAME "TestRdpgfxClose")
  set(TESTS TestRdpgfxChannelClose.c)

  create_test_sourcelist(SRCS ${MODULE_NAME}.c ${TESTS})
  add_executable(${MODULE_NAME} ${SRCS})
  target_link_libraries(${MODULE_NAME} PRIVATE winpr freerdp freerdp-client)
  set_target_properties(${MODULE_NAME} PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${TESTING_OUTPUT_DIRECTORY}")

  foreach(test ${TESTS})
    get_filename_component(TestName ${test} NAME_WE)
    add_test(NAME ${TestName} COMMAND ${MODULE_NAME} ${TestName})
  endforeach()

  set_property(TARGET ${MODULE_NAME} PROPERTY FOLDER "FreeRDP/Channel/Test")
endif()

set(FUZZER_NAME TestFuzzChannelRdpgfx)

include(AddFuzzerTest)
add_fuzzer_test(${FUZZER_NAME} "winpr freerdp freerdp-client")
