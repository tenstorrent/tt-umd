// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <fmt/format.h>

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <type_traits>

#include "tt-umd/types/noc_id.hpp"
#include "tt-umd/types/xy_pair.hpp"

namespace tt::umd {

/**
 * @brief Host memory caching strategy for an IoWindow.
 */
enum class HostMemoryCaching {
    WC,  ///< Write-Combining — bypasses cache, batches small writes into bus bursts. Higher throughput, relaxed
         ///< ordering.
    UC,  ///< Uncacheable — bypasses cache, every access hits hardware immediately. Strict ordering.
};

/**
 * @brief Transaction ordering mode for an IoWindow target.
 *
 * The enumerator values intentionally match the TLB hardware encoding in tlb_data, so that
 * translating between the two is a cast rather than a switch.
 */
enum class IoOrdering : uint8_t {
    RELAXED = 0,  ///< No ordering guarantees between transactions.
    STRICT = 1,   ///< Transactions complete in issue order.
    POSTED = 2,   ///< Writes are posted; no completion acknowledgement.

    // Pre-spec spellings, kept until external users migrate.
    Relaxed [[deprecated("Use IoOrdering::RELAXED")]] = RELAXED,
    Strict [[deprecated("Use IoOrdering::STRICT")]] = STRICT,
    Posted [[deprecated("Use IoOrdering::POSTED")]] = POSTED,
};

inline std::string to_str(IoOrdering ordering) {
    switch (ordering) {
        case IoOrdering::RELAXED:
            return "RELAXED";
        case IoOrdering::STRICT:
            return "STRICT";
        case IoOrdering::POSTED:
            return "POSTED";
    }
    return "Unknown";
}

/**
 * @brief Type-safe transaction attributes for an IoWindow target.
 *
 * Bits 2-3 form the direction field, holding the traffic the mapping carries until it is configured
 * again. A mapping reconfigured before every transfer can commit to one direction, which lets an
 * implementation route reads and writes over separate interconnect resources and so keep writes to a
 * target ordered against each other. Zero — the default — is bidirectional: a mapping that serves
 * both without being configured in between, and so cannot be given a resource of its own.
 * Implementations with nothing to gain from the distinction ignore the field.
 */
enum class WindowFlags : uint32_t {
    None = 0,
    Atomic = 1 << 0,        ///< Issue transaction as atomic on the target interconnect.
    Snoop = 1 << 1,         ///< Mark transaction as snoopable for cache coherency.
    NonCacheable = 1 << 4,  ///< Mark transaction as non-cacheable. Only windows that support it honor it.

    Bidirectional = 0 << 2,   ///< Mapping serves both reads and writes. Default.
    UnicastWrite = 1 << 2,    ///< Mapping serves writes to a single core.
    UnicastRead = 2 << 2,     ///< Mapping serves reads from a single core.
    MulticastWrite = 3 << 2,  ///< Mapping serves writes to a core range.
    DirectionMask = 3 << 2,   ///< Selects the direction field out of a set of flags.
};

constexpr WindowFlags operator|(WindowFlags lhs, WindowFlags rhs) noexcept {
    return static_cast<WindowFlags>(
        static_cast<std::underlying_type_t<WindowFlags>>(lhs) | static_cast<std::underlying_type_t<WindowFlags>>(rhs));
}

constexpr WindowFlags operator&(WindowFlags lhs, WindowFlags rhs) noexcept {
    return static_cast<WindowFlags>(
        static_cast<std::underlying_type_t<WindowFlags>>(lhs) & static_cast<std::underlying_type_t<WindowFlags>>(rhs));
}

constexpr WindowFlags operator~(WindowFlags val) noexcept {
    return static_cast<WindowFlags>(~static_cast<std::underlying_type_t<WindowFlags>>(val));
}

constexpr WindowFlags& operator|=(WindowFlags& lhs, WindowFlags rhs) noexcept {
    lhs = lhs | rhs;
    return lhs;
}

constexpr WindowFlags& operator&=(WindowFlags& lhs, WindowFlags rhs) noexcept {
    lhs = lhs & rhs;
    return lhs;
}

/**
 * @brief Device-side target for an IoWindow: core(s), address, optional NOC, and transaction flags.
 */
struct TargetIoWindowConfig {
    /// Target core, or a corner of a multicast grid (top-left on NOC0, bottom-right on NOC1).
    tt_xy_pair core_start;
    /// Opposite corner of a multicast grid (bottom-right on NOC0, top-left on NOC1), or nullopt for unicast.
    std::optional<tt_xy_pair> core_end = std::nullopt;
    uint64_t addr;  ///< Destination address on the target core(s).
    /// Routing selection, or nullopt to route over the NOC selected for this thread.
    std::optional<NocId> noc = std::nullopt;
    WindowFlags flags = WindowFlags::None;  ///< Transaction attributes, including the direction field.
};

/**
 * @brief Host-side properties for an IoWindow.
 *
 * Controls the host memory caching strategy and requested window size.
 * A size of 0 is valid and delegates the window size selection to the concrete implementation.
 */
struct HostIoWindowConfig {
    HostMemoryCaching mapping = HostMemoryCaching::WC;
    size_t size = 0;
};

}  // namespace tt::umd

template <>
struct fmt::formatter<tt::umd::IoOrdering> : fmt::formatter<std::string> {
    auto format(tt::umd::IoOrdering ordering, fmt::format_context& ctx) const {
        return fmt::formatter<std::string>::format(tt::umd::to_str(ordering), ctx);
    }
};
