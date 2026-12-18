// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <cstdint>
#include <memory>

#include "tests/test_utils/protocol_mocks.hpp"
#include "tt-umd/arch/architecture_implementation.hpp"
#include "tt-umd/tt_device/tt_device_error.hpp"
#include "tt-umd/types/arch.hpp"
#include "tt-umd/types/power_state.hpp"
#include "tt_device/firmware/blackhole_device_firmware.hpp"

using namespace tt::umd;
using namespace tt::umd::test_utils;
using ::testing::_;
using ::testing::NiceMock;
using ::testing::Return;

namespace {

// A PCIe Blackhole on a KMD that takes power state requests. The firmware is never initialized, so
// anything that needs firmware telemetry throws.
class BlackholePowerRequestsTest : public ::testing::Test {
protected:
    BlackholePowerRequestsTest() : architecture_impl_(ArchitectureImplementation::create(tt::ARCH::BLACKHOLE)) {
        ON_CALL(pcie_, supports_power_state_requests()).WillByDefault(Return(true));
        firmware_ = std::make_unique<BlackholeDeviceFirmware>(
            &protocol_, &pcie_, nullptr, architecture_impl_.get(), /*kmd_lock_available=*/false);
    }

    NiceMock<MockDeviceProtocol> protocol_;
    NiceMock<MockPcieInterface> pcie_;
    std::unique_ptr<ArchitectureImplementation> architecture_impl_;
    std::unique_ptr<BlackholeDeviceFirmware> firmware_;
};

TEST_F(BlackholePowerRequestsTest, ClockRequestsVoteOnlyForMaxAiclk) {
    EXPECT_CALL(pcie_, set_power_state(0x1, 0x1));
    firmware_->request_clock_state(ClockState::BUSY);

    EXPECT_CALL(pcie_, set_power_state(0x0, 0x1));
    firmware_->request_clock_state(ClockState::IDLE);
}

// Another client may hold the clock at maximum, so there is no clock value to wait for.
TEST_F(BlackholePowerRequestsTest, IdleClockWaitReturnsWithoutReadingTheClock) {
    EXPECT_NO_THROW(firmware_->wait_for_clock_state(ClockState::IDLE));
}

TEST_F(BlackholePowerRequestsTest, BusyClockWaitReadsTheClock) {
    EXPECT_THROW(
        firmware_->wait_for_clock_state(ClockState::BUSY), error::UmdException<error::UninitializedDeviceError>);
}

TEST_F(BlackholePowerRequestsTest, EmptyPowerDomainsVoteSendsNothing) {
    EXPECT_CALL(pcie_, set_power_state(_, _)).Times(0);
    firmware_->set_power_domains(PowerDomains{});
}

struct PowerDomainsCase {
    const char* name;
    PowerDomains domains;
    uint16_t flags;
    uint16_t valid_flags;
};

class BlackholePowerDomainsTest : public BlackholePowerRequestsTest,
                                  public ::testing::WithParamInterface<PowerDomainsCase> {};

// Only the domains given are updated, and the clock bit (0x1) is never touched.
TEST_P(BlackholePowerDomainsTest, VotesForTheGivenDomainsOnly) {
    EXPECT_CALL(pcie_, set_power_state(GetParam().flags, GetParam().valid_flags));
    firmware_->set_power_domains(GetParam().domains);
}

INSTANTIATE_TEST_SUITE_P(
    Domains,
    BlackholePowerDomainsTest,
    ::testing::Values(
        PowerDomainsCase{"GddrPhyOff", {false, std::nullopt, std::nullopt}, 0x0, 0x2},
        PowerDomainsCase{"TensixOnL2cpuOff", {std::nullopt, true, false}, 0x4, 0xC},
        PowerDomainsCase{"AllOn", {true, true, true}, 0xE, 0xE}),
    [](const ::testing::TestParamInfo<PowerDomainsCase>& info) { return info.param.name; });

}  // namespace
