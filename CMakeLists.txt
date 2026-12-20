cmake_minimum_required(VERSION 3.20)

project(force VERSION 0.1.0 LANGUAGES CXX)

if(NOT WIN32)
    message(FATAL_ERROR
        "force uses DXGI Desktop Duplication and builds only on Windows 8 or later.")
endif()

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

include(FetchContent)

# --- Dependencies -----------------------------------------------------------
# DirectX 11 / DXGI come with the Windows SDK: only the import libraries are
# linked below.
#
# OpenCV is too large to build through FetchContent in reasonable time, so it
# is found with find_package. With vcpkg, the vcpkg.json manifest installs it
# automatically; otherwise set OpenCV_DIR to an existing install.
find_package(OpenCV REQUIRED COMPONENTS core imgproc imgcodecs highgui)

# spdlog: use an installed package (e.g. from vcpkg) if there is one, otherwise
# fetch it.
find_package(spdlog CONFIG QUIET)
if(NOT spdlog_FOUND)
    message(STATUS "spdlog package not found: fetching it with FetchContent")
    FetchContent_Declare(
        spdlog
        GIT_REPOSITORY https://github.com/gabime/spdlog.git
        GIT_TAG        v1.14.1
        GIT_SHALLOW    TRUE
    )
    FetchContent_MakeAvailable(spdlog)
endif()

# --- Common compiler settings -----------------------------------------------
add_library(force_options INTERFACE)
target_compile_definitions(force_options INTERFACE
    WIN32_LEAN_AND_MEAN
    NOMINMAX
    UNICODE
    _UNICODE
)
if(MSVC)
    # /utf-8 is required by the fmt library bundled with spdlog.
    target_compile_options(force_options INTERFACE /W4 /permissive- /utf-8)
else()
    target_compile_options(force_options INTERFACE -Wall -Wextra -Wpedantic)
endif()

# --- Screen capture library -------------------------------------------------
add_library(screen_capture STATIC
    src/capture.cpp
    src/capture.hpp
)
target_include_directories(screen_capture PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/src
    ${OpenCV_INCLUDE_DIRS}
)
target_link_libraries(screen_capture
    PUBLIC
        force_options
        ${OpenCV_LIBS}
        spdlog::spdlog
    PRIVATE
        d3d11
        dxgi
)

# --- Test harness -----------------------------------------------------------
add_executable(capture_test src/main.cpp)
target_link_libraries(capture_test PRIVATE
    screen_capture
    winmm        # timeBeginPeriod, for accurate sleep_for pacing
)
