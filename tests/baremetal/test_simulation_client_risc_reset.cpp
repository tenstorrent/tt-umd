// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#include <gtest/gtest.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <tuple>
#include <vector>

#include "simulation/simulation_server_socket.hpp"
#include "tests/test_utils/fetch_local_files.hpp"
#include "tt-umd/simulation/simulation_client.hpp"
#include "tt-umd/simulation/simulation_device_identity.hpp"
#include "tt-umd/simulation/simulation_server_protocol.hpp"
#include "tt-umd/soc_arch_descriptor.hpp"
#include "tt-umd/soc_descriptor.hpp"
#include "tt-umd/tt_device/reset/risc_reset.hpp"
#include "tt-umd/tt_device/tt_device.hpp"
#include "tt-umd/types/arch.hpp"
#include "tt-umd/types/core_coordinates.hpp"
#include "tt-umd/types/noc_id.hpp"
#include "tt-umd/types/risc_type.hpp"
#include "tt-umd/types/xy_pair.hpp"
#include "tt-umd/utils/error.hpp"
#include "tt_device/protocol/simulation_protocol.hpp"
#include "tt_device/reset/tsc_risc_reset.hpp"
#include "tt_device/simulation_device_factory_internal.hpp"

using namespace tt;
using namespace tt::umd;

namespace {

struct ResetCall {
    enum class Kind { Assert, Deassert, GetState } kind;
    tt_xy_pair core;
    RiscType riscs = RiscType::NONE;
    bool staggered_start = false;
    NocId noc_id = NocId::NOC0;
};

class RecordingRiscReset final : public RiscReset {
public:
    explicit RecordingRiscReset(std::optional<RiscType> state_to_return = std::nullopt) :
        state_to_return_(state_to_return) {}

    void assert_risc_reset(tt_xy_pair core, RiscType selected_riscs, NocId noc_id) override {
        calls.push_back({ResetCall::Kind::Assert, core, selected_riscs, false, noc_id});
    }

    void deassert_risc_reset(tt_xy_pair core, RiscType selected_riscs, bool staggered_start, NocId noc_id) override {
        calls.push_back({ResetCall::Kind::Deassert, core, selected_riscs, staggered_start, noc_id});
    }

    std::optional<RiscType> get_risc_reset_state(tt_xy_pair core, NocId noc_id) override {
        calls.push_back({ResetCall::Kind::GetState, core, RiscType::NONE, false, noc_id});
        return state_to_return_;
    }

    std::vector<ResetCall> calls;

private:
    std::optional<RiscType> state_to_return_;
};

// Host SimulationProtocol backed by an in-memory tile register map so both RecordingRiscReset and
// TscRiscReset (read-modify-write) can be exercised over a real UNIX socket without a simulator.
class FakeRtlHostProtocol : public SimulationProtocol {
public:
    explicit FakeRtlHostProtocol(tt::ARCH arch) : SimulationProtocol(arch, std::filesystem::path{}) {}

    ~FakeRtlHostProtocol() override { stop_serving(); }

    SimulationBackendType backend_type() const override { return SimulationBackendType::RTL; }

    void seed_register64(tt_xy_pair core, uint64_t addr, uint64_t value) {
        std::lock_guard<std::recursive_mutex> lock(get_device_lock());
        write_bytes_locked(core, addr, &value, sizeof(value));
    }

    uint64_t read_register64(tt_xy_pair core, uint64_t addr) {
        std::lock_guard<std::recursive_mutex> lock(get_device_lock());
        uint64_t value = 0;
        read_bytes_locked(core, addr, &value, sizeof(value));
        return value;
    }

    uint32_t read_register32(tt_xy_pair core, uint64_t addr) {
        std::lock_guard<std::recursive_mutex> lock(get_device_lock());
        uint32_t value = 0;
        read_bytes_locked(core, addr, &value, sizeof(value));
        return value;
    }

    // Optional hook invoked during tile_read_bytes (used to verify reset/IO serialization).
    std::function<void(uint64_t addr)> on_read;
    std::function<void(uint64_t addr)> on_write;

protected:
    std::unique_ptr<IoWindow> create_tlb_window(int, size_t, TlbMapping) override { return nullptr; }

    void tile_read_bytes(tt_xy_pair core, uint64_t addr, void* mem_ptr, size_t size) override {
        if (on_read) {
            on_read(addr);
        }
        read_bytes_locked(core, addr, mem_ptr, size);
    }

    void tile_write_bytes(tt_xy_pair core, uint64_t addr, const void* mem_ptr, size_t size) override {
        if (on_write) {
            on_write(addr);
        }
        write_bytes_locked(core, addr, mem_ptr, size);
    }

private:
    void read_bytes_locked(tt_xy_pair core, uint64_t addr, void* mem_ptr, size_t size) {
        auto* out = static_cast<uint8_t*>(mem_ptr);
        for (size_t i = 0; i < size; ++i) {
            auto it = mem_.find({core.x, core.y, addr + i});
            out[i] = (it != mem_.end()) ? it->second : 0;
        }
    }

    void write_bytes_locked(tt_xy_pair core, uint64_t addr, const void* mem_ptr, size_t size) {
        const auto* in = static_cast<const uint8_t*>(mem_ptr);
        for (size_t i = 0; i < size; ++i) {
            mem_[{core.x, core.y, addr + i}] = in[i];
        }
    }

    std::map<std::tuple<size_t, size_t, uint64_t>, uint8_t> mem_;
};

class SimulationClientRiscResetTest : public ::testing::Test {
protected:
    void SetUp() override { std::filesystem::remove(socket_path_); }

    void TearDown() override { std::filesystem::remove(socket_path_); }

    std::unique_ptr<TTDevice> connect_client() {
        auto client = std::make_unique<SimulationClient>(socket_path_);
        const SimulationServerDeviceInfo info = fetch_device_info_from_host(*client);
        return create_rtl_sim_client_tt_device(/*chip_id=*/0, std::move(client), info);
    }

    static SocDescriptor make_quasar_soc() {
        return SocDescriptor(
            std::make_shared<SocArchDescriptor>(test_utils::get_soc_desc_path("quasar_simulation_1x1.yaml")),
            {.noc_translation_enabled = false});
    }

    std::filesystem::path socket_path_ =
        std::filesystem::temp_directory_path() / ("tt-umd-sim-reset-test-" + std::to_string(::getpid()) + ".sock");
};

// A client-mode RTL TTDevice forwards assert_risc_reset and deassert_risc_reset over the server
// socket to the host's RiscReset, preserving 64-bit RiscType masks and staggered_start, and
// surfaces nullopt state as RuntimeError just like a local RtlSimRiscReset.
TEST_F(SimulationClientRiscResetTest, ClientForwardsAssertAndDeassertToHostReset) {
    FakeRtlHostProtocol host(tt::ARCH::QUASAR);
    RecordingRiscReset host_reset(std::nullopt);
    host.set_host_risc_reset(&host_reset);
    SocDescriptor soc = make_quasar_soc();
    host.adopt_socket(SimulationServerSocket::create(socket_path_), soc, /*cluster_descriptor_yaml=*/"");

    std::unique_ptr<TTDevice> client_dev = connect_client();
    const CoreCoord tensix = soc.get_cores(CoreType::TENSIX).at(0);
    const tt_xy_pair expected_core = soc.translate_coord_to(tensix, CoordSystem::TRANSLATED).to_pair();

    const RiscType assert_mask = RiscType::DM0 | RiscType::ALL_NEO_DMS_UNCORE;
    const RiscType deassert_mask = RiscType::ALL_TRISCS | RiscType::NEO_DM_UNCORE;
    client_dev->assert_risc_reset(tensix, assert_mask);
    client_dev->deassert_risc_reset(tensix, deassert_mask, /*staggered_start=*/true);
    EXPECT_THROW(client_dev->get_risc_reset_state(tensix), std::runtime_error);

    ASSERT_EQ(host_reset.calls.size(), 3u);
    EXPECT_EQ(host_reset.calls[0].kind, ResetCall::Kind::Assert);
    EXPECT_EQ(host_reset.calls[0].core, expected_core);
    EXPECT_EQ(host_reset.calls[0].riscs, assert_mask);

    EXPECT_EQ(host_reset.calls[1].kind, ResetCall::Kind::Deassert);
    EXPECT_EQ(host_reset.calls[1].core, expected_core);
    EXPECT_EQ(host_reset.calls[1].riscs, deassert_mask);
    EXPECT_TRUE(host_reset.calls[1].staggered_start);

    EXPECT_EQ(host_reset.calls[2].kind, ResetCall::Kind::GetState);
    EXPECT_EQ(host_reset.calls[2].core, expected_core);
}

// When the host uses a read-modify-write reset (TscRiscReset), client assert/deassert/get_state
// execute on the host's TscRiscReset, updating TSC_RESET_CTRL and overlay soft-reset registers
// and returning the resulting held-in-reset RiscType mask.
TEST_F(SimulationClientRiscResetTest, ClientDrivesHostTscReadModifyWriteReset) {
    FakeRtlHostProtocol host(tt::ARCH::QUASAR);
    TscRiscReset tsc_reset(&host, HORIZON_TSC_RESET);
    host.set_host_risc_reset(&tsc_reset);
    SocDescriptor soc = make_quasar_soc();
    host.adopt_socket(SimulationServerSocket::create(socket_path_), soc, /*cluster_descriptor_yaml=*/"");

    const CoreCoord tensix = soc.get_cores(CoreType::TENSIX).at(0);
    const tt_xy_pair translated = soc.translate_coord_to(tensix, CoordSystem::TRANSLATED).to_pair();

    // Start with all cores held in reset (TSC_RESET_CTRL = 0).
    host.seed_register64(translated, HORIZON_TSC_RESET.reset_ctrl, 0);

    std::unique_ptr<TTDevice> client_dev = connect_client();

    // Release DM0 and NEO0_TRISC0; other cores stay held.
    client_dev->deassert_risc_reset(tensix, RiscType::DM0 | RiscType::NEO0_TRISC0);
    EXPECT_EQ(host.read_register32(translated, HORIZON_TSC_RESET.overlay_uncore_soft_reset), 1u);
    EXPECT_EQ(
        host.read_register32(translated, HORIZON_TSC_RESET.overlay_core_soft_reset),
        HORIZON_TSC_RESET.overlay_core_soft_reset_mask);

    const RiscType after_deassert = client_dev->get_risc_reset_state(tensix);
    EXPECT_EQ(after_deassert & RiscType::DM0, RiscType::NONE);
    EXPECT_EQ(after_deassert & RiscType::NEO0_TRISC0, RiscType::NONE);
    EXPECT_NE(after_deassert & RiscType::DM1, RiscType::NONE);

    // Re-assert DM0 only; NEO0_TRISC0 must remain released (read-modify-write preserves its bit).
    client_dev->assert_risc_reset(tensix, RiscType::DM0);
    const RiscType after_assert = client_dev->get_risc_reset_state(tensix);
    EXPECT_NE(after_assert & RiscType::DM0, RiscType::NONE);
    EXPECT_EQ(after_assert & RiscType::NEO0_TRISC0, RiscType::NONE);
}

// A host-side read-modify-write reset must remain serialized against another client's concurrent
// I/O so no write can interleave between TSC_RESET_CTRL's read and write.
TEST_F(SimulationClientRiscResetTest, ResetIsSerializedAgainstConcurrentClientIo) {
    FakeRtlHostProtocol host(tt::ARCH::QUASAR);
    TscRiscReset tsc_reset(&host, HORIZON_TSC_RESET);
    host.set_host_risc_reset(&tsc_reset);
    SocDescriptor soc = make_quasar_soc();
    host.adopt_socket(SimulationServerSocket::create(socket_path_), soc, /*cluster_descriptor_yaml=*/"");

    const CoreCoord tensix = soc.get_cores(CoreType::TENSIX).at(0);
    const tt_xy_pair translated = soc.translate_coord_to(tensix, CoordSystem::TRANSLATED).to_pair();
    constexpr uint64_t OTHER_ADDR = 0x1000;

    std::atomic<bool> in_reset_rmw{false};
    std::atomic<bool> io_interleaved{false};
    std::atomic<bool> reset_read_started{false};

    host.on_read = [&](uint64_t addr) {
        if (addr == HORIZON_TSC_RESET.reset_ctrl) {
            in_reset_rmw.store(true);
            reset_read_started.store(true);
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
    };
    host.on_write = [&](uint64_t addr) {
        if (addr == HORIZON_TSC_RESET.reset_ctrl) {
            in_reset_rmw.store(false);
        } else if (addr == OTHER_ADDR && in_reset_rmw.load()) {
            io_interleaved.store(true);
        }
    };

    std::unique_ptr<TTDevice> client1 = connect_client();
    std::unique_ptr<TTDevice> client2 = connect_client();

    std::thread t1([&]() { client1->deassert_risc_reset(tensix, RiscType::DM0); });
    while (!reset_read_started.load()) {
        std::this_thread::yield();
    }
    uint32_t marker = 0xCAFEBABE;
    client2->write_data(&marker, tensix, OTHER_ADDR, sizeof(marker));
    t1.join();

    EXPECT_FALSE(io_interleaved.load());
    EXPECT_EQ(host.read_register32(translated, OTHER_ADDR), marker);
}

}  // namespace
