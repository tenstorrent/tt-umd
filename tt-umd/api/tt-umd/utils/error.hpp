// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <stdexcept>
#include <string>
#include <utility>

#include "tt-umd-utils/error.hpp"

namespace tt::umd::error {

namespace detail {
// The device (and NOC) of the MMIO op that the current thread is about to abort with DeviceTimeoutError. The per-op
// timeout guard has no device context, so the device's hang check records it here right before it confirms the hang;
// the guard throws on the same thread immediately after, and DeviceTimeoutError takes (and clears) it.
inline thread_local std::string mmio_timeout_device;
}  // namespace detail

// Called by a device's hang check when it confirms a hang, e.g. "PCIe device ID 17, NOC0".
inline void set_mmio_timeout_device(std::string device) { detail::mmio_timeout_device = std::move(device); }

/**
 * @brief Exception thrown when a SIGBUS signal is intercepted.
 * This indicates a hardware access error, likely due to a reset or
 * hanging device while accessing mapped memory.
 */
class SigbusError : public std::runtime_error {
public:
    explicit SigbusError(const std::string& message) : std::runtime_error(message) {}
};

/**
 * @brief Structured metadata for a host-side MMIO operation that overran its budget.
 *
 * Carries the timing and progress context of the timed-out transfer. operation is an owned
 * std::string, so callers may pass temporaries safely. The IO routine that timed out is
 * recoverable from the exception's captured stack trace, so it is not duplicated here.
 */
struct DeviceTimeoutData {
    std::string operation;                ///< The individual op that overran (e.g. "store").
    std::size_t op_bytes = 0;             ///< Size in bytes of the single op that overran.
    std::chrono::nanoseconds delta{0};    ///< Wall-clock time the op actually took.
    std::chrono::milliseconds budget{0};  ///< Configured per-op budget that was exceeded.
    std::size_t bytes_remaining = 0;      ///< Bytes still to transfer when the budget elapsed.
    std::size_t total_bytes = 0;          ///< Total bytes of the overall transfer.
};

/**
 * @brief Error raised when a host-side MMIO operation exceeds its configured wall-clock budget.
 *
 * Distinct from SigbusError: SigbusError indicates the platform's PCIe completion timeout fired
 * (a hardware-detected fault), whereas DeviceTimeoutError indicates a software budget elapsed —
 * typically because writes were piling up against a slow or dead NOC before SIGBUS could fire.
 * Keeping them separate lets callers branch on retry policy.
 */
struct DeviceTimeoutError : public UmdError<DeviceTimeoutData> {
    DeviceTimeoutError(
        const std::string& operation,
        std::size_t op_bytes,
        std::chrono::nanoseconds delta,
        std::chrono::milliseconds budget,
        std::size_t bytes_remaining,
        std::size_t total_bytes) :
        UmdError<DeviceTimeoutData>(
            format_message(operation, op_bytes, delta, budget, bytes_remaining, total_bytes),
            DeviceTimeoutData{operation, op_bytes, delta, budget, bytes_remaining, total_bytes}) {}

private:
    static std::string format_message(
        const std::string& operation,
        std::size_t op_bytes,
        std::chrono::nanoseconds delta,
        std::chrono::milliseconds budget,
        std::size_t bytes_remaining,
        std::size_t total_bytes) {
        // Report in microseconds: the budget is in whole ms but a sub-ms overrun (or a 0 ms budget)
        // would otherwise truncate to "took 0 ms", under-reporting the elapsed time for diagnostics.
        const auto delta_us = std::chrono::duration_cast<std::chrono::microseconds>(delta).count();
        std::string device = std::exchange(detail::mmio_timeout_device, std::string());
        return "MMIO per-op timeout" + (device.empty() ? std::string() : " on " + device) + ": " +
               std::to_string(op_bytes) + "B " + operation + " took " + std::to_string(delta_us) +
               " us (budget=" + std::to_string(budget.count()) + " ms), " + std::to_string(bytes_remaining) + " of " +
               std::to_string(total_bytes) + " bytes remaining.";
    }
};

}  // namespace tt::umd::error
