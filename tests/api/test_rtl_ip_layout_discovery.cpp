// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

// Topology discovery of an RTL simulator build with an ip_layout.yaml, with the simulator faked: the build is a
// scratch directory, and a thread per socket stands in for the simulator's side of it (dials the host, acks, answers
// reads), as docs/IP_LAYOUT.md describes for several processes sharing one run. RtlOneChipDiscovery fakes a build
// without an ip_layout.yaml the same way. No simulator is needed.

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <thread>
#include <unordered_set>
#include <utility>
#include <vector>

#include "simulation_device_generated.h"
#include "tests/test_utils/fetch_local_files.hpp"
#include "tests/test_utils/rtl_sim_mock_remote.hpp"
#include "tests/test_utils/simulation_discovery.hpp"
#include "tests/test_utils/simulation_socket_test_utils.hpp"
#include "tests/test_utils/simulator_layout.hpp"
#include "tt-umd-workload/chip/local_chip.hpp"
#include "tt-umd-workload/cluster.hpp"
#include "tt-umd/cluster_descriptor.hpp"
#include "tt-umd/firmware/firmware_info_provider.hpp"
#include "tt-umd/simulation/simulation_connector.hpp"
#include "tt-umd/simulation/simulator_info.hpp"
#include "tt-umd/soc_descriptor.hpp"
#include "tt-umd/topology/topology_discovery.hpp"
#include "tt-umd/topology/topology_discovery_options.hpp"
#include "tt-umd/tt_device/tt_device.hpp"
#include "tt-umd/types/arch.hpp"
#include "tt-umd/types/core_coordinates.hpp"
#include "tt-umd/types/simulation_backend_type.hpp"

using namespace tt::umd;
using tt::umd::test_utils::chips_of;
using tt::umd::test_utils::MockRemote;
using tt::umd::test_utils::ScopedServerDirectory;
using tt::umd::test_utils::simulation_discovery_options;
using tt::umd::test_utils::SimulatorLayout;

// A build whose layout has two devices on IP blocks of their own, each on its own socket and with its own SoC
// descriptor: device 0 is quasar_simulation_1x3.yaml (1 Tensix core), device 1 quasar_simulation_2x3.yaml (2 Tensix
// cores). The build's own soc_descriptor.yaml, quasar_simulation_9x4.yaml, has 32, so a device built from it rather
// than from the layout is caught. Each socket is pinned to a free port, so the fake simulator knows where to dial.
// run.sh only leaves a marker file, which shows whether this process launched the simulator. The variables the tests
// set, and a TT_VISIBLE_DEVICES that would pick the chips for them, are set aside and restored after each test.
class RtlIpLayoutDiscovery : public ::testing::Test {
protected:
    void SetUp() override {
        for (const char* variable : SAVED_VARIABLES) {
            const char* value = std::getenv(variable);
            saved_variables_.emplace_back(variable, value ? std::optional<std::string>(value) : std::nullopt);
        }
        unsetenv("TT_VISIBLE_DEVICES");
        layout_.add_soc_descriptor("quasar_simulation_9x4.yaml");
        for (const char* soc_descriptor : {"quasar_simulation_1x3.yaml", "quasar_simulation_2x3.yaml"}) {
            std::filesystem::copy_file(
                test_utils::get_soc_desc_path(soc_descriptor), layout_.directory() / soc_descriptor);
        }
        std::ofstream(layout_.directory() / "ip_layout.yaml") << R"(access_points:
  - host_access: umd_ip_layout_dev0
    ip_block: 0
  - host_access: umd_ip_layout_dev1
    ip_block: 1
devices:
  - access_points: [0]
    soc_descriptor: quasar_simulation_1x3.yaml
  - access_points: [1]
    soc_descriptor: quasar_simulation_2x3.yaml
)";
        const std::filesystem::path run_script = layout_.directory() / "run.sh";
        std::ofstream(run_script) << "#!/bin/sh\ntouch \"" << launch_marker().string() << "\"\n";
        std::filesystem::permissions(run_script, std::filesystem::perms::owner_all);

        setenv("TT_SIMULATOR_LOCALHOST", "1", 1);
        for (const std::string& socket : SOCKETS) {
            const std::string port = std::to_string(test_utils::free_local_port());
            setenv(("NNG_SOCKET_LOCAL_PORT_" + socket).c_str(), port.c_str(), 1);
            addresses_.push_back("tcp://localhost:" + port);
        }
    }

    void TearDown() override {
        serving_ = false;
        for (std::thread& simulator : simulators_) {
            simulator.join();
        }
        for (const std::string& socket : SOCKETS) {
            unsetenv(("NNG_SOCKET_LOCAL_PORT_" + socket).c_str());
            unsetenv(("NNG_SOCKET_ADDR_" + socket).c_str());
        }
        for (const auto& [variable, value] : saved_variables_) {
            if (value) {
                setenv(variable.c_str(), value->c_str(), 1);
            } else {
                unsetenv(variable.c_str());
            }
        }
    }

    // Plays the simulator's side of layout device @p device's socket until the test ends. Discovery waits for the
    // ack of every socket it serves, so a test that serves a socket the fake does not answer hangs.
    void simulate_device(int device) {
        simulators_.emplace_back([this, address = addresses_.at(device)] {
            MockRemote remote(address, DEVICE_COMMAND_EXIT);
            std::atomic<int> exits{0};
            while (serving_) {
                remote.answer_one(50, exits);
            }
        });
    }

    TopologyDiscoveryOptions served_by_another_process(
        const std::unordered_set<tt::ChipId>& target_devices = {}) const {
        TopologyDiscoveryOptions options = simulation_discovery_options(layout_.directory(), target_devices);
        options.simulation->launch_simulator = false;
        return options;
    }

    // Whether run.sh has run within @p timeout. The simulator is launched as a separate process, so its marker can
    // appear only after discovery returns.
    bool launched_within(std::chrono::milliseconds timeout) const {
        const auto deadline = std::chrono::steady_clock::now() + timeout;
        while (!std::filesystem::exists(launch_marker())) {
            if (std::chrono::steady_clock::now() >= deadline) {
                return false;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        return true;
    }

    std::filesystem::path launch_marker() const { return layout_.directory() / "launched"; }

    static constexpr const char* SAVED_VARIABLES[] = {
        "TT_VISIBLE_DEVICES",
        "TT_SIMULATOR_LOCALHOST",
        "TT_UMD_SIMULATOR_LAUNCH",
        "NNG_SOCKET_LOCAL_PORT",
        "NNG_SOCKET_ADDR"};
    static inline const std::vector<std::string> SOCKETS = {"umd_ip_layout_dev0", "umd_ip_layout_dev1"};

    SimulatorLayout layout_;
    std::vector<std::string> addresses_;
    std::atomic<bool> serving_{true};
    std::vector<std::thread> simulators_;
    std::vector<std::pair<std::string, std::optional<std::string>>> saved_variables_;
};

TEST_F(RtlIpLayoutDiscovery, DiscoversOneChipPerLayoutDevice) {
    simulate_device(0);
    simulate_device(1);

    const auto [cluster_desc, devices] = TopologyDiscovery::discover(served_by_another_process());

    EXPECT_EQ(chips_of(devices), (std::set<tt::ChipId>{0, 1}));
    EXPECT_EQ(devices.at(0)->get_soc_descriptor().get_cores(tt::CoreType::TENSIX).size(), 1u);
    EXPECT_EQ(devices.at(1)->get_soc_descriptor().get_cores(tt::CoreType::TENSIX).size(), 2u);
}

TEST_F(RtlIpLayoutDiscovery, DiscoveredDevicesAreBackedByRtl) {
    simulate_device(0);
    simulate_device(1);

    const auto [cluster_desc, devices] = TopologyDiscovery::discover(served_by_another_process());

    EXPECT_EQ(get_simulation_backend(*devices.at(0)), SimulationBackendType::RTL);
}

TEST_F(RtlIpLayoutDiscovery, DoesNotLaunchWhenAnotherProcessDoes) {
    simulate_device(0);
    simulate_device(1);

    const auto [cluster_desc, devices] = TopologyDiscovery::discover(served_by_another_process());

    EXPECT_FALSE(launched_within(std::chrono::seconds(2)));
}

// The positive control for DoesNotLaunchWhenAnotherProcessDoes: the marker does appear when this process launches.
TEST_F(RtlIpLayoutDiscovery, LaunchesTheSimulatorByDefault) {
    simulate_device(0);
    simulate_device(1);

    const auto [cluster_desc, devices] = TopologyDiscovery::discover(simulation_discovery_options(layout_.directory()));

    EXPECT_TRUE(launched_within(std::chrono::seconds(2)));
}

// Only device 1's socket is answered: discovery must not serve device 0's, or it would wait for its ack.
TEST_F(RtlIpLayoutDiscovery, TargetedDeviceIsRenumberedFromZero) {
    simulate_device(1);

    const auto [cluster_desc, devices] = TopologyDiscovery::discover(served_by_another_process({1}));

    EXPECT_EQ(chips_of(devices), (std::set<tt::ChipId>{0}));
    EXPECT_EQ(devices.at(0)->get_soc_descriptor().get_cores(tt::CoreType::TENSIX).size(), 2u);
}

TEST_F(RtlIpLayoutDiscovery, DiscoveryStampsTheCallersClusterId) {
    simulate_device(0);
    simulate_device(1);
    TopologyDiscoveryOptions options = served_by_another_process();
    options.cluster_id = "ip-layout.cluster_1";

    const auto [cluster_desc, devices] = TopologyDiscovery::discover(options);

    EXPECT_EQ(cluster_desc->get_cluster_id(), std::optional<std::string>("ip-layout.cluster_1"));
}

// No device is faked: discovery must refuse the id before it serves any socket.
TEST_F(RtlIpLayoutDiscovery, IllegalClusterIdIsRefused) {
    TopologyDiscoveryOptions options = served_by_another_process();
    options.cluster_id = "not a cluster id!";

    EXPECT_ANY_THROW(TopologyDiscovery::discover(options));
}

TEST_F(RtlIpLayoutDiscovery, ClusterLeavesLaunchingToAnotherProcess) {
    simulate_device(0);
    simulate_device(1);
    setenv("TT_UMD_SIMULATOR_LAUNCH", "0", 1);
    ClusterOptions options;
    options.chip_type = ChipType::SIMULATION;
    options.simulator_directory = layout_.directory();

    Cluster cluster(options);

    EXPECT_EQ(cluster.get_target_device_ids(), (std::set<tt::ChipId>{0, 1}));
    EXPECT_FALSE(launched_within(std::chrono::seconds(2)));
}

// An RTL simulator publishes no firmware telemetry, so its devices report no clock rather than failing to.
TEST_F(RtlIpLayoutDiscovery, DiscoveredDeviceReportsNoClock) {
    simulate_device(0);
    simulate_device(1);

    const auto [cluster_desc, devices] = TopologyDiscovery::discover(served_by_another_process());

    EXPECT_EQ(devices.at(0)->get_clock_freq(), 0u);
    EXPECT_EQ(devices.at(0)->get_firmware_info_provider()->get_clock_freq(), std::nullopt);
}

// The cross-process locks of a device are named after its communication id, so each device needs one set and distinct
// from the ids of the other devices this process opens.
TEST_F(RtlIpLayoutDiscovery, DiscoveredDevicesHaveCommunicationIdsOfTheirOwn) {
    simulate_device(0);
    simulate_device(1);

    const auto [cluster_desc, devices] = TopologyDiscovery::discover(served_by_another_process());

    EXPECT_NE(devices.at(0)->get_communication_device_id(), -1);
    EXPECT_NE(devices.at(1)->get_communication_device_id(), -1);
    EXPECT_NE(devices.at(0)->get_communication_device_id(), devices.at(1)->get_communication_device_id());
}

// tt-metal's RTL flow: a build without an ip_layout.yaml or a soc_descriptor.yaml, opened with the caller's own cluster
// and SoC descriptors. Such a build has no architecture of its own, so the chip takes the SoC descriptor's. The build
// serves one unsuffixed socket (NNG_SOCKET_ADDR, as tt-umd-simulators' run scripts read it).
TEST_F(RtlIpLayoutDiscovery, ClusterOpensACallerMockDescriptorOfTheCallersSocDescriptorArch) {
    const SimulatorLayout plain_build;
    std::ofstream(plain_build.directory() / "run.sh") << "#!/bin/sh\n";
    std::filesystem::permissions(plain_build.directory() / "run.sh", std::filesystem::perms::owner_all);
    const std::string port = std::to_string(test_utils::free_local_port());
    setenv("NNG_SOCKET_LOCAL_PORT", port.c_str(), 1);
    setenv("TT_UMD_SIMULATOR_LAUNCH", "0", 1);
    addresses_.push_back("tcp://localhost:" + port);
    simulate_device(static_cast<int>(addresses_.size()) - 1);
    const std::unique_ptr<ClusterDescriptor> mock =
        ClusterDescriptor::create_mock_cluster({0}, tt::ARCH::QUASAR, false);
    ClusterOptions options;
    options.chip_type = ChipType::SIMULATION;
    options.simulator_directory = plain_build.directory();
    options.cluster_descriptor = mock.get();
    options.topology_discovery_options.soc_descriptor_path =
        test_utils::get_soc_desc_path("quasar_simulation_1x3.yaml");

    Cluster cluster(options);

    EXPECT_NE(dynamic_cast<LocalChip*>(cluster.get_chip(0)), nullptr);
    EXPECT_EQ(cluster.get_soc_descriptor(0).get_cores(tt::CoreType::TENSIX).size(), 1u);
}

// A client attached to a host that serves the build reports the host's RTL simulator, as the host does.
TEST_F(RtlIpLayoutDiscovery, ClientOfAServedBuildReportsTheRtlSimulator) {
    simulate_device(0);
    simulate_device(1);
    setenv("TT_UMD_SIMULATOR_LAUNCH", "0", 1);
    const ScopedServerDirectory server_directory(SimulationConnector::allocate_server_directory());
    ClusterOptions host_options;
    host_options.chip_type = ChipType::SIMULATION;
    host_options.simulator_directory = layout_.directory();
    host_options.serve_simulation_devices_over_sockets = true;
    host_options.simulator_server_directory = server_directory.path();
    const Cluster host(host_options);
    ClusterOptions client_options;
    client_options.chip_type = ChipType::SIMULATION;
    client_options.simulator_directory = server_directory.path();
    const Cluster client(client_options);

    const auto connection = client.get_simulation_connection();

    ASSERT_TRUE(connection.has_value());
    EXPECT_EQ(connection->role, SimulationConnector::Role::Client);
    EXPECT_EQ(connection->backend, SimulationBackendType::RTL);
    EXPECT_EQ(connection->simulator, layout_.directory());
    std::set<tt::ChipId> chips;
    for (const auto& [chip, socket] : connection->sockets) {
        chips.insert(chip);
    }
    EXPECT_EQ(chips, (std::set<tt::ChipId>{0, 1}));
}

// docs/IP_LAYOUT.md's multi-process recipe: each process picks its layout devices with TT_VISIBLE_DEVICES. Only
// device 1's socket is answered, so serving device 0's too would hang waiting for its ack.
TEST_F(RtlIpLayoutDiscovery, VisibleDevicesSelectTheDevice) {
    simulate_device(1);
    setenv("TT_VISIBLE_DEVICES", "1", 1);

    const auto [cluster_desc, devices] = TopologyDiscovery::discover(served_by_another_process());

    EXPECT_EQ(chips_of(devices), (std::set<tt::ChipId>{0}));
    EXPECT_EQ(devices.at(0)->get_soc_descriptor().get_cores(tt::CoreType::TENSIX).size(), 2u);
}

// An RTL build without an ip_layout.yaml is one chip on the unnamed socket (NNG_SOCKET_ADDR), pinned to a free port
// and answered by a thread playing the simulator. run.sh exits at once. Whether the build ships a
// soc_descriptor.yaml (quasar_simulation_1x3.yaml, 1 Tensix core) is up to each test.
class RtlOneChipDiscovery : public ::testing::Test {
protected:
    void SetUp() override {
        for (const char* variable : SAVED_VARIABLES) {
            const char* value = std::getenv(variable);
            saved_variables_.emplace_back(variable, value ? std::optional<std::string>(value) : std::nullopt);
        }
        unsetenv("TT_VISIBLE_DEVICES");
        unsetenv("TT_UMD_SIMULATOR_LAUNCH");
        const std::filesystem::path run_script = layout_.directory() / "run.sh";
        std::ofstream(run_script) << "#!/bin/sh\nexit 0\n";
        std::filesystem::permissions(run_script, std::filesystem::perms::owner_all);

        setenv("TT_SIMULATOR_LOCALHOST", "1", 1);
        const std::string port = std::to_string(test_utils::free_local_port());
        setenv("NNG_SOCKET_LOCAL_PORT", port.c_str(), 1);
        simulator_ = std::thread([this, address = "tcp://localhost:" + port] {
            MockRemote remote(address, DEVICE_COMMAND_EXIT);
            std::atomic<int> exits{0};
            while (serving_) {
                remote.answer_one(50, exits);
            }
        });
    }

    void TearDown() override {
        serving_ = false;
        simulator_.join();
        for (const auto& [variable, value] : saved_variables_) {
            if (value) {
                setenv(variable.c_str(), value->c_str(), 1);
            } else {
                unsetenv(variable.c_str());
            }
        }
    }

    static constexpr const char* SAVED_VARIABLES[] = {
        "TT_VISIBLE_DEVICES",
        "TT_SIMULATOR_LOCALHOST",
        "TT_UMD_SIMULATOR_LAUNCH",
        "NNG_SOCKET_LOCAL_PORT",
        "NNG_SOCKET_ADDR"};

    SimulatorLayout layout_;
    std::atomic<bool> serving_{true};
    std::thread simulator_;
    std::vector<std::pair<std::string, std::optional<std::string>>> saved_variables_;
};

TEST_F(RtlOneChipDiscovery, DiscoversChipZeroWithNocTranslationOff) {
    layout_.add_soc_descriptor("quasar_simulation_1x3.yaml");

    const auto [cluster_desc, devices] = TopologyDiscovery::discover(simulation_discovery_options(layout_.directory()));

    const auto chips = cluster_desc->get_all_chips();
    EXPECT_EQ(std::set<tt::ChipId>(chips.begin(), chips.end()), (std::set<tt::ChipId>{0}));
    EXPECT_EQ(chips_of(devices), (std::set<tt::ChipId>{0}));
    EXPECT_EQ(cluster_desc->get_arch(0), tt::ARCH::QUASAR);
    EXPECT_FALSE(cluster_desc->get_noc_translation_table_en().at(0));
    EXPECT_FALSE(devices.at(0)->get_soc_descriptor().noc_translation_enabled);
    EXPECT_EQ(devices.at(0)->get_soc_descriptor().get_cores(tt::CoreType::TENSIX).size(), 1u);
}

// A build that ships no soc_descriptor.yaml takes the architecture of the one the caller supplies.
TEST_F(RtlOneChipDiscovery, TakesTheArchOfTheCallersSocDescriptor) {
    TopologyDiscoveryOptions options = simulation_discovery_options(layout_.directory());
    options.soc_descriptor_path = test_utils::get_soc_desc_path("quasar_simulation_1x3.yaml");

    const auto [cluster_desc, devices] = TopologyDiscovery::discover(options);

    EXPECT_EQ(cluster_desc->get_arch(0), tt::ARCH::QUASAR);
    EXPECT_EQ(devices.at(0)->get_soc_descriptor().get_cores(tt::CoreType::TENSIX).size(), 1u);
}

// A simulation Cluster with no targets opens the build's one chip.
TEST_F(RtlOneChipDiscovery, ClusterOpensChipZero) {
    layout_.add_soc_descriptor("quasar_simulation_1x3.yaml");
    ClusterOptions options;
    options.chip_type = ChipType::SIMULATION;
    options.simulator_directory = layout_.directory();

    Cluster cluster(options);

    EXPECT_EQ(cluster.get_target_device_ids(), (std::set<tt::ChipId>{0}));
}
