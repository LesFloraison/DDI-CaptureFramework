cmake_minimum_required(VERSION 3.20)
project(renderduck_drv LANGUAGES CXX C)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT CMAKE_SIZEOF_VOID_P EQUAL 8)
    message(FATAL_ERROR "renderduck_drv v1 supports x64 builds only.")
endif()

# Static CRT (/MT) so proxy/capture DLLs have zero vcruntime140.dll dependency inside arbitrary processes
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

# Place all binaries directly under build/<Config>/
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
set(CMAKE_LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
set(CMAKE_ARCHIVE_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")

# Common compile flags: /W4, /guard:cf (Control Flow Guard compatibility for CFG processes), UNICODE
add_compile_definitions(UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
add_compile_options(/W4 /MP /guard:cf /utf-8)
add_link_options(/GUARD:CF)

include_directories("${CMAKE_SOURCE_DIR}/src")

# --- M1: Ultra-thin passthrough proxy DLL (zero WDK dependency) ---
add_library(nvldumdx_proxy SHARED
    src/proxy/dllmain.cpp
    src/proxy/proxy_exports.cpp
    src/proxy/nvldumdx_proxy.def
)
target_link_libraries(nvldumdx_proxy PRIVATE advapi32)

# --- M1: CLI Controller & Hotkey Daemon ---
add_executable(rd_ctl
    src/ctl/rd_ctl.cpp
)
target_link_libraries(rd_ctl PRIVATE advapi32 user32)

# --- M1: Offline Proxy Load Smoke Test ---
add_executable(proxy_load_test
    tests/proxy_load_test/proxy_load_test.cpp
)
target_link_libraries(proxy_load_test PRIVATE advapi32)

# --- Auto-detect official Windows 11 WDK (d3d10umddi.h) for M2/M3 ddi11_capture.dll ---
file(GLOB WDK_D3D10UMDDI_CANDIDATES
    "C:/Program Files (x86)/Windows Kits/10/Include/10.0.26100.0/um/d3d10umddi.h"
    "C:/Program Files (x86)/Windows Kits/10/Include/*/um/d3d10umddi.h"
)
if(WDK_D3D10UMDDI_CANDIDATES)
    list(SORT WDK_D3D10UMDDI_CANDIDATES ORDER DESCENDING)
    list(GET WDK_D3D10UMDDI_CANDIDATES 0 WDK_D3D10UMDDI_HEADER)
    get_filename_component(WDK_UM_INCLUDE_DIR "${WDK_D3D10UMDDI_HEADER}" DIRECTORY)
    get_filename_component(WDK_VER_DIR "${WDK_UM_INCLUDE_DIR}" DIRECTORY)
    message(STATUS "Found official WDK d3d10umddi.h at: ${WDK_D3D10UMDDI_HEADER}")
    set(HAVE_WDK_D3D10UMDDI TRUE)
else()
    message(STATUS "WDK d3d10umddi.h not yet installed; building M1 targets only.")
    set(HAVE_WDK_D3D10UMDDI FALSE)
endif()
