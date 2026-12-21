set(BAREMETAL_TESTS_SRCS
    test_architecture_tlbs.cpp
    test_pci_device_arch.cpp
    test_pci_device_ctor_failure.cpp
    test_kmd_lib_noc_io.cpp
    test_kmd_lib_events.cpp
    test_blackhole_event_source.cpp
    test_att_window.cpp
    test_att_resolver.cpp
    test_grendel_att_map.cpp
    test_horizon_x2_att_map.cpp
    test_ip_block_layout.cpp
    test_cluster_descriptor_offline.cpp
    test_cluster_descriptor_cluster_id.cpp
    test_core_coord_translation_wh.cpp
    test_core_coord_translation_bh.cpp
    test_core_coord_translation_quasar.cpp
    test_soc_arch_descriptor.cpp
    test_soc_descriptor.cpp
    test_tt_device_model.cpp
    test_long_jump.cpp
    test_notification_mechanism.cpp
    test_blackhole_arc_apb.cpp
    test_risc_reset.cpp
    test_tsc_risc_reset.cpp
    test_wormhole_arc_window.cpp
    test_refclk_counter.cpp
    test_arc_core_coordinates.cpp
    test_extended_board_id.cpp
    test_firmware_capabilities_bh.cpp
    test_blackhole_arc_message_queue.cpp
    test_register_access.cpp
    test_device_protocol.cpp
    # SimulationServerSocket and SimulationClient have no simulation deps (always compiled), so
    # their tests need no card and no simulation build -- they run in the no-card baremetal CI lane.
    test_simulation_server_socket.cpp
    test_simulation_client.cpp
    test_simulation_server_transport.cpp
    test_silicon_tlb_window.cpp
)

add_executable(baremetal_tests ${BAREMETAL_TESTS_SRCS})
target_link_libraries(baremetal_tests PRIVATE test_common)
# tt-umd links tt-kmd-lib privately, so the scalar NOC test reaches it only because
# libtt-umd.so re-exports it. Depend on it directly instead.
target_link_libraries(baremetal_tests PRIVATE tt-kmd-lib::tt-kmd-lib)

# yaml-cpp is private to tt-umd, so its headers do not reach here through test_common, and the
# ATT map fidelity test parses the vendored tables itself. Take the include path alone: linking
# the library would place a second copy of it in this binary beside the one already inside
# libtt-umd.so, which ASan reports as an ODR violation on YAML::Exception's typeinfo.
# When yaml-cpp is a shared system library, it is not inside libtt-umd.so, so link it.
target_include_directories(baremetal_tests PRIVATE $<TARGET_PROPERTY:yaml-cpp::yaml-cpp,INTERFACE_INCLUDE_DIRECTORIES>)
get_target_property(YAML_CPP_TYPE yaml-cpp::yaml-cpp TYPE)
if(YAML_CPP_TYPE STREQUAL "SHARED_LIBRARY")
    target_link_libraries(baremetal_tests PRIVATE yaml-cpp::yaml-cpp)
endif()
# CI runs these only in run-ttsim-tests.yml's "Run simulation-only baremetal tests" step, so a new
# suite here must match that step's --gtest_filter.
if(TT_UMD_BUILD_SIMULATION)
    target_sources(
        baremetal_tests
        PRIVATE
            test_simulation_tlb_allocator.cpp
            test_rtl_sim_att_program.cpp
            test_rtl_sim_ip_block_layout.cpp
            test_rtl_sim_session.cpp
            test_rtl_sim_tlb_window.cpp
            test_word_access.cpp
    )
endif()
set_target_properties(
    baremetal_tests
    PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY
            ${CMAKE_BINARY_DIR}/test/umd/baremetal
        OUTPUT_NAME
            baremetal_tests
)
