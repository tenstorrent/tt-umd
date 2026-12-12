// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <cstddef>
#include <cstdint>

#include "tt-umd/coordinates/att/att_map.hpp"

/**
 * Package addresses (SPA) computed from a package's SPA table, so that no SPA value is held
 * anywhere but in the table. Each returns the start of one slot; @p map is the package's SPA table.
 */
namespace tt::umd::att::spa {

namespace detail {

constexpr const Window& window(const MapData& map, WindowClass role) { return map.windows[static_cast<size_t>(role)]; }

}  // namespace detail

/** One 8 GiB GDDR window of Mimir @p instance, seen through its D2D port @p d2d_view. */
constexpr uint64_t gddr(const MapData& map, uint32_t d2d_view, uint32_t instance) {
    return detail::window(map, WindowClass::DRAM).make_address(instance + 16 * d2d_view, 0);
}

constexpr uint64_t gddr_size(const MapData& map) {
    return detail::window(map, WindowClass::DRAM).local_address_limit();
}

constexpr uint64_t mimir_cce_sram(const MapData& map, uint32_t instance, uint32_t cce) {
    return detail::window(map, WindowClass::DRAM_CCE_L1).make_address(2 * instance + cce, 0);
}

constexpr uint64_t mimir_config(const MapData& map, uint32_t instance) {
    return detail::window(map, WindowClass::FULL_TILE).make_address(instance, 0);
}

/** SRAM of CCE @p cce of Keraunos HSIO tile @p hsio. */
constexpr uint64_t hsio_cce_sram(const MapData& map, uint32_t hsio, uint32_t cce) {
    return detail::window(map, WindowClass::ETH_CCE_L1).make_address(16 * (hsio + 1) + 10 + cce, 0);
}

}  // namespace tt::umd::att::spa
