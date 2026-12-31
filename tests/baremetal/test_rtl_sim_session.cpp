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
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <memory>
#include <optional>
#include <sstream>
#include <string>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

#include "simulation/simulation_server_socket.hpp"
#include "simulation_device_generated.h"
#include "tests/test_utils/fetch_local_files.hpp"
#include "tt-umd/simulation/rtl_sim_communicator.hpp"
#include "tt-umd/simulation/rtl_sim_session.hpp"
#include "tt-umd/simulation/simulation_client.hpp"
#include "tt-umd/simulation/simulation_device_identity.hpp"
#include "tt-umd/simulation/simulation_host.hpp"
#include "tt-umd/soc_arch_descriptor.hpp"
#include "tt-umd/soc_descriptor.hpp"
#include "tt-umd/topology/ip_block_layout.hpp"
#include "tt-umd/tt_device/tt_device.hpp"
#include "tt-umd/types/core_coordinates.hpp"
#include "tt-umd/types/io_window_config.hpp"
#include "tt-umd/types/noc_id.hpp"
#include "tt-umd/types/risc_type.hpp"
#include "tt-umd/types/xy_pair.hpp"
#include "tt_device/protocol/rtl_sim_protocol.hpp"
#include "tt_device/simulation_device_factory_internal.hpp"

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

    // Takes one message, waiting up to @p timeout_ms: answers a read, over the NOC or SMN, with
    // expected_word()s, counts an exit in @p exits and records every command with the core it names in
    // received(). Returns the message's command, or nullopt if none came.
    std::optional<DEVICE_COMMAND> answer_one(int timeout_ms, std::atomic<int>& exits) {
        void* buf = nullptr;
        size_t size = 0;
        nng_socket_set_ms(socket_, NNG_OPT_RECVTIMEO, timeout_ms);
        if (nng_recv(socket_, &buf, &size, NNG_FLAG_ALLOC) != 0) {
            return std::nullopt;
        }
        const DeviceRequestResponse* request = GetDeviceRequestResponse(buf);
        const DEVICE_COMMAND command = request->command();
        received_.emplace_back(
            command,
            request->core() == nullptr ? tt_xy_pair(0, 0) : tt_xy_pair(request->core()->x(), request->core()->y()));
        if (command == DEVICE_COMMAND_EXIT) {
            exits++;
        } else if (command == DEVICE_COMMAND_READ || command == DEVICE_COMMAND_SMN_READ) {
            const uint32_t x = static_cast<uint32_t>(request->core()->x());
            const uint32_t y = static_cast<uint32_t>(request->core()->y());
            std::vector<uint32_t> words(request->size() / sizeof(uint32_t));
            for (size_t i = 0; i < words.size(); i++) {
                words[i] = expected_word(x, y, request->address() + i * sizeof(uint32_t));
            }
            flatbuffers::FlatBufferBuilder builder;
            const tt_vcs_core core(x, y);
            builder.Finish(CreateDeviceRequestResponse(
                builder, command, builder.CreateVector(words), &core, request->address(), request->size()));
            EXPECT_EQ(nng_send(socket_, builder.GetBufferPointer(), builder.GetSize(), 0), 0);
        }
        nng_free(buf, size);
        return command;
    }

    std::string receive() {
        void* buf = nullptr;
        size_t size = 0;
        nng_socket_set_ms(socket_, NNG_OPT_RECVTIMEO, 5000);
        if (nng_recv(socket_, &buf, &size, NNG_FLAG_ALLOC) != 0) {
            return "";
        }
        std::string message(static_cast<char*>(buf), size);
        nng_free(buf, size);
        return message;
    }

    // Read only once the thread calling answer_one() has stopped.
    const std::vector<std::pair<DEVICE_COMMAND, tt_xy_pair>>& received() const { return received_; }

private:
    nng_socket socket_;
    std::vector<std::pair<DEVICE_COMMAND, tt_xy_pair>> received_;
};

class RtlSimSessionTest : public ::testing::Test {
protected:
    void SetUp() override {
        // A directory per test, so a run.sh still winding down never sees the next test's directory.
        static int test_index = 0;
        dir_ = std::filesystem::temp_directory_path() /
               ("tt-umd-rtl-sim-session-" + std::to_string(::getpid()) + "-" + std::to_string(test_index++));
        std::filesystem::create_directories(dir_);
        // run.sh records the addresses it was launched with, to show they were exported before launch,
        // renaming the file into place so it is never read half-written, then runs like a simulator launcher until
        // TearDown() removes its directory, and records being stopped.
        write_run_script(R"(dir=$(dirname "$0")
trap 'touch "$dir/stopped"; exit' TERM
echo "$NNG_SOCKET_ADDR_ut_a $NNG_SOCKET_ADDR_ut_b" > "$dir/launched_with.tmp"
mv "$dir/launched_with.tmp" "$dir/launched_with"
while [ -d "$dir" ]; do sleep 0.1; done
)");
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

    void write_run_script(const std::string& body) {
        std::ofstream(dir_ / "run.sh") << "#!/bin/sh\n" << body;
        std::filesystem::permissions(dir_ / "run.sh", std::filesystem::perms::owner_all);
    }

    // Pins socket @p name to a free local port and returns the address the remote dials. The address
    // itself is left for SimulationHost::init() to export, before run.sh is launched.
    std::string add_socket(const std::string& name) {
        const std::string port = std::to_string(free_port());
        setenv(("NNG_SOCKET_LOCAL_PORT_" + name).c_str(), port.c_str(), 1);
        names_.push_back(name);
        return "tcp://localhost:" + port;
    }

    // Whether run.sh creates @p name in the test's directory within 5 seconds. run.sh starts after the
    // supervisor, so it may not have run yet when the session has acked.
    bool waits_for_file(const std::string& name) const {
        for (int attempt = 0; attempt < 100 && !std::filesystem::exists(dir_ / name); attempt++) {
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
        return std::filesystem::exists(dir_ / name);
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

    ASSERT_TRUE(waits_for_file("launched_with"));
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

TEST_F(RtlSimSessionTest, FailsWhenTheLauncherExitsBeforeAck) {
    add_socket("ut_a");
    write_run_script("exit 3\n");
    RtlSimSession session(dir_, {"ut_a"});

    const auto started = std::chrono::steady_clock::now();
    EXPECT_THAT(
        [&] { session.start(std::chrono::milliseconds(60'000)); },
        ::testing::ThrowsMessage<std::exception>(::testing::HasSubstr("exited with status 3")));
    EXPECT_LT(std::chrono::steady_clock::now() - started, std::chrono::seconds(10));
}

// A run that ends without the simulator being told to exit, here because it never acked, is stopped
// so that its job doesn't outlive the host. So is one whose host process dies.
TEST_F(RtlSimSessionTest, StopsTheLauncherWhenTheSimulatorIsNotToldToExit) {
    add_socket("ut_a");
    {
        RtlSimSession session(dir_, {"ut_a"});
        EXPECT_THROW(session.start(std::chrono::milliseconds(500)), std::exception);
    }

    EXPECT_TRUE(waits_for_file("stopped"));
}

TEST_F(RtlSimSessionTest, LetsTheLauncherFinishAfterTheSimulatorIsToldToExit) {
    const std::string address = add_socket("ut_a");
    {
        auto session = std::make_shared<RtlSimSession>(dir_, std::vector<std::string>{"ut_a"});
        std::unique_ptr<MockRemote> remote;
        std::thread dialer([&] { remote = std::make_unique<MockRemote>(address, DEVICE_COMMAND_EXIT); });
        session->start(std::chrono::milliseconds(10'000));
        dialer.join();

        RtlSimCommunicator communicator(RtlSimSocket(session, 0));
        communicator.initialize();
        communicator.shutdown();
    }

    std::this_thread::sleep_for(std::chrono::seconds(1));
    EXPECT_FALSE(std::filesystem::exists(dir_ / "stopped"));
}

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

// Shutting down the last communicator while the remote is idle cancels the blocked receive instead
// of waiting out a receive timeout, then sends a single exit command.
TEST_F(RtlSimSessionTest, IdleShutdownInterruptsReceive) {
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

    RtlSimCommunicator communicator(RtlSimSocket(session, 0));
    communicator.initialize();

    std::array<uint32_t, 4> data{};
    communicator.tile_read_bytes(1, 2, 0x1000, data.data(), sizeof(data));
    EXPECT_EQ(data, (std::array<uint32_t, 4>{0x1200'1000, 0x1200'1004, 0x1200'1008, 0x1200'100C}));

    const auto shutdown_start = std::chrono::steady_clock::now();
    communicator.shutdown();
    const auto shutdown_elapsed = std::chrono::steady_clock::now() - shutdown_start;
    EXPECT_LT(shutdown_elapsed, std::chrono::seconds(1))
        << "idle shutdown took " << std::chrono::duration_cast<std::chrono::milliseconds>(shutdown_elapsed).count()
        << " ms";

    for (int attempt = 0; attempt < 100 && exits.load() == 0; attempt++) {
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    serving.store(false);
    server.join();
    EXPECT_EQ(exits.load(), 1);
}

// On a shared socket, detaching one communicator leaves the remaining one working, and detaching
// the last one cancels the blocked receive promptly before sending exit.
TEST_F(RtlSimSessionTest, SharedSocketLastDetachInterruptsReceive) {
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

    first.shutdown();
    std::array<uint32_t, 4> remaining_data{};
    second.tile_read_bytes(1, 0, 0x2000, remaining_data.data(), sizeof(remaining_data));
    EXPECT_EQ(remaining_data, (std::array<uint32_t, 4>{0x1000'2000, 0x1000'2004, 0x1000'2008, 0x1000'200C}));

    const auto shutdown_start = std::chrono::steady_clock::now();
    second.shutdown();
    const auto shutdown_elapsed = std::chrono::steady_clock::now() - shutdown_start;
    EXPECT_LT(shutdown_elapsed, std::chrono::seconds(1))
        << "last detach took " << std::chrono::duration_cast<std::chrono::milliseconds>(shutdown_elapsed).count()
        << " ms";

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
    std::unique_ptr<TTDevice> device = create_rtl_sim_tt_device(session, layout_device, dir_, soc_descriptor, 0);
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
// each. The query does no IO, so the session needn't start. The Horizon maps name tiles in a Horizon
// device's frame, so these devices open a Horizon SoC descriptor.
TEST_F(RtlSimSessionTest, DeviceGivesItsAccessPointsFlatAddresses) {
    auto session = std::make_shared<RtlSimSession>(dir_, std::vector<std::string>{}, /*launch_simulator=*/false);
    const SocDescriptor soc_descriptor(
        std::make_shared<SocArchDescriptor>(test_utils::get_soc_desc_path("horizon_simulation_2x3.yaml")));
    const RtlSimDeviceAccess layout_device{IpDeviceId{1}, {{AccessPointId{2}, "ut_a"}, {AccessPointId{3}, "ut_b"}}};
    setenv("TT_UMD_NOC_ATT", "horizon_2x3", 1);
    const std::unique_ptr<TTDevice> device = create_rtl_sim_tt_device(session, layout_device, dir_, soc_descriptor, 0);
    unsetenv("TT_UMD_NOC_ATT");
    const CoreCoord tensix(0, 0, CoreType::TENSIX, CoordSystem::NOC0);

    EXPECT_EQ(device->get_access_points(), (std::vector<AccessPointId>{AccessPointId{2}, AccessPointId{3}}));
    EXPECT_EQ(
        device->get_flat_address(AccessPointId{3}, tensix, WindowFlags::UnicastWrite, IoOrdering::POSTED, 0x100),
        std::optional<uint64_t>(0x100'0000'0100));
    EXPECT_THROW(
        device->get_flat_address(AccessPointId{0}, tensix, WindowFlags::UnicastWrite, IoOrdering::POSTED, 0x100),
        std::exception);
}

TEST_F(RtlSimSessionTest, DeviceWithoutAnAttMapHasNoFlatAddresses) {
    auto session = std::make_shared<RtlSimSession>(dir_, std::vector<std::string>{}, /*launch_simulator=*/false);
    const SocDescriptor soc_descriptor(
        std::make_shared<SocArchDescriptor>(test_utils::get_soc_desc_path("horizon_simulation_2x3.yaml")));
    const std::unique_ptr<TTDevice> device =
        create_rtl_sim_tt_device(session, {IpDeviceId{0}, {{AccessPointId{0}, "ut_a"}}}, dir_, soc_descriptor, 0);

    EXPECT_EQ(
        device->get_flat_address(
            AccessPointId{0},
            CoreCoord(0, 0, CoreType::TENSIX, CoordSystem::NOC0),
            WindowFlags::Bidirectional,
            IoOrdering::STRICT),
        std::nullopt);
}

// With a map that has a table per access point, each of a device's access points has its own flat
// addresses.
TEST_F(RtlSimSessionTest, AccessPointsOfADeviceHaveTheirOwnFlatAddresses) {
    auto session = std::make_shared<RtlSimSession>(dir_, std::vector<std::string>{}, /*launch_simulator=*/false);
    const SocDescriptor soc_descriptor(
        std::make_shared<SocArchDescriptor>(test_utils::get_soc_desc_path("horizon_simulation_2x3.yaml")));
    const RtlSimDeviceAccess layout_device{
        IpDeviceId{1}, {{AccessPointId{2}, "ut_a", 0x20'4000'0000}, {AccessPointId{3}, "ut_a", 0x21'4000'0000}}};
    setenv("TT_UMD_NOC_ATT", "horizon_x2", 1);
    const std::unique_ptr<TTDevice> device = create_rtl_sim_tt_device(session, layout_device, dir_, soc_descriptor, 0);
    unsetenv("TT_UMD_NOC_ATT");
    const CoreCoord tensix(0, 0, CoreType::TENSIX, CoordSystem::NOC0);

    EXPECT_EQ(
        device->get_flat_address(AccessPointId{2}, tensix, WindowFlags::UnicastWrite, IoOrdering::POSTED, 0x100),
        std::optional<uint64_t>(0x20'4080'0100));
    EXPECT_EQ(
        device->get_flat_address(AccessPointId{3}, tensix, WindowFlags::UnicastWrite, IoOrdering::POSTED, 0x100),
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
        std::make_shared<SocArchDescriptor>(test_utils::get_soc_desc_path("horizon_simulation_2x3.yaml")));
    setenv("TT_UMD_NOC_ATT", "horizon_x2_columns", 1);
    const std::unique_ptr<TTDevice> device = create_rtl_sim_tt_device(
        session, {IpDeviceId{0}, {{AccessPointId{access_point}, "ut_a", flat_address}}}, dir_, soc_descriptor, 0);
    unsetenv("TT_UMD_NOC_ATT");

    EXPECT_EQ(
        device->get_flat_address(
            AccessPointId{access_point},
            CoreCoord(0, 0, CoreType::TENSIX, CoordSystem::NOC0),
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
            create_rtl_sim_tt_device(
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

// A Blackhole device over the mock remote, with the 2x2 descriptor of the Blackhole RTL simulator, which has no
// NOC1 tables. The simulator injects host accesses on NOC0 only, so an access made over NOC1 has to reach it
// with the tile's NOC0 coordinate: Tensix NOC0 (0, 1) is NOC1 (1, 0), and NOC0 (1, 0) is the DRAM tile. The mock
// answers a read of core (0, 1) with 0x01xx'xxxx and of core (1, 0) with 0x10xx'xxxx.
class RtlSimBlackholeNoc1Test : public RtlSimSessionTest {
protected:
    void SetUp() override {
        RtlSimSessionTest::SetUp();
        const std::string address = add_socket("ut_a");
        session_ = std::make_shared<RtlSimSession>(dir_, std::vector<std::string>{}, /*launch_simulator=*/false);
        const SocDescriptor soc_descriptor(std::make_shared<SocArchDescriptor>(
            test_utils::get_soc_desc_path("blackhole_simulation_1x2_no_noc1.yaml")));
        device_ = create_rtl_sim_tt_device(
            session_, RtlSimDeviceAccess{IpDeviceId{0}, {{AccessPointId{0}, "ut_a"}}}, dir_, soc_descriptor, 0);

        std::thread dialer([&] { remote_ = std::make_unique<MockRemote>(address, DEVICE_COMMAND_EXIT); });
        session_->start(std::chrono::milliseconds(10'000));
        dialer.join();
        server_ = std::thread([this] {
            while (serving_.load()) {
                remote_->answer_one(50, exits_);
            }
        });
    }

    void TearDown() override {
        identity_client_.reset();
        stop_serving();
        device_.reset();
        RtlSimSessionTest::TearDown();
    }

    // A client device attached to the host's socket, as a process sharing the simulator would open it.
    std::unique_ptr<TTDevice> attach_client_device() {
        const std::filesystem::path socket_path = dir_ / "chip.sock";
        get_rtl_sim_protocol(*device_)->adopt_socket(
            SimulationServerSocket::create(socket_path), device_->get_soc_descriptor(), "");
        identity_client_ = std::make_unique<SimulationClient>(socket_path);
        identity_client_->attach();
        return create_rtl_sim_client_tt_device(
            0, std::make_unique<SimulationClient>(socket_path), fetch_device_info_from_host(*identity_client_));
    }

    // Every command the remote received, with the core it named.
    const std::vector<std::pair<DEVICE_COMMAND, tt_xy_pair>>& stop_serving() {
        serving_.store(false);
        if (server_.joinable()) {
            server_.join();
        }
        return remote_->received();
    }

    // The remote serves the socket in order and answers only reads, so once this read returns it has recorded every
    // command sent before it, the unanswered writes and resets included.
    void wait_for_remote() {
        uint32_t value = 0;
        device_->read_data(&value, tensix_, 0x1000, sizeof(value));
    }

    const CoreCoord tensix_ = CoreCoord(0, 1, CoreType::TENSIX, CoordSystem::NOC0);
    std::shared_ptr<RtlSimSession> session_;
    std::unique_ptr<MockRemote> remote_;
    std::unique_ptr<TTDevice> device_;
    std::unique_ptr<SimulationClient> identity_client_;
    std::atomic<bool> serving_{true};
    std::atomic<int> exits_{0};
    std::thread server_;
};

// Reads and writes over either NOC reach the same Tensix tile, NOC0 (0, 1), never the DRAM tile at NOC0 (1, 0).
class RtlSimBlackholeNocAccessTest : public RtlSimBlackholeNoc1Test, public ::testing::WithParamInterface<NocId> {};

TEST_P(RtlSimBlackholeNocAccessTest, ReadReachesTheTileAtItsNoc0Coordinate) {
    std::array<uint32_t, 4> data{};
    device_->read_data(data.data(), tensix_, 0x1000, sizeof(data), GetParam());

    EXPECT_EQ(data, (std::array<uint32_t, 4>{0x0100'1000, 0x0100'1004, 0x0100'1008, 0x0100'100C}));
}

TEST_P(RtlSimBlackholeNocAccessTest, WriteReachesTheTileAtItsNoc0Coordinate) {
    const std::array<uint32_t, 4> data{1, 2, 3, 4};
    device_->write_data(data.data(), tensix_, 0x1000, sizeof(data), GetParam());
    wait_for_remote();

    const auto& received = stop_serving();
    EXPECT_THAT(received, ::testing::Contains(std::make_pair(DEVICE_COMMAND_WRITE, tt_xy_pair(0, 1))));
    EXPECT_THAT(received, ::testing::Not(::testing::Contains(std::make_pair(DEVICE_COMMAND_WRITE, tt_xy_pair(1, 0)))));
}

// A range write over either NOC reaches both Tensix tiles of the grid, NOC0 (0, 1) and (1, 1), and no other tile.
TEST_P(RtlSimBlackholeNocAccessTest, RangeWriteReachesEveryTensixInTheRange) {
    const uint32_t data = 0x1234'5678;
    device_->write_to_core_range(
        &data,
        sizeof(data),
        CoreCoord(0, 1, CoreType::TENSIX, CoordSystem::NOC0),
        CoreCoord(1, 1, CoreType::TENSIX, CoordSystem::NOC0),
        0x1000,
        GetParam());
    wait_for_remote();

    const auto& received = stop_serving();
    EXPECT_THAT(received, ::testing::Contains(std::make_pair(DEVICE_COMMAND_WRITE, tt_xy_pair(0, 1))));
    EXPECT_THAT(received, ::testing::Contains(std::make_pair(DEVICE_COMMAND_WRITE, tt_xy_pair(1, 1))));
    EXPECT_THAT(received, ::testing::Not(::testing::Contains(std::make_pair(DEVICE_COMMAND_WRITE, tt_xy_pair(1, 0)))));
    EXPECT_THAT(received, ::testing::Not(::testing::Contains(std::make_pair(DEVICE_COMMAND_WRITE, tt_xy_pair(0, 0)))));
}

// A client device attached to the host's socket: its write over either NOC reaches the tile the host's own write
// would, Tensix NOC0 (0, 1), never the DRAM tile at NOC0 (1, 0).
TEST_P(RtlSimBlackholeNocAccessTest, ClientWriteReachesTheTileAtItsNoc0Coordinate) {
    const std::unique_ptr<TTDevice> client_device = attach_client_device();

    const std::array<uint32_t, 4> data{1, 2, 3, 4};
    client_device->write_data(data.data(), tensix_, 0x1000, sizeof(data), GetParam());
    wait_for_remote();

    const auto& received = stop_serving();
    EXPECT_THAT(received, ::testing::Contains(std::make_pair(DEVICE_COMMAND_WRITE, tt_xy_pair(0, 1))));
    EXPECT_THAT(received, ::testing::Not(::testing::Contains(std::make_pair(DEVICE_COMMAND_WRITE, tt_xy_pair(1, 0)))));
}

// A client device's read over either NOC returns what the host's own read would: Tensix NOC0 (0, 1)'s data.
TEST_P(RtlSimBlackholeNocAccessTest, ClientReadReachesTheTileAtItsNoc0Coordinate) {
    const std::unique_ptr<TTDevice> client_device = attach_client_device();

    std::array<uint32_t, 4> data{};
    client_device->read_data(data.data(), tensix_, 0x1000, sizeof(data), GetParam());

    EXPECT_EQ(data, (std::array<uint32_t, 4>{0x0100'1000, 0x0100'1004, 0x0100'1008, 0x0100'100C}));
}

INSTANTIATE_TEST_SUITE_P(
    BothNocs,
    RtlSimBlackholeNocAccessTest,
    ::testing::Values(NocId::NOC0, NocId::NOC1),
    [](const ::testing::TestParamInfo<NocId>& info) { return info.param == NocId::NOC0 ? "Noc0" : "Noc1"; });

TEST_F(RtlSimBlackholeNoc1Test, DeassertRiscResetOverNoc1) {
    EXPECT_NO_THROW(device_->deassert_risc_reset(tensix_, RiscType::ALL, /*staggered_start=*/false, NocId::NOC1));
    wait_for_remote();

    EXPECT_THAT(
        stop_serving(), ::testing::Contains(::testing::Pair(DEVICE_COMMAND_ALL_TENSIX_RESET_DEASSERT, ::testing::_)));
}

// With grendel_qsr1, SMN writes and reads reach the Tensix at its package coordinate, (2, 2) past the soc
// descriptor's; without a map, at the descriptor's.
class RtlSimSessionSmnTest : public RtlSimSessionTest,
                             public ::testing::WithParamInterface<std::tuple<const char*, tt_xy_pair, uint32_t>> {};

TEST_P(RtlSimSessionSmnTest, SmnTargetFollowsTheAttMap) {
    const auto [att_map, target, read_word] = GetParam();
    const std::string address = add_socket("ut_a");
    auto session = std::make_shared<RtlSimSession>(dir_, std::vector<std::string>{}, /*launch_simulator=*/false);
    const SocDescriptor soc_descriptor(
        std::make_shared<SocArchDescriptor>(test_utils::get_soc_desc_path("quasar_simulation_1x3.yaml")));
    // Declared before the device, so the remote is still there to take the exit the device sends on closing.
    std::unique_ptr<MockRemote> remote;
    if (att_map != nullptr) {
        setenv("TT_UMD_NOC_ATT", att_map, 1);
    } else {
        unsetenv("TT_UMD_NOC_ATT");
    }
    const std::unique_ptr<TTDevice> device =
        create_rtl_sim_tt_device(session, {IpDeviceId{0}, {{AccessPointId{0}, "ut_a"}}}, dir_, soc_descriptor, 0);
    unsetenv("TT_UMD_NOC_ATT");
    std::thread dialer([&] { remote = std::make_unique<MockRemote>(address, DEVICE_COMMAND_EXIT); });
    session->start(std::chrono::milliseconds(10'000));
    dialer.join();
    const CoreCoord tensix(0, 1, CoreType::TENSIX, CoordSystem::NOC0);

    const uint32_t written = 0x5eed;
    device->write_data(&written, tensix, 0x1000, sizeof(written), NocId::SYSTEM_NOC);
    const std::string write_message = remote->receive();
    ASSERT_FALSE(write_message.empty()) << "the remote got no SMN write";
    const DeviceRequestResponse* write_request = GetDeviceRequestResponse(write_message.data());
    ASSERT_EQ(write_request->command(), DEVICE_COMMAND_SMN_WRITE);
    EXPECT_EQ(write_request->core()->x(), target.x);
    EXPECT_EQ(write_request->core()->y(), target.y);

    std::atomic<int> exits{0};
    std::optional<DEVICE_COMMAND> answered;
    std::thread server([&] { answered = remote->answer_one(5000, exits); });
    uint32_t word = 0;
    // A throw must not skip the join below.
    EXPECT_NO_THROW(device->read_data(&word, tensix, 0x1000, sizeof(word), NocId::SYSTEM_NOC));
    server.join();
    EXPECT_EQ(answered, DEVICE_COMMAND_SMN_READ);
    // expected_word() of the core the remote was asked for.
    EXPECT_EQ(word, read_word);
}

INSTANTIATE_TEST_SUITE_P(
    WithAndWithoutAMap,
    RtlSimSessionSmnTest,
    ::testing::Values(
        std::make_tuple("grendel_qsr1", tt_xy_pair(2, 3), uint32_t{0x2300'1000}),
        std::make_tuple(nullptr, tt_xy_pair(0, 1), uint32_t{0x0100'1000})));

}  // namespace
