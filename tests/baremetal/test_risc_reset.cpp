// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <cstdint>

#include "arch/tensix_soft_reset_layout.hpp"
#include "tests/test_utils/protocol_mocks.hpp"
#include "tt-umd/types/arch.hpp"
#include "tt-umd/types/risc_type.hpp"
#include "tt-umd/utils/error.hpp"
#include "tt_device/reset/classic_tile_risc_reset.hpp"

using namespace tt::umd;
using namespace tt::umd::test_utils;
using ::testing::_;
using ::testing::NiceMock;

namespace {

constexpr tt_xy_pair TENSIX_CORE = {1, 1};

// The soft-reset register of an architecture as its hardware defines it.
struct SoftResetRegister {
    tt::ARCH arch;
    uint64_t address;
    uint32_t brisc_bits;
    uint32_t trisc_bits;
    uint32_t all_tensix_bits;
    uint32_t staggered_start_bits;
};

constexpr SoftResetRegister WORMHOLE_SOFT_RESET = {
    tt::ARCH::WORMHOLE_B0, 0xFFB121B0, 0x0000'0800, 0x0000'7000, 0x0004'7800, 0x8000'0000};
constexpr SoftResetRegister BLACKHOLE_SOFT_RESET = {
    tt::ARCH::BLACKHOLE, 0xFFB121B0, 0x0000'0800, 0x0000'7000, 0x0004'7800, 0x8000'0000};

// The same implementation serves every architecture that keeps its RISCs in one soft-reset register
// per tile, so each case runs against both of them.
class RiscResetImplementationTest : public ::testing::TestWithParam<SoftResetRegister> {
protected:
    RiscResetImplementationTest() : risc_reset_(&protocol_, GetParam().arch) {}

    const SoftResetRegister& reg() const { return GetParam(); }

    NiceMock<MockDeviceProtocol> protocol_;
    ClassicTileRiscReset risc_reset_;
};

TEST_P(RiscResetImplementationTest, AssertAddsTheSelectedBitsToTheRegister) {
    uint32_t written = 0;
    EXPECT_CALL(
        protocol_, read_ctrl(_, TENSIX_CORE, reg().address, sizeof(uint32_t), NocId::NOC0, RegisterAccessWidth::BITS32))
        .WillOnce(serves_register(0));
    EXPECT_CALL(
        protocol_,
        write_ctrl(_, TENSIX_CORE, reg().address, sizeof(uint32_t), NocId::NOC0, RegisterAccessWidth::BITS32))
        .WillOnce(captures_register(&written));

    risc_reset_.assert_risc_reset(TENSIX_CORE, RiscType::ALL_TENSIX, NocId::NOC0);

    EXPECT_EQ(written, reg().all_tensix_bits);
}

TEST_P(RiscResetImplementationTest, AssertKeepsTheBitsThatAreAlreadySet) {
    uint32_t written = 0;
    EXPECT_CALL(protocol_, read_ctrl(_, _, _, _, _, _)).WillOnce(serves_register(reg().brisc_bits));
    EXPECT_CALL(protocol_, write_ctrl(_, _, _, _, _, _)).WillOnce(captures_register(&written));

    risc_reset_.assert_risc_reset(TENSIX_CORE, RiscType::ALL_TENSIX_TRISCS, NocId::NOC0);

    EXPECT_EQ(written, reg().brisc_bits | reg().trisc_bits);
}

TEST_P(RiscResetImplementationTest, DeassertClearsOnlyTheSelectedBits) {
    uint32_t written = 0;
    EXPECT_CALL(protocol_, read_ctrl(_, _, _, _, _, _)).WillOnce(serves_register(reg().all_tensix_bits));
    EXPECT_CALL(protocol_, write_ctrl(_, _, _, _, _, _)).WillOnce(captures_register(&written));

    risc_reset_.deassert_risc_reset(TENSIX_CORE, RiscType::ALL_TENSIX_TRISCS, /*staggered_start=*/false, NocId::NOC0);

    EXPECT_EQ(written, reg().all_tensix_bits & ~reg().trisc_bits);
}

TEST_P(RiscResetImplementationTest, DeassertWithStaggeredStartSetsTheStaggeredBit) {
    uint32_t written = 0;
    EXPECT_CALL(protocol_, read_ctrl(_, _, _, _, _, _)).WillOnce(serves_register(0));
    EXPECT_CALL(protocol_, write_ctrl(_, _, _, _, _, _)).WillOnce(captures_register(&written));

    risc_reset_.deassert_risc_reset(TENSIX_CORE, RiscType::ALL_TENSIX, /*staggered_start=*/true, NocId::NOC0);

    EXPECT_EQ(written, reg().staggered_start_bits);
}

TEST_P(RiscResetImplementationTest, ReportsTheRiscsHeldInReset) {
    EXPECT_CALL(protocol_, read_ctrl(_, _, _, _, _, _)).WillOnce(serves_register(reg().brisc_bits));

    std::optional<RiscType> state = risc_reset_.get_risc_reset_state(TENSIX_CORE, NocId::NOC0);

    ASSERT_TRUE(state.has_value());
    EXPECT_NE(state.value() & RiscType::BRISC, RiscType::NONE);
    EXPECT_EQ(state.value() & RiscType::ALL_TENSIX_TRISCS, RiscType::NONE);
}

TEST_P(RiscResetImplementationTest, RoutesOnTheGivenNoc) {
    EXPECT_CALL(
        protocol_, read_ctrl(_, TENSIX_CORE, reg().address, sizeof(uint32_t), NocId::NOC1, RegisterAccessWidth::BITS32))
        .WillOnce(serves_register(0));
    EXPECT_CALL(
        protocol_,
        write_ctrl(_, TENSIX_CORE, reg().address, sizeof(uint32_t), NocId::NOC1, RegisterAccessWidth::BITS32));

    risc_reset_.assert_risc_reset(TENSIX_CORE, RiscType::ALL_TENSIX, NocId::NOC1);
}

INSTANTIATE_TEST_SUITE_P(
    Architectures,
    RiscResetImplementationTest,
    ::testing::Values(WORMHOLE_SOFT_RESET, BLACKHOLE_SOFT_RESET),
    [](const ::testing::TestParamInfo<SoftResetRegister>& info) { return arch_to_str(info.param.arch); });

TEST(TensixSoftResetLayout, ThrowsForAnArchitectureWithoutOne) {
    EXPECT_THROW(get_tensix_soft_reset_layout(tt::ARCH::Invalid), error::UmdException<error::RuntimeError>);
}

TEST(RiscTypeToStringTest, IncludesNeo3Trisc3) {
    EXPECT_EQ(RiscTypeToString(RiscType::NEO3_TRISC3), "NEO3_TRISC3");
    EXPECT_EQ(RiscTypeToString(RiscType::NEO3_TRISC2 | RiscType::NEO3_TRISC3), "NEO3_TRISC2 | NEO3_TRISC3");
}

}  // namespace
