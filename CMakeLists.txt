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

# --- M2 Core (WDK-independent): DXBC recovery + RDC v1.2 / D3D11 v0x14 writer + LZ4 ---
set_source_files_properties(third_party/lz4/lz4.c PROPERTIES COMPILE_OPTIONS "/W0")
add_library(rd_core_static STATIC
    third_party/lz4/lz4.c
    src/capture/dxbc_recover.cpp
    src/rdc/rdc_writer.cpp
    src/rdc/d3d11_chunk_writer.cpp
)
target_include_directories(rd_core_static PRIVATE "${CMAKE_SOURCE_DIR}/third_party/lz4")
target_link_libraries(rd_core_static PRIVATE d3d11 dxgi)

add_executable(test_dxbc_recover
    tests/unit/test_dxbc_recover.cpp
)
target_link_libraries(test_dxbc_recover PRIVATE rd_core_static d3d11 d3dcompiler)

add_executable(test_rdc_writer
    tests/unit/test_rdc_writer.cpp
)
target_link_libraries(test_rdc_writer PRIVATE rd_core_static d3d11 d3dcompiler)

# --- D3D11 Sample Apps (run on NVIDIA dGPU via NvOptimusEnablement + DXGI enum) ---
add_executable(sample_triangle
    tests/d3d11_samples/sample_triangle.cpp
)
target_link_libraries(sample_triangle PRIVATE d3d11 dxgi d3dcompiler user32)

add_executable(sample_advanced
    tests/d3d11_samples/sample_advanced.cpp
)
target_link_libraries(sample_advanced PRIVATE d3d11 dxgi d3dcompiler user32)

add_executable(sample_hot_trigger
    tests/d3d11_samples/sample_hot_trigger.cpp
)
target_link_libraries(sample_hot_trigger PRIVATE d3d11 dxgi d3dcompiler user32)

# --- Headless RenderDuck GPU Replay Verifier (links against RenderDuck/x64/Release/riderduck.lib) ---
set(RENDERDUCK_DIR "${CMAKE_SOURCE_DIR}/RenderDuck")
if(EXISTS "${RENDERDUCK_DIR}/x64/Release/riderduck.lib")
    add_executable(rdc_verify
        tests/unit/rdc_verify.cpp
    )
    target_include_directories(rdc_verify PRIVATE "${RENDERDUCK_DIR}/riderduck")
    target_link_libraries(rdc_verify PRIVATE "${RENDERDUCK_DIR}/x64/Release/riderduck.lib")
    set_property(TARGET rdc_verify PROPERTY CXX_STANDARD 17)
    # RiderDuck replay headers have benign MSVC W4 warnings; silence them for this test target
    target_compile_options(rdc_verify PRIVATE /W3)
endif()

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

    # --- M2/M3: Pure Driver-Native D3D11 DDI Capture Engine (ddi11_capture.dll) ---
    add_library(ddi11_capture SHARED
        src/capture/capture_entry.cpp
        src/capture/ipc_client.cpp
        src/capture/ddi11_adapter.cpp
        src/capture/ddi11_state.cpp
        src/capture/ddi11_initstate.cpp
        src/capture/ddi11_frame_builder.cpp
        src/capture/ddi11_device_hooks.cpp
        src/capture/ddi11_capture.def
    )
    target_include_directories(ddi11_capture PRIVATE
        "${WDK_UM_INCLUDE_DIR}"
        "${WDK_VER_DIR}/shared"
    )
    target_link_libraries(ddi11_capture PRIVATE rd_core_static advapi32)
else()
    message(STATUS "WDK d3d10umddi.h not yet installed; building WDK-independent targets only.")
    set(HAVE_WDK_D3D10UMDDI FALSE)
endif()
