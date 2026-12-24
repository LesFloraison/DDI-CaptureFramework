target_sources(dcf_chunks_static PRIVATE src/rdc/d3d12_chunk_writer.cpp)

if(BUILD_TESTING)
    add_executable(test_d3d12_rdc tests/unit/test_d3d12_rdc.cpp)
    target_link_libraries(test_d3d12_rdc PRIVATE dcf_rdc_io_static d3d12 d3dcompiler)
    option(DCF_TEST_RDC_REPLAY "Test generated D3D12 files with RenderDoc replay and WARP" OFF)

    # rdc_verify is an optional target declared later in the root CMakeLists.
    function(dcf_add_d3d12_rdc_tests)
        if(DCF_TEST_RDC_REPLAY AND NOT TARGET rdc_verify)
            message(FATAL_ERROR "DCF_TEST_RDC_REPLAY needs RENDERDOC_REPLAY_DIR and renderdoc.dll on PATH")
        endif()
        foreach(scene IN ITEMS triangle advanced hot_trigger queues)
            set(name "d3d12_rdc_${scene}")
            set(base "$<TARGET_FILE_DIR:test_d3d12_rdc>/test_synthetic_d3d12_${scene}")
            add_test(NAME ${name} COMMAND test_d3d12_rdc "${base}.rdc" ${scene})
            if(DCF_TEST_RDC_REPLAY)
                set_tests_properties(${name} PROPERTIES FIXTURES_SETUP ${name}_file)
                add_test(NAME ${name}_replay COMMAND rdc_verify "${base}.rdc"
                         --warp --validate --expect-api D3D12 --sample ${scene} --save-png "${base}.png")
                set_tests_properties(${name}_replay PROPERTIES
                                     FIXTURES_REQUIRED ${name}_file RUN_SERIAL TRUE TIMEOUT 90)
            endif()
        endforeach()
    endfunction()
    cmake_language(DEFER CALL dcf_add_d3d12_rdc_tests)
endif()
