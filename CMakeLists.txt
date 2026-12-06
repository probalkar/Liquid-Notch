cmake_minimum_required(VERSION 3.24)
project(LiquidNotch VERSION 1.1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# Leave empty for local pre-GitHub builds; GitHub Actions sets this automatically from github.repository
set(LIQUID_NOTCH_GITHUB_REPO "" CACHE STRING "GitHub owner/repo for in-app updates")
set(LIQUID_NOTCH_APP_VERSION "${PROJECT_VERSION}" CACHE STRING "App semantic version string")

# Statically link MSVC runtime so Release builds are standalone portable binaries
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

add_executable(LiquidNotch WIN32
    src/main.cpp
    src/notch_compositor.cpp
)

target_compile_definitions(LiquidNotch PRIVATE
    UNICODE
    _UNICODE
    WIN32_LEAN_AND_MEAN
    NOMINMAX
    LIQUID_NOTCH_VERSION="${LIQUID_NOTCH_APP_VERSION}"
)

if(NOT LIQUID_NOTCH_GITHUB_REPO STREQUAL "")
    target_compile_definitions(LiquidNotch PRIVATE
        LIQUID_NOTCH_GITHUB_REPO="${LIQUID_NOTCH_GITHUB_REPO}"
    )
endif()

if(MSVC)
    target_compile_options(LiquidNotch PRIVATE /W4 /permissive- /utf-8)
endif()

target_link_libraries(LiquidNotch PRIVATE
    windowsapp
    d3d11
    d3dcompiler
    dcomp
    d2d1
    dwrite
    dxgi
    dxguid
    windowscodecs
    ole32
    shell32
    winhttp
    bcrypt
    advapi32
    gdi32
)