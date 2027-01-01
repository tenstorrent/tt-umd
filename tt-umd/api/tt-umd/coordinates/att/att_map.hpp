// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <array>
#include <cstddef>
#include <cstdint>

#include "tt-umd/coordinates/att/att_window.hpp"

namespace tt::umd::att {

/**
 * A pointer and a count over a transcribed table, deduced from the array so no length is spelled by
 * hand. Stands in for std::span, which UMD cannot use until C++20.
 */
template <typename T>
struct Table {
    const T* data = nullptr;
    uint32_t count = 0;

    constexpr Table() = default;

    template <size_t N>
    constexpr Table(const T (&array)[N]) : data(array), count(N) {}

    constexpr const T& operator[](uint32_t index) const { return data[index]; }

    constexpr uint32_t size() const { return count; }

    constexpr bool empty() const { return count == 0; }
};

/**
 * The role a window plays in a map.
 *
 * FULL_TILE is a tile's config aperture: the control registers every tile exposes, as opposed to
 * the L1 a worker exposes through WORKER. A NEO tile appears in both, reached through whichever
 * window matches the address.
 *
 * COUNT doubles as the window array extent.
 */
enum class WindowClass : uint8_t {
    WORKER = 0,
    DRAM,
    FULL_TILE,

    COUNT,
};

inline constexpr size_t WINDOW_CLASS_COUNT = static_cast<size_t>(WindowClass::COUNT);

/** Marks an endpoint table row the map leaves unprogrammed. No core can carry this coordinate. */
inline constexpr uint16_t ENDPOINT_UNPOPULATED = 0xffff;

/**
 * One product's ATT map, as pure data. Every field is transcribed from the generated map the
 * firmware programs; the resolver is the only code that interprets it, so supporting another
 * product is adding data rather than adding a branch.
 */
struct MapData {
    /** Window per role, indexed by WindowClass. */
    std::array<Window, WINDOW_CLASS_COUNT> windows;

    /**
     * Each window's endpoint table, one packed (y << 6) | x word per selector, in the POR package
     * frame and laid out as the hardware register file holds it. Slot order follows the POR
     * endpoint table rather than the mesh geometry, so nothing but the table can say which slot a
     * core occupies.
     */
    std::array<Table<uint16_t>, WINDOW_CLASS_COUNT> endpoint_words;

    /** Added to a soc descriptor coordinate to reach the POR package frame the tables use. */
    uint32_t package_offset_x;
    uint32_t package_offset_y;
    /**
     * Base of the WORKER window's posted-atomic copy: the same selectors and offsets at this compare,
     * where a write atomically increments the target 32-bit word by the written value. 0 when the map
     * has none.
     */
    uint64_t worker_atomic_compare = 0;
    /**
     * Base of the WORKER window's snoop copy: the same selectors and offsets at this compare, where a
     * write is tagged snoopable. 0 when the map has none.
     */
    uint64_t worker_snoop_compare = 0;
};

}  // namespace tt::umd::att
