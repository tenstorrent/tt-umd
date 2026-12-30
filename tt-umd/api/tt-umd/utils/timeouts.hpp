// SPDX-FileCopyrightText: © 2025 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <chrono>

namespace tt::umd::timeout {
inline constexpr auto NON_MMIO_RW_TIMEOUT = std::chrono::milliseconds(5'000);

// How long a simulation client waits on a simulation server's socket before the server has answered
// once. Guards against a server that is bound but not yet serving -- a client can connect (the listen
// backlog accepts it) and would otherwise block forever waiting for a response. Not applied once the
// server serves: a large read from an RTL simulator can take minutes.
inline constexpr auto SIMULATION_SOCKET_TIMEOUT = std::chrono::milliseconds(30'000);

// How long starting an RTL simulator run waits for the simulator's ack on each socket. Covers job
// scheduling and model load on an emulator (about 90 s when healthy, but in CI the emulation is a
// downstream pipeline queued for a Zebu board, which tt-umd-simulators' trigger waits up to 1 h for);
// a run that never acks, e.g. a model that fails to load, otherwise blocks UMD forever.
// The TT_UMD_RTL_SIM_ACK_TIMEOUT_S environment variable (seconds) overrides it.
inline constexpr auto RTL_SIM_ACK_TIMEOUT = std::chrono::minutes(60);

// Default per-op budget for a single host-side MMIO (TLB-mapped) transfer, overridable at runtime via
// MmioTimeoutConfig::set_op_timeout. A healthy MMIO op is microseconds; 2 ms sits well above that yet far
// below the ~700 ms latency of a read on a hung NOC, so genuine hangs are still caught promptly. A slow-
// but-healthy op that overruns this budget is not aborted: on a window with a hang detector the overrun is
// vetoed once the liveness probe reads a healthy value, and on a window without one every overrun is
// treated as a false alarm (see SiliconTlbWindow). This makes the budget robust to a low value even on a
// contended/virtualized host (e.g. a viommu CI runner) where a single op can take several ms.
inline constexpr auto MMIO_OP_TIMEOUT = std::chrono::milliseconds(2);

inline constexpr auto DMA_TIMEOUT = std::chrono::seconds(10);

inline constexpr auto FIRMWARE_MESSAGE_TIMEOUT = std::chrono::milliseconds(1'000);
// ARC clears the interrupt trigger bit quickly; this just guards against concurrent
// processes/threads opening clusters, which causes KMD to send ARC messages that
// may leave the trigger bit set momentarily.
inline constexpr auto FIRMWARE_TRIGGER_CLEAR_TIMEOUT = std::chrono::milliseconds(5);
inline constexpr auto FIRMWARE_STARTUP_TIMEOUT = std::chrono::milliseconds(300'000);
inline constexpr auto FIRMWARE_POST_RESET_TIMEOUT = std::chrono::milliseconds(1'000);
inline constexpr auto FIRMWARE_LONG_POST_RESET_TIMEOUT = std::chrono::milliseconds(300'000);

inline constexpr auto DRAM_TRAINING_TIMEOUT = std::chrono::milliseconds(300'000);
// A working core echoes the barrier value back in well under a millisecond, so 1 s is enough even on
// a loaded host, and a core that never echoes it fails in 1 s instead of hanging.
inline constexpr auto MEMBAR_SYNC_TIMEOUT = std::chrono::milliseconds(1'000);
inline constexpr auto ETH_QUEUE_ENABLE_TIMEOUT = std::chrono::milliseconds(30'000);
inline constexpr auto ETH_TRAINING_TIMEOUT = std::chrono::milliseconds(900'000);
inline constexpr auto ETH_STARTUP_TIMEOUT = std::chrono::milliseconds(10'000);
// Note: This was formerly 5ms, and it made some of our tests fail even when ETH was running.
// If adjusting, stress test using our whole test suite to see if the timeout is sufficient.
inline constexpr auto ETH_HEARTBEAT_TIMEOUT = std::chrono::milliseconds(50);

inline constexpr auto AICLK_TIMEOUT = std::chrono::milliseconds(200);

inline constexpr auto TELEMETRY_INIT_TIMEOUT = std::chrono::milliseconds(1'000);

inline constexpr auto WARM_RESET_M3_TIMEOUT = std::chrono::milliseconds(20'000);
inline constexpr auto WARM_RESET_REAPPEAR_POLL_INTERVAL = std::chrono::milliseconds(100);
inline constexpr auto WARM_RESET_MARKER_TIMEOUT = std::chrono::milliseconds(5'000);
inline constexpr auto WARM_RESET_DEVICES_REAPPEAR_TIMEOUT = std::chrono::milliseconds(10'000);

inline constexpr auto UBB_WARM_RESET_TIMEOUT = std::chrono::milliseconds(100'000);
inline constexpr auto BH_WARM_RESET_TIMEOUT = std::chrono::milliseconds(2'000);

// Poll cadence for the firmware waits (firmware ready, ETH and DRAM training). These can take seconds,
// so spin only during the first millisecond in case the firmware is already done, otherwise poll.
inline constexpr auto FIRMWARE_BUSY_POLL_WINDOW = std::chrono::microseconds(1'000);
inline constexpr auto FIRMWARE_POLL_INTERVAL = std::chrono::microseconds(10);
}  // namespace tt::umd::timeout
