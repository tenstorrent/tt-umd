// SPDX-FileCopyrightText: (c) 2025 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#include <gtest/gtest.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <set>
#include <unordered_set>
#include <vector>

#include "simulation/simulation_server_socket.hpp"
#include "tests/test_utils/simulation_socket_test_utils.hpp"
#include "tt-umd-workload/cluster.hpp"
#include "tt-umd-workload/simulation/simulation_chip.hpp"
#include "tt-umd/cluster_descriptor.hpp"
#include "tt-umd/simulation/simulation_client.hpp"
#include "tt-umd/simulation/simulation_connector.hpp"
#include "tt-umd/simulation/simulation_device_identity.hpp"
#include "tt-umd/simulation/simulation_server_protocol.hpp"
#include "tt-umd/simulation/simulator_paths.hpp"
#include "tt-umd/soc_descriptor.hpp"
#include "tt-umd/tt_device/tt_device.hpp"
#include "tt-umd/types/cluster_types.hpp"
#include "tt-umd/types/core_coordinates.hpp"
#include "tt-umd/types/noc_id.hpp"
#include "tt-umd/utils/error.hpp"

using namespace tt::umd;

namespace {

// How many of these servers are the directory under test. The listing is machine-wide, so a test
// may only assert about its own directory -- a concurrent run's servers are legitimately in there
// alongside it.
int count_directory(const std::vector<SimulationServerInfo>& servers, const std::filesystem::path& directory) {
    return static_cast<int>(
        std::count_if(servers.begin(), servers.end(), [&directory](const SimulationServerInfo& server) {
            return server.directory == directory;
        }));
}

// The permission bits of path (setuid/setgid/sticky included), for comparing against octal modes.
unsigned mode_of(const std::filesystem::path& path) {
    return static_cast<unsigned>(std::filesystem::status(path).permissions()) & 07777;
}

}  // namespace

// Integration: with no live host, discovery creates a host device that binds + exposes its
// socket, and tears it down with the device. Requires TT_UMD_SIMULATOR.
TEST(SimulationConnector, CreatesHostDeviceAndExposesSocket) {
    const char* simulator_path = std::getenv("TT_UMD_SIMULATOR");
    if (simulator_path == nullptr) {
        GTEST_SKIP() << "TT_UMD_SIMULATOR is not set.";
    }

    // Each server gets its own directory, so a fresh one never collides with a concurrent run.
    const std::filesystem::path server_directory = SimulationServerSocket::allocate_server_directory();
    const std::filesystem::path socket = SimulationServerSocket::default_socket_path(server_directory, 0);

    SimulationConnectorOptions options;
    options.simulator_directory = simulator_path;
    options.serve_over_sockets = true;  // this test exercises the socket-serving host path
    options.server_directory = server_directory;

    {
        auto devices = SimulationConnector::discover(options).devices;
        ASSERT_EQ(devices.size(), 1u);
        ASSERT_NE(devices.at(0), nullptr);
        EXPECT_TRUE(std::filesystem::exists(socket));  // host exposed it
    }

    EXPECT_FALSE(std::filesystem::exists(socket));                  // torn down with the device
    EXPECT_FALSE(std::filesystem::is_directory(server_directory));  // and its now-empty directory removed
}

// With serving off (the default), discover() still creates a working host device, but it is private
// in-process: no socket is published, so nothing else can attach. This is the direct-use entry point
// into the TTDevice layer for callers that don't want cross-process IPC. Requires TT_UMD_SIMULATOR.
TEST(SimulationConnector, CreatesPrivateHostDeviceWhenNotServing) {
    const char* simulator_path = std::getenv("TT_UMD_SIMULATOR");
    if (simulator_path == nullptr) {
        GTEST_SKIP() << "TT_UMD_SIMULATOR is not set.";
    }

    // No server directory is claimed when serving is off; if the connector wrongly served, it would
    // land here, so assert this stays empty.
    const std::filesystem::path server_directory = SimulationServerSocket::allocate_server_directory();
    const std::filesystem::path socket = SimulationServerSocket::default_socket_path(server_directory, 0);

    SimulationConnectorOptions options;
    options.simulator_directory = simulator_path;
    // serve_over_sockets defaults to false: a private in-process host, no socket published.
    options.server_directory = server_directory;

    auto devices = SimulationConnector::discover(options).devices;
    ASSERT_EQ(devices.size(), 1u);
    EXPECT_NE(devices.at(0), nullptr);              // a usable host device...
    EXPECT_FALSE(std::filesystem::exists(socket));  // ...that published no socket
}

// discover() decides the role from what simulator_directory points at (a .so file hosts TTSim, a
// directory of sockets is a client, any other directory hosts RTL). A path that is neither a .so
// file nor a directory is unrecognized and must fail loudly rather than silently mis-hosting. No
// simulator needed -- this exercises the path classifier's rejection branch.
TEST(SimulationConnector, ThrowsOnUnrecognizedSimulatorPath) {
    SimulationConnectorOptions options;
    options.simulator_directory = "/nonexistent/neither-a-so-nor-a-directory";
    EXPECT_THROW(SimulationConnector::discover(options), std::exception);
}

// End to end: the host device serves device-memory requests over its socket. A client (same
// process here) reads back what the host wrote, and a client write is visible to the host --
// exercising handle_request + the protocol + the transport against a real backend. Coordinates
// are translated client-side and passed through the host verbatim. Requires TT_UMD_SIMULATOR.
TEST(SimulationConnector, HostServesClientMemoryOverSocket) {
    const char* simulator_path = std::getenv("TT_UMD_SIMULATOR");
    if (simulator_path == nullptr) {
        GTEST_SKIP() << "TT_UMD_SIMULATOR is not set.";
    }

    const std::filesystem::path server_directory = SimulationServerSocket::allocate_server_directory();
    const std::filesystem::path socket = SimulationServerSocket::default_socket_path(server_directory, 0);

    SimulationConnectorOptions options;
    options.simulator_directory = simulator_path;
    options.serve_over_sockets = true;  // this test exercises the socket-serving host path
    options.server_directory = server_directory;
    auto devices = SimulationConnector::discover(options).devices;
    ASSERT_EQ(devices.size(), 1u);
    TTDevice* host = devices.at(0).get();
    ASSERT_NE(host, nullptr);

    const SocDescriptor& soc = host->get_soc_descriptor();
    const CoreCoord tensix = soc.get_cores(tt::CoreType::TENSIX).at(0);
    // Client-side translation: what the client puts on the wire, passed through the host as-is.
    const tt_xy_pair noc = soc.translate_chip_coord_to_translated(tensix, get_selected_noc_id());
    constexpr uint64_t addr = 0x1000;
    const std::vector<uint8_t> pattern = {0xDE, 0xAD, 0xBE, 0xEF, 0x11, 0x22, 0x33, 0x44};

    SimulationClient client(socket);
    client.attach();

    // Host writes directly; the client reads the same location over the socket.
    host->write_data(pattern.data(), tensix, addr, pattern.size());
    SimulationServerRequest read_req;
    read_req.command = SimulationServerCommand::READ;
    read_req.x = static_cast<uint32_t>(noc.x);
    read_req.y = static_cast<uint32_t>(noc.y);
    read_req.address = addr;
    read_req.size = static_cast<uint32_t>(pattern.size());
    const SimulationServerResponse read_resp = decode_response(client.transact(encode(read_req)));
    EXPECT_EQ(read_resp.status, 0);
    EXPECT_EQ(read_resp.data, pattern);

    // The client writes over the socket; the host sees it directly.
    const std::vector<uint8_t> pattern2 = {0x55, 0x66, 0x77, 0x88};
    constexpr uint64_t addr2 = 0x2000;
    SimulationServerRequest write_req;
    write_req.command = SimulationServerCommand::WRITE;
    write_req.x = static_cast<uint32_t>(noc.x);
    write_req.y = static_cast<uint32_t>(noc.y);
    write_req.address = addr2;
    write_req.size = static_cast<uint32_t>(pattern2.size());
    write_req.data = pattern2;
    const SimulationServerResponse write_resp = decode_response(client.transact(encode(write_req)));
    EXPECT_EQ(write_resp.status, 0);

    std::vector<uint8_t> readback(pattern2.size());
    host->read_data(readback.data(), tensix, addr2, pattern2.size());
    EXPECT_EQ(readback, pattern2);
}

// The host serves its full device identity over the socket; a client reads it back and it matches
// the host's live SoC descriptor field for field (serialization/deserialization through the socket).
// Requires TT_UMD_SIMULATOR.
TEST(SimulationConnector, HostServesDeviceInfoOverSocket) {
    const char* simulator_path = std::getenv("TT_UMD_SIMULATOR");
    if (simulator_path == nullptr) {
        GTEST_SKIP() << "TT_UMD_SIMULATOR is not set.";
    }

    const std::filesystem::path server_directory = SimulationServerSocket::allocate_server_directory();
    const std::filesystem::path socket = SimulationServerSocket::default_socket_path(server_directory, 0);

    SimulationConnectorOptions options;
    options.simulator_directory = simulator_path;
    options.serve_over_sockets = true;  // this test exercises the socket-serving host path
    options.server_directory = server_directory;
    auto devices = SimulationConnector::discover(options).devices;
    ASSERT_EQ(devices.size(), 1u);
    TTDevice* host = devices.at(0).get();
    ASSERT_NE(host, nullptr);
    const SocDescriptor& soc = host->get_soc_descriptor();

    SimulationClient client(socket);
    client.attach();
    SimulationServerRequest info_request;
    info_request.command = SimulationServerCommand::GET_DEVICE_INFO;
    const SimulationServerDeviceInfo info = decode_device_info(client.transact(encode(info_request)));

    EXPECT_EQ(info.status, 0);
    EXPECT_EQ(info.arch, static_cast<int32_t>(soc.get_arch()));
    const bool is_ttsim = std::filesystem::path(simulator_path).extension() == ".so";
    EXPECT_EQ(info.backend_type, is_ttsim ? SimulationBackendType::TTSIM : SimulationBackendType::RTL);
    EXPECT_EQ(info.noc_translation_enabled, soc.get_noc_translation_enabled());
    EXPECT_EQ(info.tensix_harvesting_mask, soc.get_harvesting_masks().tensix_harvesting_mask);
    EXPECT_EQ(info.dram_harvesting_mask, soc.get_harvesting_masks().dram_harvesting_mask);
    EXPECT_EQ(info.eth_harvesting_mask, soc.get_harvesting_masks().eth_harvesting_mask);
    EXPECT_EQ(info.l2cpu_harvesting_mask, soc.get_harvesting_masks().l2cpu_harvesting_mask);
    EXPECT_EQ(info.pcie_harvesting_mask, soc.get_harvesting_masks().pcie_harvesting_mask);

    // Whether the host serves its YAML or relies on the built-in descriptor, the client rebuilds the
    // host's layout from what it served.
    const SocDescriptor rebuilt = build_soc_descriptor(info);
    EXPECT_EQ(rebuilt.get_arch_descriptor().get_grid_size(), soc.get_arch_descriptor().get_grid_size());
    EXPECT_EQ(rebuilt.get_cores(tt::CoreType::TENSIX).size(), soc.get_cores(tt::CoreType::TENSIX).size());
    EXPECT_EQ(rebuilt.get_cores(tt::CoreType::DRAM).size(), soc.get_cores(tt::CoreType::DRAM).size());
    EXPECT_EQ(rebuilt.get_cores(tt::CoreType::ETH).size(), soc.get_cores(tt::CoreType::ETH).size());
}

// End to end through the client device: hosting from the .so and then discovering the socket
// *directory* yields a client-mode device whose read_data/write_data marshal over the
// socket. What the client writes the host sees, and what the host writes the client reads back.
// Requires TT_UMD_SIMULATOR.
TEST(SimulationConnector, ClientDeviceReadsAndWritesOverSocket) {
    const char* simulator_path = std::getenv("TT_UMD_SIMULATOR");
    if (simulator_path == nullptr) {
        GTEST_SKIP() << "TT_UMD_SIMULATOR is not set.";
    }

    const std::filesystem::path server_directory = SimulationServerSocket::allocate_server_directory();

    SimulationConnectorOptions host_options;
    host_options.simulator_directory = simulator_path;
    host_options.serve_over_sockets = true;  // this test exercises the socket-serving host path
    host_options.server_directory = server_directory;

    // The .so path hosts and publishes its per-chip socket; pointing discovery at that server's
    // directory takes the client path, attaching one client device per socket.
    auto host_devices = SimulationConnector::discover(host_options).devices;
    ASSERT_EQ(host_devices.size(), 1u);
    TTDevice* host = host_devices.at(0).get();
    ASSERT_NE(host, nullptr);

    SimulationConnectorOptions client_options;
    client_options.simulator_directory = server_directory;
    auto client_devices = SimulationConnector::discover(client_options).devices;
    ASSERT_EQ(client_devices.count(0), 1u);
    TTDevice* client = client_devices.at(0).get();
    ASSERT_NE(client, nullptr);

    const CoreCoord tensix = host->get_soc_descriptor().get_cores(tt::CoreType::TENSIX).at(0);

    // Client writes over the socket; the host sees it on the real backend.
    const std::vector<uint8_t> from_client = {0xDE, 0xAD, 0xBE, 0xEF};
    constexpr uint64_t addr = 0x1000;
    client->write_data(from_client.data(), tensix, addr, from_client.size());
    std::vector<uint8_t> host_readback(from_client.size());
    host->read_data(host_readback.data(), tensix, addr, from_client.size());
    EXPECT_EQ(host_readback, from_client);

    // Host writes; the client reads it back over the socket.
    const std::vector<uint8_t> from_host = {0x55, 0x66, 0x77, 0x88, 0x99};
    constexpr uint64_t addr2 = 0x2000;
    host->write_data(from_host.data(), tensix, addr2, from_host.size());
    std::vector<uint8_t> client_readback(from_host.size());
    client->read_data(client_readback.data(), tensix, addr2, from_host.size());
    EXPECT_EQ(client_readback, from_host);
}

namespace {

// A host serving over sockets and a client attached to it; members destroy in reverse, so the client detaches first.
struct ServedHostAndClient {
    SimulationConnector::Result host;
    SimulationConnector::Result client;
};

ServedHostAndClient serve_host_and_attach_client(const char* simulator_path) {
    SimulationConnectorOptions host_options;
    host_options.simulator_directory = simulator_path;
    host_options.serve_over_sockets = true;
    host_options.server_directory = SimulationServerSocket::allocate_server_directory();
    ServedHostAndClient result{.host = SimulationConnector::discover(host_options), .client = {}};

    SimulationConnectorOptions client_options;
    client_options.simulator_directory = host_options.server_directory;
    result.client = SimulationConnector::discover(client_options);
    return result;
}

}  // namespace

// A TTSim client reaches the device over NOC0 only: a NOC1 access is refused rather than served on another tile.
// Skipped on RTL builds, whose clients carry NOC1.
TEST(SimulationConnector, ClientDeviceRefusesNoc1Read) {
    const char* simulator_path = std::getenv("TT_UMD_SIMULATOR");
    if (simulator_path == nullptr) {
        GTEST_SKIP() << "TT_UMD_SIMULATOR is not set.";
    }
    if (std::filesystem::path(simulator_path).extension() != ".so") {
        GTEST_SKIP() << "RTL clients carry NOC1; RtlSimBlackholeNocAccessTest covers them.";
    }
    const ServedHostAndClient served = serve_host_and_attach_client(simulator_path);
    TTDevice* client = served.client.devices.at(0).get();
    const CoreCoord tensix = client->get_soc_descriptor().get_cores(tt::CoreType::TENSIX).at(0);

    std::array<uint8_t, 4> data{};
    EXPECT_THROW(
        client->read_data(data.data(), tensix, 0x1000, data.size(), NocId::NOC1),
        error::UmdException<error::RuntimeError>);
}

TEST(SimulationConnector, ClientDeviceRefusesNoc1Write) {
    const char* simulator_path = std::getenv("TT_UMD_SIMULATOR");
    if (simulator_path == nullptr) {
        GTEST_SKIP() << "TT_UMD_SIMULATOR is not set.";
    }
    if (std::filesystem::path(simulator_path).extension() != ".so") {
        GTEST_SKIP() << "RTL clients carry NOC1; RtlSimBlackholeNocAccessTest covers them.";
    }
    const ServedHostAndClient served = serve_host_and_attach_client(simulator_path);
    TTDevice* client = served.client.devices.at(0).get();
    const CoreCoord tensix = client->get_soc_descriptor().get_cores(tt::CoreType::TENSIX).at(0);

    const std::array<uint8_t, 4> data{0xDE, 0xAD, 0xBE, 0xEF};
    EXPECT_THROW(
        client->write_data(data.data(), tensix, 0x1000, data.size(), NocId::NOC1),
        error::UmdException<error::RuntimeError>);
}

// End to end at the Cluster level: one Cluster hosts from the .so (serving a per-chip socket); a
// second Cluster pointed at the socket *directory* attaches as a client, reconstructs the topology
// over the wire, and cluster-level I/O crosses the socket. Requires TT_UMD_SIMULATOR.
TEST(SimulationConnector, HostAndClientClustersShareDeviceMemory) {
    const char* simulator_path = std::getenv("TT_UMD_SIMULATOR");
    if (simulator_path == nullptr) {
        GTEST_SKIP() << "TT_UMD_SIMULATOR is not set.";
    }

    const std::filesystem::path server_directory = SimulationServerSocket::allocate_server_directory();

    ClusterOptions host_options;
    host_options.chip_type = ChipType::SIMULATION;
    host_options.simulator_directory = simulator_path;
    // Publishing per-chip sockets is opt-in (off by default so ordinary in-process runs stay
    // private); this test is specifically the host/client-over-socket path, so it opts in.
    host_options.serve_simulation_devices_over_sockets = true;
    host_options.simulator_server_directory = server_directory;
    // A simulator that ships a cluster_descriptor.yaml is enumerated from it, and an empty
    // target_devices then means "every chip in it". Without one the topology is discovered, which
    // reaches every chip the image models -- including, on wh_x2, one reached over ethernet that has
    // no simulator socket of its own for a client to attach to. Name chip 0 in that case, and only
    // that case, so the host serves exactly the chips the client can reconstruct.
    if (!std::filesystem::exists(get_simulator_cluster_descriptor_path(simulator_path))) {
        host_options.target_devices = {0};
    }
    Cluster host_cluster(host_options);

    ClusterOptions client_options;
    client_options.chip_type = ChipType::SIMULATION;
    client_options.simulator_directory = server_directory;  // the server directory => client role
    Cluster client_cluster(client_options);

    // The client reconstructed the same chips the host serves. Those are the host's simulator-backed
    // chips, one socket each -- not necessarily all of its chips: a chip reached over ethernet from
    // another, as wh_x2's second chip is, has no simulator of its own to serve one.
    std::set<tt::ChipId> host_served_chips;
    for (const auto& mmio_entry : host_cluster.get_cluster_description()->get_chips_with_mmio()) {
        host_served_chips.insert(mmio_entry.first);
    }
    EXPECT_EQ(client_cluster.get_target_device_ids(), host_served_chips);

    // Each Cluster can say what it is connected to: the host names the simulator it runs and the
    // directory it serves in; the client names the directory it attached to and the simulator the
    // host reported over the wire.
    const auto host_connection = host_cluster.get_simulation_connection();
    ASSERT_TRUE(host_connection.has_value());
    EXPECT_EQ(host_connection->role, SimulationConnector::Role::Host);
    EXPECT_EQ(host_connection->simulator, std::filesystem::path(simulator_path));
    EXPECT_EQ(host_connection->server_directory, server_directory);
    EXPECT_FALSE(host_connection->sockets.empty());

    const auto client_connection = client_cluster.get_simulation_connection();
    ASSERT_TRUE(client_connection.has_value());
    EXPECT_EQ(client_connection->role, SimulationConnector::Role::Client);
    EXPECT_EQ(client_connection->server_directory, server_directory);
    EXPECT_EQ(client_connection->simulator, std::filesystem::path(simulator_path));
    EXPECT_EQ(client_connection->backend, host_connection->backend);
    EXPECT_EQ(client_connection->arch, host_connection->arch);

    constexpr tt::ChipId chip = 0;
    const SocDescriptor& soc = host_cluster.get_soc_descriptor(chip);
    const CoreCoord tensix = soc.get_cores(tt::CoreType::TENSIX).at(0);
    constexpr uint64_t addr = 0x1000;

    // Host writes through its Cluster; the client reads the same location back over the socket.
    const std::vector<uint8_t> pattern = {0xDE, 0xAD, 0xBE, 0xEF, 0x11, 0x22, 0x33, 0x44};
    host_cluster.write_to_device(pattern.data(), pattern.size(), chip, tensix, addr);
    std::vector<uint8_t> readback(pattern.size());
    client_cluster.read_from_device(readback.data(), chip, tensix, addr, pattern.size());
    EXPECT_EQ(readback, pattern);
}

// discover() reports the connection it opened, not just the devices: as a serving host, the
// simulator it runs, the backend and arch behind it, and the directory and per-chip sockets it
// serves on. Requires TT_UMD_SIMULATOR.
TEST(SimulationConnector, ReportsServingHostConnection) {
    const char* simulator_path = std::getenv("TT_UMD_SIMULATOR");
    if (simulator_path == nullptr) {
        GTEST_SKIP() << "TT_UMD_SIMULATOR is not set.";
    }

    const std::filesystem::path server_directory = SimulationServerSocket::allocate_server_directory();

    SimulationConnectorOptions options;
    options.simulator_directory = simulator_path;
    options.serve_over_sockets = true;
    options.server_directory = server_directory;

    const SimulationConnector::Result result = SimulationConnector::discover(options);
    const SimulationConnector::Connection& connection = result.connection;

    EXPECT_EQ(connection.role, SimulationConnector::Role::Host);
    EXPECT_EQ(connection.simulator, std::filesystem::path(simulator_path));
    const bool is_ttsim = std::filesystem::path(simulator_path).extension() == ".so";
    EXPECT_EQ(connection.backend, is_ttsim ? SimulationBackendType::TTSIM : SimulationBackendType::RTL);
    EXPECT_EQ(connection.arch, result.devices.at(0)->get_soc_descriptor().get_arch());
    EXPECT_EQ(connection.server_directory, server_directory);
    EXPECT_EQ(connection.sockets.size(), result.devices.size());
    EXPECT_EQ(connection.sockets.at(0), SimulationServerSocket::default_socket_path(server_directory, 0));
}

// The point of reporting the connection on the host side: with server_directory left empty the
// connector allocates one internally, and the caller has no other way to learn which. Requires
// TT_UMD_SIMULATOR.
TEST(SimulationConnector, ReportsTheServerDirectoryItAllocated) {
    const char* simulator_path = std::getenv("TT_UMD_SIMULATOR");
    if (simulator_path == nullptr) {
        GTEST_SKIP() << "TT_UMD_SIMULATOR is not set.";
    }

    SimulationConnectorOptions options;
    options.simulator_directory = simulator_path;
    options.serve_over_sockets = true;
    // server_directory deliberately left empty: the connector allocates one.

    const SimulationConnector::Result result = SimulationConnector::discover(options);

    ASSERT_FALSE(result.connection.server_directory.empty());
    EXPECT_TRUE(std::filesystem::is_directory(result.connection.server_directory));
    ASSERT_EQ(result.connection.sockets.count(0), 1u);
    EXPECT_EQ(result.connection.sockets.at(0).parent_path(), result.connection.server_directory);
    EXPECT_TRUE(std::filesystem::exists(result.connection.sockets.at(0)));
}

// A private in-process host still reports its role and simulator; an empty server_directory is how
// "not serving" reads. Requires TT_UMD_SIMULATOR.
TEST(SimulationConnector, ReportsPrivateHostConnection) {
    const char* simulator_path = std::getenv("TT_UMD_SIMULATOR");
    if (simulator_path == nullptr) {
        GTEST_SKIP() << "TT_UMD_SIMULATOR is not set.";
    }

    SimulationConnectorOptions options;
    options.simulator_directory = simulator_path;
    // serve_over_sockets defaults to false.

    const SimulationConnector::Result result = SimulationConnector::discover(options);

    EXPECT_EQ(result.connection.role, SimulationConnector::Role::Host);
    EXPECT_EQ(result.connection.simulator, std::filesystem::path(simulator_path));
    EXPECT_NE(result.connection.arch, tt::ARCH::Invalid);
    EXPECT_TRUE(result.connection.server_directory.empty());
    EXPECT_TRUE(result.connection.sockets.empty());
}

// A client reports the directory it attached to and the simulator the host runs -- the latter comes
// over the wire, since a client has no local simulator build to read. Requires TT_UMD_SIMULATOR.
TEST(SimulationConnector, ReportsClientConnection) {
    const char* simulator_path = std::getenv("TT_UMD_SIMULATOR");
    if (simulator_path == nullptr) {
        GTEST_SKIP() << "TT_UMD_SIMULATOR is not set.";
    }

    const std::filesystem::path server_directory = SimulationServerSocket::allocate_server_directory();

    SimulationConnectorOptions host_options;
    host_options.simulator_directory = simulator_path;
    host_options.serve_over_sockets = true;
    host_options.server_directory = server_directory;
    const SimulationConnector::Result host = SimulationConnector::discover(host_options);

    SimulationConnectorOptions client_options;
    client_options.simulator_directory = server_directory;
    const SimulationConnector::Result client = SimulationConnector::discover(client_options);

    EXPECT_EQ(client.connection.role, SimulationConnector::Role::Client);
    EXPECT_EQ(client.connection.server_directory, server_directory);
    EXPECT_EQ(client.connection.sockets, host.connection.sockets);
    // Reported by the host over GET_DEVICE_INFO, and matching what the host itself says it runs.
    EXPECT_EQ(client.connection.simulator, host.connection.simulator);
    EXPECT_EQ(client.connection.backend, host.connection.backend);
    EXPECT_EQ(client.connection.arch, host.connection.arch);
}

// A socket file proves only that someone bound the path once. A directory holding nothing but
// sockets a crashed host left behind is not a server to attach to, and saying so beats falling
// through to hosting an RTL build out of a server directory. Needs no simulator.
TEST(SimulationConnector, ThrowsOnADirectoryOfOnlyStaleSockets) {
    const std::filesystem::path directory = SimulationServerSocket::allocate_server_directory();
    test_utils::leave_stale_socket(SimulationServerSocket::default_socket_path(directory, 0));

    // Classification is what rejects it, so both entry points do.
    EXPECT_THROW(SimulationConnector::role_for(directory), std::exception);

    SimulationConnectorOptions options;
    options.simulator_directory = directory;
    EXPECT_THROW(SimulationConnector::discover(options), std::exception);
}

// A socket the caller may not connect to (another user's host) reads as live, so the directory is a
// server to attach to rather than one of only stale sockets. Needs no simulator.
TEST(SimulationConnector, RoleForIsClientForASocketTheCallerMayNotConnectTo) {
    const test_utils::ScopedServerDirectory directory(SimulationServerSocket::allocate_server_directory());
    // Listable by everyone, so only the socket itself keeps the caller out.
    std::filesystem::permissions(directory.path(), static_cast<std::filesystem::perms>(0755));
    auto host = SimulationServerSocket::create(SimulationServerSocket::default_socket_path(directory.path(), 0));

    EXPECT_TRUE(test_utils::holds_for_a_user_who_may_not_connect(host->socket_path(), [&directory] {
        return SimulationConnector::role_for(directory.path()) == SimulationConnector::Role::Client;
    }));
}

// A directory the caller cannot list (another user's server directory) is neither a server it can
// attach to nor an RTL build to host. Needs no simulator.
TEST(SimulationConnector, RoleForThrowsOnADirectoryTheCallerCannotRead) {
    const test_utils::ScopedServerDirectory directory(SimulationServerSocket::allocate_server_directory());

    EXPECT_TRUE(test_utils::holds_for_a_user_who_may_not_read(directory.path(), [&directory] {
        return test_utils::throws([&directory] { return SimulationConnector::role_for(directory.path()); });
    }));
}

TEST(SimulationConnector, DiscoverThrowsOnADirectoryTheCallerCannotRead) {
    const test_utils::ScopedServerDirectory directory(SimulationServerSocket::allocate_server_directory());
    SimulationConnectorOptions options;
    options.simulator_directory = directory.path();

    EXPECT_TRUE(test_utils::holds_for_a_user_who_may_not_read(directory.path(), [&options] {
        return test_utils::throws([&options] { return SimulationConnector::discover(options); });
    }));
}

// One stale socket beside a live one must not drag the healthy chip out of the client's device
// list, nor make the topology probe pick the dead socket. Requires TT_UMD_SIMULATOR.
TEST(SimulationConnector, IgnoresAStaleSocketBesideALiveOne) {
    const char* simulator_path = std::getenv("TT_UMD_SIMULATOR");
    if (simulator_path == nullptr) {
        GTEST_SKIP() << "TT_UMD_SIMULATOR is not set.";
    }

    const std::filesystem::path server_directory = SimulationServerSocket::allocate_server_directory();

    SimulationConnectorOptions host_options;
    host_options.simulator_directory = simulator_path;
    host_options.serve_over_sockets = true;
    host_options.server_directory = server_directory;
    const SimulationConnector::Result host = SimulationConnector::discover(host_options);
    ASSERT_EQ(host.devices.size(), 1u);  // the live host serves chip 0

    // A second chip's socket, left behind by a host that is gone.
    test_utils::leave_stale_socket(SimulationServerSocket::default_socket_path(server_directory, 1));

    SimulationConnectorOptions client_options;
    client_options.simulator_directory = server_directory;
    const SimulationConnector::Result client = SimulationConnector::discover(client_options);

    EXPECT_EQ(client.connection.role, SimulationConnector::Role::Client);
    // Chip 1 is dropped at classification, so it reaches neither the devices nor the reported
    // sockets -- the client sees exactly the chips actually being served.
    EXPECT_EQ(client.devices.size(), 1u);
    EXPECT_EQ(client.devices.count(1), 0u);
    EXPECT_EQ(client.connection.sockets, host.connection.sockets);
}

// A killed host leaves its sockets behind, and stat() cannot tell one of those from a live host's.
// Nothing can attach to that directory, so it is not a server: listing must both leave it out and
// clear it up, without anyone having to ask for a sweep. Needs no simulator.
TEST(SimulationConnector, ListingLeavesOutAndClearsUpAServerWhoseHostIsGone) {
    test_utils::ServerDirectoryOfAnotherProcess directory;
    test_utils::leave_stale_socket(SimulationServerSocket::default_socket_path(directory.path(), 0));
    directory.kill_owner();

    EXPECT_EQ(count_directory(SimulationConnector::list_servers(), directory.path()), 0);
    EXPECT_FALSE(std::filesystem::exists(directory.path()));
}

// The same sweep, reported rather than silent: a caller that wants to clear up without listing --
// and to say what it cleared up -- gets the servers that were removed. Needs no simulator.
TEST(SimulationConnector, PruneReportsTheServerItCleared) {
    test_utils::ServerDirectoryOfAnotherProcess directory;
    test_utils::leave_stale_socket(SimulationServerSocket::default_socket_path(directory.path(), 0));
    directory.kill_owner();

    EXPECT_EQ(count_directory(SimulationConnector::prune_dead_servers(), directory.path()), 1);
    EXPECT_FALSE(std::filesystem::exists(directory.path()));
    // Gone means gone: a second sweep has nothing left to report.
    EXPECT_EQ(count_directory(SimulationConnector::prune_dead_servers(), directory.path()), 0);
}

// A host that died after claiming its directory but before binding a socket left nothing to probe,
// yet its claim says it is gone. Needs no simulator.
TEST(SimulationConnector, PruneClearsUpAServerWhoseHostDiedBeforeServing) {
    test_utils::ServerDirectoryOfAnotherProcess directory;
    directory.kill_owner();

    EXPECT_EQ(count_directory(SimulationConnector::prune_dead_servers(), directory.path()), 1);
    EXPECT_FALSE(std::filesystem::exists(directory.path()));
}

// A directory made by a UMD that predates claims has none to test, so its sockets decide: one whose
// every socket is stale is gone. Needs no simulator.
TEST(SimulationConnector, PruneClearsUpAnUnclaimedServerWhoseSocketsAreStale) {
    test_utils::ServerDirectoryOfAnotherProcess directory;
    std::filesystem::remove(directory.path() / "server.lock");
    test_utils::leave_stale_socket(SimulationServerSocket::default_socket_path(directory.path(), 0));
    directory.kill_owner();

    EXPECT_EQ(count_directory(SimulationConnector::prune_dead_servers(), directory.path()), 1);
    EXPECT_FALSE(std::filesystem::exists(directory.path()));
}

// Both halves come from one pass, so a caller acting on the live list and on what was swept sees
// one consistent view rather than two scans that can disagree. Needs no simulator.
TEST(SimulationConnector, ScanReportsBothHalvesFromOnePass) {
    test_utils::ServerDirectoryOfAnotherProcess gone;
    gone.kill_owner();
    const std::filesystem::path coming_up = SimulationServerSocket::allocate_server_directory();

    const SimulationConnector::ServerScan scan = SimulationConnector::scan_servers();

    EXPECT_EQ(count_directory(scan.removed, gone.path()), 1);
    EXPECT_EQ(count_directory(scan.live, gone.path()), 0);
    // The directory this process claimed is on the other side of the same pass.
    EXPECT_EQ(count_directory(scan.live, coming_up), 1);
    EXPECT_FALSE(std::filesystem::exists(gone.path()));
    EXPECT_TRUE(std::filesystem::is_directory(coming_up));
}

// A host that has claimed its directory and not bound its socket yet is still coming up, so neither
// the listing nor the sweep may act on it. Needs no simulator.
TEST(SimulationConnector, KeepsAClaimedServerDirectoryWithNoSocketYet) {
    const std::filesystem::path directory = SimulationServerSocket::allocate_server_directory();

    EXPECT_EQ(count_directory(SimulationConnector::list_servers(), directory), 1);
    EXPECT_EQ(count_directory(SimulationConnector::prune_dead_servers(), directory), 0);
    EXPECT_TRUE(std::filesystem::is_directory(directory));
}

// The claim, not the sockets, is what keeps a server: one whose owner lives is kept even when every
// socket in it is stale. Needs no simulator.
TEST(SimulationConnector, KeepsAServerWhoseOwnerIsAliveDespiteStaleSockets) {
    const test_utils::ServerDirectoryOfAnotherProcess directory;
    test_utils::leave_stale_socket(SimulationServerSocket::default_socket_path(directory.path(), 0));

    EXPECT_EQ(count_directory(SimulationConnector::prune_dead_servers(), directory.path()), 0);
    EXPECT_TRUE(std::filesystem::is_directory(directory.path()));
}

// The sweep covers the calling user's servers only: another user's server is left alone even when
// its host is gone, though root could remove it. Giving a directory another owner needs root, which
// the CI containers run as; no sweep of ours clears it up afterwards, so the test does. Needs no
// simulator.
TEST(SimulationConnector, PruneLeavesAnotherUsersServerAlone) {
    if (::geteuid() != 0) {
        GTEST_SKIP() << "needs root to give a directory another owner";
    }
    test_utils::ServerDirectoryOfAnotherProcess owner;
    const test_utils::ScopedServerDirectory directory(owner.path());
    test_utils::leave_stale_socket(SimulationServerSocket::default_socket_path(directory.path(), 0));
    owner.kill_owner();
    const uid_t nobody = 65534;
    ASSERT_EQ(::chown(directory.path().c_str(), nobody, nobody), 0);

    EXPECT_EQ(count_directory(SimulationConnector::prune_dead_servers(), directory.path()), 0);
    EXPECT_TRUE(std::filesystem::is_directory(directory.path()));
}

// Another spelling of a server directory is still that directory: a host that takes over a dead
// owner's directory through it claims it, so the sweep keeps it and the host's shutdown clears it
// up. Needs no simulator.
TEST(SimulationConnector, HostingThroughAnotherSpellingOfTheDirectoryClaimsIt) {
    test_utils::ServerDirectoryOfAnotherProcess directory;
    directory.kill_owner();

    auto host = SimulationServerSocket::create(SimulationServerSocket::default_socket_path(directory.path() / ".", 0));

    EXPECT_EQ(count_directory(SimulationConnector::list_servers(), directory.path()), 1);
    EXPECT_EQ(count_directory(SimulationConnector::prune_dead_servers(), directory.path()), 0);
    host.reset();
    EXPECT_FALSE(std::filesystem::exists(directory.path()));
}

// A UMD that predates claims serves without taking one, so a free claim beside a listening socket
// still means a live host: listing keeps it and the sweep leaves it alone. Needs no simulator.
TEST(SimulationConnector, KeepsAServerWhoseHostServesWithoutAClaim) {
    test_utils::ServerDirectoryOfAnotherProcess directory;
    directory.kill_owner();
    ASSERT_TRUE(std::filesystem::exists(directory.path() / "server.lock"));  // left behind, no longer held
    const std::filesystem::path socket = SimulationServerSocket::default_socket_path(directory.path(), 0);
    const test_utils::ListenerWithoutClaim host(socket);

    EXPECT_EQ(count_directory(SimulationConnector::list_servers(), directory.path()), 1);
    EXPECT_EQ(count_directory(SimulationConnector::prune_dead_servers(), directory.path()), 0);
    EXPECT_TRUE(std::filesystem::exists(socket));

    std::filesystem::remove_all(directory.path());
}

// A failed attempt to host beside a host that serves without a claim gives back the claim it took, so
// once the other host is gone its directory is cleared up while this process still runs. Needs no simulator.
TEST(SimulationConnector, PruneClearsUpAServerThisProcessFailedToHostIn) {
    test_utils::ServerDirectoryOfAnotherProcess directory;
    directory.kill_owner();
    const std::filesystem::path socket = SimulationServerSocket::default_socket_path(directory.path(), 0);
    {
        const test_utils::ListenerWithoutClaim host(socket);
        EXPECT_THROW(SimulationServerSocket::create(socket), std::exception);
    }
    ASSERT_TRUE(std::filesystem::exists(socket));  // left behind by the host that is gone

    EXPECT_EQ(count_directory(SimulationConnector::prune_dead_servers(), directory.path()), 1);
    EXPECT_FALSE(std::filesystem::exists(directory.path()));
}

// A failed attempt to host does not give up a claim the process held before it: a directory it
// allocated stays claimed for its whole life, so the sweep keeps it. Needs no simulator.
TEST(SimulationConnector, KeepsAServerDirectoryThisProcessAllocatedAfterAFailedHost) {
    const std::filesystem::path directory = SimulationServerSocket::allocate_server_directory();
    const std::filesystem::path socket = SimulationServerSocket::default_socket_path(directory, 0);
    { std::ofstream(socket) << "not a socket"; }
    EXPECT_THROW(SimulationServerSocket::create(socket), std::exception);

    EXPECT_EQ(count_directory(SimulationConnector::prune_dead_servers(), directory), 0);
    EXPECT_TRUE(std::filesystem::is_directory(directory));
}

// A directory made by a UMD that predates claims has no claim file at all, so a socket its host
// still listens on is what keeps it: listing reports it and the sweep leaves it alone. Needs no
// simulator.
TEST(SimulationConnector, KeepsAnUnclaimedServerWithALiveHost) {
    test_utils::ServerDirectoryOfAnotherProcess directory;
    std::filesystem::remove(directory.path() / "server.lock");
    directory.kill_owner();
    const std::filesystem::path socket = SimulationServerSocket::default_socket_path(directory.path(), 0);
    const test_utils::ListenerWithoutClaim host(socket);

    EXPECT_EQ(count_directory(SimulationConnector::list_servers(), directory.path()), 1);
    EXPECT_EQ(count_directory(SimulationConnector::prune_dead_servers(), directory.path()), 0);
    EXPECT_TRUE(std::filesystem::exists(socket));

    std::filesystem::remove_all(directory.path());
}

// A server directory an older UMD made may be writable by other users, so anyone can leave a FIFO
// under the claim file's name there; the sweep must not block opening it. Run in a child with a deadline, so a hang
// fails this test rather than stalling the whole run. Needs no simulator.
TEST(SimulationConnector, AFifoInPlaceOfTheClaimFileDoesNotHangTheSweep) {
    test_utils::ServerDirectoryOfAnotherProcess directory;
    directory.kill_owner();
    const std::filesystem::path claim_file = directory.path() / "server.lock";
    std::filesystem::remove(claim_file);
    ASSERT_EQ(::mkfifo(claim_file.c_str(), 0600), 0);

    EXPECT_EXIT(
        {
            ::alarm(10);
            SimulationConnector::list_servers();
            SimulationConnector::prune_dead_servers();
            std::_Exit(0);
        },
        ::testing::ExitedWithCode(0),
        "");

    std::filesystem::remove_all(directory.path());
}

// The sweep is machine-wide, so the thing it must never do is take a working server with it.
// Requires TT_UMD_SIMULATOR.
TEST(SimulationConnector, KeepsAServerWithALiveHost) {
    const char* simulator_path = std::getenv("TT_UMD_SIMULATOR");
    if (simulator_path == nullptr) {
        GTEST_SKIP() << "TT_UMD_SIMULATOR is not set.";
    }

    const std::filesystem::path server_directory = SimulationServerSocket::allocate_server_directory();

    SimulationConnectorOptions options;
    options.simulator_directory = simulator_path;
    options.serve_over_sockets = true;
    options.server_directory = server_directory;
    const SimulationConnector::Result host = SimulationConnector::discover(options);
    ASSERT_EQ(host.devices.size(), 1u);

    EXPECT_EQ(count_directory(SimulationConnector::list_servers(), server_directory), 1);
    EXPECT_EQ(count_directory(SimulationConnector::prune_dead_servers(), server_directory), 0);
    EXPECT_TRUE(std::filesystem::exists(SimulationServerSocket::default_socket_path(server_directory, 0)));
}

// A server directory handed out for a caller to serve in is private to that caller: other users
// can neither list the sockets in it nor attach to them, nor open its claim file to hold the claim.
// Needs no simulator.
TEST(SimulationConnector, AllocatesAServerDirectoryOnlyItsUserCanOpen) {
    const std::filesystem::path directory = SimulationConnector::allocate_server_directory();

    EXPECT_EQ(mode_of(directory), 0700u);
    EXPECT_EQ(mode_of(directory / "server.lock"), 0600u);
}

// Serving over sockets shares a simulation with the same user's other processes only: the
// directory the host allocates and the sockets it serves in it are owner-only. Requires
// TT_UMD_SIMULATOR.
TEST(SimulationConnector, ServesOnlyToItsOwnUser) {
    const char* simulator_path = std::getenv("TT_UMD_SIMULATOR");
    if (simulator_path == nullptr) {
        GTEST_SKIP() << "TT_UMD_SIMULATOR is not set.";
    }

    SimulationConnectorOptions options;
    options.simulator_directory = simulator_path;
    options.serve_over_sockets = true;
    // server_directory left empty: the host allocates one.
    const SimulationConnector::Result host = SimulationConnector::discover(options);
    ASSERT_EQ(host.connection.sockets.count(0), 1u);

    EXPECT_EQ(mode_of(host.connection.server_directory), 0700u);
    EXPECT_EQ(mode_of(host.connection.sockets.at(0)), 0600u);
}

// Opening devices is only half of what a caller needs: how they are wired together is the other
// half. A build that ships a cluster descriptor is reported as that topology; for a descriptor-less
// one the chips actually opened are the whole topology. Requires TT_UMD_SIMULATOR.
TEST(SimulationConnector, ReportsTheTopologyOfAHost) {
    const char* simulator_path = std::getenv("TT_UMD_SIMULATOR");
    if (simulator_path == nullptr) {
        GTEST_SKIP() << "TT_UMD_SIMULATOR is not set.";
    }

    SimulationConnectorOptions options;
    options.simulator_directory = simulator_path;  // private in-process host; no socket needed here
    const SimulationConnector::Result result = SimulationConnector::discover(options);

    ASSERT_NE(result.cluster_descriptor, nullptr);
    const std::filesystem::path shipped = get_simulator_cluster_descriptor_path(simulator_path);
    if (std::filesystem::exists(shipped)) {
        // The build's topology may name more chips than the host opens.
        EXPECT_EQ(
            result.cluster_descriptor->get_all_chips(),
            ClusterDescriptor::create_from_yaml(shipped.string())->get_all_chips());
        return;
    }
    std::unordered_set<tt::ChipId> opened;
    for (const auto& [chip_id, device] : result.devices) {
        opened.insert(chip_id);
    }
    EXPECT_EQ(result.cluster_descriptor->get_all_chips(), opened);
}

// A host reports the topology it serves, which is the simulator build's own: a descriptor the caller
// hands in configures nothing, so it must not change what the host -- or its clients -- see.
// Requires TT_UMD_SIMULATOR.
TEST(SimulationConnector, IgnoresATopologyTheCallerSupplies) {
    const char* simulator_path = std::getenv("TT_UMD_SIMULATOR");
    if (simulator_path == nullptr) {
        GTEST_SKIP() << "TT_UMD_SIMULATOR is not set.";
    }

    SimulationConnectorOptions options;
    options.simulator_directory = simulator_path;
    // Scoped so the first host is torn down before the second opens: one simulator per process.
    std::unordered_set<tt::ChipId> own_chips;
    tt::ARCH arch = tt::ARCH::Invalid;
    {
        const SimulationConnector::Result own = SimulationConnector::discover(options);
        own_chips = own.cluster_descriptor->get_all_chips();
        arch = own.connection.arch;
    }

    options.cluster_descriptor = ClusterDescriptor::create_mock_cluster({0, 1, 2}, arch, false);
    const SimulationConnector::Result result = SimulationConnector::discover(options);

    EXPECT_NE(result.cluster_descriptor, options.cluster_descriptor);
    EXPECT_EQ(result.cluster_descriptor->get_all_chips(), own_chips);
}

// A client runs no simulator of its own, so the only place its topology can come from is the host
// over the wire -- and it must describe the same cluster. Requires TT_UMD_SIMULATOR.
TEST(SimulationConnector, ClientTakesTheTopologyFromTheHost) {
    const char* simulator_path = std::getenv("TT_UMD_SIMULATOR");
    if (simulator_path == nullptr) {
        GTEST_SKIP() << "TT_UMD_SIMULATOR is not set.";
    }

    const std::filesystem::path server_directory = SimulationServerSocket::allocate_server_directory();

    SimulationConnectorOptions host_options;
    host_options.simulator_directory = simulator_path;
    host_options.serve_over_sockets = true;
    host_options.server_directory = server_directory;
    const SimulationConnector::Result host = SimulationConnector::discover(host_options);
    ASSERT_NE(host.cluster_descriptor, nullptr);

    SimulationConnectorOptions client_options;
    client_options.simulator_directory = server_directory;
    const SimulationConnector::Result client = SimulationConnector::discover(client_options);

    ASSERT_NE(client.cluster_descriptor, nullptr);
    EXPECT_EQ(client.cluster_descriptor->get_all_chips(), host.cluster_descriptor->get_all_chips());
}
