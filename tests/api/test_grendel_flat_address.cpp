// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

// Grendel chiplet package tests that need no device.
//
// GrendelImplementation: CCE reset over a mock protocol that serves a register file keyed by flat
// address, on the mmk descriptor through the chiplet-local table. Expected addresses and values are
// literals, not computed through the tables, so a wrong table or reset value fails here.

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <cstdint>
#include <cstring>
#include <initializer_list>
#include <map>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "tests/test_utils/fetch_local_files.hpp"
#include "tests/test_utils/protocol_mocks.hpp"
#include "tt-umd/coordinates/att/att_resolver.hpp"
#include "tt-umd/coordinates/att/configs/grendel_chiplet_att_map.hpp"
#include "tt-umd/soc_arch_descriptor.hpp"
#include "tt-umd/types/risc_type.hpp"
#include "tt_device/reset/cce_risc_reset.hpp"
#include "tt_device/reset/package_risc_reset.hpp"

using namespace tt::umd;
using namespace tt::umd::test_utils;
using ::testing::_;
using ::testing::NiceMock;
using ::testing::Return;

// Named, not anonymous: a unity build merges the anonymous namespaces of a batch, and a TEST_F
// fixture in one is rejected by GCC.
namespace grendel_flat_address_test {

// mmk handles.
constexpr tt_xy_pair MIMIR0_CCE0{0, 0};
constexpr tt_xy_pair MIMIR1_CCE0{2, 0};
constexpr tt_xy_pair MIMIR1_CCE1{3, 0};
constexpr tt_xy_pair HSIO2_CCE1{5, 2};
constexpr tt_xy_pair MIMIR0_SMC{0, 1};

constexpr uint64_t MIMIR0_CCE0_CTRL = 0x0200'0000;
constexpr uint64_t MIMIR1_CCE0_CTRL = 0x0A00'0000;
constexpr uint64_t MIMIR1_CCE1_CTRL = 0x0B00'0000;
constexpr uint64_t HSIO2_CCE1_CTRL = 0x2900'0000;

constexpr uint64_t PF_CTRL_RESET = 0x20'0000;
constexpr uint64_t UNCORE = 0x001;
constexpr uint64_t ALL_HARTS = 0x1FE;

constexpr uint64_t hart(uint32_t n) { return uint64_t{1} << (1 + n); }

using Write = std::pair<uint64_t, uint64_t>;  // (flat address, value)

// DMRISC remap entries 0..2 of a Mimir with SPA instance k, as (start, end, chiplet-local base, valid)
// at control view + 0x20'2000 + 0x20 * entry:
//   entry 0: mimir_config(k) = 0x13'0000'0000 + k * 128 MiB, end + 128 MiB, base 0x0
//   entry 1: mimir_cce_sram(k, 0) = 0x12'8000'0000 + 2k * 4 MiB, end + 8 MiB, base 0x4000'0000
//   entry 2: gddr(0, k) = 0x1'0000'0000'0000 + k * 8 GiB, end + 8 GiB, base 0x8'0000'0000
std::vector<Write> mimir0_remap(uint64_t ctrl) {
    return {
        {ctrl + 0x20'2000, 0x13'0000'0000},
        {ctrl + 0x20'2008, 0x13'0800'0000},
        {ctrl + 0x20'2010, 0x0},
        {ctrl + 0x20'2018, 1},
        {ctrl + 0x20'2020, 0x12'8000'0000},
        {ctrl + 0x20'2028, 0x12'8080'0000},
        {ctrl + 0x20'2030, 0x4000'0000},
        {ctrl + 0x20'2038, 1},
        {ctrl + 0x20'2040, 0x1'0000'0000'0000},
        {ctrl + 0x20'2048, 0x1'0002'0000'0000},
        {ctrl + 0x20'2050, 0x8'0000'0000},
        {ctrl + 0x20'2058, 1},
    };
}

std::vector<Write> mimir1_remap(uint64_t ctrl) {
    return {
        {ctrl + 0x20'2000, 0x13'0800'0000},
        {ctrl + 0x20'2008, 0x13'1000'0000},
        {ctrl + 0x20'2010, 0x0},
        {ctrl + 0x20'2018, 1},
        {ctrl + 0x20'2020, 0x12'8080'0000},
        {ctrl + 0x20'2028, 0x12'8100'0000},
        {ctrl + 0x20'2030, 0x4000'0000},
        {ctrl + 0x20'2038, 1},
        {ctrl + 0x20'2040, 0x1'0002'0000'0000},
        {ctrl + 0x20'2048, 0x1'0004'0000'0000},
        {ctrl + 0x20'2050, 0x8'0000'0000},
        {ctrl + 0x20'2058, 1},
    };
}

std::vector<Write> concat(std::initializer_list<std::vector<Write>> parts) {
    std::vector<Write> all;
    for (const auto& part : parts) {
        all.insert(all.end(), part.begin(), part.end());
    }
    return all;
}

class MockRiscReset : public RiscReset {
public:
    MOCK_METHOD(void, assert_risc_reset, (tt_xy_pair, RiscType, NocId), (override));
    MOCK_METHOD(void, deassert_risc_reset, (tt_xy_pair, RiscType, bool, NocId), (override));
    MOCK_METHOD(std::optional<RiscType>, get_risc_reset_state, (tt_xy_pair, NocId), (override));
};

// CceRiscReset on the mmk descriptor, resolving through the chiplet-local table, over a mock
// protocol whose control accesses read and write `registers_` and are logged in order.
class GrendelImplementation : public ::testing::Test {
protected:
    GrendelImplementation() :
        descriptor_(test_utils::get_soc_desc_path("mmk.yaml")),
        resolver_(att::GRENDEL_CHIPLET_LOCAL_MAP),
        reset_(&protocol_, &resolver_, &att::GRENDEL_CHIPLET_SPA_MAP, &descriptor_) {
        ON_CALL(protocol_, read_ctrl(_, _, _, _, _, _))
            .WillByDefault(
                [this](
                    void* dst, tt_xy_pair core, uint64_t addr, size_t size, NocId noc_id, RegisterAccessWidth width) {
                    expect_control_access(core, size, noc_id, width);
                    const uint64_t value = registers_[addr];
                    std::memcpy(dst, &value, sizeof(value));
                    reads_.push_back(addr);
                });
        ON_CALL(protocol_, write_ctrl(_, _, _, _, _, _))
            .WillByDefault([this](
                               const void* src,
                               tt_xy_pair core,
                               uint64_t addr,
                               size_t size,
                               NocId noc_id,
                               RegisterAccessWidth width) {
                expect_control_access(core, size, noc_id, width);
                uint64_t value = 0;
                std::memcpy(&value, src, sizeof(value));
                registers_[addr] = value;
                writes_.emplace_back(addr, value);
            });
        EXPECT_CALL(protocol_, read_data(_, _, _, _, _, _)).Times(0);
        EXPECT_CALL(protocol_, write_data(_, _, _, _, _, _)).Times(0);
        EXPECT_CALL(protocol_, write_to_core_range(_, _, _, _, _, _)).Times(0);
    }

    static void expect_control_access(tt_xy_pair core, size_t size, NocId noc_id, RegisterAccessWidth width) {
        EXPECT_EQ(core, tt_xy_pair(0, 0));
        EXPECT_EQ(size, sizeof(uint64_t));
        EXPECT_EQ(noc_id, NocId::NOC0);
        EXPECT_EQ(width, RegisterAccessWidth::BITS64);
    }

    void set_pf_ctrl_reset(uint64_t ctrl, uint64_t value) { registers_[ctrl + PF_CTRL_RESET] = value; }

    SocArchDescriptor descriptor_;
    att::EndpointResolver resolver_;
    NiceMock<MockDeviceProtocol> protocol_;
    CceRiscReset reset_;
    std::map<uint64_t, uint64_t> registers_;
    std::vector<uint64_t> reads_;
    std::vector<Write> writes_;
};

// The RiscType-to-hart table, through deassert and assert, on a Keraunos CCE so the uncore never adds
// a write.
TEST_F(GrendelImplementation, CceHartMaskHoldsOnlyTheSelectedHart) {
    const std::vector<std::pair<RiscType, uint64_t>> table = {
        {RiscType::ALL, ALL_HARTS},
        {RiscType::ALL_DATA_MOVEMENT, ALL_HARTS},
        {RiscType::ALL_NEO_DMS, ALL_HARTS},
        {RiscType::DM0, hart(0)},
        {RiscType::BRISC, hart(0)},
        {RiscType::DM1, hart(1)},
        {RiscType::NCRISC, hart(1)},
        {RiscType::DM2, hart(2)},
        {RiscType::DM3, hart(3)},
        {RiscType::DM4, hart(4)},
        {RiscType::DM5, hart(5)},
        {RiscType::DM6, hart(6)},
        {RiscType::DM7, hart(7)},
        {RiscType::DM0 | RiscType::DM1, hart(0) | hart(1)},
        {RiscType::ALL_NEO_DMS_UNCORE | RiscType::DM5, hart(5)},
    };
    for (const auto& [selection, harts] : table) {
        registers_.clear();
        writes_.clear();

        reset_.deassert_risc_reset(HSIO2_CCE1, selection, /*staggered_start=*/false, NocId::NOC0);

        EXPECT_EQ(writes_, (std::vector<Write>{{HSIO2_CCE1_CTRL + PF_CTRL_RESET, harts}})) << selection;

        writes_.clear();
        set_pf_ctrl_reset(HSIO2_CCE1_CTRL, ALL_HARTS | UNCORE);

        reset_.assert_risc_reset(HSIO2_CCE1, selection, NocId::NOC0);

        EXPECT_EQ(writes_, (std::vector<Write>{{HSIO2_CCE1_CTRL + PF_CTRL_RESET, (ALL_HARTS | UNCORE) & ~harts}}))
            << selection;
    }
}

TEST_F(GrendelImplementation, HartAssertClearsOnlyTheSelectedHartBits) {
    set_pf_ctrl_reset(MIMIR1_CCE0_CTRL, ALL_HARTS | UNCORE);

    reset_.assert_risc_reset(MIMIR1_CCE0, RiscType::DM3, NocId::NOC0);

    EXPECT_EQ(writes_, (std::vector<Write>{{MIMIR1_CCE0_CTRL + PF_CTRL_RESET, (ALL_HARTS | UNCORE) & ~hart(3)}}));
}

TEST_F(GrendelImplementation, HartResetOnAMimirCceLeavesTheUncore) {
    reset_.deassert_risc_reset(MIMIR1_CCE0, RiscType::ALL_NEO_DMS, /*staggered_start=*/false, NocId::NOC0);
    set_pf_ctrl_reset(MIMIR1_CCE1_CTRL, ALL_HARTS | UNCORE);
    reset_.assert_risc_reset(MIMIR1_CCE1, RiscType::ALL_NEO_DMS, NocId::NOC0);

    EXPECT_EQ(
        writes_,
        (std::vector<Write>{
            {MIMIR1_CCE0_CTRL + PF_CTRL_RESET, ALL_HARTS},
            {MIMIR1_CCE1_CTRL + PF_CTRL_RESET, UNCORE},
        }));
}

TEST_F(GrendelImplementation, AssertAllOnAMimirCceHoldsTheHartsThenTheUncore) {
    set_pf_ctrl_reset(MIMIR1_CCE0_CTRL, ALL_HARTS | UNCORE);

    reset_.assert_risc_reset(MIMIR1_CCE0, RiscType::ALL, NocId::NOC0);

    EXPECT_EQ(
        writes_,
        (std::vector<Write>{
            {MIMIR1_CCE0_CTRL + PF_CTRL_RESET, UNCORE},
            {MIMIR1_CCE0_CTRL + PF_CTRL_RESET, 0},
        }));
}

TEST_F(GrendelImplementation, AssertAllOnAKeraunosCceLeavesTheUncore) {
    set_pf_ctrl_reset(HSIO2_CCE1_CTRL, ALL_HARTS | UNCORE);

    reset_.assert_risc_reset(HSIO2_CCE1, RiscType::ALL, NocId::NOC0);

    EXPECT_EQ(writes_, (std::vector<Write>{{HSIO2_CCE1_CTRL + PF_CTRL_RESET, UNCORE}}));
}

TEST_F(GrendelImplementation, DeassertAllOnAMimirCceReleasesTheUncoreWritesTheRemapThenReleasesTheHarts) {
    reset_.deassert_risc_reset(MIMIR1_CCE0, RiscType::ALL, /*staggered_start=*/false, NocId::NOC0);

    EXPECT_EQ(
        writes_,
        concat({
            {{MIMIR1_CCE0_CTRL + PF_CTRL_RESET, UNCORE}},
            mimir1_remap(MIMIR1_CCE0_CTRL),
            {{MIMIR1_CCE0_CTRL + PF_CTRL_RESET, UNCORE | ALL_HARTS}},
        }));
}

TEST_F(GrendelImplementation, DeassertAllOnAKeraunosCceReleasesTheHartsOnly) {
    set_pf_ctrl_reset(HSIO2_CCE1_CTRL, UNCORE);

    reset_.deassert_risc_reset(HSIO2_CCE1, RiscType::ALL, /*staggered_start=*/false, NocId::NOC0);

    EXPECT_EQ(writes_, (std::vector<Write>{{HSIO2_CCE1_CTRL + PF_CTRL_RESET, UNCORE | ALL_HARTS}}));
}

TEST_F(GrendelImplementation, UncoreReleaseKeepsTheHartsHeldAndWritesTheRemap) {
    for (const RiscType uncore : {RiscType::NEO_DM_UNCORE, RiscType::ALL_NEO_DMS_UNCORE}) {
        registers_.clear();
        writes_.clear();

        reset_.deassert_risc_reset(MIMIR1_CCE0, uncore, /*staggered_start=*/false, NocId::NOC0);

        EXPECT_EQ(writes_, concat({{{MIMIR1_CCE0_CTRL + PF_CTRL_RESET, UNCORE}}, mimir1_remap(MIMIR1_CCE0_CTRL)}))
            << uncore;
    }
}

TEST_F(GrendelImplementation, UncoreReleaseOnAReleasedUncoreKeepsItReleasedAndWritesTheRemap) {
    set_pf_ctrl_reset(MIMIR1_CCE0_CTRL, UNCORE | hart(2));

    reset_.deassert_risc_reset(MIMIR1_CCE0, RiscType::NEO_DM_UNCORE, /*staggered_start=*/false, NocId::NOC0);

    EXPECT_EQ(
        writes_, concat({{{MIMIR1_CCE0_CTRL + PF_CTRL_RESET, UNCORE | hart(2)}}, mimir1_remap(MIMIR1_CCE0_CTRL)}));
}

TEST_F(GrendelImplementation, RemapEntriesFollowTheMimirInstance) {
    reset_.deassert_risc_reset(MIMIR0_CCE0, RiscType::NEO_DM_UNCORE, /*staggered_start=*/false, NocId::NOC0);
    reset_.deassert_risc_reset(MIMIR1_CCE1, RiscType::NEO_DM_UNCORE, /*staggered_start=*/false, NocId::NOC0);

    EXPECT_EQ(
        writes_,
        concat({
            {{MIMIR0_CCE0_CTRL + PF_CTRL_RESET, UNCORE}},
            mimir0_remap(MIMIR0_CCE0_CTRL),
            {{MIMIR1_CCE1_CTRL + PF_CTRL_RESET, UNCORE}},
            mimir1_remap(MIMIR1_CCE1_CTRL),
        }));
}

TEST_F(GrendelImplementation, UncoreOnlyAssertOnAMimirCceClearsTheUncore) {
    set_pf_ctrl_reset(MIMIR1_CCE0_CTRL, ALL_HARTS | UNCORE);

    reset_.assert_risc_reset(MIMIR1_CCE0, RiscType::NEO_DM_UNCORE, NocId::NOC0);

    EXPECT_EQ(writes_, (std::vector<Write>{{MIMIR1_CCE0_CTRL + PF_CTRL_RESET, ALL_HARTS}}));
}

TEST_F(GrendelImplementation, UncoreOnlyOnAKeraunosCceDoesNothing) {
    reset_.deassert_risc_reset(HSIO2_CCE1, RiscType::NEO_DM_UNCORE, /*staggered_start=*/false, NocId::NOC0);
    reset_.assert_risc_reset(HSIO2_CCE1, RiscType::NEO_DM_UNCORE, NocId::NOC0);
    reset_.deassert_risc_reset(HSIO2_CCE1, RiscType::ALL_NEO_DMS_UNCORE, /*staggered_start=*/false, NocId::NOC0);
    reset_.assert_risc_reset(HSIO2_CCE1, RiscType::ALL_NEO_DMS_UNCORE, NocId::NOC0);

    EXPECT_TRUE(reads_.empty());
    EXPECT_TRUE(writes_.empty());
}

TEST_F(GrendelImplementation, MixedDeassertOnAMimirCceReleasesTheUncoreWritesTheRemapThenReleasesTheHarts) {
    reset_.deassert_risc_reset(
        MIMIR1_CCE0, RiscType::DM0 | RiscType::DM7 | RiscType::NEO_DM_UNCORE, /*staggered_start=*/false, NocId::NOC0);

    EXPECT_EQ(
        writes_,
        concat({
            {{MIMIR1_CCE0_CTRL + PF_CTRL_RESET, UNCORE}},
            mimir1_remap(MIMIR1_CCE0_CTRL),
            {{MIMIR1_CCE0_CTRL + PF_CTRL_RESET, UNCORE | hart(0) | hart(7)}},
        }));
}

TEST_F(GrendelImplementation, MixedAssertOnAMimirCceHoldsTheHartsThenTheUncore) {
    set_pf_ctrl_reset(MIMIR1_CCE0_CTRL, ALL_HARTS | UNCORE);

    reset_.assert_risc_reset(MIMIR1_CCE0, RiscType::DM0 | RiscType::ALL_NEO_DMS_UNCORE, NocId::NOC0);

    EXPECT_EQ(
        writes_,
        (std::vector<Write>{
            {MIMIR1_CCE0_CTRL + PF_CTRL_RESET, (ALL_HARTS | UNCORE) & ~hart(0)},
            {MIMIR1_CCE0_CTRL + PF_CTRL_RESET, ALL_HARTS & ~hart(0)},
        }));
}

TEST_F(GrendelImplementation, MixedSelectionOnAKeraunosCceMovesOnlyTheHarts) {
    set_pf_ctrl_reset(HSIO2_CCE1_CTRL, UNCORE);

    reset_.deassert_risc_reset(
        HSIO2_CCE1, RiscType::DM0 | RiscType::NEO_DM_UNCORE, /*staggered_start=*/false, NocId::NOC0);
    reset_.assert_risc_reset(HSIO2_CCE1, RiscType::DM0 | RiscType::NEO_DM_UNCORE, NocId::NOC0);

    EXPECT_EQ(
        writes_,
        (std::vector<Write>{
            {HSIO2_CCE1_CTRL + PF_CTRL_RESET, UNCORE | hart(0)},
            {HSIO2_CCE1_CTRL + PF_CTRL_RESET, UNCORE},
        }));
}

TEST_F(GrendelImplementation, SelectionWithNoCceBitDoesNothing) {
    for (const tt_xy_pair core : {MIMIR1_CCE0, HSIO2_CCE1}) {
        for (const RiscType selection : {RiscType::NONE, RiscType::TRISC0, RiscType::ALL_NEO_TRISCS}) {
            reset_.assert_risc_reset(core, selection, NocId::NOC0);
            reset_.deassert_risc_reset(core, selection, /*staggered_start=*/false, NocId::NOC0);
        }
    }

    EXPECT_TRUE(reads_.empty());
    EXPECT_TRUE(writes_.empty());
}

TEST_F(GrendelImplementation, StaggeredStartIsIgnored) {
    reset_.deassert_risc_reset(MIMIR1_CCE0, RiscType::ALL, /*staggered_start=*/true, NocId::NOC0);

    EXPECT_EQ(
        writes_,
        concat({
            {{MIMIR1_CCE0_CTRL + PF_CTRL_RESET, UNCORE}},
            mimir1_remap(MIMIR1_CCE0_CTRL),
            {{MIMIR1_CCE0_CTRL + PF_CTRL_RESET, UNCORE | ALL_HARTS}},
        }));
}

TEST_F(GrendelImplementation, ResetStateReportsHeldHartsAndTheMimirUncore) {
    set_pf_ctrl_reset(MIMIR1_CCE0_CTRL, ALL_HARTS & ~hart(0) & ~hart(6));
    set_pf_ctrl_reset(HSIO2_CCE1_CTRL, ALL_HARTS & ~hart(0) & ~hart(6));

    EXPECT_EQ(
        reset_.get_risc_reset_state(MIMIR1_CCE0, NocId::NOC0),
        std::optional<RiscType>(RiscType::DM0 | RiscType::DM6 | RiscType::NEO_DM_UNCORE));
    EXPECT_EQ(
        reset_.get_risc_reset_state(HSIO2_CCE1, NocId::NOC0), std::optional<RiscType>(RiscType::DM0 | RiscType::DM6));
    EXPECT_TRUE(writes_.empty());
}

TEST_F(GrendelImplementation, ACoreThatIsNotACceIsRefused) {
    try {
        reset_.deassert_risc_reset(MIMIR0_SMC, RiscType::ALL, /*staggered_start=*/false, NocId::NOC0);
        FAIL() << "a reset of an SMC core did not throw";
    } catch (const std::runtime_error& error) {
        EXPECT_NE(std::string(error.what()).find(MIMIR0_SMC.str()), std::string::npos) << error.what();
    }
    EXPECT_THROW(reset_.assert_risc_reset(MIMIR0_SMC, RiscType::ALL, NocId::NOC0), std::runtime_error);
    EXPECT_THROW(reset_.get_risc_reset_state(MIMIR0_SMC, NocId::NOC0), std::runtime_error);
    EXPECT_TRUE(writes_.empty());
}

TEST_F(GrendelImplementation, CceRiscResetRefusesNullComponents) {
    const SocArchDescriptor descriptor(test_utils::get_soc_desc_path("mmk.yaml"));
    const att::EndpointResolver resolver(att::GRENDEL_CHIPLET_LOCAL_MAP);
    NiceMock<MockDeviceProtocol> protocol;
    const att::MapData* spa = &att::GRENDEL_CHIPLET_SPA_MAP;

    EXPECT_THROW((void)CceRiscReset(nullptr, &resolver, spa, &descriptor), std::runtime_error);
    EXPECT_THROW((void)CceRiscReset(&protocol, nullptr, spa, &descriptor), std::runtime_error);
    EXPECT_THROW((void)CceRiscReset(&protocol, &resolver, nullptr, &descriptor), std::runtime_error);
    EXPECT_THROW((void)CceRiscReset(&protocol, &resolver, spa, nullptr), std::runtime_error);
}

TEST_F(GrendelImplementation, PackageRiscResetSendsCcesToTheCceReset) {
    const SocArchDescriptor descriptor(test_utils::get_soc_desc_path("mmk.yaml"));
    auto cce_reset = std::make_unique<MockRiscReset>();
    MockRiscReset* cce = cce_reset.get();
    MockRiscReset tile;
    EXPECT_CALL(tile, assert_risc_reset(_, _, _)).Times(0);
    EXPECT_CALL(tile, deassert_risc_reset(_, _, _, _)).Times(0);
    EXPECT_CALL(tile, get_risc_reset_state(_, _)).Times(0);
    {
        ::testing::InSequence in_order;
        EXPECT_CALL(*cce, assert_risc_reset(MIMIR1_CCE0, RiscType::ALL_NEO_DMS, NocId::NOC0));
        EXPECT_CALL(*cce, deassert_risc_reset(MIMIR1_CCE0, RiscType::NEO_DM_UNCORE, true, NocId::NOC0));
        EXPECT_CALL(*cce, deassert_risc_reset(HSIO2_CCE1, RiscType::ALL_NEO_DMS, false, NocId::NOC0));
        EXPECT_CALL(*cce, get_risc_reset_state(HSIO2_CCE1, NocId::NOC0)).WillOnce(Return(RiscType::DM1));
    }
    PackageRiscReset reset(&descriptor, std::move(cce_reset), &tile);

    reset.assert_risc_reset(MIMIR1_CCE0, RiscType::ALL_NEO_DMS, NocId::NOC0);
    reset.deassert_risc_reset(MIMIR1_CCE0, RiscType::NEO_DM_UNCORE, /*staggered_start=*/true, NocId::NOC0);
    reset.deassert_risc_reset(HSIO2_CCE1, RiscType::ALL_NEO_DMS, /*staggered_start=*/false, NocId::NOC0);
    EXPECT_EQ(reset.get_risc_reset_state(HSIO2_CCE1, NocId::NOC0), std::optional<RiscType>(RiscType::DM1));
}

TEST_F(GrendelImplementation, PackageRiscResetSendsOtherCoresToTheTileReset) {
    const SocArchDescriptor descriptor(test_utils::get_soc_desc_path("mmk.yaml"));
    auto cce_reset = std::make_unique<MockRiscReset>();
    MockRiscReset* cce = cce_reset.get();
    EXPECT_CALL(*cce, assert_risc_reset(_, _, _)).Times(0);
    EXPECT_CALL(*cce, deassert_risc_reset(_, _, _, _)).Times(0);
    MockRiscReset tile;
    EXPECT_CALL(tile, assert_risc_reset(MIMIR0_SMC, RiscType::ALL, NocId::NOC0));
    EXPECT_CALL(tile, deassert_risc_reset(MIMIR0_SMC, RiscType::ALL, false, NocId::NOC0));
    PackageRiscReset reset(&descriptor, std::move(cce_reset), &tile);

    reset.assert_risc_reset(MIMIR0_SMC, RiscType::ALL, NocId::NOC0);
    reset.deassert_risc_reset(MIMIR0_SMC, RiscType::ALL, /*staggered_start=*/false, NocId::NOC0);
}

TEST_F(GrendelImplementation, PackageRiscResetWithoutTileResetRefusesOtherCores) {
    const SocArchDescriptor descriptor(test_utils::get_soc_desc_path("mmk.yaml"));
    PackageRiscReset reset(&descriptor, std::make_unique<NiceMock<MockRiscReset>>(), nullptr);

    try {
        reset.deassert_risc_reset(MIMIR0_SMC, RiscType::ALL, /*staggered_start=*/false, NocId::NOC0);
        FAIL() << "a reset of an SMC core did not throw";
    } catch (const std::runtime_error& error) {
        EXPECT_NE(std::string(error.what()).find(MIMIR0_SMC.str()), std::string::npos) << error.what();
    }
    EXPECT_THROW(reset.assert_risc_reset(MIMIR0_SMC, RiscType::ALL, NocId::NOC0), std::runtime_error);
    EXPECT_THROW(reset.get_risc_reset_state(MIMIR0_SMC, NocId::NOC0), std::runtime_error);
}

TEST_F(GrendelImplementation, PackageRiscResetRefusesNullComponents) {
    const SocArchDescriptor descriptor(test_utils::get_soc_desc_path("mmk.yaml"));

    EXPECT_THROW((void)PackageRiscReset(nullptr, std::make_unique<MockRiscReset>(), nullptr), std::runtime_error);
    EXPECT_THROW((void)PackageRiscReset(&descriptor, nullptr, nullptr), std::runtime_error);
}

}  // namespace grendel_flat_address_test
