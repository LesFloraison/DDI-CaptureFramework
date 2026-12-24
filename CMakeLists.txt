cmake_minimum_required(VERSION 3.20)
project(DDI-CaptureFramework LANGUAGES CXX C)
include(CTest)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT CMAKE_SIZEOF_VOID_P EQUAL 8)
    message(FATAL_ERROR "DDI-CaptureFramework v1 supports x64 builds only.")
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
add_library(dcf_chunks_static STATIC
    src/capture/dxbc_recover.cpp
    src/rdc/rdc_stream.cpp
    src/rdc/d3d11_chunk_writer.cpp
)

# --- Out-of-process RDC LZ4 Streaming I/O Library (linked ONLY into dcf_ctl & offline tests) ---
set_source_files_properties(third_party/lz4/lz4.c PROPERTIES COMPILE_OPTIONS "/W0")
add_library(dcf_rdc_io_static STATIC
    third_party/lz4/lz4.c
    src/rdc/rdc_writer.cpp
)
target_include_directories(dcf_rdc_io_static PRIVATE "${CMAKE_SOURCE_DIR}/third_party/lz4")
target_link_libraries(dcf_rdc_io_static PUBLIC dcf_chunks_static)
include(src/rdc/d3d12.cmake)
add_subdirectory(tests/d3d12_samples)

# --- Out-of-Process Controller, Hotkey Daemon & LZ4/RDC Ring Sink ---
add_executable(dcf_ctl
    src/ctl/dcf_ctl.cpp
    src/ctl/ring_sink.cpp
)
target_link_libraries(dcf_ctl PRIVATE dcf_rdc_io_static advapi32 user32)

# --- Universal Win32 GUI Launcher (dcf_launcher.exe) ---
add_library(dcf_launcher_core STATIC
    src/launcher/launcher_config.cpp
    src/launcher/env_monitor.cpp
    src/launcher/control_host.cpp
    src/ctl/ring_sink.cpp
)
target_link_libraries(dcf_launcher_core PUBLIC dcf_rdc_io_static dxgi advapi32 user32 psapi)

add_executable(dcf_launcher WIN32
    src/launcher/main.cpp
    src/launcher/launcher_app.cpp
    src/launcher/dcf_launcher.rc
)
target_link_libraries(dcf_launcher PRIVATE dcf_launcher_core comctl32 comdlg32 shell32 ole32 gdi32 user32)
target_link_options(dcf_launcher PRIVATE /MANIFEST:NO)

# --- Offline Single-UMD Load & Zero-Extra-DLL Smoke Test ---
add_executable(proxy_load_test
    tests/proxy_load_test/proxy_load_test.cpp
)
target_link_libraries(proxy_load_test PRIVATE advapi32)

# --- Unit Tests ---
add_executable(test_dxbc_recover
    tests/unit/test_dxbc_recover.cpp
)
target_link_libraries(test_dxbc_recover PRIVATE dcf_chunks_static d3d11 d3dcompiler)

add_executable(test_rdc_writer
    tests/unit/test_rdc_writer.cpp
)
target_link_libraries(test_rdc_writer PRIVATE dcf_rdc_io_static d3d11 d3dcompiler)

add_executable(test_ring_stream
    tests/unit/test_ring_stream.cpp
    src/capture/ring_client.cpp
    src/ctl/ring_sink.cpp
)
target_link_libraries(test_ring_stream PRIVATE dcf_rdc_io_static advapi32)

add_executable(test_launcher_core
    tests/unit/test_launcher_core.cpp
    src/capture/ring_client.cpp
)
target_link_libraries(test_launcher_core PRIVATE dcf_launcher_core advapi32)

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

# --- Optional Headless RenderDoc GPU Replay Verifier ---
# Pass -DRENDERDOC_REPLAY_DIR=<path> (e.g. a RenderDoc source/build root containing
# renderdoc/api/replay/renderdoc_replay.h and x64/Release/renderdoc.lib or renderdoc.lib)
# to enable building rdc_verify.exe. The capture framework itself has zero dependency on RenderDoc.
set(RENDERDOC_REPLAY_DIR "" CACHE PATH "Optional RenderDoc source/build directory for building rdc_verify.exe")
set(_RDOC_LIB "")
set(_RDOC_INC "")
if(RENDERDOC_REPLAY_DIR)
    foreach(_cand IN ITEMS
        "${RENDERDOC_REPLAY_DIR}/x64/Release/renderdoc.lib"
        "${RENDERDOC_REPLAY_DIR}/build/Release/renderdoc.lib"
        "${RENDERDOC_REPLAY_DIR}/renderdoc.lib"
    )
        if(EXISTS "${_cand}")
            set(_RDOC_LIB "${_cand}")
            break()
        endif()
    endforeach()
    foreach(_inc_cand IN ITEMS
        "${RENDERDOC_REPLAY_DIR}/renderdoc"
        "${RENDERDOC_REPLAY_DIR}/include"
        "${RENDERDOC_REPLAY_DIR}"
    )
        if(EXISTS "${_inc_cand}/api/replay/renderdoc_replay.h")
            set(_RDOC_INC "${_inc_cand}")
            break()
        endif()
    endforeach()
endif()
if(_RDOC_LIB AND _RDOC_INC)
    message(STATUS "Building optional rdc_verify with RenderDoc replay library: ${_RDOC_LIB}")
    add_executable(rdc_verify
        tests/unit/rdc_verify.cpp
    )
    target_include_directories(rdc_verify PRIVATE "${_RDOC_INC}")
    target_link_libraries(rdc_verify PRIVATE "${_RDOC_LIB}")
    set_property(TARGET rdc_verify PROPERTY CXX_STANDARD 17)
    # RenderDoc replay headers have benign MSVC W4 warnings; silence them for this test target
    target_compile_options(rdc_verify PRIVATE /W3)
else()
    message(STATUS "RENDERDOC_REPLAY_DIR not set or renderdoc.lib not found; skipping optional rdc_verify target.")
endif()

# --- Auto-detect official Windows 11 WDK (d3d10umddi.h) for fused single nvldumdx.dll ---
set(WDK_INCLUDE_DIR "" CACHE PATH "Optional override for Windows WDK Include/<ver> directory")
set(WDK_D3D10UMDDI_CANDIDATES "")
if(WDK_INCLUDE_DIR AND EXISTS "${WDK_INCLUDE_DIR}/um/d3d10umddi.h")
    list(APPEND WDK_D3D10UMDDI_CANDIDATES "${WDK_INCLUDE_DIR}/um/d3d10umddi.h")
endif()
if(NOT WDK_D3D10UMDDI_CANDIDATES)
    get_filename_component(_WIN_KITS_ROOT
        "[HKEY_LOCAL_MACHINE\\SOFTWARE\\Microsoft\\Windows Kits\\Installed Roots;KitsRoot10]"
        ABSOLUTE)
    if(_WIN_KITS_ROOT AND EXISTS "${_WIN_KITS_ROOT}/Include")
        file(GLOB WDK_D3D10UMDDI_CANDIDATES "${_WIN_KITS_ROOT}/Include/*/um/d3d10umddi.h")
    endif()
endif()
if(NOT WDK_D3D10UMDDI_CANDIDATES AND DEFINED ENV{WindowsSdkDir})
    file(TO_CMAKE_PATH "$ENV{WindowsSdkDir}" _WIN_SDK_DIR)
    file(GLOB WDK_D3D10UMDDI_CANDIDATES "${_WIN_SDK_DIR}/Include/*/um/d3d10umddi.h")
endif()
if(NOT WDK_D3D10UMDDI_CANDIDATES AND DEFINED ENV{USERPROFILE})
    file(TO_CMAKE_PATH "$ENV{USERPROFILE}" _USER_PROFILE)
    file(GLOB WDK_D3D10UMDDI_CANDIDATES
        "${_USER_PROFILE}/.nuget/packages/microsoft.windows.wdk.x64/*/c/Include/*/um/d3d10umddi.h"
    )
endif()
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
    target_link_libraries(ddi11_capture_static PUBLIC dcf_chunks_static)

    # Single fused drop-in nvldumdx.dll (direct nvwgf2umx.dll loader + static DDI11 capture)
    add_library(nvldumdx SHARED
        src/proxy/dllmain.cpp
        src/proxy/proxy_exports.cpp
        src/proxy/nvldumdx.def
        src/proxy/nvldumdx.rc
    )
    target_link_libraries(nvldumdx PRIVATE ddi11_capture_static advapi32)

    option(DCF_ENABLE_DDI12 "Build the D3D12 DDI backend (WDK 26100+)" ON)
    if(DCF_ENABLE_DDI12 AND EXISTS "${WDK_UM_INCLUDE_DIR}/d3d12umddi.h")
        file(STRINGS "${WDK_UM_INCLUDE_DIR}/d3d12umddi.h" DCF_DDI12_HEADER
             REGEX "^#define D3D12DDI_BUILD_VERSION_0110 ")
        if(DCF_DDI12_HEADER)
            add_library(ddi12_capture_static STATIC
                src/capture/ddi12_signature.cpp
                src/capture/ddi12_shader.cpp
                src/capture/ddi12_adapter.cpp
            )
            target_include_directories(ddi12_capture_static PUBLIC
                "${WDK_UM_INCLUDE_DIR}" "${WDK_VER_DIR}/shared")
            target_link_libraries(ddi12_capture_static PUBLIC ddi11_capture_static)
            target_compile_definitions(nvldumdx PRIVATE DCF_DDI12)
            target_link_libraries(nvldumdx PRIVATE ddi12_capture_static)
            if(BUILD_TESTING)
                foreach(t test_ddi12 test_ddi12_flow)
                    add_executable(${t} tests/unit/${t}.cpp src/ctl/ring_sink.cpp)
                    target_link_libraries(${t} PRIVATE ddi12_capture_static dcf_rdc_io_static d3d12 d3dcompiler advapi32)
                endforeach()
            endif()
        else()
            message(WARNING "D3D12 capture requires WDK 26100 or newer. Building D3D11 only.")
        endif()
    endif()
else()
    message(STATUS "WDK d3d10umddi.h not yet installed; building WDK-independent targets only.")
    set(HAVE_WDK_D3D10UMDDI FALSE)
endif()

if(BUILD_TESTING)
    add_test(NAME test_driver_slots COMMAND powershell.exe -NoProfile -ExecutionPolicy Bypass
             -File "${CMAKE_CURRENT_SOURCE_DIR}/scripts/test_driver_slots.ps1")
    foreach(name test_dxbc_recover test_rdc_writer test_ring_stream test_launcher_core test_ddi12 test_ddi12_flow proxy_load_test)
        if(TARGET ${name})
            add_test(NAME ${name} COMMAND ${name} WORKING_DIRECTORY "$<TARGET_FILE_DIR:${name}>")
            set_tests_properties(${name} PROPERTIES RUN_SERIAL TRUE)
        endif()
    endforeach()
endif()
