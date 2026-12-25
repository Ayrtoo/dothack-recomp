cmake_minimum_required(VERSION 3.21)

project(
    dothack_infection_recomp
    VERSION 0.2.0
    LANGUAGES C CXX
)

set(CMAKE_C_STANDARD 17)
set(CMAKE_C_STANDARD_REQUIRED ON)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

if(
    CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang"
    AND CMAKE_SYSTEM_PROCESSOR MATCHES "x86_64|amd64|AMD64"
)
    add_compile_options(-msse4.1)
elseif(MSVC)
    add_compile_options("/d1trimfile:${CMAKE_CURRENT_SOURCE_DIR}")
    add_link_options("/PDBALTPATH:%_PDB%")
endif()

# Build runtime only for the main application tree
set(PS2X_BUILD_RECOMP OFF CACHE BOOL "" FORCE)
set(PS2X_BUILD_ANALYZER OFF CACHE BOOL "" FORCE)
set(PS2X_BUILD_TEST OFF CACHE BOOL "" FORCE)
set(PS2X_BUILD_STUDIO OFF CACHE BOOL "" FORCE)
set(PS2X_BUILD_RUNTIME ON CACHE BOOL "" FORCE)

option(DOTHACK_ENABLE_RUNTIME_LOGS "Enable verbose PS2 runtime logs" OFF)
set(PS2X_ENABLE_RUNTIME_LOGS ${DOTHACK_ENABLE_RUNTIME_LOGS} CACHE BOOL "" FORCE)
set(PS2X_ENABLE_AGRESSIVE_LOGS OFF CACHE BOOL "" FORCE)
set(PS2X_ENABLE_IOP_RPC_TRACE ${DOTHACK_ENABLE_RUNTIME_LOGS} CACHE BOOL "" FORCE)
set(PS2X_ENABLE_RUNNER_UNITY_BUILD OFF CACHE BOOL "" FORCE)
set(DOTHACK_PAL_LANG "E" CACHE STRING "PAL language edition: E (English), F (French), G (German), I (Italian), S (Spanish)")
string(TOUPPER "${DOTHACK_PAL_LANG}" _DOTHACK_PAL_LANG_UP)
string(TOLOWER "${DOTHACK_PAL_LANG}" _DOTHACK_PAL_LANG_LO)
if(NOT _DOTHACK_PAL_LANG_UP MATCHES "^[EFGIS]$")
    message(FATAL_ERROR "Unsupported DOTHACK_PAL_LANG='${DOTHACK_PAL_LANG}'. Expected E, F, G, I, or S.")
endif()

if(NOT PS2X_DEFAULT_BOOT_ELF)
    set(PS2X_DEFAULT_BOOT_ELF "game/infection-pal/HACK.01${_DOTHACK_PAL_LANG_UP}" CACHE STRING "Guest ELF path passed directly to main() when argv is unavailable" FORCE)
endif()

add_subdirectory(extern/PS2Recomp)
include(extern/PS2Recomp/ps2xRuntime/cmake/ReleaseMode.cmake)

# Disable PS2Recomp's placeholder register_functions.cpp
set_source_files_properties(
    "${CMAKE_CURRENT_SOURCE_DIR}/extern/PS2Recomp/ps2xRuntime/src/runner/register_functions.cpp"
    TARGET_DIRECTORY ps2EntryRunner
    PROPERTIES HEADER_FILE_ONLY ON
)

# Helper to build a recompiled module as a fast unity-built static library
function(dothack_add_recomp_module target_name gen_dir exclude_register)
    file(GLOB_RECURSE MODULE_SOURCES CONFIGURE_DEPENDS "${gen_dir}/*.cpp")
    if(exclude_register)
        list(FILTER MODULE_SOURCES EXCLUDE REGEX "register_functions\\.cpp$")
    endif()

    add_library(${target_name} STATIC ${MODULE_SOURCES})
    target_include_directories(${target_name} PRIVATE "${gen_dir}")
    target_link_libraries(${target_name} PUBLIC ps2_runtime)

    set_target_properties(${target_name} PROPERTIES
        UNITY_BUILD ON
        UNITY_BUILD_BATCH_SIZE 32
    )

    if(MSVC)
        target_compile_options(${target_name} PRIVATE /bigobj /FS /wd4100 /wd4101 /wd4189 /wd4244 /wd4267 /wd4305 /wd4309 /wd4554)
    elseif(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
        target_compile_options(${target_name} PRIVATE
            "-include${CMAKE_CURRENT_SOURCE_DIR}/include/dothack/ps2recomp_gcc_compat.h"
        )
    endif()

    target_precompile_headers(${target_name} PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/extern/PS2Recomp/ps2xRuntime/include/ps2_runtime_macros.h"
        "${CMAKE_CURRENT_SOURCE_DIR}/extern/PS2Recomp/ps2xRuntime/include/ps2_runtime.h"
        "${CMAKE_CURRENT_SOURCE_DIR}/extern/PS2Recomp/ps2xRuntime/include/ps2_syscalls.h"
        "${CMAKE_CURRENT_SOURCE_DIR}/extern/PS2Recomp/ps2xRuntime/include/ps2_stubs.h"
    )
endfunction()

if(_DOTHACK_PAL_LANG_UP STREQUAL "E")
    set(DOTHACK_PAL_GEN_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/generated/pal")
    set(DOTHACK_INFECTION_HOOKS_SRC "${CMAKE_CURRENT_SOURCE_DIR}/src/games/infection_hooks.cpp")
    set(_DOTHACK_SIBLING_LANG_SUFFIX "")
else()
    set(DOTHACK_PAL_GEN_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/generated/pal/infection_${_DOTHACK_PAL_LANG_LO}")
    set(DOTHACK_INFECTION_HOOKS_SRC "${DOTHACK_PAL_GEN_ROOT}/infection_hooks.cpp")
    set(_DOTHACK_SIBLING_LANG_SUFFIX "_${_DOTHACK_PAL_LANG_LO}")
endif()

if(NOT EXISTS "${DOTHACK_PAL_GEN_ROOT}/base/register_functions.cpp" OR NOT EXISTS "${DOTHACK_INFECTION_HOOKS_SRC}")
    message(FATAL_ERROR
        "Generated PAL .hack//INFECTION (--lang ${_DOTHACK_PAL_LANG_UP}) code or relocated hooks were not found.\n"
        "Run: python tools/scripts/build_pal_pipeline.py --game infection --lang ${_DOTHACK_PAL_LANG_UP}"
    )
endif()

# 1. Base executable (HACK.01E) + 4 MWo3 overlays
dothack_add_recomp_module(dothack_base        "${DOTHACK_PAL_GEN_ROOT}/base"        TRUE)
dothack_add_recomp_module(dothack_ovl_demo    "${DOTHACK_PAL_GEN_ROOT}/ovl_demo"    FALSE)
dothack_add_recomp_module(dothack_ovl_toppage "${DOTHACK_PAL_GEN_ROOT}/ovl_toppage" FALSE)
dothack_add_recomp_module(dothack_ovl_desktop "${DOTHACK_PAL_GEN_ROOT}/ovl_desktop" FALSE)
dothack_add_recomp_module(dothack_ovl_gcmn    "${DOTHACK_PAL_GEN_ROOT}/ovl_gcmn"    FALSE)

# Exclude register_ovl_*.cpp from unity batching so extern "C"/force-link stays crisp
foreach(ovl_name IN ITEMS ovl_demo ovl_toppage ovl_desktop ovl_gcmn)
    set_source_files_properties(
        "${DOTHACK_PAL_GEN_ROOT}/${ovl_name}/register_${ovl_name}.cpp"
        PROPERTIES SKIP_UNITY_BUILD_INCLUSION TRUE
    )
endforeach()

# Put base register_functions.cpp directly into ps2EntryRunner
target_sources(ps2EntryRunner PRIVATE
    "${DOTHACK_PAL_GEN_ROOT}/base/register_functions.cpp"
)
target_include_directories(ps2EntryRunner PRIVATE
    "${DOTHACK_PAL_GEN_ROOT}/base"
    "${CMAKE_CURRENT_SOURCE_DIR}/include"
)

target_sources(ps2EntryRunner PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/src/overlay_linker.cpp"
    "${DOTHACK_INFECTION_HOOKS_SRC}"
)

target_link_libraries(ps2EntryRunner PRIVATE
    dothack_base
    dothack_ovl_demo
    dothack_ovl_toppage
    dothack_ovl_desktop
    dothack_ovl_gcmn
)

target_compile_definitions(ps2EntryRunner PRIVATE
    PS2X_APP_BINARY_NAME="dothack-infection-recomp"
)

if(MSVC)
    target_compile_options(ps2EntryRunner PRIVATE /bigobj)
endif()

set_target_properties(ps2EntryRunner PROPERTIES
    OUTPUT_NAME "dothack-infection-recomp"
)

message(STATUS "Configured .hack//INFECTION (PAL/${_DOTHACK_PAL_LANG_UP}) Multi-Overlay Native Recompilation")

set(DOTHACK_ALL_GAME_TARGETS ps2EntryRunner)

function(dothack_add_sibling_game target_name output_name game_key gen_root hooks_src default_elf)
    if(NOT EXISTS "${gen_root}/base/register_functions.cpp" OR NOT EXISTS "${hooks_src}")
        message(STATUS "Skipping ${output_name} (generated code or hooks not present yet)")
        return()
    endif()

    dothack_add_recomp_module(dothack_${game_key}_base        "${gen_root}/base"        TRUE)
    dothack_add_recomp_module(dothack_${game_key}_ovl_demo    "${gen_root}/ovl_demo"    FALSE)
    dothack_add_recomp_module(dothack_${game_key}_ovl_toppage "${gen_root}/ovl_toppage" FALSE)
    dothack_add_recomp_module(dothack_${game_key}_ovl_desktop "${gen_root}/ovl_desktop" FALSE)
    dothack_add_recomp_module(dothack_${game_key}_ovl_gcmn    "${gen_root}/ovl_gcmn"    FALSE)

    foreach(ovl_name IN ITEMS ovl_demo ovl_toppage ovl_desktop ovl_gcmn)
        if(EXISTS "${gen_root}/${ovl_name}/register_${ovl_name}.cpp")
            set_source_files_properties(
                "${gen_root}/${ovl_name}/register_${ovl_name}.cpp"
                PROPERTIES SKIP_UNITY_BUILD_INCLUSION TRUE
            )
        endif()
    endforeach()

    set(_sibling_sources
        "${CMAKE_CURRENT_SOURCE_DIR}/extern/PS2Recomp/ps2xRuntime/src/main.cpp"
        "${gen_root}/base/register_functions.cpp"
        "${CMAKE_CURRENT_SOURCE_DIR}/src/overlay_linker.cpp"
        "${hooks_src}"
    )
    if(PS2X_ENABLE_DEBUG_UI AND TARGET rlImGui AND TARGET imgui)
        list(APPEND _sibling_sources
            "${CMAKE_CURRENT_SOURCE_DIR}/extern/PS2Recomp/ps2xRuntime/src/lib/ps2_debug_panel.cpp"
        )
    endif()

    add_executable(${target_name} ${_sibling_sources})

    set_target_properties(${target_name} PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/extern/PS2Recomp/ps2xRuntime"
        OUTPUT_NAME "${output_name}"
    )

    set(_default_elf_escaped "${default_elf}")
    string(REPLACE "\\" "\\\\" _default_elf_escaped "${_default_elf_escaped}")
    string(REPLACE "\"" "\\\"" _default_elf_escaped "${_default_elf_escaped}")

    target_compile_definitions(${target_name} PRIVATE
        PS2X_DEFAULT_BOOT_ELF="${_default_elf_escaped}"
        PS2X_APP_BINARY_NAME="${output_name}"
    )
    if(PS2X_ENABLE_DEBUG_UI AND TARGET rlImGui AND TARGET imgui)
        target_compile_definitions(${target_name} PRIVATE PS2X_ENABLE_DEBUG_UI=1)
    endif()

    target_include_directories(${target_name} PRIVATE
        "${gen_root}/base"
        "${CMAKE_CURRENT_SOURCE_DIR}/include"
    )

    target_link_libraries(${target_name} PRIVATE
        ps2_runtime
        dothack_${game_key}_base
        dothack_${game_key}_ovl_demo
        dothack_${game_key}_ovl_toppage
        dothack_${game_key}_ovl_desktop
        dothack_${game_key}_ovl_gcmn
    )
    if(PS2X_ENABLE_DEBUG_UI AND TARGET rlImGui AND TARGET imgui)
        target_link_libraries(${target_name} PRIVATE rlImGui imgui)
    endif()

    if(MSVC)
        target_compile_options(${target_name} PRIVATE /bigobj /FS)
        target_link_options(${target_name} PRIVATE "/FORCE:MULTIPLE")
    endif()

    if(CMAKE_BUILD_TYPE STREQUAL "Release" OR CMAKE_BUILD_TYPE STREQUAL "RelWithDebInfo")
        EnableFastReleaseMode(${target_name})
        if(WIN32 AND NOT PS2X_SHOW_WINDOWS_CONSOLE)
            if(MSVC)
                target_link_options(${target_name} PRIVATE
                    $<$<OR:$<CONFIG:Release>,$<CONFIG:RelWithDebInfo>>:/SUBSYSTEM:WINDOWS>
                    $<$<OR:$<CONFIG:Release>,$<CONFIG:RelWithDebInfo>>:/ENTRY:mainCRTStartup>
                )
            elseif(MINGW)
                target_link_options(${target_name} PRIVATE
                    $<$<OR:$<CONFIG:Release>,$<CONFIG:RelWithDebInfo>>:-mwindows>
                )
            endif()
        endif()
    endif()

    ps2x_stage_ffmpeg_runtime_dlls(${target_name})

    list(APPEND DOTHACK_ALL_GAME_TARGETS ${target_name})
    set(DOTHACK_ALL_GAME_TARGETS "${DOTHACK_ALL_GAME_TARGETS}" PARENT_SCOPE)

    message(STATUS "Configured ${output_name} (${target_name}) Multi-Overlay Native Recompilation")
endfunction()

if(_DOTHACK_PAL_LANG_UP STREQUAL "E")
    set(_DOTHACK_MUTATION_HOOKS "${CMAKE_CURRENT_SOURCE_DIR}/src/games/mutation_hooks.cpp")
    set(_DOTHACK_OUTBREAK_HOOKS "${CMAKE_CURRENT_SOURCE_DIR}/src/games/outbreak_hooks.cpp")
    set(_DOTHACK_QUARANTINE_HOOKS "${CMAKE_CURRENT_SOURCE_DIR}/src/games/quarantine_hooks.cpp")
else()
    set(_DOTHACK_MUTATION_HOOKS "${CMAKE_CURRENT_SOURCE_DIR}/generated/pal/mutation_${_DOTHACK_PAL_LANG_LO}/mutation_hooks.cpp")
    set(_DOTHACK_OUTBREAK_HOOKS "${CMAKE_CURRENT_SOURCE_DIR}/generated/pal/outbreak_${_DOTHACK_PAL_LANG_LO}/outbreak_hooks.cpp")
    set(_DOTHACK_QUARANTINE_HOOKS "${CMAKE_CURRENT_SOURCE_DIR}/generated/pal/quarantine_${_DOTHACK_PAL_LANG_LO}/quarantine_hooks.cpp")
endif()

dothack_add_sibling_game(
    dothack_mutation
    "dothack-mutation-recomp"
    mutation
    "${CMAKE_CURRENT_SOURCE_DIR}/generated/pal/mutation${_DOTHACK_SIBLING_LANG_SUFFIX}"
    "${_DOTHACK_MUTATION_HOOKS}"
    "game/mutation-pal/HACK.02${_DOTHACK_PAL_LANG_UP}"
)

dothack_add_sibling_game(
    dothack_outbreak
    "dothack-outbreak-recomp"
    outbreak
    "${CMAKE_CURRENT_SOURCE_DIR}/generated/pal/outbreak${_DOTHACK_SIBLING_LANG_SUFFIX}"
    "${_DOTHACK_OUTBREAK_HOOKS}"
    "game/outbreak-pal/HACK.03${_DOTHACK_PAL_LANG_UP}"
)

dothack_add_sibling_game(
    dothack_quarantine
    "dothack-quarantine-recomp"
    quarantine
    "${CMAKE_CURRENT_SOURCE_DIR}/generated/pal/quarantine${_DOTHACK_SIBLING_LANG_SUFFIX}"
    "${_DOTHACK_QUARANTINE_HOOKS}"
    "game/quarantine-pal/HACK.04${_DOTHACK_PAL_LANG_UP}"
)

# Front program for the all-in-one Windows zip (disc unpacking + game selection)
if(WIN32)
    add_subdirectory(src/launcher)
    list(APPEND DOTHACK_ALL_GAME_TARGETS dothack_launcher)
endif()

add_custom_target(dothack_all
    DEPENDS ${DOTHACK_ALL_GAME_TARGETS}
)
