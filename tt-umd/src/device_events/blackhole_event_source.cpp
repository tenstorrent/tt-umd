// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#include "tt-umd/device_events/blackhole_event_source.hpp"

#include <optional>

#include "tt-umd/soc_descriptor.hpp"
#include "tt-umd/types/xy_pair.hpp"
#include "tt-umd/utils/error.hpp"

namespace tt::umd::blackhole {

namespace {

constexpr uint16_t SOURCE_KIND_SHIFT = 12;
constexpr uint16_t SOURCE_PAYLOAD_MASK = 0x0FFF;
constexpr uint16_t TILE_Y_SHIFT = 6;
constexpr uint16_t TILE_X_MASK = 0x3F;

std::optional<CoreCoord> find_translated_core(const SocDescriptor& soc_descriptor, const tt_xy_pair location) {
    // SocDescriptor has no lookup that doesn't throw for an empty location. For TRANSLATED coordinates, RuntimeError
    // means only that no core is there; anything else still propagates.
    try {
        return soc_descriptor.get_coord_at(location, CoordSystem::TRANSLATED);
    } catch (const error::UmdException<error::RuntimeError>&) {
        return std::nullopt;
    }
}

// Firmware forwards events only from Tensix, Ethernet and DRAM tiles, but its test command copies any source the host
// sends, so other cores mapped at those coordinates are not taken for tiles.
bool is_tile_core(const CoreCoord& core) {
    return core.core_type == CoreType::TENSIX || core.core_type == CoreType::ETH || core.core_type == CoreType::DRAM;
}

}  // namespace

std::optional<uint16_t> EventSource::gddr_controller() const {
    return kind_ == EventSourceKind::GDDR_CONTROLLER ? std::optional<uint16_t>(payload_) : std::nullopt;
}

EventSource EventSource::decode(const uint16_t source, const SocDescriptor& soc_descriptor) {
    const auto kind = static_cast<EventSourceKind>(source >> SOURCE_KIND_SHIFT);
    const auto payload = static_cast<uint16_t>(source & SOURCE_PAYLOAD_MASK);
    if (kind != EventSourceKind::TILE) {
        return EventSource(kind, payload, std::nullopt);
    }

    const tt_xy_pair location(payload & TILE_X_MASK, payload >> TILE_Y_SHIFT);
    std::optional<CoreCoord> core = find_translated_core(soc_descriptor, location);
    if (core.has_value() && !is_tile_core(*core)) {
        core.reset();
    }
    return EventSource(kind, payload, core);
}

}  // namespace tt::umd::blackhole
