// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#include "tt-umd/coordinates/att/att_resolver.hpp"

#include <fmt/format.h>

#include "tt-umd/soc_descriptor.hpp"
#include "tt-umd/utils/error.hpp"

namespace tt::umd::att {

namespace {

/** One NoC coordinate axis is six bits wide in an endpoint word. */
constexpr uint32_t COORD_LIMIT = 1u << 6;

/** NOC atomics act on 16-byte-aligned words, so a misaligned atomic is refused rather than issued. */
constexpr uint64_t ATOMIC_ALIGNMENT = 16;

/** Endpoint tables hold coordinates the way the hardware register does. */
constexpr uint16_t pack_coord(tt_xy_pair core) { return static_cast<uint16_t>((core.y << 6) | core.x); }

WindowClass window_class_for(CoreType core_type) {
    switch (core_type) {
        case CoreType::TENSIX:
        case CoreType::WORKER:
            return WindowClass::WORKER;
        case CoreType::DRAM:
            return WindowClass::DRAM;
        // Reached through their per-tile config aperture. Listed rather than defaulted: a type
        // this map cannot place must be refused, not sent to whichever core the config table
        // happens to hold at that coordinate.
        case CoreType::ROUTER_ONLY:
        case CoreType::ARC:
        case CoreType::PCIE:
        case CoreType::SECURITY:
        case CoreType::L2CPU:
        case CoreType::DISPATCH:
        case CoreType::ETH:
        case CoreType::ACTIVE_ETH:
        case CoreType::IDLE_ETH:
            return WindowClass::FULL_TILE;
        default:
            UMD_THROW(
                error::RuntimeError, fmt::format("Core type {} has no ATT window in this map.", to_str(core_type)));
    }
}

}  // namespace

EndpointResolver::EndpointResolver(const MapData& map) : map_(map) {
    for (size_t window_class = 0; window_class < WINDOW_CLASS_COUNT; ++window_class) {
        const Window& window = map_.windows[window_class];
        const Table<uint16_t>& words = map_.endpoint_words[window_class];

        UMD_ASSERT(
            words.size() <= window.selector_limit(),
            error::RuntimeError,
            fmt::format(
                "ATT window {} declares {} endpoint rows but its selector field only reaches {}.",
                window_class,
                words.size(),
                window.selector_limit()));

        for (uint32_t selector = 0; selector < words.size(); ++selector) {
            if (words[selector] == ENDPOINT_UNPOPULATED) {
                continue;
            }
            const bool inserted = selectors_[window_class].emplace(words[selector], selector).second;
            UMD_ASSERT(
                inserted,
                error::RuntimeError,
                fmt::format(
                    "ATT window {} names core ({}, {}) in more than one endpoint row, so a lookup by "
                    "coordinate cannot say which slot was meant.",
                    window_class,
                    words[selector] & 0x3f,
                    words[selector] >> 6));
        }
    }
}

uint64_t EndpointResolver::resolve(tt_xy_pair core, CoreType core_type, uint64_t offset, uint64_t size) const {
    WindowClass window_class = window_class_for(core_type);

    // The worker window only covers a Tensix tile's L1. Its registers (NEO_REGS, semaphores, overlay)
    // sit above L1 and are reached through the full-tile window, like on every other tile. So an
    // offset at or above the L1 window is a register access: use the full-tile window instead. A
    // transfer that starts in L1 stays on the L1 window, so one that runs past the end of L1 is
    // still rejected below.
    if (window_class == WindowClass::WORKER &&
        offset >= map_.windows[static_cast<size_t>(WindowClass::WORKER)].local_address_limit()) {
        window_class = WindowClass::FULL_TILE;
    }

    const tt_xy_pair package_core = package_coordinate(core);

    // An endpoint word carries six bits per axis. A coordinate past that wraps into a different
    // one -- (64, 4) packs the same word as (0, 5) -- so it would resolve to a real endpoint and
    // reach the wrong core instead of being refused.
    UMD_ASSERT(
        package_core.x < COORD_LIMIT && package_core.y < COORD_LIMIT,
        error::RuntimeError,
        fmt::format(
            "Core ({}, {}) is at package ({}, {}), outside the {} by {} frame an endpoint word can "
            "carry.",
            core.x,
            core.y,
            package_core.x,
            package_core.y,
            COORD_LIMIT,
            COORD_LIMIT));

    const auto& selectors = selectors_[static_cast<size_t>(window_class)];
    const auto entry = selectors.find(pack_coord(package_core));
    UMD_ASSERT(
        entry != selectors.end(),
        error::RuntimeError,
        fmt::format("Core ({}, {}) type {} has no endpoint in this ATT map.", core.x, core.y, to_str(core_type)));

    const Window& window = map_.windows[static_cast<size_t>(window_class)];
    UMD_ASSERT(
        window.transfer_supported(offset, size),
        error::RuntimeError,
        fmt::format(
            "A {} byte transfer at offset 0x{:x} runs past the 0x{:x} byte slot of core ({}, {}), so it would "
            "reach a different core.",
            size,
            offset,
            window.local_address_limit(),
            core.x,
            core.y));

    return window.make_address(entry->second, offset);
}

tt_xy_pair EndpointResolver::package_coordinate(tt_xy_pair core) const {
    return {core.x + map_.package_offset_x, core.y + map_.package_offset_y};
}

uint64_t resolve_core(
    const EndpointResolver& resolver,
    const SocDescriptor& soc_descriptor,
    const CoreCoord& core,
    uint64_t offset,
    uint64_t size) {
    // A LITERAL coordinate is device-ready by contract, so it is already in the descriptor's frame.
    const tt_xy_pair descriptor_core = core.coord_system == CoordSystem::LITERAL
                                           ? tt_xy_pair(core.x, core.y)
                                           : tt_xy_pair(soc_descriptor.translate_coord_to(core, CoordSystem::NOC0));

    const CoreType core_type = core.core_type == CoreType::UNSPECIFIED
                                   ? soc_descriptor.get_coord_at(descriptor_core, CoordSystem::NOC0).core_type
                                   : core.core_type;

    return resolver.resolve(descriptor_core, core_type, offset, size);
}

std::optional<uint64_t> resolve_io_window(
    const EndpointResolver& resolver,
    const SocDescriptor& soc_descriptor,
    const CoreCoord& core,
    WindowFlags flags,
    IoOrdering /*ordering*/,
    uint64_t offset) {
    // Currently unicast, and atomic and snoop writes to a worker's L1, in any ordering.
    const WindowFlags direction = flags & WindowFlags::DirectionMask;
    const WindowFlags type = flags & ~WindowFlags::DirectionMask;
    if (direction == WindowFlags::MulticastWrite ||
        (type != WindowFlags::None && type != WindowFlags::Atomic && type != WindowFlags::Snoop)) {
        return std::nullopt;
    }
    const uint64_t address = resolve_core(resolver, soc_descriptor, core, offset, /*size=*/1);
    if (type == WindowFlags::None) {
        return address;
    }
    const MapData& map = resolver.map();
    const Window& worker = map.windows[static_cast<size_t>(WindowClass::WORKER)];
    const bool atomic = type == WindowFlags::Atomic;
    const uint64_t compare = atomic ? map.worker_atomic_compare : map.worker_snoop_compare;
    const bool misaligned_atomic = atomic && offset % ATOMIC_ALIGNMENT != 0;
    if (direction == WindowFlags::UnicastRead || misaligned_atomic || compare == 0 || !worker.matches(address)) {
        return std::nullopt;
    }
    return compare + (address - worker.compare);
}

uint64_t resolve_translated(
    const EndpointResolver& resolver,
    const SocDescriptor& soc_descriptor,
    tt_xy_pair core,
    uint64_t offset,
    uint64_t size) {
    const CoreCoord core_coord = soc_descriptor.get_coord_at(core, CoordSystem::TRANSLATED);
    return resolve_core(resolver, soc_descriptor, core_coord, offset, size);
}

}  // namespace tt::umd::att
