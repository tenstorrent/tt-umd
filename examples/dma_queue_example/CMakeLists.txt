add_executable(dma_queue_example dma_queue_example.cpp)

target_link_libraries(dma_queue_example PRIVATE umd::tt-umd)

set_target_properties(
    dma_queue_example
    PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY
            ${CMAKE_BINARY_DIR}/examples/dma_queue_example/
        OUTPUT_NAME
            dma_queue_example
)
