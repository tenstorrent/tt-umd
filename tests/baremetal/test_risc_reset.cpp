// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <cstdint>

#include "arch/tensix_soft_reset_layout.hpp"
#include "tests/test_utils/protocol_mocks.hpp"
#include "tt-umd/types/arch.hpp"
#include "tt_device/reset/classic_tile_risc_reset.hpp"

using namespace tt::umd;
using namespace tt::umd::test_utils;
using ::testing::_;
using ::testing::NiceMock;

namespace {

constexpr tt_xy_pair TENSIX_CORE = {1, 1};

// The same implementation serves every architecture that keeps its RISCs in one soft-reset register
// per tile, so each case runs against both of them.
class RiscResetImplementationTest : public ::testing::TestWithParam<tt::ARCH> {
protected:
    RiscResetImplementationTest() :
        soft_reset_layout_(get_tensix_soft_reset_layout(GetParam())), risc_reset_(&protocol_, GetParam()) {}

    uint32_t bits_for(RiscType riscs) const { return soft_reset_layout_.to_register_bits(riscs); }

    uint64_t reset_address() const { return soft_reset_layout_.address; }

    NiceMock<MockDeviceProtocol> protocol_;
    const TensixSoftResetLayout& soft_reset_layout_;
    ClassicTileRiscReset risc_reset_;
};

TEST_P(RiscResetImplementationTest, AssertAddsTheSelectedBitsToTheRegister) {
    uint32_t written = 0;
    EXPECT_CALL(
        protocol_,
        read_ctrl(_, TENSIX_CORE, reset_address(), sizeof(uint32_t), NocId::NOC0, RegisterAccessWidth::BITS32))
        .WillOnce(serves_register(0));
    EXPECT_CALL(
        protocol_,
        write_ctrl(_, TENSIX_CORE, reset_address(), sizeof(uint32_t), NocId::NOC0, RegisterAccessWidth::BITS32))
        .WillOnce(captures_register(&written));

    risc_reset_.assert_risc_reset(TENSIX_CORE, RiscType::ALL_TENSIX, NocId::NOC0);

    EXPECT_EQ(written, bits_for(RiscType::ALL_TENSIX));
}

TEST_P(RiscResetImplementationTest, AssertKeepsTheBitsThatAreAlreadySet) {
    uint32_t written = 0;
    EXPECT_CALL(protocol_, read_ctrl(_, _, _, _, _, _)).WillOnce(serves_register(bits_for(RiscType::BRISC)));
    EXPECT_CALL(protocol_, write_ctrl(_, _, _, _, _, _)).WillOnce(captures_register(&written));

    risc_reset_.assert_risc_reset(TENSIX_CORE, RiscType::ALL_TENSIX_TRISCS, NocId::NOC0);

    EXPECT_EQ(written, bits_for(RiscType::BRISC) | bits_for(RiscType::ALL_TENSIX_TRISCS));
}

TEST_P(RiscResetImplementationTest, DeassertClearsOnlyTheSelectedBits) {
    uint32_t written = 0;
    EXPECT_CALL(protocol_, read_ctrl(_, _, _, _, _, _)).WillOnce(serves_register(bits_for(RiscType::ALL_TENSIX)));
    EXPECT_CALL(protocol_, write_ctrl(_, _, _, _, _, _)).WillOnce(captures_register(&written));

    risc_reset_.deassert_risc_reset(TENSIX_CORE, RiscType::ALL_TENSIX_TRISCS, /*staggered_start=*/false, NocId::NOC0);

    EXPECT_EQ(written, bits_for(RiscType::ALL_TENSIX) & ~bits_for(RiscType::ALL_TENSIX_TRISCS));
}

TEST_P(RiscResetImplementationTest, DeassertWithStaggeredStartSetsTheStaggeredBit) {
    uint32_t written = 0;
    EXPECT_CALL(protocol_, read_ctrl(_, _, _, _, _, _)).WillOnce(serves_register(0));
    EXPECT_CALL(protocol_, write_ctrl(_, _, _, _, _, _)).WillOnce(captures_register(&written));

    risc_reset_.deassert_risc_reset(TENSIX_CORE, RiscType::ALL_TENSIX, /*staggered_start=*/true, NocId::NOC0);

    EXPECT_EQ(written, soft_reset_layout_.staggered_start_bits);
}

TEST_P(RiscResetImplementationTest, ReportsTheRiscsHeldInReset) {
    EXPECT_CALL(protocol_, read_ctrl(_, _, _, _, _, _)).WillOnce(serves_register(bits_for(RiscType::BRISC)));

    std::optional<RiscType> state = risc_reset_.get_risc_reset_state(TENSIX_CORE, NocId::NOC0);

    ASSERT_TRUE(state.has_value());
    EXPECT_NE(state.value() & RiscType::BRISC, RiscType::NONE);
    EXPECT_EQ(state.value() & RiscType::ALL_TENSIX_TRISCS, RiscType::NONE);
}

TEST_P(RiscResetImplementationTest, RoutesOnTheGivenNoc) {
    EXPECT_CALL(
        protocol_,
        read_ctrl(_, TENSIX_CORE, reset_address(), sizeof(uint32_t), NocId::NOC1, RegisterAccessWidth::BITS32))
        .WillOnce(serves_register(0));
    EXPECT_CALL(
        protocol_,
        write_ctrl(_, TENSIX_CORE, reset_address(), sizeof(uint32_t), NocId::NOC1, RegisterAccessWidth::BITS32));

    risc_reset_.assert_risc_reset(TENSIX_CORE, RiscType::ALL_TENSIX, NocId::NOC1);
}

INSTANTIATE_TEST_SUITE_P(
    Architectures,
    RiscResetImplementationTest,
    ::testing::Values(tt::ARCH::WORMHOLE_B0, tt::ARCH::BLACKHOLE),
    [](const ::testing::TestParamInfo<tt::ARCH>& info) { return arch_to_str(info.param); });

}  // namespace
