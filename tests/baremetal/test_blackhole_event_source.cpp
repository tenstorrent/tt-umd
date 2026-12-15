// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#include <gtest/gtest.h>

#include <cstdint>
#include <memory>
#include <string>
#include <variant>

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
    EventSource decode(uint16_t source) const { return decode_event_source(source, soc_descriptor_); }

private:
    // A full Blackhole has two of its Ethernet cores harvested.
    const SocDescriptor soc_descriptor_{
        std::make_shared<SocArchDescriptor>(test_utils::get_soc_desc_path("blackhole_140_arch.yaml")),
        ChipInfo{.noc_translation_enabled = true, .harvesting_masks = {.eth_harvesting_mask = 0x3}}};
};

struct EventSourceTileCase {
    std::string name;
    uint16_t source;
    CoreCoord core;
};

class EventSourceTileTest : public BlackholeEventSourceTest,
                            public ::testing::WithParamInterface<EventSourceTileCase> {};

TEST_P(EventSourceTileTest, DecodesTranslatedCoreWithItsType) {
    const EventSource source = decode(GetParam().source);

    const auto* tile = std::get_if<EventSourceTile>(&source);
    ASSERT_NE(tile, nullptr);
    EXPECT_EQ(tile->core, GetParam().core);
}

INSTANTIATE_TEST_SUITE_P(
    BlackholeEventSource,
    EventSourceTileTest,
    ::testing::Values(
        EventSourceTileCase{"Tensix", 0x1081, CoreCoord(1, 2, CoreType::TENSIX, CoordSystem::TRANSLATED)},
        EventSourceTileCase{"Ethernet", 0x1654, CoreCoord(20, 25, CoreType::ETH, CoordSystem::TRANSLATED)},
        EventSourceTileCase{"Dram", 0x1311, CoreCoord(17, 12, CoreType::DRAM, CoordSystem::TRANSLATED)}),
    [](const ::testing::TestParamInfo<EventSourceTileCase>& info) { return info.param.name; });

TEST_F(BlackholeEventSourceTest, DecodesNone) { EXPECT_TRUE(std::holds_alternative<EventSourceNone>(decode(0x0000))); }

TEST_F(BlackholeEventSourceTest, DecodesArc) { EXPECT_TRUE(std::holds_alternative<EventSourceArc>(decode(0x2000))); }

TEST_F(BlackholeEventSourceTest, DecodesGddrController) {
    const EventSource source = decode(0x3005);

    const auto* gddr_controller = std::get_if<EventSourceGddrController>(&source);
    ASSERT_NE(gddr_controller, nullptr);
    EXPECT_EQ(gddr_controller->index, 5);
}

// Sources the decoder can't place keep their raw kind and payload, so a client can still log or handle them.
struct EventSourceUnknownCase {
    std::string name;
    uint16_t source;
    uint8_t kind;
    uint16_t payload;
};

class EventSourceUnknownTest : public BlackholeEventSourceTest,
                               public ::testing::WithParamInterface<EventSourceUnknownCase> {};

TEST_P(EventSourceUnknownTest, KeepsKindAndPayload) {
    const EventSource source = decode(GetParam().source);

    const auto* unknown = std::get_if<EventSourceUnknown>(&source);
    ASSERT_NE(unknown, nullptr);
    EXPECT_EQ(unknown->kind, GetParam().kind);
    EXPECT_EQ(unknown->payload, GetParam().payload);
}

INSTANTIATE_TEST_SUITE_P(
    BlackholeEventSource,
    EventSourceUnknownTest,
    ::testing::Values(
        EventSourceUnknownCase{"TileWithoutCore", 0x1FFF, 0x1, 0xFFF},
        EventSourceUnknownCase{"TileAtArcCore", 0x1008, 0x1, 0x008},
        EventSourceUnknownCase{"NoneWithPayload", 0x0005, 0x0, 0x005},
        EventSourceUnknownCase{"ArcWithPayload", 0x2001, 0x2, 0x001},
        EventSourceUnknownCase{"SpareKind", 0x400B, 0x4, 0x00B},
        EventSourceUnknownCase{"HighKind", 0xE123, 0xE, 0x123}),
    [](const ::testing::TestParamInfo<EventSourceUnknownCase>& info) { return info.param.name; });
