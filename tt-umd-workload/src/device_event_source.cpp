// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#include "tt-umd-workload/device_event_source.hpp"

#include <exception>
#include <optional>

#include "tt-umd/soc_descriptor.hpp"
#include "tt-umd/types/xy_pair.hpp"

namespace tt::umd {

namespace {

// See device_event_source.hpp.
constexpr uint8_t SOURCE_TAG_TILE = 0x0;
constexpr uint8_t SOURCE_TAG_ARC = 0x1;
constexpr uint8_t SOURCE_TAG_DRAM_CONTROLLER = 0x2;
constexpr uint8_t SOURCE_TAG_NONE = 0xF;

constexpr uint16_t SOURCE_TAG_SHIFT = 12;
constexpr uint16_t SOURCE_PAYLOAD_MASK = 0x0FFF;
constexpr uint16_t TILE_Y_SHIFT = 6;
constexpr uint16_t TILE_X_MASK = 0x3F;

std::optional<CoreCoord> find_translated_core(const SocDescriptor& soc_descriptor, const tt_xy_pair location) {
    // SocDescriptor has no lookup that doesn't throw for an empty location.
    try {
        return soc_descriptor.get_coord_at(location, CoordSystem::TRANSLATED);
    } catch (const std::exception&) {
        return std::nullopt;
    }
}

}  // namespace

EventSource decode_event_source(const uint16_t source, const SocDescriptor& soc_descriptor) {
    const auto tag = static_cast<uint8_t>(source >> SOURCE_TAG_SHIFT);
    const auto payload = static_cast<uint16_t>(source & SOURCE_PAYLOAD_MASK);
    const EventSourceUnknown unknown{tag, payload};

    switch (tag) {
        case SOURCE_TAG_NONE:
            return payload == 0 ? EventSource{EventSourceNone{}} : EventSource{unknown};
        case SOURCE_TAG_TILE: {
            const tt_xy_pair location(payload & TILE_X_MASK, payload >> TILE_Y_SHIFT);
            const std::optional<CoreCoord> core = find_translated_core(soc_descriptor, location);
            return core.has_value() ? EventSource{EventSourceTile{*core}} : EventSource{unknown};
        }
        case SOURCE_TAG_ARC:
            return payload == 0 ? EventSource{EventSourceArc{}} : EventSource{unknown};
        case SOURCE_TAG_DRAM_CONTROLLER:
            return EventSourceDramController{payload};
        default:
            return unknown;
    }
}

}  // namespace tt::umd
