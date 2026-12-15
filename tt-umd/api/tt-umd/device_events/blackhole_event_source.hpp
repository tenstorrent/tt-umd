// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <cstdint>
#include <variant>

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

struct EventSourceNone {};

// A Tensix, Ethernet or DRAM core.
struct EventSourceTile {
    CoreCoord core;  // In CoordSystem::TRANSLATED, with the core's type.
};

// Raised by ARC about itself or the chip as a whole.
struct EventSourceArc {};

// Raised by ARC about a GDDR controller it monitors.
struct EventSourceGddrController {
    uint16_t index;
};

// A kind this version doesn't know, a nonzero payload for a kind that has none (none, ARC), or tile coordinates at
// which the chip has no Tensix, Ethernet or DRAM core. A GDDR controller index is passed on as firmware reports it.
struct EventSourceUnknown {
    uint8_t kind;
    uint16_t payload;
};

using EventSource =
    std::variant<EventSourceNone, EventSourceTile, EventSourceArc, EventSourceGddrController, EventSourceUnknown>;

// Decodes the DeviceEvent::source of an event raised by the Blackhole chip that soc_descriptor describes. To decode
// events after the descriptor's owner, such as a Cluster, is gone, pass a copy taken while it was alive.
EventSource decode_event_source(uint16_t source, const SocDescriptor& soc_descriptor);

}  // namespace tt::umd::blackhole
