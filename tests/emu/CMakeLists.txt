add_executable(emu_tests test_emu_endpoint_device.cpp)
target_link_libraries(emu_tests PRIVATE test_common)
set_target_properties(
    emu_tests
    PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY
            ${CMAKE_BINARY_DIR}/test/umd/emu
        OUTPUT_NAME
            emu_tests
)
