// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <array>
#include <cstdint>
#include <optional>
#include <unordered_map>

#include "tt-umd/coordinates/att/att_map.hpp"
#include "tt-umd/types/core_coordinates.hpp"
#include "tt-umd/types/io_window_config.hpp"
#include "tt-umd/types/xy_pair.hpp"

namespace tt::umd {

class SocDescriptor;

}

namespace tt::umd::att {

/**
 * Resolves a target core and a core-local offset into the single flat address the Quasar NOC ATT
 * needs to reach it.
 *
 * Wormhole and Blackhole carry the destination core out of band, leaving the address on the wire
 * core-local. Quasar is the opposite: the ATT resolves a flat address into a destination core plus
 * a local address, so the driver folds the coordinate into the address.
 */
class EndpointResolver {
public:
    /** @param map Window and selector tables for the target product. */
    explicit EndpointResolver(const MapData& map);

    /**
     * Flat address reaching @p core at core-local byte offset @p offset for a transfer of
     * @p size bytes.
     *
     * @param core Target core, in the frame the soc descriptor uses.
     * @param core_type Selects the window. Inferring it from the coordinate instead is ambiguous:
     *                  the D2D ingress rows overlap coordinates that legitimately belong to
     *                  another window. Where the map populates a CCE role and declares its
     *                  MapData::local_range, the offset also chooses: on a DRAM core, an offset in
     *                  the DRAM_CCE_CTRL or DRAM_CCE_L1 range selects that role, else DRAM; on an eth
     *                  core, an offset in the ETH_CCE_CTRL range selects it, else ETH_CCE_L1 when the
     *                  map populates it, else FULL_TILE. The range base is subtracted, then the row's
     *                  MapData::native_base rule applies.
     * @throws error::RuntimeError if the core has no window in this map, or the transfer would
     *         run past the target's slot.
     */
    uint64_t resolve(tt_xy_pair core, CoreType core_type, uint64_t offset, uint64_t size) const;

    /** The map this resolver resolves through. */
    const MapData& map() const { return map_; }

private:
    MapData map_;

    /**
     * Each window's endpoint words inverted into a coordinate lookup, built once at construction.
     * Indexed by WindowClass, like map_.windows and map_.endpoint_words, so one index names a
     * window, the rows it resolves through, and the inverse of those rows.
     */
    std::array<std::unordered_map<uint16_t, uint32_t>, WINDOW_CLASS_COUNT> selectors_;
};

/**
 * Resolve @p core against @p resolver, taking the coordinate frame and the core type from
 * @p soc_descriptor.
 *
 * A coordinate that arrives already translated carries no core type, so the type is read back from
 * the descriptor. Both forms of the same core must reach one address: a client hands the host a
 * translated coordinate, and the host resolves it exactly as it resolves its own.
 */
uint64_t resolve_core(
    const EndpointResolver& resolver,
    const SocDescriptor& soc_descriptor,
    const CoreCoord& core,
    uint64_t offset,
    uint64_t size);

/**
 * Flat address for a transfer at an already-translated coordinate (the frame NOC accesses carry).
 * The coordinate is converted to the descriptor's frame before the map lookup, so the result does
 * not rely on the two frames coinciding. The host path and the RTL-sim TLB windows both use this.
 */
uint64_t resolve_translated(
    const EndpointResolver& resolver,
    const SocDescriptor& soc_descriptor,
    tt_xy_pair core,
    uint64_t offset,
    uint64_t size);

/**
 * Flat address of @p offset in @p core's memory for an IoWindow with @p flags and @p ordering, or
 * nullopt when the map has no window for them: currently unicast, and an atomic write to a
 * 16-byte-aligned word of a worker's L1 where the map has an atomic window. The core is resolved as
 * resolve_core() does.
 *
 * The windows don't depend on @p ordering: an atomic window is posted, whichever ordering is asked for.
 */
std::optional<uint64_t> resolve_io_window(
    const EndpointResolver& resolver,
    const SocDescriptor& soc_descriptor,
    const CoreCoord& core,
    WindowFlags flags,
    IoOrdering ordering,
    uint64_t offset);

}  // namespace tt::umd::att
