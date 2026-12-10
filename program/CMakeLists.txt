cmake_minimum_required(VERSION 3.21)
project(RedWings VERSION 0.1.0 LANGUAGES C)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

# Repository layout: external code in ../libs (SDL3 and TinyCC submodules); the built programs go to
# ../builds (not committed: releases ship them).
set(RW_LIBS_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../libs")
set(RW_BUILDS_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../builds")
option(RW_BUILD_TESTS "Build unit tests" ON)
# SDL3's source: the libs/SDL submodule, or another checkout.
set(RW_SDL_DIR "${RW_LIBS_DIR}/SDL" CACHE PATH "SDL3 source folder")
option(RW_COPY_TO_SOURCE "Copy the built executables to ../builds" ON)

# ---- warnings -----------------------------------------------------------------
option(RW_WERROR "Treat warnings in our own code as errors (CI)" OFF)
# Japanese text in the overlay (a game's Japanese messages): Noto Sans JP, libs/fonts/ui_fonts_jp.h,
# about 3.4 MB in the program. On here: the Japanese release's message dialogs are shown in it.
option(RW_UI_JAPANESE "Build the overlay with the Japanese fallback font" ON)
if(MSVC)
  set(RW_WARNINGS /W4 /utf-8 /wd4996)
  add_compile_definitions(_CRT_SECURE_NO_WARNINGS UNICODE _UNICODE)
  # RelWithDebInfo (what ships) inlines only functions marked inline (/Ob1); the rasterizer's small
  # helpers (edge functions, texel reads, clamps) cost a third of its time as calls (2026-12-06).
  string(REPLACE "/Ob1" "/Ob2" CMAKE_C_FLAGS_RELWITHDEBINFO "${CMAKE_C_FLAGS_RELWITHDEBINFO}")
  if(RW_WERROR)
    list(APPEND RW_WARNINGS /WX)
  endif()
else()
  set(RW_WARNINGS -Wall -Wextra -Wpedantic -Wshadow -Wstrict-prototypes -Wno-unused-parameter)
  if(CMAKE_C_COMPILER_ID STREQUAL "GNU")
    # GCC 11 at -O2 flags snprintf calls that could truncate; truncating is what snprintf is for here.
    list(APPEND RW_WARNINGS -Wno-format-truncation)
  endif()
  # an interpreter must round each floating-point multiply and add separately, like the hardware
  add_compile_options(-ffp-contract=off)
  if(MINGW)
    add_compile_definitions(__USE_MINGW_ANSI_STDIO=1)   # C99 printf (%zu, %lld) as on Linux
  endif()
  if(RW_WERROR)
    list(APPEND RW_WARNINGS -Werror)
  endif()
endif()

# ---- core library (no SDL): everything the tests and the CLI need --------------------------------
# Add the console's cpu/, machine/ and formats/ sources here.
add_library(rw_core STATIC
  src/core/fs.c
  src/core/log.c
  src/core/paths.c
  src/core/config.c
  src/core/json.c
  src/core/zip.c
  src/core/proc.c
  src/core/thread.c
  src/core/png.c
  src/recomp/tcc_build.c
  src/recomp/codegen.c
  src/recomp/recomp.c
  src/recomp/known.c
  src/crypto/sha1.c
  src/formats/storage.c
  src/formats/iso9660.c
  src/formats/sfo.c
  src/formats/disc_folder.c
  src/formats/psp_disc.c
  src/formats/chd.c
  src/formats/inflate.c
  src/formats/lzma.c
  src/formats/flac.c
  src/formats/zstd.c
  src/formats/atrac3plus.c
  src/formats/h264.c
  src/formats/psmf.c
  src/formats/psp_elf.c
  src/formats/png_read.c
  src/games/fixes.c
  src/games/library.c
  src/games/versions.c
  src/cpu/allegrex.c
  src/cpu/vfpu.c
  src/cpu/allegrex_disasm.c
  src/machine/prx.c
  src/machine/psp.c
  src/machine/kernel.c
  src/machine/hle_kernel.c
  src/machine/hle_io.c
  src/machine/hle_misc.c
  src/machine/hle_savedata.c
  src/machine/hle_ge.c
  src/machine/hle_sas.c
  src/machine/hle_atrac.c
  src/machine/hle_psmf.c
  src/gpu/raster.c
)
target_include_directories(rw_core PUBLIC src)
if(NOT WIN32)
  find_package(Threads REQUIRED)
  target_link_libraries(rw_core PUBLIC m Threads::Threads ${CMAKE_DL_LIBS})
endif()
target_compile_options(rw_core PRIVATE ${RW_WARNINGS})
target_compile_definitions(rw_core PUBLIC RW_VERSION_STRING="${PROJECT_VERSION}")
if(NOT WIN32)
  target_compile_definitions(rw_core PUBLIC _FILE_OFFSET_BITS=64 _POSIX_C_SOURCE=200809L)
endif()

# ---- the overlay and the UI drawing (no SDL): canvas, text, prompts, the F1 overlay ---------------
add_library(rw_ui STATIC
  src/ui/ui_canvas.c
  src/ui/ui_path.c
  src/ui/ui_text.c
  src/ui/ui_prompts.c
  src/ui/ui_image.c
  src/ui/overlay_def.c
  src/ui/overlay.c
  src/ui/overlay_draw.c
  src/ui/choice_page.c
  src/game/game_font.c
)
target_include_directories(rw_ui PUBLIC src PRIVATE ${RW_LIBS_DIR})   # fonts/ui_fonts.h, kenney/prompts.h
target_link_libraries(rw_ui PUBLIC rw_core)
target_compile_options(rw_ui PRIVATE ${RW_WARNINGS})
if(RW_UI_JAPANESE)
  target_compile_definitions(rw_ui PUBLIC RW_UI_JAPANESE=1)   # its tests check the fallback
endif()

# ---- the launcher's state, drawing and providers (no SDL; docs/LAUNCHER.md) ----------------------
# launcher_project.c is the project's: the versions it supports, prepare and play.
add_library(rw_launcher STATIC
  src/launcher/launcher_ui.c
  src/launcher/launcher_draw.c
  src/launcher/launcher_provider.c
  src/launcher/launcher_demo.c
  src/launcher/launcher_project.c
)
target_link_libraries(rw_launcher PUBLIC rw_ui)
target_compile_options(rw_launcher PRIVATE ${RW_WARNINGS})

# rw-ovtool checks program/overlay.json and embeds it (a mistake in it fails the build), and keeps
# packaging/recomplauncher.json's "settings" in step with it. A build tool only: never shipped.
add_executable(rw_ovtool src/tools/ovtool.c)
set_target_properties(rw_ovtool PROPERTIES OUTPUT_NAME rw-ovtool)
target_link_libraries(rw_ovtool PRIVATE rw_ui)
target_compile_options(rw_ovtool PRIVATE ${RW_WARNINGS})

# Embeds an overlay definition into a target as <symbol>[] and <symbol>_len.
function(rw_embed_overlay target json symbol)
  set(_out "${CMAKE_CURRENT_BINARY_DIR}/${symbol}.c")
  add_custom_command(OUTPUT "${_out}"
    COMMAND rw_ovtool embed "${json}" "${_out}" ${symbol}
    DEPENDS "${json}" rw_ovtool
    COMMENT "Checking and embedding ${json}"
    VERBATIM)
  target_sources(${target} PRIVATE "${_out}")
endfunction()

set(RW_OVERLAY_JSON "${CMAKE_CURRENT_SOURCE_DIR}/overlay.json")
set(RW_MANIFEST "${CMAKE_CURRENT_SOURCE_DIR}/packaging/recomplauncher.json")
if(EXISTS "${RW_MANIFEST}")
  # RecompLauncher's settings are written from overlay.json at every build
  add_custom_target(rw_manifest ALL
    COMMAND rw_ovtool manifest "${RW_OVERLAY_JSON}" "${RW_MANIFEST}"
    DEPENDS "${RW_OVERLAY_JSON}"
    VERBATIM)
endif()

# ---- SDL3 (libs/SDL, a submodule), built statically --------------------------------------------
set(SDL_SHARED OFF CACHE BOOL "" FORCE)
set(SDL_STATIC ON CACHE BOOL "" FORCE)
set(SDL_TEST_LIBRARY OFF CACHE BOOL "" FORCE)
set(SDL_TESTS OFF CACHE BOOL "" FORCE)
set(SDL_EXAMPLES OFF CACHE BOOL "" FORCE)
set(SDL_INSTALL OFF CACHE BOOL "" FORCE)
if(NOT EXISTS ${RW_SDL_DIR}/CMakeLists.txt)
  message(FATAL_ERROR "libs/SDL is missing: run program/scripts/bootstrap (it adds the SDL3 submodule), or pass -DRW_SDL_DIR=<an SDL3 checkout>")
endif()
add_subdirectory(${RW_SDL_DIR} ${CMAKE_CURRENT_BINARY_DIR}/sdl EXCLUDE_FROM_ALL)

# ---- TinyCC (rw-tcc) ----------------------------------------------------------------
# The recompiler compiles its generated C into one library per module with TinyCC, built here as its
# own program (rw-tcc), so the LGPL code stays a separate executable. Never link libtcc.
set(RW_TCC_DIR "${RW_LIBS_DIR}/tinycc")
if(EXISTS "${RW_TCC_DIR}/tcc.c")
  file(STRINGS "${RW_TCC_DIR}/VERSION" _tcc_version LIMIT_COUNT 1)
  set(_tcc_cfg "${CMAKE_CURRENT_BINARY_DIR}/tcc_config")
  file(WRITE "${_tcc_cfg}/config.h" "#define TCC_VERSION \"${_tcc_version}\"\n#define CONFIG_TCC_PREDEFS 0\n")
  add_executable(rw_tcc "${RW_TCC_DIR}/tcc.c")
  set_target_properties(rw_tcc PROPERTIES OUTPUT_NAME rw-tcc)
  target_include_directories(rw_tcc PRIVATE "${_tcc_cfg}" "${RW_TCC_DIR}")
  target_compile_definitions(rw_tcc PRIVATE ONE_SOURCE=1)
  if(WIN32)
    target_compile_definitions(rw_tcc PRIVATE TCC_TARGET_PE TCC_TARGET_X86_64 _CRT_SECURE_NO_WARNINGS)
  else()
    target_link_libraries(rw_tcc PRIVATE m ${CMAKE_DL_LIBS} pthread)
  endif()
  if(MSVC)
    target_compile_options(rw_tcc PRIVATE /W0)
  else()
    target_compile_options(rw_tcc PRIVATE -w)
  endif()
  # Next to the compiler: tcc/include (TinyCC's own headers and our small stdint.h) and tcc/rw
  # (the headers generated code includes: add the CPU state and semantics headers here).
  set(RW_TCC_FILES
    "${RW_TCC_DIR}/include/tccdefs.h" "${RW_TCC_DIR}/include/stddef.h" "${RW_TCC_DIR}/include/stdarg.h"
    "${RW_TCC_DIR}/include/stdbool.h" "${RW_TCC_DIR}/include/float.h"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/recomp/tcc_include/stdint.h")
  set(RW_SDK_FILES "${CMAKE_CURRENT_SOURCE_DIR}/src/recomp/rw_rt.h"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/cpu/allegrex.h" "${CMAKE_CURRENT_SOURCE_DIR}/src/cpu/allegrex_ops.h")
  set(_tcc_dests "$<TARGET_FILE_DIR:rw_tcc>/tcc")
  if(RW_COPY_TO_SOURCE)
    list(APPEND _tcc_dests "${RW_BUILDS_DIR}/tcc")
  endif()
  foreach(_d ${_tcc_dests})
    add_custom_command(TARGET rw_tcc POST_BUILD
      COMMAND ${CMAKE_COMMAND} -E make_directory "${_d}/include" "${_d}/rw" "${_d}/lib"
      COMMAND ${CMAKE_COMMAND} -E copy_if_different ${RW_TCC_FILES} "${_d}/include/"
      COMMAND ${CMAKE_COMMAND} -E copy_if_different ${RW_SDK_FILES} "${_d}/rw/"
      COMMAND ${CMAKE_COMMAND} -E copy_if_different "${RW_TCC_DIR}/win32/lib/chkstk.S" "${_d}/lib/")
  endforeach()
  if(RW_COPY_TO_SOURCE)
    add_custom_command(TARGET rw_tcc POST_BUILD
      COMMAND ${CMAKE_COMMAND} -E make_directory "${RW_BUILDS_DIR}"
      COMMAND ${CMAKE_COMMAND} -E copy_if_different $<TARGET_FILE:rw_tcc> "${RW_BUILDS_DIR}/")
  endif()
else()
  message(WARNING "libs/tinycc is missing: run program/scripts/bootstrap")
endif()

# ---- the window, sound and input (the only code that uses SDL) ------------------------------------
add_library(rw_platform STATIC
  src/platform/window.c
  src/platform/sound.c
  src/platform/input.c
  src/platform/input_actions.c
  src/platform/overlay_host.c
  src/platform/overlay_present.c
  src/platform/overlay_shot.c
)
target_link_libraries(rw_platform PUBLIC rw_core rw_ui SDL3::SDL3-static)
target_compile_options(rw_platform PRIVATE ${RW_WARNINGS})

# game/: the game window (the machine run in real time, with picture, sound, input and the overlay)
set(RW_EXE_SOURCES src/main.c src/launcher/launcher_cli.c src/launcher/launcher_gui.c src/launcher/launcher_shot.c
  src/game/game_window.c src/game/setup.c)
if(WIN32)
  add_executable(rw WIN32 ${RW_EXE_SOURCES})   # no console window behind the launcher
else()
  add_executable(rw ${RW_EXE_SOURCES})
endif()
target_link_libraries(rw PRIVATE rw_core rw_launcher rw_platform)
target_compile_options(rw PRIVATE ${RW_WARNINGS})
rw_embed_overlay(rw "${RW_OVERLAY_JSON}" rw_overlay_json)

# On Windows the launcher uses the WINDOWS subsystem, so a shell doesn't wait for it and its output
# arrives after the prompt. rw-cli.exe is the same program as a console app.
if(WIN32)
  add_executable(rw_cli ${RW_EXE_SOURCES})
  set_target_properties(rw_cli PROPERTIES OUTPUT_NAME rw-cli)
  target_link_libraries(rw_cli PRIVATE rw_core rw_launcher rw_platform)
  target_compile_options(rw_cli PRIVATE ${RW_WARNINGS})
  rw_embed_overlay(rw_cli "${RW_OVERLAY_JSON}" rw_overlay_json)
  target_compile_definitions(rw_cli PRIVATE RW_CONSOLE=1)
  set(RW_CLI_TARGET rw_cli)
else()
  set(RW_CLI_TARGET rw)
endif()

# The overlay demo: a magenta window where F1 opens the overlay with the design's boards
# (tests/overlay_demo.json). Stays in the build folder (overlay_demo.bat runs it); never shipped.
add_executable(rw_overlay_demo src/demo/overlay_demo.c)
set_target_properties(rw_overlay_demo PROPERTIES OUTPUT_NAME rw-overlay-demo)
target_link_libraries(rw_overlay_demo PRIVATE rw_core rw_platform)
target_compile_options(rw_overlay_demo PRIVATE ${RW_WARNINGS})
rw_embed_overlay(rw_overlay_demo "${CMAKE_CURRENT_SOURCE_DIR}/tests/overlay_demo.json" rw_overlay_demo_json)

# From ../builds the program scans ../games by default and keeps built games, settings, saves and logs
# in ../recompiled (see core/paths.c).
if(RW_COPY_TO_SOURCE)
  add_custom_command(TARGET rw POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E make_directory "${RW_BUILDS_DIR}"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different $<TARGET_FILE:rw> "${RW_BUILDS_DIR}/")
  if(WIN32)
    add_custom_command(TARGET rw_cli POST_BUILD
      COMMAND ${CMAKE_COMMAND} -E make_directory "${RW_BUILDS_DIR}"
      COMMAND ${CMAKE_COMMAND} -E copy_if_different $<TARGET_FILE:rw_cli> "${RW_BUILDS_DIR}/")
  endif()
endif()

# ---- tests (never game data) ----------------------------------------------------------------
if(RW_BUILD_TESTS)
  enable_testing()
  foreach(t core formats chd cpu savedata movie atrac gpu known)
    add_executable(test_${t} tests/test_${t}.c)
    target_link_libraries(test_${t} PRIVATE rw_core)
    target_compile_options(test_${t} PRIVATE ${RW_WARNINGS})
    add_test(NAME ${t} COMMAND test_${t} WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR})
  endforeach()

  # the recompiler against the interpreter, built with the real rw-tcc (next to the test)
  if(TARGET rw_tcc)
    add_executable(test_recomp tests/test_recomp.c)
    target_link_libraries(test_recomp PRIVATE rw_core)
    target_compile_options(test_recomp PRIVATE ${RW_WARNINGS})
    add_dependencies(test_recomp rw_tcc)
    add_test(NAME recomp COMMAND test_recomp WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR})
  endif()

  # the overlay: its definition, logic and drawing at every size (no SDL)
  add_executable(test_overlay tests/test_overlay.c)
  target_link_libraries(test_overlay PRIVATE rw_ui)
  target_compile_options(test_overlay PRIVATE ${RW_WARNINGS})
  rw_embed_overlay(test_overlay "${CMAKE_CURRENT_SOURCE_DIR}/tests/overlay_demo.json" rw_overlay_demo_json)
  add_test(NAME overlay COMMAND test_overlay WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR})
  add_test(NAME overlay_json COMMAND rw_ovtool check "${RW_OVERLAY_JSON}")

  # the launcher: cartridges, actions, navigation, the picture file and drawing (no SDL)
  add_executable(test_launcher tests/test_launcher.c)
  target_link_libraries(test_launcher PRIVATE rw_launcher)
  target_compile_options(test_launcher PRIVATE ${RW_WARNINGS})
  add_test(NAME launcher COMMAND test_launcher WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR})
  if(EXISTS "${RW_MANIFEST}")
    # fails when recomplauncher.json's settings no longer match overlay.json
    add_test(NAME overlay_manifest COMMAND rw_ovtool manifest "${RW_OVERLAY_JSON}" "${RW_MANIFEST}" --check)
  endif()


  # Smoke tests of the real executable, no game needed.
  file(MAKE_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}/smoke_empty_games)
  add_test(NAME cli_help COMMAND ${RW_CLI_TARGET} --portable --cli help)
  add_test(NAME cli_scan_empty COMMAND ${RW_CLI_TARGET} --portable --cli scan ${CMAKE_CURRENT_BINARY_DIR}/smoke_empty_games)
  set_tests_properties(cli_scan_empty PROPERTIES PASS_REGULAR_EXPRESSION "no dumps found")
  # with no dumps, the launcher shows the supported versions as Not found
  add_test(NAME cli_launcher_empty COMMAND ${RW_CLI_TARGET} --portable --cli launcher-list ${CMAKE_CURRENT_BINARY_DIR}/smoke_empty_games)
  set_tests_properties(cli_launcher_empty PROPERTIES PASS_REGULAR_EXPRESSION "Not found")
endif()

# ---- the release package (cpack) -------------------------------------------------------
# The programs, the files rw-tcc needs next to it, and the licences. Never game data.
install(TARGETS rw RUNTIME DESTINATION .)
if(WIN32)
  install(TARGETS rw_cli RUNTIME DESTINATION .)
endif()
if(TARGET rw_tcc)
  install(TARGETS rw_tcc RUNTIME DESTINATION .)
  install(FILES ${RW_TCC_FILES} DESTINATION tcc/include)
  install(FILES ${RW_SDK_FILES} DESTINATION tcc/rw)
  if(WIN32)
    install(FILES "${RW_TCC_DIR}/win32/lib/chkstk.S" DESTINATION tcc/lib)
  endif()
  install(FILES "${RW_TCC_DIR}/COPYING" DESTINATION licenses RENAME TinyCC-LGPL-2.1.txt)
endif()
install(FILES "${RW_SDL_DIR}/LICENSE.txt" DESTINATION licenses RENAME SDL3-zlib.txt)
install(FILES "${RW_LIBS_DIR}/fonts/OFL-InterTight.txt" "${RW_LIBS_DIR}/fonts/OFL-SpaceGrotesk.txt"
              "${RW_LIBS_DIR}/fonts/OFL-JetBrainsMono.txt" DESTINATION licenses)
# sharp text's fonts (game/game_font.c), always built in
install(FILES "${RW_LIBS_DIR}/fonts/OFL-ZenKakuGothicNew.txt" "${RW_LIBS_DIR}/fonts/OFL-ZenOldMincho.txt"
              "${RW_LIBS_DIR}/fonts/OFL-Felipa.txt" DESTINATION licenses)
if(RW_UI_JAPANESE)
  install(FILES "${RW_LIBS_DIR}/fonts/OFL-NotoSansJP.txt" DESTINATION licenses)
endif()
install(FILES "${RW_LIBS_DIR}/kenney/License.txt" DESTINATION licenses RENAME Kenney-Input-Prompts-CC0.txt)

set(CPACK_PACKAGE_NAME "rw")
set(CPACK_PACKAGE_VERSION "${PROJECT_VERSION}")
if(WIN32)
  set(CPACK_GENERATOR ZIP)
  set(_pkg_os windows)
else()
  set(CPACK_GENERATOR TGZ)
  string(TOLOWER "${CMAKE_SYSTEM_NAME}" _pkg_os)
endif()
set(CPACK_PACKAGE_FILE_NAME "rw-${PROJECT_VERSION}-${_pkg_os}-x64")
set(CPACK_PACKAGE_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/package")
set(CPACK_INCLUDE_TOPLEVEL_DIRECTORY ON)
include(CPack)
