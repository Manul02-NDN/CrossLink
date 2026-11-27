cmake_minimum_required(VERSION 3.20)
project(CrossLinkServer VERSION 2.0.0 LANGUAGES CXX)

if(APPLE)
    enable_language(OBJCXX)
endif()

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

option(CROSSLINK_SERVER_BUILD_TESTS "Build CrossLink Server automated test suite" ON)

include(FetchContent)
find_package(Threads REQUIRED)

# ---- 1. CrossLink Audio Protocol Core (pure AUDIO component, zero video deps) ----
list(APPEND CMAKE_MODULE_PATH "${CMAKE_CURRENT_SOURCE_DIR}/cmake")
include(FindCrossLinkCore)

# ---- 2. SDL3 (Metal on macOS / Direct3D 11 on Windows / Vulkan on Linux) ----
find_package(SDL3 QUIET)
if(NOT SDL3_FOUND)
    message(STATUS "CrossLink Server: SDL3 not found locally, fetching SDL3 via FetchContent...")
    set(SDL_TEST_LIBRARY OFF CACHE BOOL "" FORCE)
    set(SDL_TESTS OFF CACHE BOOL "" FORCE)
    set(SDL_EXAMPLES OFF CACHE BOOL "" FORCE)
    set(SDL_SHARED OFF CACHE BOOL "" FORCE)
    set(SDL_STATIC ON CACHE BOOL "" FORCE)
    FetchContent_Declare(
        SDL3
        GIT_REPOSITORY https://github.com/libsdl-org/SDL.git
        GIT_TAG        release-3.2.10
        GIT_SHALLOW    TRUE
    )
    FetchContent_MakeAvailable(SDL3)
endif()

if(TARGET SDL3::SDL3)
    set(CL_SDL3_TARGET SDL3::SDL3)
elseif(TARGET SDL3::SDL3-static)
    set(CL_SDL3_TARGET SDL3::SDL3-static)
else()
    message(FATAL_ERROR "SDL3 target not available.")
endif()

# ---- 3. Dear ImGui (SDL3 + SDLRenderer3 backend -> Metal / D3D11 / Vulkan) ----
set(CROSSLINK_IMGUI_DIR "" CACHE PATH "Optional local path to Dear ImGui sources")
if(NOT CROSSLINK_IMGUI_DIR)
    if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/../build/_deps/imgui-src/imgui.cpp")
        set(IMGUI_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/../build/_deps/imgui-src")
        message(STATUS "CrossLink Server: reusing cached Dear ImGui at ${IMGUI_ROOT}")
    else()
        FetchContent_Declare(
            imgui
            GIT_REPOSITORY https://github.com/ocornut/imgui.git
            GIT_TAG        v1.92.9b
            GIT_SHALLOW    TRUE
        )
        FetchContent_MakeAvailable(imgui)
        set(IMGUI_ROOT "${imgui_SOURCE_DIR}")
    endif()
else()
    set(IMGUI_ROOT "${CROSSLINK_IMGUI_DIR}")
endif()

add_library(imgui_sdl3 STATIC
    "${IMGUI_ROOT}/imgui.cpp"
    "${IMGUI_ROOT}/imgui_draw.cpp"
    "${IMGUI_ROOT}/imgui_tables.cpp"
    "${IMGUI_ROOT}/imgui_widgets.cpp"
    "${IMGUI_ROOT}/backends/imgui_impl_sdl3.cpp"
    "${IMGUI_ROOT}/backends/imgui_impl_sdlrenderer3.cpp"
)
target_include_directories(imgui_sdl3 PUBLIC
    "${IMGUI_ROOT}"
    "${IMGUI_ROOT}/backends"
)
target_link_libraries(imgui_sdl3 PUBLIC ${CL_SDL3_TARGET})
if(MSVC)
    target_compile_options(imgui_sdl3 PRIVATE /W2 /utf-8)
else()
    target_compile_options(imgui_sdl3 PRIVATE -Wno-unused-parameter -Wno-sign-conversion)
endif()

# ---- 4. Optional Linux ALSA audio/MIDI backend ----
set(CL_SERVER_OS_LIBS "")
set(CL_SERVER_OS_DEFS "")
if(UNIX AND NOT APPLE)
    find_package(ALSA QUIET)
    if(ALSA_FOUND)
        message(STATUS "CrossLink Server: ALSA found -> enabling Linux ALSA enumeration")
        list(APPEND CL_SERVER_OS_LIBS ALSA::ALSA)
        list(APPEND CL_SERVER_OS_DEFS CL_SERVER_HAVE_ALSA=1)
    endif()
elseif(WIN32)
    list(APPEND CL_SERVER_OS_LIBS ws2_32 ole32 uuid winmm mmdevapi shell32)
endif()

# ---- 5. CrossLink Server Core Library (Hardware Audio -> CrossLink Protocol + Controller Integration) ----
add_library(crosslink_server_engine STATIC
    src/platform/app_paths.cpp
    src/platform/os_audio_bridge.cpp
    src/server/json_util.cpp
    src/server/state_store.cpp
    src/server/audio_server_engine.cpp
)
target_include_directories(crosslink_server_engine
    PUBLIC
        "${CMAKE_CURRENT_SOURCE_DIR}/src"
        "${CROSSLINK_CORE_ROOT}/sdk/include"
        "${CROSSLINK_CORE_ROOT}/sdk/cpp"
        "${CROSSLINK_CORE_ROOT}/src/crosslink"
        "${CROSSLINK_CORE_ROOT}/src"
)
target_compile_definitions(crosslink_server_engine
    PUBLIC
        NET_COMMON_NS=cl_sys
        NET_COMMON_IMPORT_NS=cl
        CL_HAVE_SHM_BUS=1
        CL_HAVE_OPUS=1
        ${CL_SERVER_OS_DEFS}
)
target_link_libraries(crosslink_server_engine
    PUBLIC
        crosslink_core
        Threads::Threads
        ${CL_SERVER_OS_LIBS}
)
if(MSVC)
    target_compile_options(crosslink_server_engine PRIVATE /W4 /utf-8 /permissive-)
    target_compile_definitions(crosslink_server_engine PUBLIC NOMINMAX WIN32_LEAN_AND_MEAN _CRT_SECURE_NO_WARNINGS)
else()
    target_compile_options(crosslink_server_engine PRIVATE -Wall -Wextra -Wpedantic)
endif()

# ---- 6. CrossLink Server Native Studio GUI Executable (SDL3 + Custom Studio UI / ImGui) ----
add_executable(CrossLinkServer
    src/main.cpp
    src/ui/studio_theme.cpp
    src/ui/studio_icons.cpp
    src/ui/studio_widgets.cpp
    src/ui/view_server.cpp
    src/ui/studio_app.cpp
)
target_link_libraries(CrossLinkServer PRIVATE
    crosslink_server_engine
    imgui_sdl3
    ${CL_SDL3_TARGET}
)
if(MSVC)
    target_compile_options(CrossLinkServer PRIVATE /W4 /utf-8 /permissive-)
else()
    target_compile_options(CrossLinkServer PRIVATE -Wall -Wextra -Wpedantic)
endif()

if(APPLE)
    set_target_properties(CrossLinkServer PROPERTIES
        MACOSX_BUNDLE FALSE
        BUILD_RPATH "/opt/homebrew/lib;/opt/homebrew/opt/sdl3/lib"
    )
endif()

# ---- 7. Automated Tests ----
if(CROSSLINK_SERVER_BUILD_TESTS)
    enable_testing()
    add_executable(crosslink_server_tests
        tests/test_crosslink_server.cpp
    )
    target_link_libraries(crosslink_server_tests PRIVATE crosslink_server_engine)
    if(MSVC)
        target_compile_options(crosslink_server_tests PRIVATE /W4 /utf-8 /permissive-)
    else()
        target_compile_options(crosslink_server_tests PRIVATE -Wall -Wextra -Wpedantic)
    endif()
    add_test(NAME crosslink_server_tests COMMAND crosslink_server_tests)
endif()
