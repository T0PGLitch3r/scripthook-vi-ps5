# ScriptHook VI for PS5. The engine, SDK headers and samples come from the main repository
# (vendor/scripthook-vi, a submodule); the PS5 runtime, loader payload and their tests live here.
#
#   console  cmake -S . -B build/ps5 -DCMAKE_TOOLCHAIN_FILE=sdk/cmake/toolchains/ps5.cmake
#            -> ScriptHookVI.elf, shvi_loader.elf and the samples as mod images (<mod>.elf)
#   host     cmake -S . -B build/host        (Linux/macOS clang or gcc; Windows MSVC)
#            -> the PS5 unit tests and the runtime "dry run" on the desktop (ctest)
cmake_minimum_required(VERSION 3.24)
project(scripthook_vi_ps5 VERSION 0.4.0 LANGUAGES C CXX) # x-release-please-version

include(sdk/cmake/ShviModPs5.cmake)
message(STATUS "ScriptHook VI PS5 ${PROJECT_VERSION}, platform ${SHVI_PLATFORM}, engine ${SHVI_ROOT}")
enable_testing()

if(SHVI_PLATFORM STREQUAL "ps5")
  shvi_add_mod(hello_engine SOURCES ${SHVI_ROOT}/samples/hello_engine/hello_engine.c)
  shvi_add_mod(menu_demo SOURCES ${SHVI_ROOT}/samples/menu_demo/menu_demo.cpp)
  shvi_add_mod(trainer SOURCES ${SHVI_ROOT}/samples/trainer/trainer_main.cpp)
  shvi_add_ps5_loader()
  return()
endif()

include(cmake/host_tests.cmake)
