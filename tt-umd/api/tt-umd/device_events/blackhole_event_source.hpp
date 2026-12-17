// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <cstdint>
#include <optional>

#include "tt-umd/types/core_coordinates.hpp"

namespace tt::umd {
class SocDescriptor;
}  // namespace tt::umd

namespace tt::umd::blackhole {

// What a DeviceEvent from a Blackhole chip came from or is about, decoded from DeviceEvent::source. Other chips don't
// define this layout.
//
// source[15:12] is the kind of source and source[11:0] is that kind's payload, as firmware defines them in
// EVENT_SOURCE_KIND_* (tt-system-firmware lib/tenstorrent/bh_arc/device_events.h):
//
//   Kind  Source                                     Payload
//   0x0   none                                       0
//   0x1   a tile (Tensix, Ethernet or DRAM)          translated NOC coordinates, x | y << 6
//   0x2   ARC, about itself or the chip as a whole   0
//   0x3   ARC, about a GDDR controller               the controller's instance
//
// A tile source names the tile only, not which of its cores raised the event. Only ARC raises the ARC and GDDR kinds;
// a GDDR controller raises no events itself.

// The kinds firmware defines. A source's kind can also be a value this version doesn't name (0x4-0xF); it is kept as
// is.
enum class EventSourceKind : uint8_t {
    NONE = 0x0,
    TILE = 0x1,
    ARC = 0x2,
    GDDR_CONTROLLER = 0x3,
};

// The kind and payload as firmware reports them, with the payload read for the kinds that carry one. A kind that
// becomes named in a later version keeps its value and payload, so code matching on them keeps working.
class EventSource {
public:
    // Decodes the DeviceEvent::source of an event raised by the Blackhole chip that soc_descriptor describes. To decode
    // events after the descriptor's owner, such as a Cluster, is gone, pass a copy taken while it was alive.
    static EventSource decode(uint16_t source, const SocDescriptor& soc_descriptor);

    EventSourceKind kind() const { return kind_; }

    uint16_t payload() const { return payload_; }

    // For a tile source, the Tensix, Ethernet or DRAM core at its coordinates, in CoordSystem::TRANSLATED with the
    // core's type. Empty for other kinds, and for coordinates at which the chip has no such core.
    std::optional<CoreCoord> core() const { return core_; }

    // For a GDDR controller source, the controller's instance as firmware reports it. Empty for other kinds.
    std::optional<uint16_t> gddr_controller() const;

private:
    EventSource(EventSourceKind kind, uint16_t payload, std::optional<CoreCoord> core) :
        kind_(kind), payload_(payload), core_(core) {}

    EventSourceKind kind_;
    uint16_t payload_;
    // Resolved by decode() because it needs the SocDescriptor; readings that need only kind_ and payload_ are not
    // stored.
    std::optional<CoreCoord> core_;
};

}  // namespace tt::umd::blackhole
