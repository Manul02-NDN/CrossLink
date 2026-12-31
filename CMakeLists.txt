cmake_minimum_required(VERSION 3.20)
project(CrossLink VERSION 1.6.1 LANGUAGES C CXX)

# CrossLink — ULAC-256 Edition. Own code on native OS APIs only; no third-party libraries (see THIRD_PARTY_NOTICES.md).

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)

option(CROSSLINK_ASAN "Build CrossLink and libulac256 with AddressSanitizer + UBSan" OFF)
option(CROSSLINK_BUILD_UI "Build the native CrossLink Studio UI" ON)
option(CROSSLINK_BUILD_DRIVERS "Build the user-mode virtual drivers (macOS HAL plug-in, Windows ASIO bridge)" ON)
set(_ulac256_default "${CMAKE_CURRENT_SOURCE_DIR}/../ulac256")
if(NOT EXISTS "${_ulac256_default}/include/ulac/ulac.h" AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/../LanVid/ulac256/include/ulac/ulac.h")
    set(_ulac256_default "${CMAKE_CURRENT_SOURCE_DIR}/../LanVid/ulac256")
endif()
set(ULAC256_DIR "${_ulac256_default}" CACHE PATH "ULAC-256 v1.9.0-unified source tree")
if(NOT EXISTS "${ULAC256_DIR}/include/ulac/ulac.h" AND EXISTS "${_ulac256_default}/include/ulac/ulac.h")
    set(ULAC256_DIR "${_ulac256_default}" CACHE PATH "ULAC-256 v1.8.1-eth source tree (certified, used unmodified)" FORCE)
endif()

if(NOT EXISTS "${ULAC256_DIR}/include/ulac/ulac.h")
    message(FATAL_ERROR "ULAC256_DIR=${ULAC256_DIR} is not a ULAC-256 source tree")
endif()

# libulac256 + ulac_net_hal, with its own tests (check_no_fp, test_bit_identity 10/10 SHA-256, ...): the library is
# built with its own flags; CrossLink never adds compile options to it.
set(ULAC_BUILD_TOOLS OFF CACHE BOOL "" FORCE)
set(ULAC_BUILD_TESTS ON CACHE BOOL "" FORCE)
set(ULAC_ENABLE_SANITIZERS ${CROSSLINK_ASAN} CACHE BOOL "" FORCE)
if(MSVC)
    set(ULAC_ENABLE_AVX2 ON CACHE BOOL "" FORCE)
endif()
enable_testing()
if(MSVC)
    # ulac256's own MSVC registration passes the top-level build dir; as a subproject its objects live in <build>/ulac256.
    # The certified tree stays unmodified: the same script is registered here with the right directory.
    set(ULAC_ENABLE_NO_FP_CHECK OFF CACHE BOOL "" FORCE)
endif()
add_subdirectory(${ULAC256_DIR} ulac256)
if(MSVC)
    add_test(NAME ulac_no_fp_check
             COMMAND powershell -NoProfile -ExecutionPolicy Bypass -File ${ULAC256_DIR}/scripts/check_no_fp_msvc.ps1 -Build ${CMAKE_BINARY_DIR}/ulac256)
endif()

if(CROSSLINK_ASAN AND NOT MSVC)
    add_compile_options(-fsanitize=address,undefined -fno-omit-frame-pointer)
    add_link_options(-fsanitize=address,undefined)
endif()

if(MSVC)
    # C4324: alignas(64) padding of the SHM / SeqLock structures is intended (cache-line separation)
    set(CL_WARN /W4 /WX /permissive- /utf-8 /wd4324)
    add_compile_definitions(_CRT_SECURE_NO_WARNINGS)
else()
    set(CL_WARN -Wall -Wextra -Wpedantic -Werror -Wno-gnu-zero-variadic-macro-arguments)
endif()

# ---------------------------------------------------------------------------------------------------------------
# CrossLinkEngine
add_library(crosslink_engine STATIC
    src/engine/cl_engine.cpp
    src/engine/cl_meter.cpp
    src/engine/cl_patchbay.cpp
    src/engine/cl_testgen.cpp
    src/engine/cl_audio_io.cpp
    src/engine/cl_net_util.cpp
    src/engine/cl_preset.cpp
    src/engine/cl_midi_bridge.cpp
    src/engine/cl_stagebox_sync.cpp
    src/engine/cl_multi_device.cpp
    src/engine/cl_server_ctrl.cpp
    src/engine/cl_fabric_agent.cpp
    src/engine/crypto_primitives.cpp
    ${ULAC256_DIR}/tests/test_signals.cpp   # integer reference signal generator of ULAC-256 (StudioHarmonicMix)
)
if(WIN32)
    target_sources(crosslink_engine PRIVATE src/engine/cl_wasapi_loopback.cpp)
    target_link_libraries(crosslink_engine PUBLIC iphlpapi ole32 shell32 advapi32 avrt winmm ws2_32)
elseif(APPLE)
    target_link_libraries(crosslink_engine PUBLIC "-framework CoreMIDI" "-framework CoreFoundation")
endif()
set(_LV_SDK_INC "${CMAKE_CURRENT_SOURCE_DIR}/../sdk-win64/include")
foreach(_cand
    "${LANVID_SDK_DIR}/include"
    "${CMAKE_CURRENT_SOURCE_DIR}/../sdk-win64/include"
    "${CMAKE_CURRENT_SOURCE_DIR}/../lanvid/sdk/include"
    "${CMAKE_CURRENT_SOURCE_DIR}/../../sdk/include")
    if(NOT _cand STREQUAL "/include" AND EXISTS "${_cand}/lanvid/fs_utf8.hpp")
        set(_LV_SDK_INC "${_cand}")
        break()
    endif()
endforeach()
target_include_directories(crosslink_engine
    PUBLIC  ${CMAKE_CURRENT_SOURCE_DIR}/include ${CMAKE_CURRENT_SOURCE_DIR}/src/engine ${_LV_SDK_INC}
    PRIVATE ${ULAC256_DIR}/tests)
target_link_libraries(crosslink_engine PUBLIC ulac_net_hal)
target_compile_options(crosslink_engine PRIVATE ${CL_WARN})

# Headless node (CLI) - same engine as the UI
add_executable(crosslink_node src/app/node_main.cpp)
target_link_libraries(crosslink_node PRIVATE crosslink_engine)
target_compile_options(crosslink_node PRIVATE ${CL_WARN})

# ---------------------------------------------------------------------------------------------------------------
# Virtual drivers
if(CROSSLINK_BUILD_DRIVERS)
    if(APPLE)
        add_subdirectory(driver/macos_hal)
    elseif(WIN32)
        add_subdirectory(driver/windows_asio_bridge)
    endif()
endif()

# ---------------------------------------------------------------------------------------------------------------
# CrossLink Studio UI
if(CROSSLINK_BUILD_UI)
    add_subdirectory(src/ui)
endif()

# ---------------------------------------------------------------------------------------------------------------
# Tests
add_subdirectory(tests)
