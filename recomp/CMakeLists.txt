cmake_minimum_required(VERSION 3.16)
# Default to an optimized build. (Must be set before project(): some toolchains, such as clang on
# Windows, otherwise pick Debug and compile the runtime at -O0.)
if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE RelWithDebInfo CACHE STRING "Build type" FORCE)
endif()
project(sfa_recomp C)

# SFA_GAME: the disc this build runs, GF7E01 (USA) or GF7P01 (Europe). Another version than the USA one
# needs `python recomp/tools/ppcrecomp.py --version GF7P01`, and its runtime is a copy of recomp/runtime
# with the US addresses translated (tools/port_runtime.py, run at build time).
set(SFA_GAME "GF7E01" CACHE STRING "Game version: GF7E01 (USA) or GF7P01 (Europe)")
# Generated sources come from: python recomp/tools/ppcrecomp.py [--version ${SFA_GAME}]
set(GENERATED_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../build/${SFA_GAME}/recomp" CACHE PATH "ppcrecomp.py output")
if(NOT EXISTS "${GENERATED_DIR}/sources.txt")
  message(FATAL_ERROR "Run `python recomp/tools/ppcrecomp.py` first (no ${GENERATED_DIR}/sources.txt)")
endif()

file(STRINGS "${GENERATED_DIR}/sources.txt" GENERATED_SOURCES)
# Re-run configure whenever the generator's file list changes.
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${GENERATED_DIR}/sources.txt")
list(TRANSFORM GENERATED_SOURCES PREPEND "${GENERATED_DIR}/")

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)

# The replacement system fonts (recomp/fonts, Apache 2.0) are compiled in, so players need only a disc image.
set(FONTS_C "${CMAKE_CURRENT_BINARY_DIR}/fonts_embedded.c")
add_custom_command(OUTPUT "${FONTS_C}"
  COMMAND ${CMAKE_COMMAND} -DIN_DIR=${CMAKE_CURRENT_SOURCE_DIR}/fonts -DOUT=${FONTS_C}
          -P ${CMAKE_CURRENT_SOURCE_DIR}/tools/embed_fonts.cmake
  DEPENDS fonts/font_western.bin fonts/font_japanese.bin tools/embed_fonts.cmake
  COMMENT "Embedding the system fonts")

set(RUNTIME_SOURCES runtime.c hle.c threads.c dvd.c gx.c video.c card.c ax.c launcher.c updater.c bots.c aim.c controls.c netplay.c online.c
    texpack.c mods.c coop.c texscale.c)
if(SFA_GAME STREQUAL "GF7E01")
  set(RUNTIME_DIR "${CMAKE_CURRENT_SOURCE_DIR}/runtime")
else()
  find_package(Python3 REQUIRED COMPONENTS Interpreter)
  set(RUNTIME_DIR "${CMAKE_CURRENT_BINARY_DIR}/runtime_${SFA_GAME}")
  file(GLOB RUNTIME_ORIG CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/runtime/*.c" "${CMAKE_CURRENT_SOURCE_DIR}/runtime/*.h")
  set(PORTED)
  foreach(f ${RUNTIME_ORIG})
    get_filename_component(n "${f}" NAME)
    list(APPEND PORTED "${RUNTIME_DIR}/${n}")
  endforeach()
  add_custom_command(OUTPUT ${PORTED}
    COMMAND Python3::Interpreter "${CMAKE_CURRENT_SOURCE_DIR}/tools/port_runtime.py" ${SFA_GAME} "${RUNTIME_DIR}"
    DEPENDS ${RUNTIME_ORIG} tools/port_runtime.py tools/version_map.py
            "${CMAKE_CURRENT_SOURCE_DIR}/../config/${SFA_GAME}/from_GF7E01.txt"
    COMMENT "Translating the runtime's addresses for ${SFA_GAME}")
endif()
list(TRANSFORM RUNTIME_SOURCES PREPEND "${RUNTIME_DIR}/")
add_executable(sfa "${FONTS_C}" ${RUNTIME_SOURCES} ${GENERATED_SOURCES})
# The release version (recomp/VERSION, bumped for each release): shown on the start screen and compared
# with GitHub's releases by the updater.
file(STRINGS "${CMAKE_CURRENT_SOURCE_DIR}/VERSION" SFA_VERSION LIMIT_COUNT 1)
string(STRIP "${SFA_VERSION}" SFA_VERSION)  # a checkout may have CRLF line endings
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/VERSION")
target_compile_definitions(sfa PRIVATE SFA_VERSION="${SFA_VERSION}")
# The game version: its disc ID, the region named on screen, and whether it's a PAL (European) disc.
if(SFA_GAME STREQUAL "GF7P01")
  target_compile_definitions(sfa PRIVATE RT_GAME_ID="GF7P01" RT_GAME_REGION="Europe" RT_GAME_PAL=1)
  set_target_properties(sfa PROPERTIES OUTPUT_NAME sfa-eu) # (sfa runs the USA disc, and hands this one a European one)
else()
  target_compile_definitions(sfa PRIVATE RT_GAME_ID="GF7E01" RT_GAME_REGION="USA" RT_GAME_PAL=0)
endif()
target_include_directories(sfa PRIVATE "${RUNTIME_DIR}" "${GENERATED_DIR}")

if(CMAKE_C_COMPILER_ID MATCHES "Clang|GNU")
  # Generated code has a label per branch target and compares registers to themselves.
  # GENERATED_OPT: optimization level for the generated code (-O1 builds faster; -O2 runs faster)
  set(GENERATED_OPT "-O1" CACHE STRING "Optimization flag for the generated sources")
  set_source_files_properties(${GENERATED_SOURCES} PROPERTIES
    COMPILE_OPTIONS "-Wno-unused-label;-Wno-unused-variable;-Wno-parentheses-equality;${GENERATED_OPT}")
  if(NOT WIN32)
    target_link_libraries(sfa PRIVATE m)
  endif()
endif()
# -DRT_WATCH=ON: debug build with a memory write watchpoint (SFA_WATCH=<addr>:<len>)
option(RT_WATCH "Compile the guest memory write watchpoint" OFF)
if(RT_WATCH)
  target_compile_definitions(sfa PRIVATE RT_WATCH)
endif()

find_package(Threads REQUIRED)
target_link_libraries(sfa PRIVATE Threads::Threads)

# SDL2 for the window, OpenGL context and input. On Windows, point SDL2_DIR at the official
# SDL2-devel-*-VC package (default: build/deps/SDL2-2.32.10/cmake); elsewhere use the system SDL2.
if(WIN32 AND NOT SDL2_DIR)
  set(SDL2_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../build/deps/SDL2-2.32.10/cmake")
endif()
find_package(SDL2 REQUIRED CONFIG)
target_link_libraries(sfa PRIVATE SDL2::SDL2)
if(WIN32)
  target_link_libraries(sfa PRIVATE winmm comdlg32 ole32 dbghelp ws2_32)  # timeBeginPeriod (1 ms sleeps); the Open dialog
  target_link_options(sfa PRIVATE -Xlinker /pdbaltpath:%_PDB%)  # only the .pdb's name in the program, not this PC's folders
endif()
if(WIN32)
  add_custom_command(TARGET sfa POST_BUILD COMMAND ${CMAKE_COMMAND} -E copy_if_different
    $<TARGET_FILE:SDL2::SDL2> $<TARGET_FILE_DIR:sfa>)
endif()
if(WIN32)
  target_compile_definitions(sfa PRIVATE _CRT_SECURE_NO_WARNINGS)
endif()
