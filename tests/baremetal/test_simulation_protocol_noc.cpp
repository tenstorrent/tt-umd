// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#include <gtest/gtest.h>
#include <unistd.h>

#include <cstdint>
#include <cstring>
#include <filesystem>
#include <map>
#include <memory>
#include <string>
#include <tuple>
#include <vector>

#include "simulation/simulation_server_socket.hpp"
#include "tests/test_utils/fetch_local_files.hpp"
#include "tt-umd/simulation/simulation_client.hpp"
#include "tt-umd/simulation/simulation_server_protocol.hpp"
#include "tt-umd/soc_arch_descriptor.hpp"
#include "tt-umd/soc_descriptor.hpp"
#include "tt-umd/types/arch.hpp"
#include "tt-umd/types/noc_id.hpp"
#include "tt-umd/types/xy_pair.hpp"
#include "tt_device/protocol/simulation_protocol.hpp"

using namespace tt::umd;

namespace {

struct RecordedAccess {
    bool is_write;
    NocId noc_id;
    tt_xy_pair core;
    uint64_t addr;
    std::vector<uint8_t> data;
};

// Minimal host SimulationProtocol that stores per-(noc_id, core, addr) payloads so a client
// attached over a real UNIX socket can verify that reads and writes reach the requested NOC.
class RecordingHostSimulationProtocol : public SimulationProtocol {
public:
    explicit RecordingHostSimulationProtocol(tt::ARCH arch) : SimulationProtocol(arch, std::filesystem::path{}) {}

    ~RecordingHostSimulationProtocol() override { stop_serving(); }

    SimulationBackendType backend_type() const override { return SimulationBackendType::RTL; }

    std::vector<RecordedAccess> accesses;

protected:
    std::unique_ptr<IoWindow> create_tlb_window(int, size_t, TlbMapping) override { return nullptr; }

    void tile_read_bytes(tt_xy_pair core, uint64_t addr, void* mem_ptr, size_t size) override {
        const NocId noc = get_selected_noc_id();
        std::vector<uint8_t> out(size, 0);
        auto it = storage_.find({noc, core.x, core.y, addr});
        if (it != storage_.end() && it->second.size() >= size) {
            std::memcpy(out.data(), it->second.data(), size);
        }
        std::memcpy(mem_ptr, out.data(), size);
        accesses.push_back({.is_write = false, .noc_id = noc, .core = core, .addr = addr, .data = out});
    }

    void tile_write_bytes(tt_xy_pair core, uint64_t addr, const void* mem_ptr, size_t size) override {
        const NocId noc = get_selected_noc_id();
        const auto* bytes = static_cast<const uint8_t*>(mem_ptr);
        std::vector<uint8_t> payload(bytes, bytes + size);
        storage_[{noc, core.x, core.y, addr}] = payload;
        accesses.push_back({.is_write = true, .noc_id = noc, .core = core, .addr = addr, .data = payload});
    }

private:
    std::map<std::tuple<NocId, size_t, size_t, uint64_t>, std::vector<uint8_t>> storage_;
};

class ClientSimulationProtocol : public SimulationProtocol {
public:
    ClientSimulationProtocol(tt::ARCH arch, std::unique_ptr<SimulationClient> client) :
        SimulationProtocol(arch, std::move(client)) {
        attach_client();
    }

    ~ClientSimulationProtocol() override { detach_client(); }

    SimulationBackendType backend_type() const override { return SimulationBackendType::RTL; }

protected:
    std::unique_ptr<IoWindow> create_tlb_window(int, size_t, TlbMapping) override { return nullptr; }

    void tile_read_bytes(tt_xy_pair, uint64_t, void*, size_t) override {}

    void tile_write_bytes(tt_xy_pair, uint64_t, const void*, size_t) override {}
};

class SimulationProtocolNocTest : public ::testing::Test {
protected:
    void SetUp() override { std::filesystem::remove(socket_path_); }

    void TearDown() override { std::filesystem::remove(socket_path_); }

    std::filesystem::path socket_path_ =
        std::filesystem::temp_directory_path() / ("tt-umd-sim-noc-test-" + std::to_string(::getpid()) + ".sock");
};

// Client reads and writes on NOC0, NOC1, and SYSTEM_NOC each travel over the server socket with
// their NocId intact and are issued on that exact NOC by the host.
TEST_F(SimulationProtocolNocTest, ClientReadAndWriteReachHostOnRequestedNoc) {
    RecordingHostSimulationProtocol host(tt::ARCH::QUASAR);
    SocDescriptor soc(
        std::make_shared<SocArchDescriptor>(test_utils::get_soc_desc_path("quasar_simulation_1x1.yaml")),
        {.noc_translation_enabled = false});
    host.adopt_socket(SimulationServerSocket::create(socket_path_), soc, /*cluster_descriptor_yaml=*/"");

    ClientSimulationProtocol client(tt::ARCH::QUASAR, std::make_unique<SimulationClient>(socket_path_));

    const tt_xy_pair core{1, 2};
    const uint64_t addr = 0x4000;
    const std::vector<uint8_t> noc0_val = {0x10, 0x20, 0x30, 0x40};
    const std::vector<uint8_t> noc1_val = {0x50, 0x60, 0x70, 0x80};
    const std::vector<uint8_t> sys_val = {0xAA, 0xBB, 0xCC, 0xDD};

    client.write_data(noc0_val.data(), core, addr, noc0_val.size(), NocId::NOC0, IoOrdering::STRICT);
    client.write_data(noc1_val.data(), core, addr, noc1_val.size(), NocId::NOC1, IoOrdering::STRICT);
    client.write_data(sys_val.data(), core, addr, sys_val.size(), NocId::SYSTEM_NOC, IoOrdering::STRICT);

    std::vector<uint8_t> read_sys(4, 0);
    std::vector<uint8_t> read_noc1(4, 0);
    std::vector<uint8_t> read_noc0(4, 0);
    client.read_data(read_sys.data(), core, addr, read_sys.size(), NocId::SYSTEM_NOC, IoOrdering::STRICT);
    client.read_data(read_noc1.data(), core, addr, read_noc1.size(), NocId::NOC1, IoOrdering::STRICT);
    client.read_data(read_noc0.data(), core, addr, read_noc0.size(), NocId::NOC0, IoOrdering::STRICT);

    EXPECT_EQ(read_sys, sys_val);
    EXPECT_EQ(read_noc1, noc1_val);
    EXPECT_EQ(read_noc0, noc0_val);

    ASSERT_EQ(host.accesses.size(), 6u);
    EXPECT_EQ(host.accesses[0].noc_id, NocId::NOC0);
    EXPECT_TRUE(host.accesses[0].is_write);
    EXPECT_EQ(host.accesses[1].noc_id, NocId::NOC1);
    EXPECT_TRUE(host.accesses[1].is_write);
    EXPECT_EQ(host.accesses[2].noc_id, NocId::SYSTEM_NOC);
    EXPECT_TRUE(host.accesses[2].is_write);
    EXPECT_EQ(host.accesses[3].noc_id, NocId::SYSTEM_NOC);
    EXPECT_FALSE(host.accesses[3].is_write);
    EXPECT_EQ(host.accesses[4].noc_id, NocId::NOC1);
    EXPECT_FALSE(host.accesses[4].is_write);
    EXPECT_EQ(host.accesses[5].noc_id, NocId::NOC0);
    EXPECT_FALSE(host.accesses[5].is_write);
}

}  // namespace
