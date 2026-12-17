// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#include <arpa/inet.h>
#include <flatbuffers/flatbuffer_builder.h>
#include <gmock/gmock.h>
#include <gtest/gtest.h>
#include <netdb.h>
#include <netinet/in.h>
#include <nng/nng.h>
#include <nng/protocol/pair1/pair.h>
#include <sys/socket.h>
#include <unistd.h>

#include <array>
#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <optional>
#include <sstream>
#include <string>
#include <thread>
#include <tuple>
#include <vector>

#include "simulation_device_generated.h"
#include "tests/test_utils/fetch_local_files.hpp"
#include "tt-umd/simulation/rtl_sim_communicator.hpp"
#include "tt-umd/simulation/rtl_sim_session.hpp"
#include "tt-umd/simulation/simulation_host.hpp"
#include "tt-umd/soc_arch_descriptor.hpp"
#include "tt-umd/soc_descriptor.hpp"
#include "tt-umd/topology/ip_block_layout.hpp"
#include "tt-umd/tt_device/rtl_simulation_tt_device.hpp"
#include "tt-umd/types/core_coordinates.hpp"
#include "tt-umd/types/io_window_config.hpp"

using namespace tt;
using namespace tt::umd;

namespace {

int free_port() {
    const int sock = ::socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    // Checked on every interface, since that is where a host without TT_SIMULATOR_LOCALHOST listens.
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = 0;
    socklen_t len = sizeof(addr);
    const bool ok = ::bind(sock, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0 &&
                    ::getsockname(sock, reinterpret_cast<sockaddr*>(&addr), &len) == 0;
    ::close(sock);
    EXPECT_TRUE(ok) << "could not reserve a local port";
    return ntohs(addr.sin_port);
}

// What the mock remote answers a read of the word at @p addr on core (@p x, @p y): unique per core
// and word, so a response handed to the wrong request is caught.
uint32_t expected_word(uint32_t x, uint32_t y, uint64_t addr) {
    return static_cast<uint32_t>(addr) ^ (x << 28) ^ (y << 24);
}

// The simulator side of one socket: dials the host and sends one message.
class MockRemote {
public:
    MockRemote(const std::string& address, DEVICE_COMMAND command) {
        nng_pair1_open(&socket_);
        int dialed = -1;
        for (int attempt = 0; attempt < 500 && (dialed = nng_dial(socket_, address.c_str(), nullptr, 0)) != 0;
             attempt++) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        EXPECT_EQ(dialed, 0) << "could not dial " << address;
        flatbuffers::FlatBufferBuilder builder;
        const tt_vcs_core core(0, 0);
        builder.Finish(CreateDeviceRequestResponse(
            builder, command, builder.CreateVector(std::vector<uint32_t>{1, 0}), &core, 0, 0));
        EXPECT_EQ(nng_send(socket_, builder.GetBufferPointer(), builder.GetSize(), 0), 0);
    }

    ~MockRemote() { nng_close(socket_); }

    MockRemote(const MockRemote&) = delete;
    MockRemote& operator=(const MockRemote&) = delete;

    // Takes one message, waiting up to @p timeout_ms: answers a read with expected_word()s and counts
    // an exit in @p exits.
    void answer_one(int timeout_ms, std::atomic<int>& exits) {
        void* buf = nullptr;
        size_t size = 0;
        nng_socket_set_ms(socket_, NNG_OPT_RECVTIMEO, timeout_ms);
        if (nng_recv(socket_, &buf, &size, NNG_FLAG_ALLOC) != 0) {
            return;
        }
        const DeviceRequestResponse* request = GetDeviceRequestResponse(buf);
        if (request->command() == DEVICE_COMMAND_EXIT) {
            exits++;
        } else if (request->command() == DEVICE_COMMAND_READ) {
            const uint32_t x = static_cast<uint32_t>(request->core()->x());
            const uint32_t y = static_cast<uint32_t>(request->core()->y());
            std::vector<uint32_t> words(request->size() / sizeof(uint32_t));
            for (size_t i = 0; i < words.size(); i++) {
                words[i] = expected_word(x, y, request->address() + i * sizeof(uint32_t));
            }
            flatbuffers::FlatBufferBuilder builder;
            const tt_vcs_core core(x, y);
            builder.Finish(CreateDeviceRequestResponse(
                builder, DEVICE_COMMAND_READ, builder.CreateVector(words), &core, request->address(), request->size()));
            EXPECT_EQ(nng_send(socket_, builder.GetBufferPointer(), builder.GetSize(), 0), 0);
        }
        nng_free(buf, size);
    }

    // Takes one message as is, waiting up to @p timeout_ms; empty if none came.
    std::string receive(int timeout_ms = 5000) {
        void* buf = nullptr;
        size_t size = 0;
        nng_socket_set_ms(socket_, NNG_OPT_RECVTIMEO, timeout_ms);
        if (nng_recv(socket_, &buf, &size, NNG_FLAG_ALLOC) != 0) {
            return "";
        }
        std::string message(static_cast<char*>(buf), size);
        nng_free(buf, size);
        return message;
    }

private:
    nng_socket socket_;
};

class RtlSimSessionTest : public ::testing::Test {
protected:
    void SetUp() override {
        dir_ = std::filesystem::temp_directory_path() / ("tt-umd-rtl-sim-session-" + std::to_string(::getpid()));
        std::filesystem::create_directories(dir_);
        // run.sh records the addresses it was launched with, to show they were exported before launch.
        std::ofstream(dir_ / "run.sh") << "#!/bin/sh\necho \"$NNG_SOCKET_ADDR_ut_a $NNG_SOCKET_ADDR_ut_b\" > \""
                                       << (dir_ / "launched_with").string() << "\"\n";
        std::filesystem::permissions(dir_ / "run.sh", std::filesystem::perms::owner_all);
        setenv("TT_SIMULATOR_LOCALHOST", "1", 1);
    }

    void TearDown() override {
        for (const std::string& name : names_) {
            unsetenv(("NNG_SOCKET_LOCAL_PORT_" + name).c_str());
            unsetenv(("NNG_SOCKET_ADDR_" + name).c_str());
        }
        unsetenv("TT_SIMULATOR_LOCALHOST");
        unsetenv("TT_UMD_RTL_SIM_ACK_TIMEOUT_S");
        std::filesystem::remove_all(dir_);
    }

    // Pins socket @p name to a free local port and returns the address the remote dials. The address
    // itself is left for SimulationHost::init() to export, before run.sh is launched.
    std::string add_socket(const std::string& name) {
        const std::string port = std::to_string(free_port());
        setenv(("NNG_SOCKET_LOCAL_PORT_" + name).c_str(), port.c_str(), 1);
        names_.push_back(name);
        return "tcp://localhost:" + port;
    }

    std::filesystem::path dir_;
    std::vector<std::string> names_;
};

TEST_F(RtlSimSessionTest, AcksOnEverySocket) {
    const std::string address_a = add_socket("ut_a");
    const std::string address_b = add_socket("ut_b");
    RtlSimSession session(dir_, {"ut_a", "ut_b"});

    std::unique_ptr<MockRemote> remote_a;
    std::unique_ptr<MockRemote> remote_b;
    std::thread remotes([&] {
        remote_a = std::make_unique<MockRemote>(address_a, DEVICE_COMMAND_EXIT);
        remote_b = std::make_unique<MockRemote>(address_b, DEVICE_COMMAND_EXIT);
    });
    session.start(std::chrono::milliseconds(10'000));
    remotes.join();

    EXPECT_EQ(session.get_num_sockets(), 2);

    std::ifstream launched_with(dir_ / "launched_with");
    std::stringstream seen;
    seen << launched_with.rdbuf();
    EXPECT_EQ(seen.str(), address_a + " " + address_b + "\n");

    std::string to_a = "to a";
    std::string to_b = "to b";
    session.get_host(0).send_to_device(reinterpret_cast<uint8_t*>(to_a.data()), to_a.size());
    session.get_host(1).send_to_device(reinterpret_cast<uint8_t*>(to_b.data()), to_b.size());
    EXPECT_EQ(remote_a->receive(), "to a");
    EXPECT_EQ(remote_b->receive(), "to b");
}

TEST_F(RtlSimSessionTest, TimesOutWithoutAck) {
    add_socket("ut_a");
    RtlSimSession session(dir_, {"ut_a"});

    EXPECT_THROW(session.start(std::chrono::milliseconds(200)), std::exception);
}

TEST_F(RtlSimSessionTest, AckTimeoutDefaultsToAnHour) {
    unsetenv("TT_UMD_RTL_SIM_ACK_TIMEOUT_S");

    EXPECT_EQ(RtlSimSession::get_ack_timeout(), std::chrono::hours(1));
}

TEST_F(RtlSimSessionTest, AckTimeoutPassedInWinsOverTheVariable) {
    setenv("TT_UMD_RTL_SIM_ACK_TIMEOUT_S", "7200", 1);

    EXPECT_EQ(RtlSimSession::get_ack_timeout(std::chrono::seconds(30)), std::chrono::seconds(30));
}

TEST_F(RtlSimSessionTest, AckTimeoutComesFromTheVariable) {
    setenv("TT_UMD_RTL_SIM_ACK_TIMEOUT_S", "7200", 1);

    EXPECT_EQ(RtlSimSession::get_ack_timeout(), std::chrono::seconds(7200));
}

class RtlSimSessionAckTimeoutVariableTest : public RtlSimSessionTest,
                                            public ::testing::WithParamInterface<std::string> {};

TEST_P(RtlSimSessionAckTimeoutVariableTest, IgnoresAnInvalidValue) {
    setenv("TT_UMD_RTL_SIM_ACK_TIMEOUT_S", GetParam().c_str(), 1);

    EXPECT_EQ(RtlSimSession::get_ack_timeout(), std::chrono::hours(1));
}

INSTANTIATE_TEST_SUITE_P(
    NotPositiveWholeSeconds,
    RtlSimSessionAckTimeoutVariableTest,
    ::testing::Values("", "abc", "1.5", "2h", "0", "-30", "99999999999"));

TEST_F(RtlSimSessionTest, RejectsAWrongAck) {
    const std::string address = add_socket("ut_a");
    RtlSimSession session(dir_, {"ut_a"});

    std::unique_ptr<MockRemote> remote;
    std::thread dialer([&] { remote = std::make_unique<MockRemote>(address, DEVICE_COMMAND_READ); });
    EXPECT_THROW(session.start(std::chrono::milliseconds(10'000)), std::exception);
    dialer.join();
}

TEST_F(RtlSimSessionTest, RejectsDuplicateSocketNames) {
    EXPECT_THROW(RtlSimSession(dir_, {"ut_a", "ut_a"}), std::exception);
}

TEST_F(RtlSimSessionTest, RejectsAnInvalidSocketName) {
    add_socket("ut_a");
    RtlSimSession session(dir_, {"ut-a"});

    EXPECT_THROW(session.start(std::chrono::milliseconds(200)), std::exception);
}

TEST_F(RtlSimSessionTest, HandsOutHostsOnlyAfterStart) {
    const std::string address = add_socket("ut_a");
    auto session = std::make_shared<RtlSimSession>(dir_, std::vector<std::string>{"ut_a"});
    EXPECT_THROW(session->get_host(0), std::exception);

    std::unique_ptr<MockRemote> remote;
    std::thread dialer([&] { remote = std::make_unique<MockRemote>(address, DEVICE_COMMAND_EXIT); });
    session->start(std::chrono::milliseconds(10'000));
    dialer.join();

    EXPECT_NO_THROW(session->get_host(0));
    EXPECT_THROW(session->start(std::chrono::milliseconds(200)), std::exception);

    // A socket handle reaches the same host and keeps the session alive.
    const RtlSimSocket socket(session, 0);
    EXPECT_EQ(&socket.get_host(), &session->get_host(0));
    EXPECT_THROW(RtlSimSocket(session, 1), std::exception);
    EXPECT_THROW(RtlSimSocket(nullptr, 0), std::exception);
}

TEST_F(RtlSimSessionTest, ServesWithoutLaunching) {
    const std::string address = add_socket("ut_a");
    RtlSimSession session(dir_, {"ut_a"}, /*launch_simulator=*/false);

    std::unique_ptr<MockRemote> remote;
    std::thread dialer([&] { remote = std::make_unique<MockRemote>(address, DEVICE_COMMAND_EXIT); });
    session.start(std::chrono::milliseconds(10'000));
    dialer.join();

    EXPECT_FALSE(std::filesystem::exists(dir_ / "launched_with"));
}

// A remote simulator reaches the host over whichever interface routes to it, which need not be the one
// the hostname resolves to locally (127.0.1.1 on a default Ubuntu host), so the host listens on all.
// Dialing 127.0.0.1 shows that only where the hostname doesn't resolve to it, including where it
// doesn't resolve at all.
TEST_F(RtlSimSessionTest, ListensOnEveryInterface) {
    char hostname[256];
    ASSERT_EQ(gethostname(hostname, sizeof(hostname)), 0);
    addrinfo hints{};
    hints.ai_family = AF_INET;
    addrinfo* resolved = nullptr;
    bool hostname_is_loopback = false;
    if (getaddrinfo(hostname, nullptr, &hints, &resolved) == 0) {
        hostname_is_loopback =
            ntohl(reinterpret_cast<sockaddr_in*>(resolved->ai_addr)->sin_addr.s_addr) == INADDR_LOOPBACK;
        freeaddrinfo(resolved);
    }
    if (hostname_is_loopback) {
        GTEST_SKIP() << "The hostname resolves to 127.0.0.1, so dialing it can't tell which interfaces are served.";
    }

    unsetenv("TT_SIMULATOR_LOCALHOST");
    add_socket("ut_a");
    const std::string loopback_address = "tcp://127.0.0.1:" + std::string(std::getenv("NNG_SOCKET_LOCAL_PORT_ut_a"));
    RtlSimSession session(dir_, {"ut_a"}, /*launch_simulator=*/false);

    std::unique_ptr<MockRemote> remote;
    std::thread dialer([&] { remote = std::make_unique<MockRemote>(loopback_address, DEVICE_COMMAND_EXIT); });
    EXPECT_NO_THROW(session.start(std::chrono::milliseconds(10'000)));
    dialer.join();
}

// The flat-address functions move only what the simulator moves: whole, aligned words.
TEST_F(RtlSimSessionTest, GlobalAccessRejectsPartialWords) {
    const std::string address = add_socket("ut_a");
    RtlSimSession session(dir_, {"ut_a"});
    std::unique_ptr<MockRemote> remote;
    std::thread dialer([&] { remote = std::make_unique<MockRemote>(address, DEVICE_COMMAND_EXIT); });
    session.start(std::chrono::milliseconds(10'000));
    dialer.join();

    RtlSimCommunicator communicator(session.get_host(0));
    uint32_t word = 0;
    EXPECT_THROW(communicator.global_write_words(0x1000, &word, 1), std::exception);
    EXPECT_THROW(communicator.global_write_words(0x1001, &word, 4), std::exception);
    EXPECT_THROW(communicator.global_read_words(0x1000, &word, 2), std::exception);
    EXPECT_THROW(communicator.global_read_words(0x1002, &word, 4), std::exception);
}

// A second open in the same process gets a new generated port, so the address an earlier open
// exported is stale and must be replaced, or the simulator dials a listener that is gone.
TEST_F(RtlSimSessionTest, ReplacesAStaleAddressWithAGeneratedPort) {
    names_.push_back("ut_a");
    setenv("NNG_SOCKET_ADDR_ut_a", "tcp://localhost:1", 1);
    SimulationHost host;
    host.init("ut_a");

    EXPECT_STRNE(std::getenv("NNG_SOCKET_ADDR_ut_a"), "tcp://localhost:1");
}

// With a pinned port the address the simulator dials can differ from the one listened on (a port
// forward), so a given address is kept.
TEST_F(RtlSimSessionTest, KeepsAGivenAddressWithAPinnedPort) {
    add_socket("ut_a");
    setenv("NNG_SOCKET_ADDR_ut_a", "tcp://forwarded:53487", 1);
    SimulationHost host;
    host.init("ut_a");

    EXPECT_STREQ(std::getenv("NNG_SOCKET_ADDR_ut_a"), "tcp://forwarded:53487");
}

// Devices whose access points share a socket share its channel: each request gets its own response,
// however their threads interleave, and the remote is told to exit once, after the last of them is done.
TEST_F(RtlSimSessionTest, CommunicatorsShareASocket) {
    const std::string address = add_socket("ut_a");
    auto session = std::make_shared<RtlSimSession>(dir_, std::vector<std::string>{"ut_a"}, /*launch_simulator=*/false);
    std::unique_ptr<MockRemote> remote;
    std::thread dialer([&] { remote = std::make_unique<MockRemote>(address, DEVICE_COMMAND_EXIT); });
    session->start(std::chrono::milliseconds(10'000));
    dialer.join();

    std::atomic<bool> serving{true};
    std::atomic<int> exits{0};
    std::thread server([&] {
        while (serving.load()) {
            remote->answer_one(50, exits);
        }
    });

    RtlSimCommunicator first(RtlSimSocket(session, 0));
    RtlSimCommunicator second(RtlSimSocket(session, 0));
    first.initialize();
    second.initialize();

    const auto read_all = [](RtlSimCommunicator& communicator, uint32_t x, int& mismatches) {
        for (uint64_t addr = 0x1000; addr < 0x1000 + 200 * 64; addr += 64) {
            std::array<uint32_t, 4> data{};
            communicator.tile_read_bytes(x, 0, addr, data.data(), sizeof(data));
            for (size_t i = 0; i < data.size(); i++) {
                mismatches += data[i] != expected_word(x, 0, addr + i * sizeof(uint32_t)) ? 1 : 0;
            }
        }
    };
    int first_mismatches = 0;
    int second_mismatches = 0;
    std::thread reader_a([&] { read_all(first, 0, first_mismatches); });
    std::thread reader_b([&] { read_all(second, 1, second_mismatches); });
    reader_a.join();
    reader_b.join();
    EXPECT_EQ(first_mismatches, 0);
    EXPECT_EQ(second_mismatches, 0);

    first.shutdown();
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    EXPECT_EQ(exits.load(), 0) << "the remote was told to exit while a device still used the socket";

    second.shutdown();
    for (int attempt = 0; attempt < 100 && exits.load() == 0; attempt++) {
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    serving.store(false);
    server.join();
    EXPECT_EQ(exits.load(), 1);
}

// A communicator attaches while its session is still being put together, and its requests work once
// the session has started. Sockets can be added by name only until then.
TEST_F(RtlSimSessionTest, CommunicatorsAttachBeforeStart) {
    const std::string address = add_socket("ut_a");
    auto session = std::make_shared<RtlSimSession>(dir_, std::vector<std::string>{}, /*launch_simulator=*/false);
    RtlSimCommunicator communicator(RtlSimSocket(session, "ut_a"));
    communicator.initialize();

    std::unique_ptr<MockRemote> remote;
    std::thread dialer([&] { remote = std::make_unique<MockRemote>(address, DEVICE_COMMAND_EXIT); });
    session->start(std::chrono::milliseconds(10'000));
    dialer.join();
    EXPECT_THROW(RtlSimSocket(session, "ut_b"), std::exception);

    std::atomic<bool> serving{true};
    std::atomic<int> exits{0};
    std::thread server([&] {
        while (serving.load()) {
            remote->answer_one(50, exits);
        }
    });
    std::array<uint32_t, 4> data{};
    communicator.tile_read_bytes(1, 2, 0x1000, data.data(), sizeof(data));
    EXPECT_EQ(data, (std::array<uint32_t, 4>{0x1200'1000, 0x1200'1004, 0x1200'1008, 0x1200'100C}));

    communicator.shutdown();
    for (int attempt = 0; attempt < 100 && exits.load() == 0; attempt++) {
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    serving.store(false);
    server.join();
    EXPECT_EQ(exits.load(), 1);
}

// A device with several access points talks over its first: only that socket joins the session, so
// the session starts with the remote dialing that one alone, and the device says goodbye on it.
TEST_F(RtlSimSessionTest, DeviceTalksOverItsFirstAccessPoint) {
    const std::string address = add_socket("ut_a");
    auto session = std::make_shared<RtlSimSession>(dir_, std::vector<std::string>{}, /*launch_simulator=*/false);
    const SocDescriptor soc_descriptor(
        std::make_shared<SocArchDescriptor>(test_utils::get_soc_desc_path("quasar_simulation_1x3.yaml")));
    const RtlSimDeviceAccess layout_device{IpDeviceId{0}, {{AccessPointId{0}, "ut_a"}, {AccessPointId{1}, "ut_b"}}};
    auto device = std::make_unique<RtlSimulationTTDevice>(session, layout_device, dir_, soc_descriptor, 0);
    EXPECT_EQ(session->get_num_sockets(), 1);

    std::unique_ptr<MockRemote> remote;
    std::thread dialer([&] { remote = std::make_unique<MockRemote>(address, DEVICE_COMMAND_EXIT); });
    session->start(std::chrono::milliseconds(10'000));
    dialer.join();

    device.reset();
    std::atomic<int> exits{0};
    remote->answer_one(5000, exits);
    EXPECT_EQ(exits.load(), 1);
}

// Fabric reads a device's access points and, with an ATT map named, a core's flat address through
// each. The query does no IO, so the session needn't start.
TEST_F(RtlSimSessionTest, DeviceGivesItsAccessPointsFlatAddresses) {
    auto session = std::make_shared<RtlSimSession>(dir_, std::vector<std::string>{}, /*launch_simulator=*/false);
    const SocDescriptor soc_descriptor(
        std::make_shared<SocArchDescriptor>(test_utils::get_soc_desc_path("quasar_simulation_2x3.yaml")));
    const RtlSimDeviceAccess layout_device{IpDeviceId{1}, {{AccessPointId{2}, "ut_a"}, {AccessPointId{3}, "ut_b"}}};
    setenv("TT_UMD_NOC_ATT", "horizon_2x3", 1);
    const RtlSimulationTTDevice device(session, layout_device, dir_, soc_descriptor, 0);
    unsetenv("TT_UMD_NOC_ATT");
    const CoreCoord tensix(0, 0, CoreType::TENSIX, CoordSystem::LITERAL);

    EXPECT_EQ(device.get_access_points(), (std::vector<AccessPointId>{AccessPointId{2}, AccessPointId{3}}));
    EXPECT_EQ(
        device.get_flat_address(AccessPointId{3}, tensix, WindowFlags::UnicastWrite, IoOrdering::POSTED, 0x100),
        std::optional<uint64_t>(0x100'0000'0100));
    EXPECT_THROW(
        device.get_flat_address(AccessPointId{0}, tensix, WindowFlags::UnicastWrite, IoOrdering::POSTED, 0x100),
        std::exception);
}

TEST_F(RtlSimSessionTest, DeviceWithoutAnAttMapHasNoFlatAddresses) {
    auto session = std::make_shared<RtlSimSession>(dir_, std::vector<std::string>{}, /*launch_simulator=*/false);
    const SocDescriptor soc_descriptor(
        std::make_shared<SocArchDescriptor>(test_utils::get_soc_desc_path("quasar_simulation_2x3.yaml")));
    const RtlSimulationTTDevice device(session, {IpDeviceId{0}, {{AccessPointId{0}, "ut_a"}}}, dir_, soc_descriptor, 0);

    EXPECT_EQ(
        device.get_flat_address(
            AccessPointId{0},
            CoreCoord(0, 0, CoreType::TENSIX, CoordSystem::LITERAL),
            WindowFlags::Bidirectional,
            IoOrdering::STRICT),
        std::nullopt);
}

// With a map that has a table per access point, each of a device's access points has its own flat
// addresses.
TEST_F(RtlSimSessionTest, AccessPointsOfADeviceHaveTheirOwnFlatAddresses) {
    auto session = std::make_shared<RtlSimSession>(dir_, std::vector<std::string>{}, /*launch_simulator=*/false);
    const SocDescriptor soc_descriptor(
        std::make_shared<SocArchDescriptor>(test_utils::get_soc_desc_path("quasar_simulation_2x3.yaml")));
    const RtlSimDeviceAccess layout_device{
        IpDeviceId{1}, {{AccessPointId{2}, "ut_a", 0x20'4000'0000}, {AccessPointId{3}, "ut_a", 0x21'4000'0000}}};
    setenv("TT_UMD_NOC_ATT", "horizon_x2", 1);
    const RtlSimulationTTDevice device(session, layout_device, dir_, soc_descriptor, 0);
    unsetenv("TT_UMD_NOC_ATT");
    const CoreCoord tensix(0, 0, CoreType::TENSIX, CoordSystem::LITERAL);

    EXPECT_EQ(
        device.get_flat_address(AccessPointId{2}, tensix, WindowFlags::UnicastWrite, IoOrdering::POSTED, 0x100),
        std::optional<uint64_t>(0x20'4080'0100));
    EXPECT_EQ(
        device.get_flat_address(AccessPointId{3}, tensix, WindowFlags::UnicastWrite, IoOrdering::POSTED, 0x100),
        std::optional<uint64_t>(0x21'4080'0100));
}

// horizon_x2_columns takes its tables in the order of the column layout's access points
// (docs/IP_LAYOUT.md), so each access point reaches its own column device.
class RtlSimSessionColumnLayoutTest : public RtlSimSessionTest,
                                      public ::testing::WithParamInterface<std::tuple<uint32_t, uint64_t, uint64_t>> {};

TEST_P(RtlSimSessionColumnLayoutTest, AccessPointReachesItsColumn) {
    const auto [access_point, flat_address, address] = GetParam();
    auto session = std::make_shared<RtlSimSession>(dir_, std::vector<std::string>{}, /*launch_simulator=*/false);
    const SocDescriptor soc_descriptor(
        std::make_shared<SocArchDescriptor>(test_utils::get_soc_desc_path("quasar_simulation_2x3.yaml")));
    setenv("TT_UMD_NOC_ATT", "horizon_x2_columns", 1);
    const RtlSimulationTTDevice device(
        session, {IpDeviceId{0}, {{AccessPointId{access_point}, "ut_a", flat_address}}}, dir_, soc_descriptor, 0);
    unsetenv("TT_UMD_NOC_ATT");

    EXPECT_EQ(
        device.get_flat_address(
            AccessPointId{access_point},
            CoreCoord(0, 0, CoreType::TENSIX, CoordSystem::LITERAL),
            WindowFlags::UnicastWrite,
            IoOrdering::POSTED,
            0x5'0000),
        std::optional<uint64_t>(address));
}

// Device 0 columns 0 and 1, then device 1 columns 0 and 1.
INSTANTIATE_TEST_SUITE_P(
    InLayoutOrder,
    RtlSimSessionColumnLayoutTest,
    ::testing::Values(
        std::make_tuple(0u, uint64_t{0x10'4000'0000}, uint64_t{0x10'4005'0000}),
        std::make_tuple(1u, uint64_t{0x11'4000'0000}, uint64_t{0x11'4005'0000}),
        std::make_tuple(2u, uint64_t{0x20'4000'0000}, uint64_t{0x20'4005'0000}),
        std::make_tuple(3u, uint64_t{0x21'4000'0000}, uint64_t{0x21'4005'0000})));

// With a map that has a table per access point, a device opens only if ip_layout.yaml states each
// access point's flat address as the map gives it.
class RtlSimSessionFlatAddressTest : public RtlSimSessionTest,
                                     public ::testing::WithParamInterface<std::optional<uint64_t>> {};

TEST_P(RtlSimSessionFlatAddressTest, DeviceRejectsAFlatAddressItsMapDoesNotGive) {
    auto session = std::make_shared<RtlSimSession>(dir_, std::vector<std::string>{}, /*launch_simulator=*/false);
    const SocDescriptor soc_descriptor(
        std::make_shared<SocArchDescriptor>(test_utils::get_soc_desc_path("quasar_simulation_2x3.yaml")));
    setenv("TT_UMD_NOC_ATT", "horizon_x2", 1);

    EXPECT_THAT(
        [&] {
            RtlSimulationTTDevice(
                session, {IpDeviceId{0}, {{AccessPointId{1}, "ut_a", GetParam()}}}, dir_, soc_descriptor, 0);
        },
        ::testing::ThrowsMessage<std::exception>(
            ::testing::HasSubstr("puts access point 1's L1 window at 0x1140000000")));
    unsetenv("TT_UMD_NOC_ATT");
}

// Missing, and access point 0's address.
INSTANTIATE_TEST_SUITE_P(
    MissingOrWrong,
    RtlSimSessionFlatAddressTest,
    ::testing::Values(std::nullopt, std::optional<uint64_t>(0x10'4000'0000)));

// The action the process had for a signal before any session started: counts the signals it gets.
volatile sig_atomic_t previous_action_calls = 0;

void previous_action(int) { previous_action_calls = previous_action_calls + 1; }

// A handler installed on top of the session's, like Python's: counts, then chains to what it replaced.
volatile sig_atomic_t on_top_action_calls = 0;

struct sigaction replaced_by_on_top {};

void on_top_action(int signal) {
    on_top_action_calls = on_top_action_calls + 1;
    if ((replaced_by_on_top.sa_flags & SA_SIGINFO) != 0) {
        siginfo_t info{};
        info.si_signo = signal;
        replaced_by_on_top.sa_sigaction(signal, &info, nullptr);
    } else {
        replaced_by_on_top.sa_handler(signal);
    }
}

// The session takes over the signals at most once per process and keeps them, chaining to the actions
// they had then. So each scenario runs in a process of its own, which sets the actions it needs before
// its first session; the scenario passes if the process ends with no failed expectation.
class RtlSimSessionInterruptTest : public RtlSimSessionTest {
protected:
    void in_own_process(const std::function<void()>& scenario) {
        GTEST_FLAG_SET(death_test_style, "threadsafe");
        EXPECT_EXIT(
            {
                scenario();
                std::filesystem::remove_all(dir_);
                print_failures();
                std::_Exit(::testing::Test::HasFailure() ? 1 : 0);
            },
            ::testing::ExitedWithCode(0),
            "");
    }

    // The child's failed expectations reach the death-test report only through its stderr.
    static void print_failures() {
        const ::testing::TestResult* result = ::testing::UnitTest::GetInstance()->current_test_info()->result();
        for (int i = 0; i < result->total_part_count(); i++) {
            const ::testing::TestPartResult& part = result->GetTestPartResult(i);
            if (part.failed()) {
                std::fprintf(
                    stderr,
                    "%s:%d: Failure\n%s\n",
                    part.file_name() != nullptr ? part.file_name() : "unknown",
                    part.line_number(),
                    part.summary());
            }
        }
        std::fflush(stderr);
    }

    static void set_action(int signal, void (*handler)(int)) {
        struct sigaction action {};

        action.sa_handler = handler;
        sigemptyset(&action.sa_mask);
        sigaction(signal, &action, nullptr);
    }

    // Starts @p session with a remote dialing each of @p addresses, in the session's socket order.
    static std::vector<std::unique_ptr<MockRemote>> start(
        RtlSimSession& session, const std::vector<std::string>& addresses) {
        std::vector<std::unique_ptr<MockRemote>> remotes(addresses.size());
        std::thread dialer([&] {
            for (size_t i = 0; i < addresses.size(); i++) {
                remotes[i] = std::make_unique<MockRemote>(addresses[i], DEVICE_COMMAND_EXIT);
            }
        });
        session.start(std::chrono::milliseconds(10'000));
        dialer.join();
        return remotes;
    }
};

class RtlSimSessionInterruptSignalTest : public RtlSimSessionInterruptTest,
                                         public ::testing::WithParamInterface<int> {};

// An interrupted run tells the remote on every socket to exit, then the signal does what it did before.
TEST_P(RtlSimSessionInterruptSignalTest, TellsEveryRemoteToExitThenTakesThePreviousAction) {
    in_own_process([&] {
        const std::string address_a = add_socket("ut_a");
        const std::string address_b = add_socket("ut_b");
        set_action(GetParam(), previous_action);
        RtlSimSession session(dir_, {"ut_a", "ut_b"}, /*launch_simulator=*/false);
        const auto remotes = start(session, {address_a, address_b});

        std::raise(GetParam());

        EXPECT_EQ(previous_action_calls, 1);
        std::atomic<int> exits_a{0};
        std::atomic<int> exits_b{0};
        remotes[0]->answer_one(5000, exits_a);
        remotes[1]->answer_one(5000, exits_b);
        EXPECT_EQ(exits_a.load(), 1);
        EXPECT_EQ(exits_b.load(), 1);
    });
}

INSTANTIATE_TEST_SUITE_P(EachSignal, RtlSimSessionInterruptSignalTest, ::testing::Values(SIGINT, SIGTERM, SIGHUP));

TEST_F(RtlSimSessionInterruptTest, SecondSignalDoesNotTellTheRemoteAgain) {
    in_own_process([&] {
        const std::string address = add_socket("ut_a");
        set_action(SIGINT, previous_action);
        RtlSimSession session(dir_, {"ut_a"}, /*launch_simulator=*/false);
        const auto remotes = start(session, {address});

        std::raise(SIGINT);
        std::raise(SIGINT);

        EXPECT_EQ(previous_action_calls, 2);
        std::atomic<int> exits{0};
        remotes[0]->answer_one(5000, exits);
        remotes[0]->answer_one(500, exits);
        EXPECT_EQ(exits.load(), 1);
    });
}

// A device torn down after the interrupt does not tell the remote again.
TEST_F(RtlSimSessionInterruptTest, TeardownAfterASignalDoesNotTellTheRemoteAgain) {
    in_own_process([&] {
        const std::string address = add_socket("ut_a");
        set_action(SIGINT, previous_action);
        auto session =
            std::make_shared<RtlSimSession>(dir_, std::vector<std::string>{"ut_a"}, /*launch_simulator=*/false);
        const auto remotes = start(*session, {address});
        std::atomic<bool> serving{true};
        std::atomic<int> exits{0};
        std::thread server([&] {
            while (serving.load()) {
                remotes[0]->answer_one(50, exits);
            }
        });
        auto communicator = std::make_unique<RtlSimCommunicator>(RtlSimSocket(session, 0));
        communicator->initialize();

        std::raise(SIGINT);
        communicator.reset();
        session.reset();

        std::this_thread::sleep_for(std::chrono::milliseconds(500));
        serving.store(false);
        server.join();
        EXPECT_EQ(previous_action_calls, 1);
        EXPECT_EQ(exits.load(), 1);
    });
}

// A process that survives the signal does not hang on its next request: the socket no longer talks to
// the remote it told to exit.
TEST_F(RtlSimSessionInterruptTest, RequestAfterASignalFails) {
    in_own_process([&] {
        const std::string address = add_socket("ut_a");
        set_action(SIGINT, previous_action);
        auto session =
            std::make_shared<RtlSimSession>(dir_, std::vector<std::string>{"ut_a"}, /*launch_simulator=*/false);
        const auto remotes = start(*session, {address});
        RtlSimCommunicator communicator(RtlSimSocket(session, 0));
        communicator.initialize();

        std::raise(SIGINT);

        std::array<uint32_t, 4> data{};
        EXPECT_THROW(communicator.tile_read_bytes(1, 2, 0x1000, data.data(), sizeof(data)), std::exception);
        std::atomic<int> exits{0};
        remotes[0]->answer_one(5000, exits);
        EXPECT_EQ(exits.load(), 1);
        EXPECT_EQ(remotes[0]->receive(500), "") << "the socket talked to the remote after telling it to exit";
    });
}

TEST_F(RtlSimSessionInterruptTest, RequestWaitingWhenSignalledFails) {
    in_own_process([&] {
        const std::string address = add_socket("ut_a");
        set_action(SIGINT, previous_action);
        auto session =
            std::make_shared<RtlSimSession>(dir_, std::vector<std::string>{"ut_a"}, /*launch_simulator=*/false);
        const auto remotes = start(*session, {address});
        RtlSimCommunicator communicator(RtlSimSocket(session, 0));
        communicator.initialize();

        std::thread reader([&] {
            std::array<uint32_t, 4> data{};
            EXPECT_THROW(communicator.tile_read_bytes(1, 2, 0x1000, data.data(), sizeof(data)), std::exception);
        });
        // The remote takes the request and never answers it.
        EXPECT_NE(remotes[0]->receive(), "");

        std::raise(SIGINT);

        reader.join();
        EXPECT_EQ(previous_action_calls, 1);
    });
}

// A remote that is already gone does not keep the signal from taking its previous action.
TEST_F(RtlSimSessionInterruptTest, GoneRemoteDoesNotHoldUpTheSignal) {
    in_own_process([&] {
        const std::string address = add_socket("ut_a");
        set_action(SIGINT, previous_action);
        RtlSimSession session(dir_, {"ut_a"}, /*launch_simulator=*/false);
        auto remotes = start(session, {address});
        remotes[0].reset();

        std::raise(SIGINT);

        EXPECT_EQ(previous_action_calls, 1);
    });
}

TEST_F(RtlSimSessionInterruptTest, IgnoredSignalTellsNoRemote) {
    in_own_process([&] {
        const std::string address = add_socket("ut_a");
        set_action(SIGINT, SIG_IGN);
        RtlSimSession session(dir_, {"ut_a"}, /*launch_simulator=*/false);
        const auto remotes = start(session, {address});

        std::raise(SIGINT);

        std::atomic<int> exits{0};
        remotes[0]->answer_one(500, exits);
        EXPECT_EQ(exits.load(), 0);
    });
}

// Once its session is gone, a signal still takes its previous action, once.
TEST_F(RtlSimSessionInterruptTest, TornDownSessionStillTakesThePreviousAction) {
    in_own_process([&] {
        const std::string address = add_socket("ut_a");
        set_action(SIGINT, previous_action);
        std::vector<std::unique_ptr<MockRemote>> remotes;
        {
            RtlSimSession session(dir_, {"ut_a"}, /*launch_simulator=*/false);
            remotes = start(session, {address});
        }

        std::raise(SIGINT);

        EXPECT_EQ(previous_action_calls, 1);
    });
}

// A handler installed on top of the session's and chaining back to it, as Python does, does not make
// a later session loop between the two: the signal tells the new remote once and reaches each handler once.
TEST_F(RtlSimSessionInterruptTest, HandlerInstalledOnTopDoesNotLoopInALaterSession) {
    in_own_process([&] {
        const std::string address_a = add_socket("ut_a");
        const std::string address_b = add_socket("ut_b");
        set_action(SIGINT, previous_action);
        {
            RtlSimSession first(dir_, {"ut_a"}, /*launch_simulator=*/false);
            const auto remotes = start(first, {address_a});
            struct sigaction on_top {};

            on_top.sa_handler = on_top_action;
            sigemptyset(&on_top.sa_mask);
            sigaction(SIGINT, &on_top, &replaced_by_on_top);
        }
        RtlSimSession second(dir_, {"ut_b"}, /*launch_simulator=*/false);
        const auto remotes = start(second, {address_b});

        std::raise(SIGINT);

        EXPECT_EQ(on_top_action_calls, 1);
        EXPECT_EQ(previous_action_calls, 1);
        std::atomic<int> exits{0};
        remotes[0]->answer_one(5000, exits);
        EXPECT_EQ(exits.load(), 1);
    });
}

// With the default action, the signal still ends the process with that signal.
TEST_F(RtlSimSessionInterruptTest, DefaultActionStillEndsTheProcess) {
    GTEST_FLAG_SET(death_test_style, "threadsafe");
    const std::string address = add_socket("ut_a");

    EXPECT_EXIT(
        {
            set_action(SIGTERM, SIG_DFL);
            RtlSimSession session(dir_, {"ut_a"}, /*launch_simulator=*/false);
            const auto remotes = start(session, {address});
            std::raise(SIGTERM);
        },
        ::testing::KilledBySignal(SIGTERM),
        "");
}

}  // namespace
