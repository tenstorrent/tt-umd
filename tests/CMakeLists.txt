add_library(test_common INTERFACE)
target_link_libraries(
    test_common
    INTERFACE
        umd::tt-umd
        tt-umd-utils::internal
        gtest_main
        gtest
        gmock
        pthread
        spdlog::spdlog_header_only
        fmt::fmt-header-only
        tt-logger::tt-logger
        $<$<BOOL:${TT_UMD_BUILD_SIMULATION}>:nng>
)
target_include_directories(
    test_common
    INTERFACE
        ${PROJECT_SOURCE_DIR}
        ${CMAKE_CURRENT_SOURCE_DIR}
)
# tt-umd-base's INCLUDE_DIRECTORIES carries its private third-party deps (e.g. asio), which are
# system includes on the library itself. Re-expose them as SYSTEM so clang-tidy keeps skipping
# third-party headers; without SYSTEM the copy lands as plain -I and trips warnings-as-errors.
target_include_directories(test_common SYSTEM INTERFACE "$<TARGET_PROPERTY:umd::tt-umd-base,INCLUDE_DIRECTORIES>")

if(MASTER_PROJECT)
    add_subdirectory(${CMAKE_CURRENT_SOURCE_DIR}/microbenchmark)
endif()
add_subdirectory(${CMAKE_CURRENT_SOURCE_DIR}/api)
add_subdirectory(${CMAKE_CURRENT_SOURCE_DIR}/baremetal)
add_subdirectory(${CMAKE_CURRENT_SOURCE_DIR}/destructive)
add_subdirectory(${CMAKE_CURRENT_SOURCE_DIR}/blackhole)
add_subdirectory(${CMAKE_CURRENT_SOURCE_DIR}/misc)
add_subdirectory(${CMAKE_CURRENT_SOURCE_DIR}/pcie)
# Opt-in via TT_UMD_BUILD_RDMA: needs libibverbs to build and an RDMA NIC to run. Deliberately left
# out of the umd_tests aggregate target, which CI runs, for the same reason.
if(TT_UMD_BUILD_RDMA)
    add_subdirectory(${CMAKE_CURRENT_SOURCE_DIR}/rdma)
endif()
# Needs the chippy-backed transports to build and a live emulator AXI command server to run, so it is
# left out of the umd_tests aggregate target as well.
if(TT_UMD_BUILD_GRENDEL_JTAG)
    add_subdirectory(${CMAKE_CURRENT_SOURCE_DIR}/emu)
endif()
add_subdirectory(${CMAKE_CURRENT_SOURCE_DIR}/unified)
add_subdirectory(${CMAKE_CURRENT_SOURCE_DIR}/wormhole)
add_subdirectory(${CMAKE_CURRENT_SOURCE_DIR}/test_utils)

add_custom_target(
    umd_tests
    DEPENDS
        unit_tests_blackhole
        unit_tests_wormhole
        unit_tests_glx
        test_pcie_device
        api_tests
        destructive_tests
        baremetal_tests
        umd_misc_tests
        tt_umd_utils_tests
        unified_tests
        test_utils_tests
)
