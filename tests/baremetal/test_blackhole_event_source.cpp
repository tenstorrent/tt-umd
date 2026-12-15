// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#include <gtest/gtest.h>

#include <cstdint>
#include <memory>
#include <optional>
#include <string>

#include "tests/test_utils/fetch_local_files.hpp"
#include "tt-umd/device_events/blackhole_event_source.hpp"
#include "tt-umd/soc_arch_descriptor.hpp"
#include "tt-umd/soc_descriptor.hpp"
#include "tt-umd/types/cluster_descriptor_types.hpp"
#include "tt-umd/types/core_coordinates.hpp"

using namespace tt;
using namespace tt::umd;
using namespace tt::umd::blackhole;

class BlackholeEventSourceTest : public ::testing::Test {
protected:
    EventSource decode(uint16_t source) const { return EventSource::decode(source, soc_descriptor_); }

private:
    // A full Blackhole has two of its Ethernet cores harvested.
    const SocDescriptor soc_descriptor_{
        std::make_shared<SocArchDescriptor>(test_utils::get_soc_desc_path("blackhole_140_arch.yaml")),
        ChipInfo{.noc_translation_enabled = true, .harvesting_masks = {.eth_harvesting_mask = 0x3}}};
};

// One source each, with every accessor's expected answer, so a failure names the source that broke.
struct EventSourceCase {
    std::string name;
    uint16_t source;
    EventSourceKind kind;
    uint16_t payload;
    std::optional<CoreCoord> core;
    std::optional<uint16_t> gddr_controller;
};

class EventSourceDecodeTest : public BlackholeEventSourceTest, public ::testing::WithParamInterface<EventSourceCase> {};

TEST_P(EventSourceDecodeTest, DecodesKindPayloadAndTarget) {
    const EventSource source = decode(GetParam().source);

    EXPECT_EQ(source.kind(), GetParam().kind);
    EXPECT_EQ(source.payload(), GetParam().payload);
    EXPECT_EQ(source.core(), GetParam().core);
    EXPECT_EQ(source.gddr_controller(), GetParam().gddr_controller);
}

INSTANTIATE_TEST_SUITE_P(
    BlackholeEventSource,
    EventSourceDecodeTest,
    ::testing::Values(
        EventSourceCase{"None", 0x0000, EventSourceKind::NONE, 0x000, std::nullopt, std::nullopt},
        EventSourceCase{
            "Tensix",
            0x1081,
            EventSourceKind::TILE,
            0x081,
            CoreCoord(1, 2, CoreType::TENSIX, CoordSystem::TRANSLATED),
            std::nullopt},
        EventSourceCase{
            "Ethernet",
            0x1654,
            EventSourceKind::TILE,
            0x654,
            CoreCoord(20, 25, CoreType::ETH, CoordSystem::TRANSLATED),
            std::nullopt},
        EventSourceCase{
            "Dram",
            0x1311,
            EventSourceKind::TILE,
            0x311,
            CoreCoord(17, 12, CoreType::DRAM, CoordSystem::TRANSLATED),
            std::nullopt},
        // No core at these coordinates, and the ARC core, which is not a tile, keep the tile kind without a core.
        EventSourceCase{"TileWithoutCore", 0x1FFF, EventSourceKind::TILE, 0xFFF, std::nullopt, std::nullopt},
        EventSourceCase{"TileAtArcCore", 0x1008, EventSourceKind::TILE, 0x008, std::nullopt, std::nullopt},
        EventSourceCase{"Arc", 0x2000, EventSourceKind::ARC, 0x000, std::nullopt, std::nullopt},
        EventSourceCase{"GddrController", 0x3005, EventSourceKind::GDDR_CONTROLLER, 0x005, std::nullopt, 5},
        // Kinds this version doesn't name keep their raw value and payload.
        EventSourceCase{"SpareKind", 0x400B, EventSourceKind{0x4}, 0x00B, std::nullopt, std::nullopt},
        EventSourceCase{"HighKind", 0xE123, EventSourceKind{0xE}, 0x123, std::nullopt, std::nullopt}),
    [](const ::testing::TestParamInfo<EventSourceCase>& info) { return info.param.name; });
