find_program(XVFB_RUN_EXECUTABLE xvfb-run)
if(XVFB_RUN_EXECUTABLE)
  add_executable(TestX11RailConfigure TestX11RailConfigure.c)
  target_link_libraries(TestX11RailConfigure PRIVATE xfreerdp-client)
  add_test(NAME TestX11RailConfigure COMMAND ${XVFB_RUN_EXECUTABLE} -a -s "-screen 0 1280x1024x24 -nolisten tcp"
                                             $<TARGET_FILE:TestX11RailConfigure>
  )
endif()

if(XVFB_RUN_EXECUTABLE AND WITH_XEXT AND X11_Xext_FOUND AND X11_Xtst_FOUND)
  add_executable(TestX11RailResize TestX11RailResize.c)
  target_link_libraries(TestX11RailResize PRIVATE xfreerdp-client ${X11_Xext_LIB} ${X11_Xtst_LIB} ${CMAKE_DL_LIBS})
  add_test(NAME TestX11RailResize COMMAND ${XVFB_RUN_EXECUTABLE} -a -s "-screen 0 1280x1024x24 -nolisten tcp"
                                          $<TARGET_FILE:TestX11RailResize>
  )
  add_test(NAME TestX11RailResize-state-changes
           COMMAND ${XVFB_RUN_EXECUTABLE} -a -s "-screen 0 1280x1024x24 -nolisten tcp"
                   $<TARGET_FILE:TestX11RailResize> state-changes
  )
  set_tests_properties(TestX11RailResize PROPERTIES TIMEOUT 30)
  set_tests_properties(TestX11RailResize-state-changes PROPERTIES TIMEOUT 60)
endif()

if(XVFB_RUN_EXECUTABLE AND WITH_XRANDR AND X11_Xrandr_FOUND)
  add_executable(TestX11Monitor TestX11Monitor.c)
  target_link_libraries(TestX11Monitor PRIVATE xfreerdp-client ${X11_Xrandr_LIB})
  add_test(NAME TestX11Monitor COMMAND ${XVFB_RUN_EXECUTABLE} -a -s "-screen 0 3120x1920x24 -nolisten tcp"
                                       $<TARGET_FILE:TestX11Monitor>
  )

  add_executable(TestX11Disp TestX11Disp.c)
  target_link_libraries(TestX11Disp PRIVATE xfreerdp-client ${X11_Xrandr_LIB})
  add_test(NAME TestX11Disp COMMAND ${XVFB_RUN_EXECUTABLE} -a -s "-screen 0 3120x1920x24 -nolisten tcp"
                                    $<TARGET_FILE:TestX11Disp>
  )
  set_tests_properties(TestX11Disp PROPERTIES TIMEOUT 30)
endif()

add_executable(TestX11RailSizeHints TestX11RailSizeHints.c)
target_link_libraries(TestX11RailSizeHints PRIVATE xfreerdp-client)
if(XVFB_RUN_EXECUTABLE)
  add_test(NAME TestX11RailSizeHints COMMAND ${XVFB_RUN_EXECUTABLE} -a -s "-screen 0 640x480x24 -nolisten tcp"
                                             $<TARGET_FILE:TestX11RailSizeHints>
  )
else()
  add_test(NAME TestX11RailSizeHints COMMAND TestX11RailSizeHints)
endif()
set_tests_properties(TestX11RailSizeHints PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 30)

add_executable(TestX11DeferredAlt TestX11DeferredAlt.c)
target_link_libraries(TestX11DeferredAlt PRIVATE xfreerdp-client)
add_test(NAME TestX11DeferredAlt COMMAND TestX11DeferredAlt)

add_executable(TestX11CmdLine TestX11CmdLine.c)
target_link_libraries(TestX11CmdLine PRIVATE xfreerdp-client)
add_test(NAME TestX11CmdLine COMMAND TestX11CmdLine)

add_executable(TestX11RailGfxExpose TestX11RailGfxExpose.c)
target_link_libraries(TestX11RailGfxExpose PRIVATE xfreerdp-client)
foreach(
  mode
  gfx-sw
  gfx-nonsw
  gfx-argb
  legacy
  partial
  gfx-no-pixmap
  gfx-no-gc
)
  if(XVFB_RUN_EXECUTABLE)
    add_test(NAME TestX11RailGfxExpose-${mode}
             COMMAND ${XVFB_RUN_EXECUTABLE} -a -s "-screen 0 320x240x24 -nolisten tcp"
                     $<TARGET_FILE:TestX11RailGfxExpose> ${mode}
    )
  else()
    add_test(NAME TestX11RailGfxExpose-${mode} COMMAND TestX11RailGfxExpose ${mode})
  endif()
  set_tests_properties(TestX11RailGfxExpose-${mode} PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 10)
endforeach()

add_executable(TestX11RailGeometry TestX11RailGeometry.c)
target_link_libraries(TestX11RailGeometry PRIVATE xfreerdp-client)
add_test(NAME TestX11RailGeometry COMMAND TestX11RailGeometry)

file(STRINGS "${CMAKE_CURRENT_SOURCE_DIR}/TestX11RailGeometryScenarios.txt" rail_geometry_scenarios)
foreach(scenario IN LISTS rail_geometry_scenarios)
  add_test(NAME TestX11RailGeometry-${scenario} COMMAND TestX11RailGeometry ${scenario})
  set_tests_properties(TestX11RailGeometry-${scenario} PROPERTIES TIMEOUT 10)
endforeach()
