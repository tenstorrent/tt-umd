add_executable(
    drisc_tests
    test_drisc_dma_queue.cpp
    test_drisc_host_address.cpp
    test_drisc_msi.cpp
    test_drisc_transfer.cpp
    test_kmd_wake.cpp
)
target_link_libraries(drisc_tests PRIVATE test_common)
set_target_properties(
    drisc_tests
    PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY
            ${CMAKE_BINARY_DIR}/test/umd/drisc
)
