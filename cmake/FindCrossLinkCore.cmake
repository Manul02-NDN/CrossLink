# FindCrossLinkCore.cmake
# Locates the local CrossLink Audio Protocol source tree (~/LanVid/lanvid) or falls back
# to FetchContent so Windows, macOS, and Linux builds work identically out of the box.

set(CROSSLINK_SDK_SOURCE_DIR "" CACHE PATH
    "Path to the LanVid/CrossLink repository root containing CMakeLists.txt")

if(NOT CROSSLINK_SDK_SOURCE_DIR)
    set(_cl_candidates
        "$ENV{HOME}/LanVid/lanvid"
        "$ENV{USERPROFILE}/LanVid/lanvid"
        "${CMAKE_CURRENT_LIST_DIR}/../../LanVid/lanvid"
        "${CMAKE_CURRENT_LIST_DIR}/../lanvid"
    )
    foreach(_cand IN LISTS _cl_candidates)
        if(EXISTS "${_cand}/CMakeLists.txt" AND EXISTS "${_cand}/src/crosslink/net/packet.hpp")
            get_filename_component(_cand_abs "${_cand}" ABSOLUTE)
            set(CROSSLINK_SDK_SOURCE_DIR "${_cand_abs}" CACHE PATH
                "Path to the LanVid/CrossLink repository root" FORCE)
            break()
        endif()
    endforeach()
endif()

# Reuse cached opus source if already downloaded nearby (speeds up offline/local builds)
if(NOT FETCHCONTENT_SOURCE_DIR_OPUS)
    set(_opus_cache_candidates
        "$ENV{HOME}/Downloads/LanVid Monitor/build/_sdk_build/_deps/opus-src"
        "${CMAKE_CURRENT_LIST_DIR}/../LanVid Monitor/build/_sdk_build/_deps/opus-src"
    )
    foreach(_oc IN LISTS _opus_cache_candidates)
        if(EXISTS "${_oc}/CMakeLists.txt")
            set(FETCHCONTENT_SOURCE_DIR_OPUS "${_oc}" CACHE PATH "Cached libopus source" FORCE)
            break()
        endif()
    endforeach()
endif()

if(CROSSLINK_SDK_SOURCE_DIR AND EXISTS "${CROSSLINK_SDK_SOURCE_DIR}/CMakeLists.txt")
    message(STATUS "CrossLink Controller: using local CrossLink protocol tree at ${CROSSLINK_SDK_SOURCE_DIR}")
    set(LANVID_SDK_COMPONENTS "AUDIO" CACHE STRING "" FORCE)
    set(LANVID_BUILD_VIDEO OFF CACHE BOOL "" FORCE)
    set(CROSSLINK_BUILD_AUDIO ON CACHE BOOL "" FORCE)
    set(LANVID_BUILD_SHARED OFF CACHE BOOL "" FORCE)
    set(LANVID_BUILD_TESTS OFF CACHE BOOL "" FORCE)
    add_subdirectory("${CROSSLINK_SDK_SOURCE_DIR}" "${CMAKE_BINARY_DIR}/_crosslink_core" EXCLUDE_FROM_ALL)
    set(CROSSLINK_CORE_ROOT "${CROSSLINK_SDK_SOURCE_DIR}")
else()
    include(FetchContent)
    message(STATUS "CrossLink Controller: fetching CrossLink protocol from GitHub...")
    set(LANVID_SDK_COMPONENTS "AUDIO" CACHE STRING "" FORCE)
    set(LANVID_BUILD_VIDEO OFF CACHE BOOL "" FORCE)
    set(CROSSLINK_BUILD_AUDIO ON CACHE BOOL "" FORCE)
    set(LANVID_BUILD_SHARED OFF CACHE BOOL "" FORCE)
    set(LANVID_BUILD_TESTS OFF CACHE BOOL "" FORCE)
    FetchContent_Declare(
        crosslink_repo
        GIT_REPOSITORY https://github.com/Manul02-NDN/lanvid.git
        GIT_TAG        main
        GIT_SHALLOW    TRUE
    )
    FetchContent_MakeAvailable(crosslink_repo)
    set(CROSSLINK_CORE_ROOT "${crosslink_repo_SOURCE_DIR}")
endif()

if(NOT TARGET crosslink_core)
    message(FATAL_ERROR "crosslink_core target was not created. Check CROSSLINK_SDK_SOURCE_DIR.")
endif()
