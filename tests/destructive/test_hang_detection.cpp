// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#include <fmt/base.h>
#include <gtest/gtest.h>

#include <chrono>
#include <cstdint>
#include <memory>
#include <set>
#include <string>
#include <tt-logger/tt-logger.hpp>
#include <vector>

#include "tests/test_utils/device_test_utils.hpp"
#include "tt-umd-utils/internal/host.hpp"
#include "tt-umd-workload/cluster.hpp"
#include "tt-umd/api/tt-umd/warm_reset.hpp"
#include "tt-umd/api/tt-umd/warm_reset_with_recovery.hpp"
#include "tt-umd/arch/blackhole_implementation.hpp"
#include "tt-umd/arch/wormhole_implementation.hpp"
#include "tt-umd/cluster_descriptor.hpp"
#include "tt-umd/io_window/io_window.hpp"
#include "tt-umd/pcie/pci_device.hpp"
#include "tt-umd/soc_descriptor.hpp"
#include "tt-umd/topology/topology_discovery.hpp"
#include "tt-umd/topology/topology_discovery_options.hpp"
#include "tt-umd/tt_device/tt_device.hpp"
#include "tt-umd/tt_device/tt_device_factory.hpp"
#include "tt-umd/types/arch.hpp"
#include "tt-umd/types/cluster_descriptor_types.hpp"
#include "tt-umd/types/core_coordinates.hpp"
#include "tt-umd/types/io_window_config.hpp"
#include "tt-umd/types/noc_id.hpp"
#include "tt-umd/types/xy_pair.hpp"
#include "tt-umd/utils/error.hpp"
#include "tt-umd/utils/mmio_timeout_config.hpp"

using namespace tt;
using namespace tt::umd;
using namespace tt::umd::utils;

class HangDetectionTest : public ::testing::Test {
protected:
    static constexpr uint64_t WH_NOC_HANG_ADDR = 0xFFB11030;
    static constexpr uint64_t BH_NOC_HANG_ADDR = 0xFFBA0000;

    std::unique_ptr<TTDevice> tt_device_;
    std::unique_ptr<SocDescriptor> soc_desc_;

    // Set when a test deliberately hangs a NOC, so TearDown knows the device must be recovered.
    bool noc_hung_ = false;

    void SetUp() override {
        if (utils::is_arm_platform()) {
            GTEST_SKIP() << "Skipping on ARM64 – NOC hang can lock up the system.";
        }
        std::vector<int> pci_device_ids = PCIDevice::enumerate_devices();
        if (pci_device_ids.empty()) {
            GTEST_SKIP() << "No PCI devices found.";
        }
        init_device(pci_device_ids.at(0));

        // Galaxy (UBB) boards are reset over IPMI, not by the PCIe-level warm_reset() that
        // recover_device() drives on TearDown. On these boards that reset doesn't clear the hang, so
        // the board stays wedged for the rest of the test binary. Galaxy 2 is skipped as well until a warm reset
        // is shown to clear the hang on it.
        const BoardType board_type = tt_device_->get_board_type();
        if (board_type == tt::BoardType::UBB_WORMHOLE || board_type == tt::BoardType::UBB_BLACKHOLE ||
            board_type == tt::BoardType::UBB_BLACKHOLE_2) {
            GTEST_SKIP() << "Skipping test that hangs the NOC on Galaxy configurations.";
        }
    }

    void TearDown() override {
        if (noc_hung_) {
            recover_device();
        }
    }

    void init_device(int pci_device_id) {
        tt_device_ = create_tt_device(pci_device_id);
        tt_device_->set_power_state(PowerState::HIGH);
        tt_device_->init_device();
        soc_desc_ = std::make_unique<SocDescriptor>(tt_device_->get_soc_descriptor());
    }

    // Deliberately hangs the specified NOC by reading an address that causes the NOC transaction to
    // never complete. On WH, this targets a TDMA register on the tensix core. On BH, the tensix core
    // is first put into reset, then a read to a private tensix address is issued. Both approaches were
    // empirically found by the tt-exalens team to reliably hang the NOC. Returns nothing: the read's
    // value is meaningless here (and with the per-op MMIO timeout active the read aborts before it can
    // return one) — the NOC is hung regardless. Callers verify the hang via is_noc_hung() / the timeout.
    void hang_noc(CoreCoord tensix_core, NocId noc = NocId::NOC0) {
        noc_hung_ = true;
        uint32_t hang_read_value = 0;
        if (tt_device_->get_arch() == tt::ARCH::BLACKHOLE) {
            tt_device_->assert_risc_reset(tensix_core, RiscType::ALL_TENSIX, noc);
        }
        try {
            tt_device_->read_data(
                &hang_read_value, tensix_core, noc_hang_addr(tt_device_->get_arch()), sizeof(hang_read_value), noc);
        } catch (const error::UmdException<error::DeviceTimeoutError>&) {
            // Once the per-op MMIO timeout is active, the hang-inducing read stalls past the
            // default 100 ms budget and aborts before returning. The NOC is hung regardless.
        }
    }

    void recover_device() {
        tt_device_.reset();
        soc_desc_.reset();
        WarmResetWithRecovery::warm_reset();
        noc_hung_ = false;
    }

    void warm_reset_and_reinit() {
        int pci_device_id = tt_device_->get_communication_device_id();
        recover_device();

        auto cluster = test_utils::make_default_test_cluster();
        EXPECT_FALSE(cluster->get_target_device_ids().empty()) << "No chips present after warm reset.";
        cluster.reset();

        init_device(pci_device_id);
    }

protected:
    uint64_t noc_hang_addr(tt::ARCH arch) {
        switch (arch) {
            case tt::ARCH::WORMHOLE_B0:
                return WH_NOC_HANG_ADDR;
            case tt::ARCH::BLACKHOLE:
                return BH_NOC_HANG_ADDR;
            default:
                UMD_THROW(error::RuntimeError, fmt::format("Invalid architecture: {}.", arch));
        }
    }
};

// TODO: the NOC hang detection itself is verified, but the post-reset warm-reset + topology
// rediscovery path is still occasionally flaky and needs further investigation.

class NocHangDetectionTest : public HangDetectionTest, public ::testing::WithParamInterface<NocId> {
protected:
    static tt_xy_pair extract_node_id(uint32_t reg_val) { return tt_xy_pair(reg_val & 0x3F, (reg_val >> 6) & 0x3F); }

    // Returns the BAR0 address for the NOC node ID register for the given arch and NOC.
    uint32_t get_bar_node_id_offset(tt::ARCH arch, NocId noc) {
        if (arch == tt::ARCH::WORMHOLE_B0) {
            // WH: ARC NIU BAR0 base + node ID register offset (0x2C).
            uint32_t niu_base =
                (noc == NocId::NOC0) ? wormhole::NIU_CFG_NOC0_BAR_ARC_ADDR : wormhole::NIU_CFG_NOC1_BAR_ARC_ADDR;
            return niu_base + wormhole::NOC_NODE_ID_OFFSET;
        } else if (arch == tt::ARCH::BLACKHOLE) {
            // BH: PCIe NIU BAR0 base + node ID register offset (0x44).
            uint32_t niu_base =
                (noc == NocId::NOC0) ? blackhole::NIU_CFG_NOC0_BAR_PCIE_ADDR : blackhole::NIU_CFG_NOC1_BAR_PCIE_ADDR;
            return niu_base + blackhole::NOC_NODE_ID_OFFSET;
        }
        UMD_THROW(error::RuntimeError, "Unsupported architecture.");
    }
};

// TODO: Add reading NODE ID via NOC.
TEST_P(NocHangDetectionTest, ReadNodeIdViaBar) {
    NocId noc = GetParam();
    tt::ARCH arch = tt_device_->get_arch();

    uint32_t bar_raw = tt_device_->get_pcie_interface()->bar_read32(get_bar_node_id_offset(arch, noc));
    tt_xy_pair bar_node_id = extract_node_id(bar_raw);

    log_info(
        LogUMD, "NOC{} node ID: BAR=({},{}) [0x{:08X}]", static_cast<int>(noc), bar_node_id.x, bar_node_id.y, bar_raw);

    EXPECT_NE(bar_raw, 0xFFFFFFFF) << "BAR read returned all ones.";

    EXPECT_FALSE(tt_device_->is_noc_hung(noc, TTDevice::HangAction::RETURN))
        << "NOC" << static_cast<int>(noc) << " appears hung on a healthy device.";
}

TEST_P(NocHangDetectionTest, TestIsNocHungAPI) {
    NocId noc_to_hang = GetParam();

    if (tt_device_->get_arch() == tt::ARCH::BLACKHOLE && noc_to_hang == NocId::NOC0) {
        GTEST_SKIP()
            << "BH: Hanging NOC0 on BH can prevent warm reset from working and a host reboot is then necessary.";
    }

    ASSERT_FALSE(tt_device_->is_noc_hung(noc_to_hang, TTDevice::HangAction::RETURN))
        << "is_noc_hung() returned true before any hang.";

    CoreCoord tensix_core = soc_desc_->get_cores(CoreType::TENSIX, CoordSystem::TRANSLATED)[0];
    hang_noc(tensix_core, noc_to_hang);

    EXPECT_TRUE(tt_device_->is_noc_hung(noc_to_hang, TTDevice::HangAction::RETURN))
        << "is_noc_hung() did not detect the hang.";

    warm_reset_and_reinit();

    EXPECT_FALSE(tt_device_->is_noc_hung(noc_to_hang, TTDevice::HangAction::RETURN))
        << "is_noc_hung() still true after warm reset.";
}

// Verifies the per-op MMIO timeout (PR #2629) on the memcpy read path and that it is runtime
// configurable via MmioTimeoutConfig: once a NOC is hung its reads complete only after ~700 ms on WH and
// ~55 ms on BH, so a budget below that aborts the memcpy with DeviceTimeoutError (instead of letting ops
// pile up and grind the host), while a budget above it lets the same read silently return all ones.
// Exercises two budgets to show usage.
TEST_P(NocHangDetectionTest, PerOpTimeoutThrowsOnHungNoc) {
    NocId noc_to_hang = GetParam();

    if (tt_device_->get_arch() == tt::ARCH::BLACKHOLE && noc_to_hang == NocId::NOC0) {
        GTEST_SKIP()
            << "BH: Hanging NOC0 on BH can prevent warm reset from working and a host reboot is then necessary.";
    }

    CoreCoord tensix_core = soc_desc_->get_cores(CoreType::TENSIX, CoordSystem::TRANSLATED)[0];
    hang_noc(tensix_core, noc_to_hang);

    const auto original_budget = MmioTimeoutConfig::get_op_timeout();
    const uint64_t hang_addr = noc_hang_addr(tt_device_->get_arch());
    uint32_t value = 0;

    // Budget 1: tight (below the hung-read latency on every arch) — the memcpy read trips the per-op timeout.
    MmioTimeoutConfig::set_op_timeout(std::chrono::milliseconds(20));
    EXPECT_THROW(
        tt_device_->read_data(&value, tensix_core, hang_addr, sizeof(value), noc_to_hang),
        error::UmdException<error::DeviceTimeoutError>)
        << "A read on the hung NOC should trip the 20 ms per-op budget.";

    // Budget 2: generous (above the hung-read latency) — the same read completes, returning all ones.
    MmioTimeoutConfig::set_op_timeout(std::chrono::milliseconds(5000));
    EXPECT_NO_THROW(tt_device_->read_data(&value, tensix_core, hang_addr, sizeof(value), noc_to_hang))
        << "A 5 s per-op budget should outlast the hung-read latency.";
    EXPECT_EQ(value, 0xFFFFFFFF) << "A completed read on the hung NOC should return all ones.";

    // Restore the process-global default so the change doesn't leak into other tests.
    MmioTimeoutConfig::set_op_timeout(original_budget);
}

// Multi-word writes check the per-op MMIO timeout once per group of stores, so a stall is reported only after
// the whole group. Verifies that this does not hold the caller for long on a hung NOC. PCIe writes are posted,
// so the host may never stall: completing without an error is also accepted.
TEST_P(NocHangDetectionTest, MultiWordWriteOnHungNocReturnsQuickly) {
    NocId noc_to_hang = GetParam();

    if (tt_device_->get_arch() == tt::ARCH::BLACKHOLE && noc_to_hang == NocId::NOC0) {
        GTEST_SKIP()
            << "BH: Hanging NOC0 on BH can prevent warm reset from working and a host reboot is then necessary.";
    }

    CoreCoord tensix_core = soc_desc_->get_cores(CoreType::TENSIX, CoordSystem::TRANSLATED)[0];
    TargetIoWindowConfig target;
    target.core_start = tt_xy_pair(tensix_core.x, tensix_core.y);
    target.addr = 0x10000;
    target.noc = noc_to_hang;
    // Large enough to fill the buffers that absorb posted writes, so that a stall can reach the host.
    const std::vector<uint32_t> data(16384, 0x5a5a5a5a);
    // On an uncached mapping every store is its own PCIe write, the most a group can stall for.
    std::unique_ptr<IoWindow> window = tt_device_->create_io_window(
        target, {.mapping = HostMemoryCaching::UC, .size = data.size() * sizeof(uint32_t)});

    hang_noc(tensix_core, noc_to_hang);
    ASSERT_TRUE(tt_device_->is_noc_hung(noc_to_hang, TTDevice::HangAction::RETURN)) << "Failed to hang the NOC.";

    const auto original_budget = MmioTimeoutConfig::get_op_timeout();
    MmioTimeoutConfig::set_op_timeout(std::chrono::milliseconds(20));
    bool timed_out = false;
    const auto start = std::chrono::steady_clock::now();
    try {
        window->write_aligned(0, data.data(), data.size() * sizeof(uint32_t));
    } catch (const error::UmdException<error::DeviceTimeoutError>&) {
        timed_out = true;
    }
    const auto elapsed =
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start);
    // Restore the process-global default so the change doesn't leak into other tests.
    MmioTimeoutConfig::set_op_timeout(original_budget);

    log_info(LogUMD, "Write on the hung NOC took {} ms, timed out: {}.", elapsed.count(), timed_out);
    // Leaves room for one stalled access and the liveness probe (~700 ms each on WH), but not for a stall on
    // every store of a group.
    EXPECT_LT(elapsed, std::chrono::milliseconds(3000));
}

INSTANTIATE_TEST_SUITE_P(
    PerNoc,
    NocHangDetectionTest,
    ::testing::Values(NocId::NOC0, NocId::NOC1),
    [](const ::testing::TestParamInfo<NocId>& info) { return (info.param == NocId::NOC0) ? "NOC0" : "NOC1"; });

// Hangs NOC0 on the first discovered device, then runs topology discovery with device init
// failures ignored, and verifies that the resulting cluster descriptor records a NocHangError
// in its health errors for the unhealthy device.
TEST_F(HangDetectionTest, TopologyDiscoveryRecordsNocHangHealthError) {
    if (tt_device_->get_arch() == tt::ARCH::BLACKHOLE) {
        GTEST_SKIP()
            << "BH: Hanging NOC0 on BH can prevent warm reset from working and a host reboot is then necessary.";
    }

    // NOC0 is the NOC that init_device() probes during discovery, so hang that one.
    CoreCoord tensix_core = soc_desc_->get_cores(CoreType::TENSIX, CoordSystem::TRANSLATED)[0];
    hang_noc(tensix_core, NocId::NOC0);
    ASSERT_TRUE(tt_device_->is_noc_hung(NocId::NOC0, TTDevice::HangAction::RETURN))
        << "Failed to hang NOC0 before running topology discovery.";

    // Release the device so topology discovery can open it fresh and hit the hang during init.
    tt_device_.reset();
    soc_desc_.reset();

    TopologyDiscoveryOptions options;
    options.discover_remote_devices = false;
    options.device_init_failure_action = TopologyDiscoveryOptions::Action::IGNORE;
    auto [cluster_desc, devices] = TopologyDiscovery::discover(options);

    // The hung device should be discovered as unhealthy and have a NocHangError recorded.
    EXPECT_FALSE(cluster_desc->get_unhealthy_devices().empty()) << "No unhealthy devices were recorded.";

    bool found_noc_hang = false;
    for (const auto& [chip_id, errors] : cluster_desc->get_health_errors()) {
        for (const auto& error : errors) {
            if (std::holds_alternative<error::NocHangError>(error)) {
                found_noc_hang = true;
            }
        }
    }
    EXPECT_TRUE(found_noc_hang) << "Expected a NocHangError in cluster descriptor health errors.";
}
