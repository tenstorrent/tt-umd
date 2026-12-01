// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <cstdint>
#include <variant>

#include "tt-umd/types/core_coordinates.hpp"

namespace tt::umd {

class SocDescriptor;

// What a DeviceEvent came from or is about, decoded from DeviceEvent::source.
//
// source[15:12] is a tag naming the kind of source and source[11:0] is that kind's payload. The tag values follow
// the proposal under discussion with firmware and tt-metal and may still change:
//
//   Tag  Kind                Payload
//   0x0  none                0
//   0x1  a tile              translated NOC coordinates, x | y << 6
//   0x2  ARC                 0
//   0x3  a DRAM controller   its index

struct EventSourceNone {};

// A Tensix, Ethernet or DRAM core.
struct EventSourceTile {
    CoreCoord core;  // In CoordSystem::TRANSLATED, with the core's type.
};

// ARC itself, or the chip as a whole.
struct EventSourceArc {};

struct EventSourceDramController {
    uint16_t index;
};

// A tag this version doesn't know, a payload its kind doesn't allow, or tile coordinates at which the chip has no
// core.
struct EventSourceUnknown {
    uint8_t tag;
    uint16_t payload;
};

using EventSource =
    std::variant<EventSourceNone, EventSourceTile, EventSourceArc, EventSourceDramController, EventSourceUnknown>;

// Decodes the DeviceEvent::source of an event raised by the chip that soc_descriptor describes.
EventSource decode_event_source(uint16_t source, const SocDescriptor& soc_descriptor);

}  // namespace tt::umd
