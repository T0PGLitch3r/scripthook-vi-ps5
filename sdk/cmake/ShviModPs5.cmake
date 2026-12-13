# ScriptHook VI for PS5 - build a mod (and the loader payload) for the console.
#
#   cmake_minimum_required(VERSION 3.24)
#   project(my_mod LANGUAGES C CXX)
#   set(SHVI_ROOT <scripthook-vi checkout or unpacked shvi-sdk>)   # optional, see below
#   include(<this repo>/sdk/cmake/ShviModPs5.cmake)
#   shvi_add_mod(my_mod SOURCES src/main.cpp)
#
#   cmake -S . -B build/ps5 -DCMAKE_TOOLCHAIN_FILE=<this repo>/sdk/cmake/toolchains/ps5.cmake
#
# The main SDK (modpapi/scripthook-vi) builds win64 and sim only. This file adds the ps5 platform on top
# of it: the portable engine and headers come from SHVI_ROOT, the PS5 runtime and loader from this repo
# (SHVI_PS5_ROOT).
#
#   SHVI_PLATFORM=ps5   shvi_add_mod() -> <mod>.elf: one self-contained image (mod + PS5 runtime + engine)
#                       shvi_add_ps5_loader() -> ScriptHookVI.elf and shvi_loader.elf
#   anything else       the main SDK's ShviMod.cmake (sim on Linux/macOS, win64 with MSVC); the PS5
#                       runtime sources are still listed so host tests can build them.
include_guard(GLOBAL)

get_filename_component(SHVI_PS5_ROOT "${CMAKE_CURRENT_LIST_DIR}/../.." ABSOLUTE)
if(NOT SHVI_ROOT)
  if(EXISTS "${SHVI_PS5_ROOT}/sdk/include/shvi/shvi.h")
    # shvi-sdk-ps5 unpacked over shvi-sdk: engine and PS5 files share one tree.
    set(SHVI_ROOT "${SHVI_PS5_ROOT}")
  else()
    # this repository: the engine is the vendor/scripthook-vi submodule.
    set(SHVI_ROOT "${SHVI_PS5_ROOT}/vendor/scripthook-vi")
  endif()
endif()
get_filename_component(SHVI_ROOT "${SHVI_ROOT}" ABSOLUTE)
if(NOT EXISTS "${SHVI_ROOT}/sdk/include/shvi/shvi.h")
  message(FATAL_ERROR "ScriptHook VI not found at SHVI_ROOT='${SHVI_ROOT}'. "
                      "Run: git submodule update --init (or set SHVI_ROOT to an unpacked shvi-sdk).")
endif()

set(SHVI_PS5_RUNTIME_DIR "${SHVI_PS5_ROOT}/platforms/ps5/runtime")
set(SHVI_PS5_PAYLOAD_DIR "${SHVI_PS5_ROOT}/platforms/ps5/payload")
set(SHVI_PS5_RUNTIME_SOURCES
  ${SHVI_PS5_RUNTIME_DIR}/runtime.cpp
  ${SHVI_PS5_RUNTIME_DIR}/runtime_main.cpp
  ${SHVI_PS5_RUNTIME_DIR}/draw.cpp
  ${SHVI_PS5_RUNTIME_DIR}/draw_scaleform.cpp
  ${SHVI_PS5_RUNTIME_DIR}/gpu_overlay.cpp
  ${SHVI_PS5_RUNTIME_DIR}/hooks.cpp
  ${SHVI_PS5_RUNTIME_DIR}/native_call.c
  ${SHVI_PS5_RUNTIME_DIR}/natives_ps5.cpp
  ${SHVI_PS5_RUNTIME_DIR}/script_ps5.cpp
  ${SHVI_PS5_RUNTIME_DIR}/pad_map.c
  ${SHVI_PS5_RUNTIME_DIR}/flip.c)

if(NOT SHVI_PLATFORM STREQUAL "ps5")
  # Host build: the main SDK owns the platform, the engine library, the simulator and shvi_add_mod().
  include("${SHVI_ROOT}/sdk/cmake/ShviMod.cmake")
  function(shvi_add_ps5_loader)
  endfunction()
  return()
endif()

# ---------------------------------------------------------------------------------------------- ps5
set(SHVI_SDK_INCLUDE "${SHVI_ROOT}/sdk/include")
set(SHVI_ENGINE_SOURCES
  ${SHVI_ROOT}/src/engine/host.cpp
  ${SHVI_ROOT}/src/engine/scheduler.cpp
  ${SHVI_ROOT}/src/engine/draw.cpp)

function(_shvi_target_defaults tgt)
  set_target_properties(${tgt} PROPERTIES CXX_STANDARD 20 CXX_STANDARD_REQUIRED ON C_STANDARD 11)
  target_include_directories(${tgt} PRIVATE ${SHVI_SDK_INCLUDE} ${SHVI_ROOT}/src)
  target_compile_definitions(${tgt} PRIVATE SHVI_PLATFORM_PS5=1)
  target_compile_options(${tgt} PRIVATE -fPIC)
endfunction()

# The simulator does not run PS5 images; kept so projects shared with sim/win64 configure unchanged.
function(shvi_engine_library)
endfunction()
function(shvi_sim_runner)
endfunction()

# shvi_add_mod(<name> SOURCES <files...> [INCLUDES <dirs...>] [DEFINES <defs...>] [LIBS <libs...>]
#              [SIM_ARGS <ignored>] [NO_INSTALL])
function(shvi_add_mod name)
  cmake_parse_arguments(M "NO_INSTALL" "" "SOURCES;INCLUDES;DEFINES;LIBS;SIM_ARGS" ${ARGN})
  if(NOT M_SOURCES)
    message(FATAL_ERROR "shvi_add_mod(${name}): SOURCES is required")
  endif()
  # One image: mod + runtime + engine, in the payload ELF format the console's ELF loader runs.
  add_executable(${name} ${M_SOURCES} ${SHVI_ENGINE_SOURCES} ${SHVI_PS5_RUNTIME_SOURCES})
  set_target_properties(${name} PROPERTIES SUFFIX ".elf")
  _shvi_target_defaults(${name})
  target_include_directories(${name} PRIVATE ${SHVI_PS5_RUNTIME_DIR})
  # Export only the runtime entry points (shvi_ps5_*) into .dynsym so the loader can find them by name.
  # --export-dynamic exported ~24,500 symbols and GTA VI's mmap refused the 7 MB image (proven on hardware).
  target_link_options(${name} PRIVATE -Wl,--dynamic-list=${SHVI_PS5_RUNTIME_DIR}/exports.list)
  set_property(TARGET ${name} APPEND PROPERTY LINK_DEPENDS ${SHVI_PS5_RUNTIME_DIR}/exports.list)
  # The image is mapped into the game's few free MiB: optimise for size and drop unreferenced code/data.
  target_compile_options(${name} PRIVATE -Os -ffunction-sections -fdata-sections)
  target_link_options(${name} PRIVATE -Wl,--gc-sections)
  if(M_INCLUDES)
    target_include_directories(${name} PRIVATE ${M_INCLUDES})
  endif()
  if(M_DEFINES)
    target_compile_definitions(${name} PRIVATE ${M_DEFINES})
  endif()
  if(M_LIBS)
    target_link_libraries(${name} PRIVATE ${M_LIBS})
  endif()
  if(NOT M_NO_INSTALL)
    install(TARGETS ${name} RUNTIME DESTINATION ps5/shvi/mods)
  endif()
endfunction()

# shvi_add_ps5_loader(): the payloads sent to the console's ELF loader (elfldr, port 9021):
#   ScriptHookVI.elf  finds the game, maps the mod image from /data/shvi/mods/, starts the runtime in
#                     the game and installs the in-game hooks (what players send)
#   shvi_loader.elf   the same code in its injection-test mode (development)
function(shvi_add_ps5_loader)
  if(TARGET shvi_loader)
    return()
  endif()
  set(P ${SHVI_PS5_PAYLOAD_DIR})
  set(srcs ${P}/main.c ${P}/proc.c ${P}/proc_select.c ${P}/inject.c ${P}/detour.c
           ${P}/elfmap.c ${P}/dynsym.c ${P}/imgmap.c ${P}/profile.c ${P}/hooks.c ${P}/notify.c
           ${P}/target.c ${P}/scan.c ${P}/resolve.c ${P}/targets_ps5.c
           # the ptrace-free transport and the loader.log file logging (v14/v15)
           ${P}/kcall.c ${P}/klogfile.c ${P}/state.c
           # the native handler-id check and sweep (resolve.c), shared with the runtime
           ${SHVI_PS5_RUNTIME_DIR}/native_call.c)
  add_executable(shvi_loader ${srcs})
  add_executable(shvi_run ${srcs})
  target_compile_definitions(shvi_run PRIVATE SHVI_FORCE_RUN)
  set_target_properties(shvi_loader PROPERTIES SUFFIX ".elf" C_STANDARD 11)
  set_target_properties(shvi_run PROPERTIES OUTPUT_NAME ScriptHookVI SUFFIX ".elf" C_STANDARD 11)
  # every klog_printf in the loader also goes to /data/shvi/loader.log (klogfile.h)
  target_compile_options(shvi_loader PRIVATE -Wall -Wextra -O2 -include ${P}/klogfile.h)
  target_compile_options(shvi_run PRIVATE -Wall -Wextra -O2 -include ${P}/klogfile.h)
  install(TARGETS shvi_loader shvi_run RUNTIME DESTINATION ps5)
endfunction()
