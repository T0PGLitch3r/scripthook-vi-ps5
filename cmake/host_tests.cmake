# PS5 code that runs on the desktop: unit tests of the pure loader/runtime logic, and the PS5 runtime +
# a mod linked as one desktop program (the same "dry run" a console runs). No console, no game.
shvi_engine_library()

set(R ${SHVI_PS5_RUNTIME_DIR})
set(P ${SHVI_PS5_PAYLOAD_DIR})
set(T ${CMAKE_CURRENT_SOURCE_DIR}/tests/ps5)

# shvi_ps5_test(<name> <test sources...> [CXX] [ENGINE] [INC <dirs...>])
function(shvi_ps5_test name)
  cmake_parse_arguments(A "CXX;ENGINE" "" "SOURCES;INC" ${ARGN})
  add_executable(shvi_ps5_${name}_tests ${A_SOURCES})
  if(A_CXX OR A_ENGINE)
    _shvi_target_defaults(shvi_ps5_${name}_tests)
  endif()
  target_include_directories(shvi_ps5_${name}_tests PRIVATE ${A_INC})
  if(A_ENGINE)
    target_link_libraries(shvi_ps5_${name}_tests PRIVATE shvi_engine)
  endif()
  add_test(NAME ps5_${name} COMMAND shvi_ps5_${name}_tests)
endfunction()

# Runtime: menu renderer, GPU overlay, Scaleform scene builder, native backend, flip buffers, pad mapping.
shvi_ps5_test(draw ENGINE SOURCES ${T}/draw_tests.cpp ${R}/draw.cpp INC ${R})
shvi_ps5_test(gpu_overlay ENGINE SOURCES ${T}/gpu_overlay_tests.cpp ${R}/gpu_overlay.cpp ${R}/draw.cpp INC ${R})
shvi_ps5_test(scaleform ENGINE SOURCES ${T}/scaleform_tests.cpp ${R}/draw_scaleform.cpp INC ${R})
shvi_ps5_test(natives ENGINE SOURCES ${T}/natives_tests.cpp ${R}/natives_ps5.cpp ${R}/native_call.c INC ${R})
shvi_ps5_test(native_task ENGINE SOURCES ${T}/native_task_tests.cpp ${R}/script_ps5.cpp ${R}/natives_ps5.cpp ${R}/native_call.c INC ${R})
shvi_ps5_test(flip SOURCES ${T}/flip_tests.c ${R}/flip.c INC ${R})
shvi_ps5_test(pad_map CXX SOURCES ${T}/pad_map_tests.cpp ${R}/pad_map.c INC ${R})
shvi_ps5_test(pad_filter CXX SOURCES ${T}/pad_filter_tests.cpp INC ${R})

# Loader payload: game process selection, detours, ELF analysis, game profile, signature scan,
# native-call layout, game resolve.
if(NOT WIN32) # proc.h uses POSIX pid_t
  shvi_ps5_test(proc SOURCES ${CMAKE_CURRENT_SOURCE_DIR}/platforms/ps5/tests/test_proc.c ${P}/proc_select.c INC ${P})
endif()
shvi_ps5_test(detour SOURCES ${T}/detour_tests.c ${P}/detour.c INC ${P})
shvi_ps5_test(elfmap SOURCES ${T}/elfmap_tests.c ${P}/elfmap.c INC ${P})
shvi_ps5_test(profile SOURCES ${T}/profile_tests.c ${P}/profile.c INC ${P})
shvi_ps5_test(scan SOURCES ${T}/scan_tests.c ${P}/scan.c ${P}/profile.c INC ${P})
shvi_ps5_test(native_call SOURCES ${T}/native_call_tests.c ${R}/native_call.c ${P}/scan.c ${P}/profile.c INC ${R} ${P})
# Set SHVI_PS5_GAME_ELF=<game_prospero_master.elf> to also run it against the real image.
shvi_ps5_test(resolve ENGINE SOURCES ${T}/resolve_tests.cpp ${P}/resolve.c ${P}/scan.c ${P}/profile.c
              ${P}/targets_ps5.c ${R}/natives_ps5.cpp ${R}/native_call.c INC ${R} ${P})

# The PS5 runtime + a sample mod as one desktop program.
function(shvi_ps5_dryrun_test name mod_source)
  add_executable(${name} ${mod_source} ${SHVI_ENGINE_SOURCES} ${SHVI_PS5_RUNTIME_SOURCES})
  _shvi_target_defaults(${name})
  target_include_directories(${name} PRIVATE ${R})
  if(NOT WIN32)
    find_package(Threads REQUIRED)
    target_link_libraries(${name} PRIVATE Threads::Threads)
  endif()
  add_test(NAME ${name} COMMAND ${name} ${ARGN})
endfunction()
shvi_ps5_dryrun_test(ps5_dryrun_hello ${SHVI_ROOT}/samples/hello_engine/hello_engine.c 2)
shvi_ps5_dryrun_test(ps5_dryrun_trainer ${SHVI_ROOT}/samples/trainer/trainer_main.cpp 3 menu)
set_tests_properties(ps5_dryrun_hello PROPERTIES PASS_REGULAR_EXPRESSION "mod: shvi_plugin_load -> 0.*dry run done")
set_tests_properties(ps5_dryrun_trainer PROPERTIES PASS_REGULAR_EXPRESSION
                     "trainer: key open -> menu open.*menu frame: [1-9][0-9]* item.*dry run done, 180 frames, 1 script")

# self2elf (platforms/ps5/tools): the game-dump converter the resolve tests and docs use.
find_package(Python3 COMPONENTS Interpreter)
if(Python3_FOUND)
  add_test(NAME ps5_self2elf COMMAND ${Python3_EXECUTABLE} -m unittest discover -s tests -v
           WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}/platforms/ps5)
endif()
