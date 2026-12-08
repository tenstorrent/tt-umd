// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <fmt/format.h>

#include <chrono>
#include <cstdint>
#include <optional>
#include <vector>

#include "tt-umd/types/cluster_descriptor_types.hpp"
#include "tt-umd/types/eth_training_status.hpp"
#include "tt-umd/types/noc_id.hpp"
#include "tt-umd/types/power_state.hpp"
#include "tt-umd/types/xy_pair.hpp"
#include "tt-umd/utils/error.hpp"

namespace tt::umd {

/**
 * @brief Result of a firmware command execution.
 *
 * Bundles the exit code and any return values from the firmware into a single return type,
 * eliminating the need for out-parameters.
 */
struct DeviceCommandResult {
    uint32_t exit_code = 0;
    std::vector<uint32_t> return_values;
};

/**
 * @brief Requested clock state for a device.
 */
enum class ClockState {
    BUSY,  ///< Maximum AICLK frequency.
    IDLE,  ///< Minimum AICLK frequency.
};

/**
 * @brief Interface to the device's management firmware.
 *
 * Owns the interaction with the firmware running on the device's management processor: waiting for
 * it to boot, issuing commands, and reading the state it publishes. TTDevice forwards the
 * firmware-backed parts of its API here; the implementations are built from protocol interfaces
 * rather than a TTDevice, so they carry no dependency on the facade.
 *
 * The interface grows one capability at a time, each added together with the TTDevice code it
 * replaces, so every addition is reviewable as a move.
 */
class DeviceFirmware {
public:
    virtual ~DeviceFirmware() = default;

    /**
     * @brief Performs the firmware initialization.
     *
     * Blocks until the management firmware reports it has booted.
     *
     * @param timeout_ms Maximum time to wait for the firmware to become ready.
     * @param noc_id NOC to route the status reads over.
     * @throws error::FirmwareStartupError if the firmware does not come up within the timeout.
     */
    virtual void init_firmware(
        std::chrono::milliseconds timeout_ms, [[maybe_unused]] NocId noc_id = NocId::DEFAULT_NOC) = 0;

    /**
     * @brief Sends a command to the management firmware and waits for the result.
     * @param msg_code Command identifier understood by the firmware.
     * @param args Arguments for the command.
     * @param timeout Timeout for the command to complete.
     * @param noc_id NOC to route through.
     * @return DeviceCommandResult The exit code and any return values.
     * @throws error::UninitializedDeviceError if the implementation has no way to reach the firmware
     * before init_firmware() has run -- where the transport is itself built from something the
     * firmware publishes during boot, rather than being readable from reset.
     */
    virtual DeviceCommandResult send_device_command(
        uint32_t msg_code,
        const std::vector<uint32_t> &args,
        std::chrono::milliseconds timeout,
        [[maybe_unused]] NocId noc_id = NocId::DEFAULT_NOC) = 0;

    /**
     * @brief Sets the device clock frequency.
     *
     * Distinct from a power-state change: this drives AICLK through the firmware, then waits for
     * the clock to settle near the target before returning.
     *
     * @param state The target clock state.
     * @param noc_id NOC to route through (if the feature is routed through NOC).
     */
    virtual void set_clock_state(ClockState state, [[maybe_unused]] NocId noc_id = NocId::DEFAULT_NOC) = 0;

    /**
     * @brief Requests a hardware power domain state change.
     *
     * Distinct from set_clock_state(): this manages power domains rather than the clock frequency.
     *
     * @param state The requested power state.
     * @param noc_id NOC to route through (if the feature is routed through NOC).
     */
    virtual void set_power_state(PowerState state, [[maybe_unused]] NocId noc_id = NocId::DEFAULT_NOC) = 0;

    /**
     * @brief Queries whether NOC address translation is active on this chip.
     * @param noc_id NOC to route through.
     * @return true if translation is enabled.
     */
    virtual bool get_noc_translation_enabled([[maybe_unused]] NocId noc_id = NocId::DEFAULT_NOC) = 0;

    /**
     * @brief Queries the chip's physical identity and configuration.
     * @param noc_id NOC to route through.
     * @return ChipInfo Harvesting masks, board identity, and NOC translation state.
     * @throws error::UninitializedDeviceError if init_firmware() has not run: the answers come from
     * state the firmware publishes.
     */
    virtual ChipInfo get_chip_info([[maybe_unused]] NocId noc_id = NocId::DEFAULT_NOC) = 0;

    /**
     * @brief Returns the NOC coordinate of the management firmware core.
     * @param noc_id NOC to resolve the coordinate for.
     */
    virtual tt_xy_pair get_firmware_noc_coord([[maybe_unused]] NocId noc_id = NocId::DEFAULT_NOC) const = 0;

    /**
     * @brief Waits for an Ethernet core to complete link training.
     * @param eth_core Target Ethernet core coordinate, resolved for noc_id.
     * @param timeout_ms Maximum time to wait.
     * @param noc_id NOC to route through.
     * @return true if training completed within the timeout.
     */
    virtual bool wait_eth_core_training(
        tt_xy_pair eth_core,
        std::chrono::milliseconds timeout_ms,
        [[maybe_unused]] NocId noc_id = NocId::DEFAULT_NOC) = 0;

    /**
     * @brief Reads the current link training status of an Ethernet core.
     * @param eth_core Target Ethernet core coordinate, resolved for noc_id.
     * @param noc_id NOC to route through.
     * @return EthTrainingStatus The current training state.
     */
    virtual EthTrainingStatus get_eth_core_training_status(
        tt_xy_pair eth_core, [[maybe_unused]] NocId noc_id = NocId::DEFAULT_NOC) = 0;

    /**
     * @brief Waits for a DRAM channel to complete training.
     * @param dram_channel The DRAM channel index to wait on.
     * @param timeout_ms Maximum time to wait.
     * @param noc_id NOC to route through.
     * @return true if training completed within the timeout.
     */
    virtual bool wait_dram_channel_training(
        uint32_t dram_channel,
        std::chrono::milliseconds timeout_ms,
        [[maybe_unused]] NocId noc_id = NocId::DEFAULT_NOC) = 0;

    /**
     * @brief Reads the current training status of a DRAM channel.
     *
     * Optional to implement: the default reports the status as unavailable by throwing, since every
     * DramTrainingStatus value would claim a state the firmware never reported, and IN_PROGRESS would keep a
     * polling caller waiting. Per-channel status is available through
     * FirmwareInfoProvider::get_dram_training_status().
     *
     * @param dram_channel The DRAM channel index to query.
     * @param noc_id NOC to route through.
     * @return DramTrainingStatus The current training state.
     * @throws error::RuntimeError if the implementation does not provide the status.
     */
    virtual DramTrainingStatus get_dram_channel_training_status(
        uint32_t dram_channel, [[maybe_unused]] NocId noc_id = NocId::DEFAULT_NOC) {
        UMD_THROW(error::RuntimeError, fmt::format("DRAM channel {} training status is not available.", dram_channel));
    }

    /**
     * @brief Retrieves the address of the runtime telemetry buffer.
     * @param noc_id NOC to route through.
     * @return std::optional<uint64_t> NOC address of the runtime telemetry buffer on the ARC core, usable
     * directly for reads/writes to the ARC core. 0 if firmware has not published the buffer.
     */
    virtual std::optional<uint64_t> get_runtime_telemetry_buffer_address(
        [[maybe_unused]] NocId noc_id = NocId::DEFAULT_NOC) = 0;

    /**
     * @brief Retrieves the size of the runtime telemetry buffer.
     * @param noc_id NOC to route through.
     * @return std::optional<uint32_t> Size of the runtime telemetry buffer.
     */
    virtual std::optional<uint32_t> get_runtime_telemetry_buffer_size(
        [[maybe_unused]] NocId noc_id = NocId::DEFAULT_NOC) = 0;

    /**
     * @brief Reads the free-running reference clock counter the management processor exposes.
     *
     * Served here because the counter lives in the ARC reset unit, reached through this component's
     * register windows; the facade would otherwise need per-arch routing of its own.
     *
     * @param noc_id NOC to route through, where the access goes over a NOC.
     * @return uint64_t The current reference clock tick count.
     */
    virtual uint64_t get_refclk_counter([[maybe_unused]] NocId noc_id = NocId::DEFAULT_NOC) = 0;

    /**
     * @brief Reads the trained link speed of an Ethernet core, in Gbps.
     * @param eth_core Target Ethernet core coordinate, resolved for noc_id.
     * @param noc_id NOC to route through.
     * @return Speed if the port is up and training passed; nullopt otherwise or if not supported.
     */
    virtual std::optional<uint32_t> get_eth_core_train_speed(
        tt_xy_pair eth_core, [[maybe_unused]] NocId noc_id = NocId::DEFAULT_NOC) = 0;

    /**
     * @brief Reads the target link speed from the Ethernet core boot params, in Gbps.
     * Set by ETH firmware at boot, so it is read in any port state.
     * Without running ETH firmware the value is undefined.
     * @param eth_core Target Ethernet core coordinate, resolved for noc_id.
     * @param noc_id NOC to route through.
     * @return Target speed; nullopt if not supported.
     */
    virtual std::optional<uint32_t> get_eth_core_target_speed(
        tt_xy_pair eth_core, [[maybe_unused]] NocId noc_id = NocId::DEFAULT_NOC) = 0;
};

}  // namespace tt::umd
