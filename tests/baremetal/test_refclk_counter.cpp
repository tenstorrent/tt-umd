// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <cstdint>
#include <memory>

#include "tests/test_utils/protocol_mocks.hpp"
#include "tt-umd/arch/architecture_implementation_factory.hpp"
#include "tt-umd/arch/blackhole_implementation.hpp"
#include "tt-umd/arch/wormhole_implementation.hpp"
#include "tt-umd/types/arch.hpp"
#include "tt_device/firmware/blackhole_device_firmware.hpp"
#include "tt_device/firmware/wormhole_device_firmware.hpp"
#include "tt_device/locks/simulation_device_locks.hpp"

using namespace tt::umd;
using namespace tt::umd::test_utils;
using ::testing::_;
using ::testing::AnyNumber;
using ::testing::NiceMock;
using ::testing::Return;

namespace {

// The device is opened over PCIe with the ARC tile reachable through the BAR, so that every ARC
// register read on both architectures is a BAR read, where the counter words are served.
class RefclkCounterTest : public ::testing::TestWithParam<tt::ARCH> {
protected:
    // The Blackhole PCIe tile x-coordinate that has the direct AXI path to ARC.
    static constexpr uint32_t PCIE_X_ARC_OVER_AXI = 11;

    // SimulationDeviceLocks names its locks after the protocol's device id; an id no simulated device
    // has keeps them apart from a real run's, should a case ever take one.
    static constexpr int UNUSED_DEVICE_ID = 4244;

    RefclkCounterTest() : architecture_impl_(create_architecture_implementation(GetParam())) {
        // Blackhole also reads its routing probe and NOC translation state over the BAR; only the
        // counter words are of interest.
        EXPECT_CALL(pcie_, bar_read32(_)).Times(AnyNumber());
        ON_CALL(protocol_, get_mmio_id()).WillByDefault(Return(UNUSED_DEVICE_ID));
        if (GetParam() == tt::ARCH::WORMHOLE_B0) {
            firmware_ = std::make_unique<WormholeDeviceFirmware>(
                &protocol_, &pcie_, nullptr, architecture_impl_.get(), &device_locks_);
        } else {
            // Blackhole only takes the BAR route when its PCIe tile is the one wired to ARC over AXI.
            ON_CALL(pcie_, bar_read32(blackhole::NIU_CFG_NOC0_BAR_PCIE_ADDR + blackhole::NOC_NODE_ID_OFFSET))
                .WillByDefault(Return(PCIE_X_ARC_OVER_AXI));
            firmware_ =
                std::make_unique<BlackholeDeviceFirmware>(&protocol_, &pcie_, architecture_impl_.get(), &device_locks_);
        }
    }

    uint32_t high_word_address() const {
        return GetParam() == tt::ARCH::WORMHOLE_B0
                   ? wormhole::ARC_APB_BAR0_XBAR_OFFSET_START + wormhole::ARC_RESET_REFCLK_HIGH_OFFSET
                   : blackhole::ARC_APB_BAR0_XBAR_OFFSET_START + blackhole::ARC_RESET_REFCLK_HIGH_OFFSET;
    }

    uint32_t low_word_address() const {
        return GetParam() == tt::ARCH::WORMHOLE_B0
                   ? wormhole::ARC_APB_BAR0_XBAR_OFFSET_START + wormhole::ARC_RESET_REFCLK_LOW_OFFSET
                   : blackhole::ARC_APB_BAR0_XBAR_OFFSET_START + blackhole::ARC_RESET_REFCLK_LOW_OFFSET;
    }

    NiceMock<MockDeviceProtocol> protocol_;
    NiceMock<MockPcieInterface> pcie_;
    // Reading the counter takes no lock, so any backend serves; this one needs no hardware.
    SimulationDeviceLocks device_locks_{&protocol_};
    std::unique_ptr<ArchitectureImplementation> architecture_impl_;
    std::unique_ptr<DeviceFirmware> firmware_;
};

TEST_P(RefclkCounterTest, ReturnsBothWords) {
    EXPECT_CALL(pcie_, bar_read32(high_word_address())).WillRepeatedly(Return(0x00000012));
    EXPECT_CALL(pcie_, bar_read32(low_word_address())).WillOnce(Return(0x34567890));

    EXPECT_EQ(firmware_->get_refclk_counter(), 0x0000001234567890);
}

// The low word wraps between the reads, carrying into the high word: the stale low word must not be
// paired with the new high word.
TEST_P(RefclkCounterTest, PairsTheNewHighWordWithAFreshLowWordAfterACarry) {
    EXPECT_CALL(pcie_, bar_read32(high_word_address())).WillOnce(Return(0x00000012)).WillOnce(Return(0x00000013));
    EXPECT_CALL(pcie_, bar_read32(low_word_address())).WillOnce(Return(0xFFFFFFFF)).WillOnce(Return(0x00000005));

    EXPECT_EQ(firmware_->get_refclk_counter(), 0x0000001300000005);
}

INSTANTIATE_TEST_SUITE_P(
    Architectures,
    RefclkCounterTest,
    ::testing::Values(tt::ARCH::WORMHOLE_B0, tt::ARCH::BLACKHOLE),
    [](const ::testing::TestParamInfo<tt::ARCH>& info) { return tt::arch_to_str(info.param); });

}  // namespace
