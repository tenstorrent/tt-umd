# Check if this is being built as a standalone project by running cmake from this dir
if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
    # This is a root project build from install artifacts
    cmake_minimum_required(VERSION 3.16)
    project(tt_umd_tools)

    set(CMAKE_CXX_STANDARD 17)
    set(CMAKE_CXX_STANDARD_REQUIRED ON)

    message(STATUS "Building tools as standalone project from UMD install artifacts")

    include(${PROJECT_SOURCE_DIR}/../cmake/example_client.cmake)
endif()

add_library(tools_common INTERFACE)
target_link_libraries(
    tools_common
    INTERFACE
        umd::tt-umd
        tt-logger::tt-logger
        cxxopts::cxxopts
)

add_executable(telemetry telemetry.cpp)
target_link_libraries(telemetry PRIVATE tools_common)
set_target_properties(
    telemetry
    PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY
            ${CMAKE_BINARY_DIR}/tools/umd/
        OUTPUT_NAME
            telemetry
)

add_executable(topology topology.cpp)
target_link_libraries(topology PRIVATE tools_common)
set_target_properties(
    topology
    PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY
            ${CMAKE_BINARY_DIR}/tools/umd/
        OUTPUT_NAME
            topology
)

add_executable(harvesting harvesting.cpp)
target_link_libraries(harvesting PRIVATE tools_common)
set_target_properties(
    harvesting
    PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY
            ${CMAKE_BINARY_DIR}/tools/umd/
        OUTPUT_NAME
            harvesting
)

add_executable(system_health system_health.cpp)
target_link_libraries(system_health PRIVATE tools_common)
set_target_properties(
    system_health
    PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY
            ${CMAKE_BINARY_DIR}/tools/umd/
        OUTPUT_NAME
            system_health
)

# tlb_virus drives PCIDevice, which is not part of the installed API, so it is only built in-tree.
if(TARGET umd::tt-umd-base)
    add_executable(tlb_virus tlb_virus.cpp)
    target_link_libraries(tlb_virus PRIVATE tools_common)
    target_include_directories(tlb_virus SYSTEM PRIVATE "$<TARGET_PROPERTY:umd::tt-umd-base,INCLUDE_DIRECTORIES>")
    set_target_properties(
        tlb_virus
        PROPERTIES
            RUNTIME_OUTPUT_DIRECTORY
                ${CMAKE_BINARY_DIR}/tools/umd/
            OUTPUT_NAME
                tlb_virus
    )
endif()

add_executable(warm_reset warm_reset.cpp)
target_link_libraries(warm_reset PRIVATE tools_common)
set_target_properties(
    warm_reset
    PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY
            ${CMAKE_BINARY_DIR}/tools/umd/
        OUTPUT_NAME
            warm_reset
)

add_executable(lock_virus lock_virus.cpp)
target_link_libraries(lock_virus PRIVATE tools_common)
set_target_properties(
    lock_virus
    PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY
            ${CMAKE_BINARY_DIR}/tools/umd/
        OUTPUT_NAME
            lock_virus
)

# sim_server manages simulation host processes, so it is only built when the simulation backend is.
if(TT_UMD_BUILD_SIMULATION)
    add_executable(sim_server sim_server.cpp)
    target_link_libraries(sim_server PRIVATE tools_common)
    set_target_properties(
        sim_server
        PROPERTIES
            RUNTIME_OUTPUT_DIRECTORY
                ${CMAKE_BINARY_DIR}/tools/umd/
            OUTPUT_NAME
                sim_server
    )
endif()

add_custom_target(
    umd_tools
    DEPENDS
        telemetry
        topology
        harvesting
        system_health
        warm_reset
        tlb_virus
        lock_virus
)
if(TT_UMD_BUILD_SIMULATION)
    add_dependencies(umd_tools sim_server)
endif()
