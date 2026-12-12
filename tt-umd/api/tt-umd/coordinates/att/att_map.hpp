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
 * DRAM_CCE_L1, DRAM_CCE_CTRL and ETH_CCE_CTRL are selected on a DRAM or eth core by an offset in
 * their MapData::local_range. ETH_CCE_L1 is an eth core's default role where the map populates it.
 * See EndpointResolver::resolve. A role whose endpoint table is empty is absent from the map.
 *
 * COUNT doubles as the window array extent.
 */
enum class WindowClass : uint8_t {
    WORKER = 0,
    DRAM,
    FULL_TILE,
    DRAM_CCE_L1,    // SRAM of the CCE behind a DRAM core
    DRAM_CCE_CTRL,  // that CCE's control registers
    ETH_CCE_L1,     // SRAM of the CCE that an eth core is
    ETH_CCE_CTRL,   // that CCE's control registers

    COUNT,
};

inline constexpr size_t WINDOW_CLASS_COUNT = static_cast<size_t>(WindowClass::COUNT);

/** Marks an endpoint table row the map leaves unprogrammed. No core can carry this coordinate. */
inline constexpr uint16_t ENDPOINT_UNPOPULATED = 0xffff;

/** A range of core-local offsets that selects a role. */
struct LocalRange {
    uint64_t base = 0;
    /** 0: the role is not reached through a core-local range. */
    uint64_t size = 0;

    constexpr bool contains(uint64_t offset) const { return size != 0 && offset >= base && offset - base < size; }
};

/**
 * One product's ATT map, as pure data: either a transcription of the generated map the firmware
 * programs into the device, or, for a product with no such table, host-side fixed address offsets
 * in the same form. The resolver is the only code that interprets it, so supporting another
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
     * Per endpoint row, the core-local offset at which that core's own software sees the start of
     * its slot; an empty table or a missing row means 0. A transfer at or above it that fits the slot
     * once it is subtracted has it subtracted, so the offsets x and native_base + x reach the same word.
     */
    std::array<Table<uint64_t>, WINDOW_CLASS_COUNT> native_base = {};

    /**
     * Per role, the core-local offsets of a DRAM or eth core that select it. The range base is
     * subtracted before the offset reaches the window. A role with no range is not selected this way.
     */
    std::array<LocalRange, WINDOW_CLASS_COUNT> local_range = {};
};

}  // namespace tt::umd::att
