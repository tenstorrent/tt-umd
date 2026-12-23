set(MICROBENCHMARK_SRC_FILES
    benchmarks/tlb/test_tlb.cpp
    benchmarks/pcie_dma/test_pcie_dma.cpp
    benchmarks/ethernet_io/test_ethernet_io.cpp
    benchmarks/iommu/test_iommu.cpp
    benchmarks/simulator/test_simulator.cpp
    benchmarks/wc_combining/test_wc_combining.cpp
)
add_executable(umd_microbenchmark ${MICROBENCHMARK_SRC_FILES})
target_link_libraries(
    umd_microbenchmark
    PRIVATE
        test_common
        nanobench
        # tt-umd links tt-kmd-lib privately; the write-combining benchmark maps its TLB through it directly.
        tt-kmd-lib::tt-kmd-lib
)
target_include_directories(
    umd_microbenchmark
    PRIVATE
        ${nanobench_SOURCE_DIR}/src/include
        .
)
set_target_properties(
    umd_microbenchmark
    PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY
            ${CMAKE_BINARY_DIR}/test/umd/microbenchmark
)

# Host-side one-off benchmarks (e.g. locking backends) live in their own subdirectory with a
# dedicated CMakeLists, separate from the regular device microbenchmarks above.
add_subdirectory(host_benchmark)
