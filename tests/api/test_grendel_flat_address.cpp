// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

// Grendel chiplet package tests that need no device.
//
// GrendelImplementation: CCE reset over a mock protocol that serves a register file keyed by flat
// address, on the mmk descriptor through the chiplet-local table. Expected addresses and values are
// literals, not computed through the tables, so a wrong table or reset value fails here.
//
// GrendelFlatAddress: ChipletRouter over mock bus transports. A flat address the resolver gives for
// the chiplet-local table reaches the bus of the chiplet it names, at the chiplet-local address.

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

#include "coordinates/att/grendel_packages.hpp"
#include "tests/test_utils/bus_transport_mocks.hpp"
#include "tests/test_utils/fetch_local_files.hpp"
#include "tests/test_utils/protocol_mocks.hpp"
#include "tt-umd/coordinates/att/att_resolver.hpp"
#include "tt-umd/coordinates/att/configs/grendel_chiplet_att_map.hpp"
#include "tt-umd/soc_arch_descriptor.hpp"
#include "tt-umd/types/core_coordinates.hpp"
#include "tt-umd/types/risc_type.hpp"
#include "tt_device/protocol/chiplet_router.hpp"
#include "tt_device/reset/cce_risc_reset.hpp"
#include "tt_device/reset/package_risc_reset.hpp"

using namespace tt::umd;
using namespace tt::umd::test_utils;
using ::testing::_;
using ::testing::NiceMock;
using ::testing::Return;
using tt::CoreType;

// Named, not anonymous: a unity build merges the anonymous namespaces of a batch, and a TEST_F
// fixture in one is rejected by GCC.
namespace grendel_flat_address_test {

// mmk handles.
constexpr tt_xy_pair DRAM_CHIPLET0_CCE0{0, 0};
constexpr tt_xy_pair DRAM_CHIPLET1_CCE0{2, 0};
constexpr tt_xy_pair DRAM_CHIPLET1_CCE1{3, 0};
constexpr tt_xy_pair HSIO2_CCE1{5, 2};
constexpr tt_xy_pair DRAM_CHIPLET0_SMC{0, 1};

constexpr uint64_t DRAM_CHIPLET0_CCE0_CTRL = 0x0200'0000;
constexpr uint64_t DRAM_CHIPLET1_CCE0_CTRL = 0x0A00'0000;
constexpr uint64_t DRAM_CHIPLET1_CCE1_CTRL = 0x0B00'0000;
constexpr uint64_t HSIO2_CCE1_CTRL = 0x2900'0000;

constexpr uint64_t PF_CTRL_RESET = 0x20'0000;
constexpr uint64_t UNCORE = 0x001;
constexpr uint64_t ALL_HARTS = 0x1FE;

constexpr uint64_t hart(uint32_t n) { return uint64_t{1} << (1 + n); }

using Write = std::pair<uint64_t, uint64_t>;  // (flat address, value)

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
        reset_(&protocol_, &resolver_, &descriptor_) {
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

// The RiscType-to-hart table, through deassert and assert, on an ethernet chiplet CCE so the uncore never adds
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
    set_pf_ctrl_reset(DRAM_CHIPLET1_CCE0_CTRL, ALL_HARTS | UNCORE);

    reset_.assert_risc_reset(DRAM_CHIPLET1_CCE0, RiscType::DM3, NocId::NOC0);

    EXPECT_EQ(
        writes_, (std::vector<Write>{{DRAM_CHIPLET1_CCE0_CTRL + PF_CTRL_RESET, (ALL_HARTS | UNCORE) & ~hart(3)}}));
}

TEST_F(GrendelImplementation, HartResetOnADramChipletCceLeavesTheUncore) {
    reset_.deassert_risc_reset(DRAM_CHIPLET1_CCE0, RiscType::ALL_NEO_DMS, /*staggered_start=*/false, NocId::NOC0);
    set_pf_ctrl_reset(DRAM_CHIPLET1_CCE1_CTRL, ALL_HARTS | UNCORE);
    reset_.assert_risc_reset(DRAM_CHIPLET1_CCE1, RiscType::ALL_NEO_DMS, NocId::NOC0);

    EXPECT_EQ(
        writes_,
        (std::vector<Write>{
            {DRAM_CHIPLET1_CCE0_CTRL + PF_CTRL_RESET, ALL_HARTS},
            {DRAM_CHIPLET1_CCE1_CTRL + PF_CTRL_RESET, UNCORE},
        }));
}

TEST_F(GrendelImplementation, AssertAllOnADramChipletCceHoldsTheHartsThenTheUncore) {
    set_pf_ctrl_reset(DRAM_CHIPLET1_CCE0_CTRL, ALL_HARTS | UNCORE);

    reset_.assert_risc_reset(DRAM_CHIPLET1_CCE0, RiscType::ALL, NocId::NOC0);

    EXPECT_EQ(
        writes_,
        (std::vector<Write>{
            {DRAM_CHIPLET1_CCE0_CTRL + PF_CTRL_RESET, UNCORE},
            {DRAM_CHIPLET1_CCE0_CTRL + PF_CTRL_RESET, 0},
        }));
}

TEST_F(GrendelImplementation, AssertAllOnAnEthernetChipletCceLeavesTheUncore) {
    set_pf_ctrl_reset(HSIO2_CCE1_CTRL, ALL_HARTS | UNCORE);

    reset_.assert_risc_reset(HSIO2_CCE1, RiscType::ALL, NocId::NOC0);

    EXPECT_EQ(writes_, (std::vector<Write>{{HSIO2_CCE1_CTRL + PF_CTRL_RESET, UNCORE}}));
}

TEST_F(GrendelImplementation, DeassertAllOnADramChipletCceReleasesTheUncoreThenTheHarts) {
    reset_.deassert_risc_reset(DRAM_CHIPLET1_CCE0, RiscType::ALL, /*staggered_start=*/false, NocId::NOC0);

    EXPECT_EQ(
        writes_,
        (std::vector<Write>{
            {DRAM_CHIPLET1_CCE0_CTRL + PF_CTRL_RESET, UNCORE},
            {DRAM_CHIPLET1_CCE0_CTRL + PF_CTRL_RESET, UNCORE | ALL_HARTS},
        }));
}

TEST_F(GrendelImplementation, DeassertAllOnAnEthernetChipletCceReleasesTheHartsOnly) {
    set_pf_ctrl_reset(HSIO2_CCE1_CTRL, UNCORE);

    reset_.deassert_risc_reset(HSIO2_CCE1, RiscType::ALL, /*staggered_start=*/false, NocId::NOC0);

    EXPECT_EQ(writes_, (std::vector<Write>{{HSIO2_CCE1_CTRL + PF_CTRL_RESET, UNCORE | ALL_HARTS}}));
}

TEST_F(GrendelImplementation, UncoreReleaseKeepsTheHartsHeld) {
    for (const RiscType uncore : {RiscType::NEO_DM_UNCORE, RiscType::ALL_NEO_DMS_UNCORE}) {
        registers_.clear();
        writes_.clear();

        reset_.deassert_risc_reset(DRAM_CHIPLET1_CCE0, uncore, /*staggered_start=*/false, NocId::NOC0);

        EXPECT_EQ(writes_, (std::vector<Write>{{DRAM_CHIPLET1_CCE0_CTRL + PF_CTRL_RESET, UNCORE}})) << uncore;
    }
}

TEST_F(GrendelImplementation, UncoreReleaseOnAReleasedUncoreKeepsItReleased) {
    set_pf_ctrl_reset(DRAM_CHIPLET1_CCE0_CTRL, UNCORE | hart(2));

    reset_.deassert_risc_reset(DRAM_CHIPLET1_CCE0, RiscType::NEO_DM_UNCORE, /*staggered_start=*/false, NocId::NOC0);

    EXPECT_EQ(writes_, (std::vector<Write>{{DRAM_CHIPLET1_CCE0_CTRL + PF_CTRL_RESET, UNCORE | hart(2)}}));
}

// The DMRISC remap entries, like every register but PF_CTRL_RESET, are bring-up's: on either DRAM chiplet an
// uncore release reads and writes PF_CTRL_RESET once and accesses nothing else.
TEST_F(GrendelImplementation, DramChipletUncoreReleaseIsOnePfCtrlResetReadModifyWrite) {
    for (const auto& [core, ctrl] : std::vector<std::pair<tt_xy_pair, uint64_t>>{
             {DRAM_CHIPLET0_CCE0, DRAM_CHIPLET0_CCE0_CTRL}, {DRAM_CHIPLET1_CCE1, DRAM_CHIPLET1_CCE1_CTRL}}) {
        for (const RiscType uncore : {RiscType::NEO_DM_UNCORE, RiscType::ALL_NEO_DMS_UNCORE}) {
            registers_.clear();
            reads_.clear();
            writes_.clear();
            set_pf_ctrl_reset(ctrl, hart(4));

            reset_.deassert_risc_reset(core, uncore, /*staggered_start=*/false, NocId::NOC0);

            EXPECT_EQ(reads_, std::vector<uint64_t>{ctrl + PF_CTRL_RESET}) << core.str() << " " << uncore;
            EXPECT_EQ(writes_, (std::vector<Write>{{ctrl + PF_CTRL_RESET, hart(4) | UNCORE}}))
                << core.str() << " " << uncore;
        }
    }
}

TEST_F(GrendelImplementation, UncoreOnlyAssertOnADramChipletCceClearsTheUncore) {
    set_pf_ctrl_reset(DRAM_CHIPLET1_CCE0_CTRL, ALL_HARTS | UNCORE);

    reset_.assert_risc_reset(DRAM_CHIPLET1_CCE0, RiscType::NEO_DM_UNCORE, NocId::NOC0);

    EXPECT_EQ(writes_, (std::vector<Write>{{DRAM_CHIPLET1_CCE0_CTRL + PF_CTRL_RESET, ALL_HARTS}}));
}

TEST_F(GrendelImplementation, UncoreOnlyOnAnEthernetChipletCceDoesNothing) {
    reset_.deassert_risc_reset(HSIO2_CCE1, RiscType::NEO_DM_UNCORE, /*staggered_start=*/false, NocId::NOC0);
    reset_.assert_risc_reset(HSIO2_CCE1, RiscType::NEO_DM_UNCORE, NocId::NOC0);
    reset_.deassert_risc_reset(HSIO2_CCE1, RiscType::ALL_NEO_DMS_UNCORE, /*staggered_start=*/false, NocId::NOC0);
    reset_.assert_risc_reset(HSIO2_CCE1, RiscType::ALL_NEO_DMS_UNCORE, NocId::NOC0);

    EXPECT_TRUE(reads_.empty());
    EXPECT_TRUE(writes_.empty());
}

TEST_F(GrendelImplementation, MixedDeassertOnADramChipletCceReleasesTheUncoreThenTheHarts) {
    reset_.deassert_risc_reset(
        DRAM_CHIPLET1_CCE0,
        RiscType::DM0 | RiscType::DM7 | RiscType::NEO_DM_UNCORE,
        /*staggered_start=*/false,
        NocId::NOC0);

    EXPECT_EQ(
        writes_,
        (std::vector<Write>{
            {DRAM_CHIPLET1_CCE0_CTRL + PF_CTRL_RESET, UNCORE},
            {DRAM_CHIPLET1_CCE0_CTRL + PF_CTRL_RESET, UNCORE | hart(0) | hart(7)},
        }));
}

TEST_F(GrendelImplementation, MixedAssertOnADramChipletCceHoldsTheHartsThenTheUncore) {
    set_pf_ctrl_reset(DRAM_CHIPLET1_CCE0_CTRL, ALL_HARTS | UNCORE);

    reset_.assert_risc_reset(DRAM_CHIPLET1_CCE0, RiscType::DM0 | RiscType::ALL_NEO_DMS_UNCORE, NocId::NOC0);

    EXPECT_EQ(
        writes_,
        (std::vector<Write>{
            {DRAM_CHIPLET1_CCE0_CTRL + PF_CTRL_RESET, (ALL_HARTS | UNCORE) & ~hart(0)},
            {DRAM_CHIPLET1_CCE0_CTRL + PF_CTRL_RESET, ALL_HARTS & ~hart(0)},
        }));
}

TEST_F(GrendelImplementation, MixedSelectionOnAnEthernetChipletCceMovesOnlyTheHarts) {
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
    for (const tt_xy_pair core : {DRAM_CHIPLET1_CCE0, HSIO2_CCE1}) {
        for (const RiscType selection : {RiscType::NONE, RiscType::TRISC0, RiscType::ALL_NEO_TRISCS}) {
            reset_.assert_risc_reset(core, selection, NocId::NOC0);
            reset_.deassert_risc_reset(core, selection, /*staggered_start=*/false, NocId::NOC0);
        }
    }

    EXPECT_TRUE(reads_.empty());
    EXPECT_TRUE(writes_.empty());
}

TEST_F(GrendelImplementation, StaggeredStartIsIgnored) {
    reset_.deassert_risc_reset(DRAM_CHIPLET1_CCE0, RiscType::ALL, /*staggered_start=*/true, NocId::NOC0);

    EXPECT_EQ(
        writes_,
        (std::vector<Write>{
            {DRAM_CHIPLET1_CCE0_CTRL + PF_CTRL_RESET, UNCORE},
            {DRAM_CHIPLET1_CCE0_CTRL + PF_CTRL_RESET, UNCORE | ALL_HARTS},
        }));
}

TEST_F(GrendelImplementation, ResetStateReportsHeldHartsAndTheDramChipletUncore) {
    set_pf_ctrl_reset(DRAM_CHIPLET1_CCE0_CTRL, ALL_HARTS & ~hart(0) & ~hart(6));
    set_pf_ctrl_reset(HSIO2_CCE1_CTRL, ALL_HARTS & ~hart(0) & ~hart(6));

    EXPECT_EQ(
        reset_.get_risc_reset_state(DRAM_CHIPLET1_CCE0, NocId::NOC0),
        std::optional<RiscType>(RiscType::DM0 | RiscType::DM6 | RiscType::NEO_DM_UNCORE));
    EXPECT_EQ(
        reset_.get_risc_reset_state(HSIO2_CCE1, NocId::NOC0), std::optional<RiscType>(RiscType::DM0 | RiscType::DM6));
    EXPECT_TRUE(writes_.empty());
}

TEST_F(GrendelImplementation, ACoreThatIsNotACceIsRefused) {
    try {
        reset_.deassert_risc_reset(DRAM_CHIPLET0_SMC, RiscType::ALL, /*staggered_start=*/false, NocId::NOC0);
        FAIL() << "a reset of an SMC core did not throw";
    } catch (const std::runtime_error& error) {
        EXPECT_NE(std::string(error.what()).find(DRAM_CHIPLET0_SMC.str()), std::string::npos) << error.what();
    }
    EXPECT_THROW(reset_.assert_risc_reset(DRAM_CHIPLET0_SMC, RiscType::ALL, NocId::NOC0), std::runtime_error);
    EXPECT_THROW(reset_.get_risc_reset_state(DRAM_CHIPLET0_SMC, NocId::NOC0), std::runtime_error);
    EXPECT_TRUE(writes_.empty());
}

TEST_F(GrendelImplementation, CceRiscResetRefusesNullComponents) {
    const SocArchDescriptor descriptor(test_utils::get_soc_desc_path("mmk.yaml"));
    const att::EndpointResolver resolver(att::GRENDEL_CHIPLET_LOCAL_MAP);
    NiceMock<MockDeviceProtocol> protocol;

    EXPECT_THROW((void)CceRiscReset(nullptr, &resolver, &descriptor), std::runtime_error);
    EXPECT_THROW((void)CceRiscReset(&protocol, nullptr, &descriptor), std::runtime_error);
    EXPECT_THROW((void)CceRiscReset(&protocol, &resolver, nullptr), std::runtime_error);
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
        EXPECT_CALL(*cce, assert_risc_reset(DRAM_CHIPLET1_CCE0, RiscType::ALL_NEO_DMS, NocId::NOC0));
        EXPECT_CALL(*cce, deassert_risc_reset(DRAM_CHIPLET1_CCE0, RiscType::NEO_DM_UNCORE, true, NocId::NOC0));
        EXPECT_CALL(*cce, deassert_risc_reset(HSIO2_CCE1, RiscType::ALL_NEO_DMS, false, NocId::NOC0));
        EXPECT_CALL(*cce, get_risc_reset_state(HSIO2_CCE1, NocId::NOC0)).WillOnce(Return(RiscType::DM1));
    }
    PackageRiscReset reset(&descriptor, std::move(cce_reset), &tile);

    reset.assert_risc_reset(DRAM_CHIPLET1_CCE0, RiscType::ALL_NEO_DMS, NocId::NOC0);
    reset.deassert_risc_reset(DRAM_CHIPLET1_CCE0, RiscType::NEO_DM_UNCORE, /*staggered_start=*/true, NocId::NOC0);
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
    EXPECT_CALL(tile, assert_risc_reset(DRAM_CHIPLET0_SMC, RiscType::ALL, NocId::NOC0));
    EXPECT_CALL(tile, deassert_risc_reset(DRAM_CHIPLET0_SMC, RiscType::ALL, false, NocId::NOC0));
    PackageRiscReset reset(&descriptor, std::move(cce_reset), &tile);

    reset.assert_risc_reset(DRAM_CHIPLET0_SMC, RiscType::ALL, NocId::NOC0);
    reset.deassert_risc_reset(DRAM_CHIPLET0_SMC, RiscType::ALL, /*staggered_start=*/false, NocId::NOC0);
}

TEST_F(GrendelImplementation, PackageRiscResetWithoutTileResetRefusesOtherCores) {
    const SocArchDescriptor descriptor(test_utils::get_soc_desc_path("mmk.yaml"));
    PackageRiscReset reset(&descriptor, std::make_unique<NiceMock<MockRiscReset>>(), nullptr);

    try {
        reset.deassert_risc_reset(DRAM_CHIPLET0_SMC, RiscType::ALL, /*staggered_start=*/false, NocId::NOC0);
        FAIL() << "a reset of an SMC core did not throw";
    } catch (const std::runtime_error& error) {
        EXPECT_NE(std::string(error.what()).find(DRAM_CHIPLET0_SMC.str()), std::string::npos) << error.what();
    }
    EXPECT_THROW(reset.assert_risc_reset(DRAM_CHIPLET0_SMC, RiscType::ALL, NocId::NOC0), std::runtime_error);
    EXPECT_THROW(reset.get_risc_reset_state(DRAM_CHIPLET0_SMC, NocId::NOC0), std::runtime_error);
}

TEST_F(GrendelImplementation, PackageRiscResetRefusesNullComponents) {
    const SocArchDescriptor descriptor(test_utils::get_soc_desc_path("mmk.yaml"));

    EXPECT_THROW((void)PackageRiscReset(nullptr, std::make_unique<MockRiscReset>(), nullptr), std::runtime_error);
    EXPECT_THROW((void)PackageRiscReset(&descriptor, nullptr, nullptr), std::runtime_error);
}

// A ChipletRouter of one package over memory buses, with the chiplet-local resolver that produces
// the flat addresses it routes.
struct RoutedPackage {
    explicit RoutedPackage(const std::string& package_name) :
        package(att::find_package_maps(package_name)),
        resolver(att::GRENDEL_CHIPLET_LOCAL_MAP),
        router(make_memory_buses(package.buses.size(), buses), package) {}

    // The message of the error a 4-byte write at `flat` raises, or an empty string when it raises none.
    std::string write_error(uint64_t flat, size_t size = sizeof(uint32_t)) {
        const std::vector<uint8_t> data(size, 0xA5);
        try {
            router.write(flat, data.data(), size);
        } catch (const std::runtime_error& error) {
            return error.what();
        }
        return "";
    }

    bool untouched() const {
        for (const MemoryBusTransport* bus : buses) {
            if (!bus->transfers.empty()) {
                return false;
            }
        }
        return true;
    }

    const att::PackageMaps& package;
    att::EndpointResolver resolver;
    std::vector<MemoryBusTransport*> buses;
    ChipletRouter router;
};

void expect_message_contains(const std::string& message, const std::string& part) {
    EXPECT_NE(message.find(part), std::string::npos) << "expected '" << part << "' in: " << message;
}

constexpr uint64_t DRAM_CCE_L1_RANGE = 0x20'0000'0000;
constexpr uint64_t CCE_CTRL_RANGE = 0x21'0000'0000;

TEST(GrendelFlatAddress, ChipletLocalTranslatesToChipletAxi) {
    RoutedPackage mimir_2x("mimir_2x");
    MemoryBusTransport& dram_chiplet0 = *mimir_2x.buses[0];
    MemoryBusTransport& dram_chiplet1 = *mimir_2x.buses[1];

    // SRAM of DRAM chiplet 1 CCE 0: the flat slot is past DRAM chiplet 0's two; the bus address is CCE 0's SRAM.
    const uint64_t sram = mimir_2x.resolver.resolve({2, 0}, CoreType::DRAM, DRAM_CCE_L1_RANGE + 0x1000, 4);
    ASSERT_EQ(sram, 0x4080'1000);
    const uint32_t sram_value = 0xA1B2C3D4;
    mimir_2x.router.write(sram, &sram_value, sizeof(sram_value));
    EXPECT_EQ(dram_chiplet1.word(0x4000'1000), sram_value);
    EXPECT_EQ(dram_chiplet1.transfers, (std::vector<BusTransfer>{{true, 0x4000'1000, 4}}));
    EXPECT_TRUE(dram_chiplet0.transfers.empty());

    uint32_t read_back = 0;
    mimir_2x.router.read(sram, &read_back, sizeof(read_back));
    EXPECT_EQ(read_back, sram_value);
    EXPECT_EQ(dram_chiplet1.transfers.back(), (BusTransfer{false, 0x4000'1000, 4}));

    // SRAM of DRAM chiplet 1 CCE 1 follows CCE 0's on the same bus.
    const uint64_t cce1_sram = mimir_2x.resolver.resolve({3, 0}, CoreType::DRAM, DRAM_CCE_L1_RANGE + 0x800, 4);
    ASSERT_EQ(cce1_sram, 0x40C0'0800);
    mimir_2x.router.write(cce1_sram, &sram_value, sizeof(sram_value));
    EXPECT_EQ(dram_chiplet1.word(0x4040'0800), sram_value);

    // GDDR through the second DRAM handle of DRAM chiplet 1, 4 GiB into its slot.
    const uint64_t gddr = mimir_2x.resolver.resolve({3, 0}, CoreType::DRAM, 0x1'0000'0020, 4);
    ASSERT_EQ(gddr, 0xF'0000'0020);
    const uint32_t gddr_value = 0x11223344;
    mimir_2x.router.write(gddr, &gddr_value, sizeof(gddr_value));
    EXPECT_EQ(dram_chiplet1.word(0x9'0000'0020), gddr_value);

    // The config aperture of each DRAM chiplet through its SMC handle, and a CCE control view inside it.
    const uint64_t smc0 = mimir_2x.resolver.resolve({0, 1}, CoreType::ARC, 0x6'0000, 4);
    const uint64_t smc1 = mimir_2x.resolver.resolve({1, 1}, CoreType::ARC, 0x6'0000, 4);
    ASSERT_EQ(smc0, 0x6'0000);
    ASSERT_EQ(smc1, 0x806'0000);
    const uint32_t smc0_value = 0x51AC0000;
    const uint32_t smc1_value = 0x51AC0001;
    mimir_2x.router.write(smc0, &smc0_value, sizeof(smc0_value));
    mimir_2x.router.write(smc1, &smc1_value, sizeof(smc1_value));
    EXPECT_EQ(dram_chiplet0.word(0x6'0000), smc0_value);
    EXPECT_EQ(dram_chiplet1.word(0x6'0000), smc1_value);

    const uint64_t control = mimir_2x.resolver.resolve({3, 0}, CoreType::DRAM, CCE_CTRL_RANGE + PF_CTRL_RESET, 8);
    ASSERT_EQ(control, 0x0B20'0000);
    const uint64_t control_value = 0x1FF;
    mimir_2x.router.write(control, &control_value, sizeof(control_value));
    EXPECT_EQ(dram_chiplet1.dword(0x0320'0000), control_value);
    EXPECT_EQ(dram_chiplet1.transfers.back(), (BusTransfer{true, 0x0320'0000, 8}));

    // DRAM chiplet 0's bus received its SMC write and nothing else.
    EXPECT_EQ(dram_chiplet0.transfers, (std::vector<BusTransfer>{{true, 0x6'0000, 4}}));
}

TEST(GrendelFlatAddress, EtherChipletSramAndControlUseTheEthernetChipletBus) {
    RoutedPackage mmk("mmk");
    MemoryBusTransport& dram_chiplet0 = *mmk.buses[0];
    MemoryBusTransport& dram_chiplet1 = *mmk.buses[1];
    MemoryBusTransport& ethernet_chiplet = *mmk.buses[2];

    // An ethernet chiplet flat address is its chiplet-local address.
    const uint64_t sram = mmk.resolver.resolve({4, 0}, CoreType::ETH, 0x800, 4);
    ASSERT_EQ(sram, 0x2280'0800);
    const uint32_t sram_value = 0xA1B2C3D4;
    mmk.router.write(sram, &sram_value, sizeof(sram_value));
    EXPECT_EQ(ethernet_chiplet.word(0x2280'0800), sram_value);

    const uint64_t control = mmk.resolver.resolve({4, 0}, CoreType::ETH, CCE_CTRL_RANGE + PF_CTRL_RESET, 8);
    ASSERT_EQ(control, 0x2020'0000);
    const uint64_t control_value = 0x1;
    mmk.router.write(control, &control_value, sizeof(control_value));
    EXPECT_EQ(ethernet_chiplet.dword(0x2020'0000), control_value);

    // CCE1 of the tile, (5, 0): its SRAM and control view follow CCE0's, on the same bus.
    const uint64_t cce1_sram = mmk.resolver.resolve({5, 0}, CoreType::ETH, 0x800, 4);
    ASSERT_EQ(cce1_sram, 0x22C0'0800);
    mmk.router.write(cce1_sram, &sram_value, sizeof(sram_value));
    EXPECT_EQ(ethernet_chiplet.word(0x22C0'0800), sram_value);
    const uint64_t cce1_control = mmk.resolver.resolve({5, 0}, CoreType::ETH, CCE_CTRL_RANGE + PF_CTRL_RESET, 8);
    ASSERT_EQ(cce1_control, 0x2120'0000);
    mmk.router.write(cce1_control, &control_value, sizeof(control_value));
    EXPECT_EQ(ethernet_chiplet.dword(0x2120'0000), control_value);

    // HSIO tile 2 CCE 1 at its native image address, and its PF_CTRL_RESET.
    const uint64_t hsio2_sram = mmk.resolver.resolve(HSIO2_CCE1, CoreType::ETH, 0x40'0100, 4);
    ASSERT_EQ(hsio2_sram, 0x2AC0'0100);
    mmk.router.write(hsio2_sram, &sram_value, sizeof(sram_value));
    EXPECT_EQ(ethernet_chiplet.word(0x2AC0'0100), sram_value);
    const uint64_t hsio2_control = mmk.resolver.resolve(HSIO2_CCE1, CoreType::ETH, CCE_CTRL_RANGE + PF_CTRL_RESET, 8);
    ASSERT_EQ(hsio2_control, HSIO2_CCE1_CTRL + PF_CTRL_RESET);
    mmk.router.write(hsio2_control, &control_value, sizeof(control_value));
    EXPECT_EQ(ethernet_chiplet.dword(0x2920'0000), control_value);

    EXPECT_TRUE(dram_chiplet0.transfers.empty());
    EXPECT_TRUE(dram_chiplet1.transfers.empty());
    const size_t ethernet_chiplet_transfers = ethernet_chiplet.transfers.size();

    // A DRAM chiplet CCE address still belongs to that DRAM chiplet's bus.
    const uint64_t dram_chiplet_sram =
        mmk.resolver.resolve(DRAM_CHIPLET1_CCE0, CoreType::DRAM, DRAM_CCE_L1_RANGE + 0x800, 4);
    const uint32_t dram_chiplet_value = 0x11223344;
    mmk.router.write(dram_chiplet_sram, &dram_chiplet_value, sizeof(dram_chiplet_value));
    EXPECT_EQ(dram_chiplet1.word(0x4000'0800), dram_chiplet_value);
    EXPECT_TRUE(dram_chiplet0.transfers.empty());
    EXPECT_EQ(ethernet_chiplet.transfers.size(), ethernet_chiplet_transfers);
}

TEST(GrendelFlatAddress, RouterNeedsOneBusTransportPerBus) {
    const att::PackageMaps& mmk = att::find_package_maps("mmk");
    std::vector<MemoryBusTransport*> observers;
    EXPECT_THROW(ChipletRouter(make_memory_buses(2, observers), mmk), std::runtime_error);
    EXPECT_THROW(ChipletRouter(make_memory_buses(4, observers), mmk), std::runtime_error);

    std::vector<std::unique_ptr<BusTransport>> with_null = make_memory_buses(3, observers);
    with_null[1].reset();
    EXPECT_THROW(ChipletRouter(std::move(with_null), mmk), std::runtime_error);
}

TEST(GrendelFlatAddress, AddressOutsideEveryDecodeRangeIsRefused) {
    RoutedPackage mmk("mmk");
    expect_message_contains(mmk.write_error(0x1000'0000), "0x10000000");
    expect_message_contains(mmk.write_error(0x4100'0000), "0x41000000");
    expect_message_contains(mmk.write_error(0x7'FFFF'FFFC), "0x7fffffffc");
    expect_message_contains(mmk.write_error(0x10'0000'0000), "0x1000000000");

    uint32_t value = 0;
    EXPECT_THROW(mmk.router.read(0x1000'0000, &value, sizeof(value)), std::runtime_error);
    EXPECT_TRUE(mmk.untouched());
}

TEST(GrendelFlatAddress, RouteToAChipletThePackageLacksIsRefused) {
    // An ethernet chiplet address on a package of two DRAM chiplets.
    RoutedPackage mimir_2x("mimir_2x");
    std::string message = mimir_2x.write_error(0x2280'0800);
    expect_message_contains(message, "0x22800800");
    expect_message_contains(message, "ethernet chiplet 0");
    expect_message_contains(message, "mimir_2x");
    uint32_t value = 0;
    EXPECT_THROW(mimir_2x.router.read(0x2280'0800, &value, sizeof(value)), std::runtime_error);
    EXPECT_TRUE(mimir_2x.untouched());

    // DRAM chiplet 1 addresses on a package of one DRAM chiplet: its config aperture, CCE SRAM and GDDR.
    RoutedPackage mimir_1x1("mimir_1x1");
    message = mimir_1x1.write_error(0x806'0000);
    expect_message_contains(message, "0x8060000");
    expect_message_contains(message, "DRAM chiplet 1");
    expect_message_contains(mimir_1x1.write_error(0x4080'0000), "0x40800000");
    expect_message_contains(mimir_1x1.write_error(0xC'0000'0000), "0xc00000000");
    EXPECT_TRUE(mimir_1x1.untouched());
}

TEST(GrendelFlatAddress, TransferThatLeavesItsChipletIsRefused) {
    RoutedPackage mimir_2x("mimir_2x");
    // The last word of DRAM chiplet 0's config aperture and the first of DRAM chiplet 1's.
    expect_message_contains(mimir_2x.write_error(0x7FF'FFFC, 8), "0x7fffffc");
    // The last word of the DRAM chiplet config range and the gap after it.
    expect_message_contains(mimir_2x.write_error(0xFFF'FFFC, 8), "0xffffffc");
    EXPECT_TRUE(mimir_2x.untouched());

    EXPECT_EQ(mimir_2x.write_error(0x7FF'FFF8, 8), "");
    EXPECT_EQ(mimir_2x.buses[0]->transfers, (std::vector<BusTransfer>{{true, 0x7FF'FFF8, 8}}));
}

}  // namespace grendel_flat_address_test
