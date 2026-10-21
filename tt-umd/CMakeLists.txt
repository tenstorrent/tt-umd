cmake_minimum_required(VERSION 3.16)

set(POSITION_INDEPENDENT_CODE ON)
include(CheckFunctionExists)

if(TT_UMD_BUILD_SIMULATION)
    set(FBS_FILES
        ${PROJECT_SOURCE_DIR}/tt-umd/src/simulation/simulation_device.fbs
        ${PROJECT_SOURCE_DIR}/tt-umd/src/simulation/simulation_server_protocol.fbs
    )
    set(FBS_DEPENDS "")
    if(TARGET flatc)
        set(FBS_DEPENDS flatc)
    endif()
    set(FBS_GENERATED_HEADERS "")
    foreach(FBS_FILE ${FBS_FILES})
        get_filename_component(FBS_FILE_NAME ${FBS_FILE} NAME_WLE)
        set(FBS_GENERATED_HEADER "${CMAKE_CURRENT_BINARY_DIR}/${FBS_FILE_NAME}_generated.h")
        add_custom_command(
            OUTPUT
                ${FBS_GENERATED_HEADER}
            COMMAND
                flatc --cpp -o "${CMAKE_CURRENT_BINARY_DIR}" ${FBS_FILE}
            DEPENDS
                ${FBS_DEPENDS}
                ${FBS_FILE}
            COMMENT "Generating FlatBuffers header ${FBS_GENERATED_HEADER}"
            VERBATIM
        )
        list(APPEND FBS_GENERATED_HEADERS ${FBS_GENERATED_HEADER})
    endforeach()

    # Add FlatBuffers headers to the code analysis target
    add_custom_target(umd_device_generated_files DEPENDS ${FBS_GENERATED_HEADERS})
    add_dependencies(umd_all_generated_files umd_device_generated_files)
endif()

# The UMD core, built into the tt-umd library together with the workload layer that builds on top of it (see
# tt-umd-workload).
add_library(tt-umd-base OBJECT)
add_library(${PROJECT_NAME}::tt-umd-base ALIAS tt-umd-base)

# Enable unity builds for faster compilation
# Note: Requires TT_ENABLE_UNITY_BUILD function from parent project
if(COMMAND TT_ENABLE_UNITY_BUILD)
    tt_enable_unity_build(tt-umd-base)
endif()

target_sources(
    tt-umd-base
    PRIVATE
        src/arch/architecture_implementation_factory.cpp
        src/arch/architecture_registers.cpp
        src/arch/architecture_tlbs.cpp
        src/arch/tensix_soft_reset_layout.cpp
        src/arch/tlb_window_size.cpp
        src/system_memory/host_mem_channels.cpp
        src/system_memory/simulation_sysmem_manager.cpp
        src/system_memory/silicon_sysmem_manager.cpp
        src/system_memory/system_memory_buffer.cpp
        src/pcie/io_window_reconfigure.cpp
        src/pcie/tlb_window_common.cpp
        src/common/noc_address_space.cpp
        src/common/register_access.cpp
        src/io_window/io_window_target.cpp
        src/io_window/kmd_noc_window.cpp
        src/pcie/device_memcpy.cpp
        src/pcie/silicon_tlb_window.cpp
        src/pcie/silicon_tlb_handle.cpp
        src/tt_device_model/wormhole_tt_device_model.cpp
        src/tt_device_model/blackhole_tt_device_model.cpp
        src/tt_device_model/grendel_tt_device_model.cpp
        src/tt_device/ethernet_broadcast.cpp
        src/coordinates/coordinate_manager.cpp
        src/coordinates/coordinate_manager_arch_factory.cpp
        src/cpuset_lib.cpp
        src/arch/wormhole_implementation.cpp
        src/arch/blackhole_implementation.cpp
        src/arch/grendel_implementation.cpp
        src/hugepage.cpp
        src/logging/config.cpp
        src/pcie/pci_device.cpp
        src/pcie/sysfs.cpp
        src/pcie/tt_kmd_device_queries.cpp
        src/types/tlb.cpp
        src/cluster_descriptor.cpp
        src/tt_device/tt_device.cpp
        src/tt_device/tt_device_factory.cpp
        src/tt_device/tt_device_error.cpp
        src/tt_device/reset/classic_tile_risc_reset.cpp
        src/tt_device/reset/tsc_risc_reset.cpp
        src/tt_device/hang_detection/hang_detector.cpp
        src/tt_device/hang_detection/hang_detector_implementation.cpp
        src/tt_device/hang_detection/wormhole_hang_detector.cpp
        src/tt_device/hang_detection/blackhole_hang_detector.cpp
        src/tt_device/firmware/blackhole_arc_apb.cpp
        src/tt_device/firmware/blackhole_arc_message_queue.cpp
        src/tt_device/firmware/blackhole_device_firmware.cpp
        src/tt_device/firmware/wormhole_arc_window.cpp
        src/tt_device/firmware/wormhole_device_firmware.cpp
        src/tt_device/protocol/pcie_protocol.cpp
        src/tt_device/protocol/pcie_peer_window.cpp
        src/tt_device/protocol/kmd_protocol.cpp
        src/tt_device/protocol/remote_protocol.cpp
        src/tt_device/protocol/pcie_dma/wormhole_dma_transfer.cpp
        src/tt_device/protocol/pcie_dma/blackhole_dma_transfer.cpp
        src/firmware/firmware_info_provider_implementation.cpp
        src/firmware/firmware_utils.cpp
        src/types/risc_type.cpp
        src/soc_arch_descriptor.cpp
        src/soc_arch_descriptor_factory.cpp
        src/soc_descriptor.cpp
        src/coordinates/wormhole_coordinate_manager.cpp
        src/coordinates/blackhole_coordinate_manager.cpp
        src/coordinates/quasar_coordinate_manager.cpp
        src/coordinates/grendel_noc_address_resolver.cpp
        src/coordinates/att/att_resolver.cpp
        src/firmware_telemetry/arc_telemetry_reader.cpp
        src/firmware_telemetry/wormhole_arc_telemetry_reader.cpp
        src/firmware_telemetry/blackhole_arc_telemetry_reader.cpp
        src/firmware_telemetry/smbus_arc_telemetry_reader.cpp
        src/device_events/blackhole_event_source.cpp
        src/device_events/kmd_device_event_listener.cpp
        src/device_events/kmd_device_event_reader.cpp
        src/noc_access.cpp
        src/warm_reset.cpp
        src/warm_reset_with_recovery.cpp
        src/types/xy_pair.cpp
        src/utils/lock_manager.cpp
        src/utils/kmd_mutex.cpp
        src/utils/noc_cleanup_write.cpp
        src/topology/topology_discovery.cpp
        src/topology/topology_discovery_blackhole.cpp
        src/topology/topology_discovery_wormhole.cpp
        src/topology/topology_discovery_error.cpp
        src/topology/ip_block_layout.cpp
        src/tt_device/remote_communication.cpp
        src/tt_device/remote_communication_legacy_firmware.cpp
        # UNIX domain socket (asio, already a core dependency) + filesystem; no simulation deps,
        # so always built. This lets its unit tests run in the no-card baremetal CI lane
        # (TT_UMD_BUILD_SIMULATION=OFF).
        src/simulation/simulation_server_socket.cpp
        src/simulation/simulation_client.cpp
        # Length-prefixed message framing over the socket (uses asio, a core dependency; no
        # FlatBuffers), so it is always built and unit-tested in the same no-card baremetal lane.
        src/simulation/simulation_server_transport.cpp
)

if(TT_UMD_BUILD_SIMULATION)
    target_sources(
        tt-umd-base
        PRIVATE
            src/simulation/simulation_connector.cpp
            src/simulation/simulation_server_protocol.cpp
            src/simulation/simulation_device_identity.cpp
            src/simulation/simulation_host.cpp
            src/simulation/simulator_paths.cpp
            src/simulation/tt_sim_communicator.cpp
            src/simulation/rtl_sim_channel.cpp
            src/simulation/rtl_sim_communicator.cpp
            src/simulation/rtl_sim_session.cpp
            src/simulation/rtl_sim_att_program.cpp
            src/simulation/rtl_sim_ip_block_layout.cpp
            src/tt_device/simulation_tt_device.cpp
            src/tt_device/reset/tt_sim_risc_reset.cpp
            src/tt_device/reset/rtl_sim_risc_reset.cpp
            src/tt_device/rtl_simulation_tt_device.cpp
            src/tt_device/protocol/simulation_protocol.cpp
            src/tt_device/protocol/tt_sim_protocol.cpp
            src/tt_device/protocol/simulation_noc_protocol.cpp
            # Composes the protocol above, so it cannot be built without it. Every user of it is a
            # simulation device, all of which are in this block too.
            src/tt_device_model/simulation_tt_device_model.cpp
            src/tt_device/simulation_device_factory.cpp
            src/pcie/tt_sim_tlb_window.cpp
            src/pcie/tt_sim_tlb_handle.cpp
            src/pcie/rtl_sim_tlb_window.cpp
            src/pcie/rtl_sim_tlb_handle.cpp
            src/pcie/simulation_tlb_allocator.cpp
            ${FBS_GENERATED_HEADERS}
    )
    target_compile_definitions(tt-umd-base PUBLIC TT_UMD_BUILD_SIMULATION)
endif()

if(TT_UMD_BUILD_EMULE)
    target_sources(
        tt-umd-base
        PRIVATE
            src/io_window/sw_emule_io_window.cpp
            src/tt_device/protocol/sw_emule_protocol.cpp
            src/tt_device/sw_emule_device_memory.cpp
            src/tt_device_model/sw_emule_tt_device_model.cpp
    )
    target_link_libraries(tt-umd-base PRIVATE tt-emule::headers)
endif()

if(CMAKE_VERSION VERSION_GREATER_EQUAL 3.23)
    target_sources(
        tt-umd-base
        PUBLIC
            FILE_SET api
            TYPE HEADERS
            BASE_DIRS ${CMAKE_CURRENT_SOURCE_DIR}/api
            FILES
                api/tt-umd/arch/architecture_implementation.hpp
                api/tt-umd/arch/architecture_implementation_factory.hpp
                api/tt-umd/arch/architecture_registers.hpp
                api/tt-umd/arch/architecture_tlbs.hpp
                api/tt-umd/arch/configs/keraunos_address_map.hpp
                api/tt-umd/firmware_telemetry/arc_telemetry_reader.hpp
                api/tt-umd/firmware_telemetry/firmware_telemetry_reader.hpp
                api/tt-umd/firmware_telemetry/smbus_arc_telemetry_reader.hpp
                api/tt-umd/device_events/blackhole_event_source.hpp
                api/tt-umd/device_events/device_event_listener.hpp
                api/tt-umd/device_events/device_event_reader.hpp
                api/tt-umd/coordinates/att/att_map.hpp
                api/tt-umd/coordinates/att/att_window.hpp
                api/tt-umd/coordinates/att/att_resolver.hpp
                api/tt-umd/coordinates/att/configs/grendel_qsr1_att_map.hpp
                api/tt-umd/coordinates/att/configs/horizon_2x3_att_map.hpp
                api/tt-umd/coordinates/att/configs/horizon_x2_att_map.hpp
                api/tt-umd/coordinates/att/configs/horizon_x2_columns_att_map.hpp
                api/tt-umd/arch/blackhole_implementation.hpp
                api/tt-umd/system_memory/host_mem_channels.hpp
                api/tt-umd/system_memory/system_memory_allocator.hpp
                api/tt-umd/system_memory/system_memory_buffer.hpp
                api/tt-umd/system_memory/sysmem_buffer.hpp
                api/tt-umd/coordinates/coordinate_manager.hpp
                api/tt-umd/coordinates/noc_address_resolver.hpp
                api/tt-umd/coordinates/grendel_noc_address_resolver.hpp
                api/tt-umd/logging/config.hpp
                api/tt-umd/utils/lock_manager.hpp
                api/tt-umd/utils/kmd_versions.hpp
                api/tt-umd/driver_atomics.hpp
                api/tt-umd/pcie/pci_device.hpp
                api/tt-umd/pcie/pcie_device_info.hpp
                api/tt-umd/pcie/silicon_tlb_window.hpp
                api/tt-umd/pcie/tlb_handle.hpp
                api/tt-umd/pcie/silicon_tlb_handle.hpp
                api/tt-umd/io_window/io_window.hpp
                api/tt-umd/warm_reset.hpp
                api/tt-umd/warm_reset_with_recovery.hpp
                api/tt-umd/utils/semver.hpp
                api/tt-umd/utils/kmd_mutex.hpp
                api/tt-umd/cluster_description.hpp
                api/tt-umd/utils/noc_cleanup_write.hpp
                api/tt-umd/cluster_descriptor.hpp
                api/tt-umd/types/core_coordinates.hpp
                api/tt-umd/tt_device/tt_device.hpp
                api/tt-umd/tt_device/tt_device_factory.hpp
                api/tt-umd/tt_device/tt_device_error.hpp
                api/tt-umd/tt_device/reset/risc_reset.hpp
                api/tt-umd/tt_device/hang_detection/hang_detector.hpp
                api/tt-umd/tt_device_model/tt_device_model.hpp
                api/tt-umd/types/eth_training_status.hpp
                api/tt-umd/tt_device/rtl_simulation_tt_device.hpp
                api/tt-umd/tt_device/simulation_tt_device.hpp
                api/tt-umd/tt_device/emu_tt_device.hpp
                api/tt-umd/tt_device/grendel_jtag_tt_device.hpp
                api/tt-umd/tt_device/grendel_tt_device.hpp
                api/tt-umd/simulation/rtl_sim_communicator.hpp
                api/tt-umd/simulation/rtl_sim_session.hpp
                api/tt-umd/simulation/simulation_host.hpp
                api/tt-umd/tt_device/simulation_device_factory.hpp
                api/tt-umd/tt_device/protocol/device_protocol.hpp
                api/tt-umd/tt_device/protocol/dma_interface.hpp
                api/tt-umd/tt_device/protocol/pcie_interface.hpp
                api/tt-umd/tt_device/protocol/peer_dma_interface.hpp
                api/tt-umd/tt_device/protocol/jtag_interface.hpp
                api/tt-umd/tt_device/protocol/grendel_jtag_protocol.hpp
                api/tt-umd/tt_device/protocol/remote_interface.hpp
                api/tt-umd/tt_device/firmware/blackhole_arc_apb.hpp
                api/tt-umd/tt_device/firmware/blackhole_arc_message_queue.hpp
                api/tt-umd/tt_device/firmware/device_firmware.hpp
                api/tt-umd/tt_device/firmware/wormhole_arc_window.hpp
                api/tt-umd/tt_device/remote_communication.hpp
                api/tt-umd/tt_device/remote_communication_legacy_firmware.hpp
                api/tt-umd/tt_device/ethernet_broadcast.hpp
                api/tt-umd/firmware/firmware_info_provider.hpp
                api/tt-umd/firmware/firmware_info_provider_implementation.hpp
                api/tt-umd/firmware/firmware_telemetry_mapping.hpp
                api/tt-umd/firmware/firmware_utils.hpp
                api/tt-umd/types/noc_id.hpp
                api/tt-umd/types/power_state.hpp
                api/tt-umd/types/register_access_width.hpp
                api/tt-umd/types/risc_type.hpp
                api/tt-umd/simulation/simulation_connector.hpp
                api/tt-umd/simulation/simulator_paths.hpp
                api/tt-umd/simulation/simulation_client.hpp
                api/tt-umd/simulation/simulation_device_identity.hpp
                api/tt-umd/simulation/simulation_server_protocol.hpp
                api/tt-umd/simulation/tt_sim_communicator.hpp
                api/tt-umd/soc_arch_descriptor.hpp
                api/tt-umd/soc_arch_descriptor_factory.hpp
                api/tt-umd/soc_descriptor.hpp
                api/tt-umd/topology/topology_discovery.hpp
                api/tt-umd/topology/topology_discovery_options.hpp
                api/tt-umd/topology/topology_discovery_error.hpp
                api/tt-umd/topology/ip_block_layout.hpp
                api/tt-umd/utils/common.hpp
                api/tt-umd/utils/error.hpp
                api/tt-umd/utils/mmio_timeout_config.hpp
                api/tt-umd/utils/timeouts.hpp
                api/tt-umd/types/arch.hpp
                api/tt-umd/types/blackhole_arc.hpp
                api/tt-umd/types/blackhole_eth.hpp
                api/tt-umd/types/blackhole_l1.hpp
                api/tt-umd/types/cluster_descriptor_types.hpp
                api/tt-umd/types/cluster_types.hpp
                api/tt-umd/types/communication_protocol.hpp
                api/tt-umd/types/core_coordinates.hpp
                api/tt-umd/types/dma.hpp
                api/tt-umd/types/gddr_telemetry.hpp
                api/tt-umd/types/host_memory.hpp
                api/tt-umd/types/telemetry.hpp
                api/tt-umd/types/tlb.hpp
                api/tt-umd/types/io_window_config.hpp
                api/tt-umd/types/wormhole_eth.hpp
                api/tt-umd/types/wormhole_l1.hpp
                api/tt-umd/types/wormhole_telemetry.hpp
                api/tt-umd/types/xy_pair.hpp
                api/tt-umd/arch/wormhole_implementation.hpp
                api/tt-umd/arch/grendel_implementation.hpp
                # Backward-compat forwarding header for the pre-rename "umd/device/..." include path.
                api/umd/device/tt_device/protocol/grendel_jtag_protocol.hpp
                api/umd/device/coordinates/noc_address_resolver.hpp
                api/umd/device/coordinates/grendel_noc_address_resolver.hpp
                api/umd/device/tt_device/emu_tt_device.hpp
                api/umd/device/tt_device/grendel_jtag_tt_device.hpp
                api/umd/device/tt_device/grendel_tt_device.hpp
    )
endif()

target_include_directories(
    tt-umd-base
    PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/api>
    PRIVATE
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/src>
        $<BUILD_INTERFACE:${CMAKE_CURRENT_BINARY_DIR}>
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}>/src/common
)

target_link_libraries(
    tt-umd-base
    PUBLIC
        fmt::fmt-header-only
    PRIVATE
        hwloc
        rt
        spdlog::spdlog_header_only
        tt-logger::tt-logger
        yaml-cpp::yaml-cpp
)

target_link_libraries(tt-umd-base PRIVATE umd_asio_lib)

target_link_libraries(tt-umd-base PRIVATE tt-kmd-lib::tt-kmd-lib)

# Grendel (chippy) JTAG. Empty INTERFACE lib when TT_UMD_BUILD_GRENDEL_JTAG=OFF,
# so this link is a no-op for normal builds.
target_link_libraries(tt-umd PRIVATE umd_grendel_jtag)

if(TT_UMD_BUILD_GRENDEL_JTAG)
    target_compile_definitions(tt-umd PRIVATE TT_UMD_BUILD_GRENDEL_JTAG)
    # These translation units include chippy headers and must compile as C++20.
    # Confine the bump to them (the -std override comes after the target's
    # -std=c++17, so it wins); UMD's public standard stays C++17.
    set(
        GRENDEL_CHIPPY_SRCS
        src/tt_device/protocol/grendel_jtag_protocol.cpp
        src/tt_device/grendel_jtag_tt_device.cpp
        src/tt_device/grendel_tt_device.cpp
        src/tt_device/grendel_flat_address.cpp
        src/tt_device/mimir_chippy_memory.cpp
    )
    if(TT_UMD_BUILD_SIMULATION)
        # The emu backend derives from SimulationTTDevice, which only exists in a simulation
        # build -- it is a pre-silicon backend, so it belongs to that layer rather than beside
        # the silicon protocol.
        list(APPEND GRENDEL_CHIPPY_SRCS src/tt_device/emu_tt_device.cpp)
    endif()
    target_sources(tt-umd PRIVATE ${GRENDEL_CHIPPY_SRCS})

    set(GRENDEL_CHIPPY_COMPILE_OPTIONS "-std=c++20")
    # Chippy's JTAG2AXI headers use C++20 std::format and require GCC/libstdc++ >= 13. Metal's
    # Clang toolchain may otherwise select the GCC 12 installation even when g++-13 is present.
    if(CMAKE_CXX_COMPILER_ID MATCHES "Clang")
        set(GRENDEL_GCC13_ROOT "/usr/lib/gcc/${CMAKE_LIBRARY_ARCHITECTURE}/13")
        if(NOT EXISTS "${GRENDEL_GCC13_ROOT}")
            message(
                FATAL_ERROR
                "TT_UMD_BUILD_GRENDEL_JTAG with Clang requires libstdc++ 13 at ${GRENDEL_GCC13_ROOT}"
            )
        endif()
        list(APPEND GRENDEL_CHIPPY_COMPILE_OPTIONS "--gcc-install-dir=${GRENDEL_GCC13_ROOT}")
        target_link_directories(tt-umd BEFORE PRIVATE "${GRENDEL_GCC13_ROOT}")
    endif()
    set_source_files_properties(
        ${GRENDEL_CHIPPY_SRCS}
        PROPERTIES
            COMPILE_OPTIONS
                "${GRENDEL_CHIPPY_COMPILE_OPTIONS}"
    )
endif()

# tt-umd-utils ships inside tt-umd rather than as its own package, but tt-umd public headers include its headers.
target_link_libraries(
    tt-umd-base
    PRIVATE
        tt-umd-utils::tt-umd-utils
        tt-umd-utils::internal
        tt-umd-utils::tracy-shim
)
target_include_directories(tt-umd-base PUBLIC $<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/tt-umd-utils/api>)

check_function_exists(
    backtrace
    HAVE_BACKTRACE
)

if(NOT HAVE_BACKTRACE)
    find_library(EXECINFO_LIB execinfo)
    if(EXECINFO_LIB)
        target_link_libraries(tt-umd-base PRIVATE ${EXECINFO_LIB})
    endif()
endif()

if(TT_UMD_BUILD_SIMULATION)
    target_link_libraries(
        tt-umd-base
        PRIVATE
            flatbuffers::flatbuffers
            nng
            uv_a
    )
endif()

# Installs the headers only: the objects are part of the tt-umd library.
if(CMAKE_VERSION VERSION_GREATER_EQUAL 3.23 AND NOT TT_UMD_BUILD_STATIC)
    install(
        TARGETS
            tt-umd-base
        FILE_SET
        api
            DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}
            COMPONENT umd-dev
    )
endif()
