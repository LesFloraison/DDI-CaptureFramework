cmake_minimum_required(VERSION 3.20)
project(renderduck_drv LANGUAGES CXX C)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT CMAKE_SIZEOF_VOID_P EQUAL 8)
    message(FATAL_ERROR "renderduck_drv v1 supports x64 builds only.")
endif()

# Static CRT (/MT) so nvldumdx.dll has zero vcruntime140.dll dependency inside arbitrary processes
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

# --- Core Chunk & DXBC Library (zero LZ4 / zero disk I/O / zero d3d11 runtime imports) ---
add_library(rd_chunks_static STATIC
    src/capture/dxbc_recover.cpp
    src/rdc/rdc_stream.cpp
    src/rdc/d3d11_chunk_writer.cpp
)

# --- Out-of-process RDC LZ4 Streaming I/O Library (linked ONLY into rd_ctl & offline tests) ---
set_source_files_properties(third_party/lz4/lz4.c PROPERTIES COMPILE_OPTIONS "/W0")
add_library(rd_rdc_io_static STATIC
    third_party/lz4/lz4.c
    src/rdc/rdc_writer.cpp
)
target_include_directories(rd_rdc_io_static PRIVATE "${CMAKE_SOURCE_DIR}/third_party/lz4")
target_link_libraries(rd_rdc_io_static PUBLIC rd_chunks_static)

# --- Out-of-Process Controller, Hotkey Daemon & LZ4/RDC Ring Sink ---
add_executable(rd_ctl
    src/ctl/rd_ctl.cpp
    src/ctl/ring_sink.cpp
)
target_link_libraries(rd_ctl PRIVATE rd_rdc_io_static advapi32 user32)

# --- Universal Win32 GUI Launcher (rd_launcher.exe) ---
add_library(rd_launcher_core STATIC
    src/launcher/launcher_config.cpp
    src/launcher/env_monitor.cpp
    src/launcher/control_host.cpp
    src/ctl/ring_sink.cpp
)
target_link_libraries(rd_launcher_core PUBLIC rd_rdc_io_static dxgi advapi32 user32 psapi)

add_executable(rd_launcher WIN32
    src/launcher/main.cpp
    src/launcher/launcher_app.cpp
    src/launcher/rd_launcher.rc
)
target_link_libraries(rd_launcher PRIVATE rd_launcher_core comctl32 comdlg32 shell32 ole32 gdi32 user32)
target_link_options(rd_launcher PRIVATE /MANIFEST:NO)

# --- Offline Single-UMD Load & Zero-Extra-DLL Smoke Test ---
add_executable(proxy_load_test
    tests/proxy_load_test/proxy_load_test.cpp
)
target_link_libraries(proxy_load_test PRIVATE advapi32)

# --- Unit Tests ---
add_executable(test_dxbc_recover
    tests/unit/test_dxbc_recover.cpp
)
target_link_libraries(test_dxbc_recover PRIVATE rd_chunks_static d3d11 d3dcompiler)

add_executable(test_rdc_writer
    tests/unit/test_rdc_writer.cpp
)
target_link_libraries(test_rdc_writer PRIVATE rd_rdc_io_static d3d11 d3dcompiler)

add_executable(test_ring_stream
    tests/unit/test_ring_stream.cpp
    src/capture/ring_client.cpp
    src/ctl/ring_sink.cpp
)
target_link_libraries(test_ring_stream PRIVATE rd_rdc_io_static advapi32)

add_executable(test_launcher_core
    tests/unit/test_launcher_core.cpp
    src/capture/ring_client.cpp
)
target_link_libraries(test_launcher_core PRIVATE rd_launcher_core advapi32)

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

# --- Auto-detect official Windows 11 WDK (d3d10umddi.h) for fused single nvldumdx.dll ---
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

    # Statically compiled DDI11 capture engine (zero separate ddi11_capture.dll)
    add_library(ddi11_capture_static STATIC
        src/capture/ipc_client.cpp
        src/capture/ring_client.cpp
        src/capture/ddi11_adapter.cpp
        src/capture/ddi11_state.cpp
        src/capture/ddi11_initstate.cpp
        src/capture/ddi11_frame_builder.cpp
        src/capture/ddi11_device_hooks.cpp
    )
    target_include_directories(ddi11_capture_static PUBLIC
        "${WDK_UM_INCLUDE_DIR}"
        "${WDK_VER_DIR}/shared"
    )
    target_link_libraries(ddi11_capture_static PUBLIC rd_chunks_static)

    # Single fused drop-in nvldumdx.dll (direct nvwgf2umx.dll loader + static DDI11 capture)
    add_library(nvldumdx SHARED
        src/proxy/dllmain.cpp
        src/proxy/proxy_exports.cpp
        src/proxy/nvldumdx.def
        src/proxy/nvldumdx.rc
    )
    target_link_libraries(nvldumdx PRIVATE ddi11_capture_static advapi32)
else()
    message(STATUS "WDK d3d10umddi.h not yet installed; building WDK-independent targets only.")
    set(HAVE_WDK_D3D10UMDDI FALSE)
endif()
