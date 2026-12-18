// SPDX-FileCopyrightText: © 2024 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <set>
#include <stdexcept>
#include <tuple>
#include <vector>

#include "coordinates/quasar_coordinate_manager.hpp"
#include "tt-umd/arch/grendel_implementation.hpp"
#include "tt-umd/coordinates/coordinate_manager.hpp"
#include "tt-umd/types/arch.hpp"
#include "tt-umd/types/cluster_descriptor_types.hpp"
#include "tt-umd/types/core_coordinates.hpp"
#include "tt-umd/types/xy_pair.hpp"
#include "tt-umd/utils/common.hpp"
#include "tt-umd/utils/error.hpp"

using namespace tt;
using namespace tt::umd;

// QuasarCoordinateManager currently maps every NOC0 coordinate to itself in
// the TRANSLATED system (see #2494). These tests assert that identity mapping
// for every core type the manager handles, plus the logical/NOC0 and
// harvesting plumbing inherited from CoordinateManager. Quasar has no NOC1.

namespace {

// Checks that NOC0 -> TRANSLATED is an identity on (x, y). The placeholder
// Quasar arch constants have overlapping NOC0 entries across core types
// (e.g. {9, 2} is in both TENSIX_CORES_NOC0 and DRAM_CORES_NOC0), so the
// looked-up TRANSLATED core_type is not guaranteed to match the requested
// one — but the coordinate identity is what QuasarCoordinateManager actually
// promises.
void expect_identity_translated_for_cores(
    const std::shared_ptr<CoordinateManager>& cm, const std::vector<tt_xy_pair>& cores_noc0, CoreType core_type) {
    for (const tt_xy_pair& core_noc0 : cores_noc0) {
        const CoreCoord noc0(core_noc0.x, core_noc0.y, core_type, CoordSystem::NOC0);
        const CoreCoord translated = cm->translate_coord_to(noc0, CoordSystem::TRANSLATED);
        EXPECT_EQ(translated.x, core_noc0.x);
        EXPECT_EQ(translated.y, core_noc0.y);
        EXPECT_EQ(translated.coord_system, CoordSystem::TRANSLATED);
    }
}

}  // namespace

// With no harvesting, the logical grid covers all TENSIX_GRID_SIZE cores in
// row-major order and every NOC0 coordinate maps to itself in TRANSLATED.
TEST(CoordinateManager, CoordinateManagerQuasarNoHarvesting) {
    std::shared_ptr<CoordinateManager> cm = CoordinateManager::create_coordinate_manager(tt::ARCH::QUASAR, true);

    const tt_xy_pair grid = grendel::TENSIX_GRID_SIZE;
    EXPECT_EQ(cm->get_grid_size(CoreType::TENSIX).x, grid.x);
    EXPECT_EQ(cm->get_grid_size(CoreType::TENSIX).y, grid.y);

    for (size_t y = 0; y < grid.y; y++) {
        for (size_t x = 0; x < grid.x; x++) {
            const CoreCoord logical(x, y, CoreType::TENSIX, CoordSystem::LOGICAL);
            const CoreCoord noc0 = cm->translate_coord_to(logical, CoordSystem::NOC0);
            const CoreCoord translated = cm->translate_coord_to(logical, CoordSystem::TRANSLATED);
            const tt_xy_pair expected_noc0 = grendel::TENSIX_CORES_NOC0[y * grid.x + x];

            EXPECT_EQ(noc0.x, expected_noc0.x);
            EXPECT_EQ(noc0.y, expected_noc0.y);
            EXPECT_EQ(translated.x, noc0.x);
            EXPECT_EQ(translated.y, noc0.y);
        }
    }
}

// Harvesting the first NOC0 row shifts the top-left logical core onto the
// second NOC0 row of TENSIX_CORES_NOC0.
TEST(CoordinateManager, CoordinateManagerQuasarTopLeftCoreHarvested) {
    constexpr size_t tensix_harvesting_mask = (1 << 0);
    std::shared_ptr<CoordinateManager> cm = CoordinateManager::create_coordinate_manager(
        tt::ARCH::QUASAR, true, {.tensix_harvesting_mask = tensix_harvesting_mask});

    const tt_xy_pair grid = cm->get_grid_size(CoreType::TENSIX);
    EXPECT_EQ(grid.x, grendel::TENSIX_GRID_SIZE.x);
    EXPECT_EQ(grid.y, grendel::TENSIX_GRID_SIZE.y - 1);

    const CoreCoord logical(0, 0, CoreType::TENSIX, CoordSystem::LOGICAL);
    const CoreCoord noc0 = cm->translate_coord_to(logical, CoordSystem::NOC0);
    const tt_xy_pair expected_noc0 = grendel::TENSIX_CORES_NOC0[grendel::TENSIX_GRID_SIZE.x];
    EXPECT_EQ(noc0.x, expected_noc0.x);
    EXPECT_EQ(noc0.y, expected_noc0.y);

    const CoreCoord translated = cm->translate_coord_to(logical, CoordSystem::TRANSLATED);
    EXPECT_EQ(translated.x, noc0.x);
    EXPECT_EQ(translated.y, noc0.y);
}

// Logical <-> NOC0 must be a bijection on the unharvested grid for every
// possible tensix harvesting mask.
TEST(CoordinateManager, CoordinateManagerQuasarLogicalNOC0Mapping) {
    const size_t num_rows = grendel::TENSIX_GRID_SIZE.y;

    for (size_t harvesting = 0; harvesting < (1u << num_rows); harvesting++) {
        std::shared_ptr<CoordinateManager> cm = CoordinateManager::create_coordinate_manager(
            tt::ARCH::QUASAR, true, {.tensix_harvesting_mask = harvesting});

        const size_t num_harvested = CoordinateManager::get_num_harvested(harvesting);
        const tt_xy_pair grid = grendel::TENSIX_GRID_SIZE;

        std::set<CoreCoord> noc0_seen;
        for (size_t y = 0; y < grid.y - num_harvested; y++) {
            for (size_t x = 0; x < grid.x; x++) {
                const CoreCoord logical(x, y, CoreType::TENSIX, CoordSystem::LOGICAL);
                const CoreCoord noc0 = cm->translate_coord_to(logical, CoordSystem::NOC0);
                EXPECT_EQ(noc0_seen.count(noc0), 0u);
                noc0_seen.insert(noc0);

                const CoreCoord back = cm->translate_coord_to(noc0, CoordSystem::LOGICAL);
                EXPECT_EQ(back, logical);
            }
        }
        EXPECT_EQ(noc0_seen.size(), grid.x * (grid.y - num_harvested));
    }
}

// Even rows hidden from the logical grid by tensix harvesting still get an
// identity TRANSLATED entry, since Quasar's fill_tensix_noc0_translated_mapping
// delegates to the base-class identity default.
TEST(CoordinateManager, CoordinateManagerQuasarTensixTranslatedMappingHarvested) {
    const size_t tensix_harvesting_mask = (1 << 0) | (1 << 2);
    std::shared_ptr<CoordinateManager> cm = CoordinateManager::create_coordinate_manager(
        tt::ARCH::QUASAR, true, {.tensix_harvesting_mask = tensix_harvesting_mask});

    expect_identity_translated_for_cores(cm, grendel::TENSIX_CORES_NOC0, CoreType::TENSIX);
}

// DRAM, ETH, ARC, PCIE all use identity NOC0 -> TRANSLATED on Quasar.
TEST(CoordinateManager, CoordinateManagerQuasarIdentityTranslatedNonTensix) {
    std::shared_ptr<CoordinateManager> cm = CoordinateManager::create_coordinate_manager(tt::ARCH::QUASAR, true);

    expect_identity_translated_for_cores(cm, grendel::DRAM_LOCATIONS, CoreType::DRAM);
    expect_identity_translated_for_cores(cm, grendel::ETH_CORES_NOC0, CoreType::ETH);
    expect_identity_translated_for_cores(cm, grendel::ARC_CORES_NOC0, CoreType::ARC);
    expect_identity_translated_for_cores(cm, grendel::PCIE_CORES_NOC0, CoreType::PCIE);
}

// DRAM logical(channel, subchannel) -> NOC0 follows grendel::DRAM_CORES_NOC0.
TEST(CoordinateManager, CoordinateManagerQuasarDRAMLogicalNOC0Mapping) {
    std::shared_ptr<CoordinateManager> cm = CoordinateManager::create_coordinate_manager(tt::ARCH::QUASAR, true);

    for (size_t ch = 0; ch < grendel::DRAM_CORES_NOC0.size(); ch++) {
        for (size_t sub = 0; sub < grendel::DRAM_CORES_NOC0[ch].size(); sub++) {
            const CoreCoord logical(ch, sub, CoreType::DRAM, CoordSystem::LOGICAL);
            const CoreCoord noc0 = cm->translate_coord_to(logical, CoordSystem::NOC0);
            EXPECT_EQ(noc0.x, grendel::DRAM_CORES_NOC0[ch][sub].x);
            EXPECT_EQ(noc0.y, grendel::DRAM_CORES_NOC0[ch][sub].y);
        }
    }
}

// ETH logical(0, channel) -> NOC0 follows grendel::ETH_CORES_NOC0.
TEST(CoordinateManager, CoordinateManagerQuasarETHLogicalNOC0Mapping) {
    std::shared_ptr<CoordinateManager> cm = CoordinateManager::create_coordinate_manager(tt::ARCH::QUASAR, true);

    for (size_t ch = 0; ch < grendel::ETH_CORES_NOC0.size(); ch++) {
        const CoreCoord logical(0, ch, CoreType::ETH, CoordSystem::LOGICAL);
        const CoreCoord noc0 = cm->translate_coord_to(logical, CoordSystem::NOC0);
        EXPECT_EQ(noc0.x, grendel::ETH_CORES_NOC0[ch].x);
        EXPECT_EQ(noc0.y, grendel::ETH_CORES_NOC0[ch].y);
    }
}

// DRAM harvesting is rejected by the base CoordinateManager outside Blackhole.
TEST(CoordinateManager, CoordinateManagerQuasarDRAMHarvestingThrows) {
    EXPECT_THROW(
        CoordinateManager::create_coordinate_manager(tt::ARCH::QUASAR, true, {.dram_harvesting_mask = 0x1}),
        std::runtime_error);
}

// ETH harvesting is rejected by the base CoordinateManager outside Blackhole.
TEST(CoordinateManager, CoordinateManagerQuasarETHHarvestingThrows) {
    EXPECT_THROW(
        CoordinateManager::create_coordinate_manager(tt::ARCH::QUASAR, true, {.eth_harvesting_mask = 0x1}),
        std::runtime_error);
}

// Quasar has no NOC1, so the coordinate manager knows no NOC1 coordinate for any core type.
class CoordinateManagerQuasarNoNoc1 : public ::testing::TestWithParam<CoreType> {};

TEST_P(CoordinateManagerQuasarNoNoc1, TranslateToNoc1Throws) {
    std::shared_ptr<CoordinateManager> cm = CoordinateManager::create_coordinate_manager(tt::ARCH::QUASAR, true);
    const CoreCoord core_noc0 = cm->get_cores(GetParam()).front();

    EXPECT_THROW(cm->translate_coord_to(core_noc0, CoordSystem::NOC1), error::UmdException<error::RuntimeError>);
}

INSTANTIATE_TEST_SUITE_P(
    CoordinateManager,
    CoordinateManagerQuasarNoNoc1,
    ::testing::Values(CoreType::TENSIX, CoreType::DRAM, CoreType::ETH, CoreType::ARC, CoreType::PCIE),
    [](const ::testing::TestParamInfo<CoreType>& info) { return to_str(info.param); });

// Each type's first core at its NOC1 coordinate under a Blackhole-style mirrored NOC1 grid (16 - x, 11 - y). Quasar has
// no NOC1, so even these coordinates must not translate.
class CoordinateManagerQuasarNoNoc1Input : public ::testing::TestWithParam<CoreCoord> {};

TEST_P(CoordinateManagerQuasarNoNoc1Input, TranslateFromNoc1Throws) {
    std::shared_ptr<CoordinateManager> cm = CoordinateManager::create_coordinate_manager(tt::ARCH::QUASAR, true);

    EXPECT_THROW(cm->translate_coord_to(GetParam(), CoordSystem::NOC0), error::UmdException<error::RuntimeError>);
}

INSTANTIATE_TEST_SUITE_P(
    CoordinateManager,
    CoordinateManagerQuasarNoNoc1Input,
    ::testing::Values(
        CoreCoord(14, 9, CoreType::TENSIX, CoordSystem::NOC1),
        CoreCoord(16, 11, CoreType::DRAM, CoordSystem::NOC1),
        CoreCoord(15, 10, CoreType::ETH, CoordSystem::NOC1),
        CoreCoord(8, 11, CoreType::ARC, CoordSystem::NOC1),
        CoreCoord(14, 11, CoreType::PCIE, CoordSystem::NOC1)),
    [](const ::testing::TestParamInfo<CoreCoord>& info) { return to_str(info.param.core_type); });

// With noc_translation_enabled=false the base manager still installs the
// identity NOC0 -> TRANSLATED defaults, so TRANSLATED lookups stay valid.
TEST(CoordinateManager, CoordinateManagerQuasarNoNocTranslation) {
    std::shared_ptr<CoordinateManager> cm = CoordinateManager::create_coordinate_manager(tt::ARCH::QUASAR, false);

    expect_identity_translated_for_cores(cm, grendel::TENSIX_CORES_NOC0, CoreType::TENSIX);
    expect_identity_translated_for_cores(cm, grendel::DRAM_LOCATIONS, CoreType::DRAM);
    expect_identity_translated_for_cores(cm, grendel::ETH_CORES_NOC0, CoreType::ETH);
    expect_identity_translated_for_cores(cm, grendel::ARC_CORES_NOC0, CoreType::ARC);
    expect_identity_translated_for_cores(cm, grendel::PCIE_CORES_NOC0, CoreType::PCIE);
}

// get_harvesting_masks should round-trip whatever tensix mask was passed in.
TEST(CoordinateManager, CoordinateManagerQuasarHarvestingMaskRoundTrip) {
    const size_t num_rows = grendel::TENSIX_GRID_SIZE.y;
    for (size_t harvesting = 0; harvesting < (1u << num_rows); harvesting++) {
        std::shared_ptr<CoordinateManager> cm = CoordinateManager::create_coordinate_manager(
            tt::ARCH::QUASAR, true, {.tensix_harvesting_mask = harvesting});
        EXPECT_EQ(cm->get_harvesting_masks().tensix_harvesting_mask, harvesting);
    }
}

TEST(CoreType, L3ToStr) { EXPECT_EQ(to_str(CoreType::L3), "L3"); }

TEST(CoreType, L3CoordStr) { EXPECT_EQ(CoreCoord(0, 0, CoreType::L3, CoordSystem::NOC0).str(), "m0-0 (NOC0)"); }

// Models an architecture whose L3 cache shares DRAM's NOC0 location: it keeps the two apart by overriding
// translate_from_noc0 and serves L3 by overriding the memory core hooks.
class SharedLocationCoordinateManager : public QuasarCoordinateManager {
public:
    SharedLocationCoordinateManager() :
        QuasarCoordinateManager(
            true,
            tt::HarvestingMasks{},
            grendel::TENSIX_GRID_SIZE,
            grendel::TENSIX_CORES_NOC0,
            grendel::DRAM_GRID_SIZE,
            flatten_vector(grendel::DRAM_CORES_NOC0),
            grendel::ETH_CORES_NOC0,
            grendel::ARC_GRID_SIZE,
            grendel::ARC_CORES_NOC0,
            grendel::PCIE_GRID_SIZE,
            grendel::PCIE_CORES_NOC0,
            grendel::ROUTER_CORES_NOC0,
            grendel::SECURITY_CORES_NOC0,
            grendel::L2CPU_CORES_NOC0,
            grendel::DISPATCH_CORES_NOC0) {
        // L3 channel 0 on the NOC0 location of DRAM channel 0, subchannel 0.
        add_core_translation(CoreCoord(0, 0, CoreType::L3, CoordSystem::NOC0), {0, 0});
        add_core_translation(CoreCoord(0, 0, CoreType::L3, CoordSystem::LOGICAL), {0, 0});
        for (const auto& [core_coord, noc0] : to_noc0_map) {
            from_noc0_by_type.insert({{noc0, core_coord.coord_system, core_coord.core_type}, core_coord});
        }
    }

protected:
    CoreCoord translate_from_noc0(
        const tt_xy_pair noc0, const CoordSystem target, const CoreType core_type) const override {
        return from_noc0_by_type.at({noc0, target, core_type});
    }

    std::vector<CoreCoord> get_memory_cores(const CoreType type) const override {
        if (type == CoreType::L3) {
            return {CoreCoord(0, 0, CoreType::L3, CoordSystem::NOC0)};
        }
        return QuasarCoordinateManager::get_memory_cores(type);
    }

    tt_xy_pair get_memory_grid_size(const CoreType type) const override {
        if (type == CoreType::L3) {
            return {1, 1};
        }
        return QuasarCoordinateManager::get_memory_grid_size(type);
    }

private:
    std::map<std::tuple<tt_xy_pair, CoordSystem, CoreType>, CoreCoord> from_noc0_by_type;
};

TEST(CoordinateManager, TranslateFromNoc0OverrideKeepsCoreTypeAtSharedLocation) {
    const SharedLocationCoordinateManager coordinate_manager;

    EXPECT_EQ(
        coordinate_manager.translate_coord_to(CoreCoord(0, 0, CoreType::L3, CoordSystem::LOGICAL), CoordSystem::NOC0),
        CoreCoord(0, 0, CoreType::L3, CoordSystem::NOC0));
    EXPECT_EQ(
        coordinate_manager.translate_coord_to(CoreCoord(0, 0, CoreType::DRAM, CoordSystem::LOGICAL), CoordSystem::NOC0),
        CoreCoord(0, 0, CoreType::DRAM, CoordSystem::NOC0));
}

TEST(CoordinateManager, MemoryOverrideServesL3ThroughGetCores) {
    const SharedLocationCoordinateManager coordinate_manager;

    EXPECT_EQ(
        coordinate_manager.get_cores(CoreType::L3),
        std::vector<CoreCoord>{CoreCoord(0, 0, CoreType::L3, CoordSystem::NOC0)});
    EXPECT_EQ(coordinate_manager.get_grid_size(CoreType::L3), tt_xy_pair(1, 1));
}
