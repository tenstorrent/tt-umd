// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <fmt/format.h>

#include <optional>
#include <vector>

#include "tt-umd/firmware/firmware_info_provider.hpp"
#include "tt-umd/tt_device/firmware/device_firmware.hpp"
#include "tt-umd/types/arch.hpp"
#include "tt-umd/utils/error.hpp"

namespace tt::umd {

// What a simulated device whose simulator models no management firmware reports: every value is
// unavailable, which the interface spells std::nullopt (or an empty list). The firmware bundle version
// has no "unavailable" form, so it is the default 0.0.0. Getters the interface already defaults to
// "unavailable" are left to it.
class UnreportedFirmwareInfoProvider final : public FirmwareInfoProvider {
public:
    FirmwareBundleVersion get_firmware_version(NocId /*noc_id*/) const override { return FirmwareBundleVersion{}; }

    std::optional<uint32_t> get_eth_fw_version(NocId /*noc_id*/) const override { return std::nullopt; }

    std::optional<SemVer> get_eth_fw_version_semver(NocId /*noc_id*/) const override { return std::nullopt; }

    std::optional<SemVer> get_gddr_fw_version(NocId /*noc_id*/) const override { return std::nullopt; }

    std::optional<SemVer> get_cm_fw_version(NocId /*noc_id*/) const override { return std::nullopt; }

    std::optional<SemVer> get_dm_app_fw_version(NocId /*noc_id*/) const override { return std::nullopt; }

    std::optional<SemVer> get_dm_bl_fw_version(NocId /*noc_id*/) const override { return std::nullopt; }

    std::optional<SemVer> get_tt_flash_version(NocId /*noc_id*/) const override { return std::nullopt; }

    std::optional<uint64_t> get_board_id(NocId /*noc_id*/) const override { return std::nullopt; }

    std::optional<uint8_t> get_asic_location(NocId /*noc_id*/) const override { return std::nullopt; }

    std::optional<double> get_asic_temperature(NocId /*noc_id*/) const override { return std::nullopt; }

    std::optional<double> get_board_temperature(NocId /*noc_id*/) const override { return std::nullopt; }

    std::optional<double> get_thm_limit_shutdown(NocId /*noc_id*/) const override { return std::nullopt; }

    std::optional<double> get_thm_limit_throttle(NocId /*noc_id*/) const override { return std::nullopt; }

    std::optional<uint32_t> get_therm_trip_count(NocId /*noc_id*/) const override { return std::nullopt; }

    std::optional<uint32_t> get_aiclk(NocId /*noc_id*/) const override { return std::nullopt; }

    std::optional<uint32_t> get_clock_freq(NocId /*noc_id*/) const override { return std::nullopt; }

    std::optional<uint32_t> get_axiclk(NocId /*noc_id*/) const override { return std::nullopt; }

    std::optional<uint32_t> get_arcclk(NocId /*noc_id*/) const override { return std::nullopt; }

    std::optional<uint32_t> get_max_clock_freq(NocId /*noc_id*/) const override { return std::nullopt; }

    std::optional<uint32_t> get_min_clock_freq(NocId /*noc_id*/) const override { return std::nullopt; }

    std::optional<uint32_t> get_tdp(NocId /*noc_id*/) const override { return std::nullopt; }

    std::optional<uint32_t> get_tdc(NocId /*noc_id*/) const override { return std::nullopt; }

    std::optional<uint32_t> get_vcore(NocId /*noc_id*/) const override { return std::nullopt; }

    std::optional<uint32_t> get_board_power_limit(NocId /*noc_id*/) const override { return std::nullopt; }

    std::optional<uint32_t> get_fan_speed(NocId /*noc_id*/) const override { return std::nullopt; }

    std::optional<uint32_t> get_fan_rpm(NocId /*noc_id*/) const override { return std::nullopt; }

    std::optional<std::vector<bool>> get_eth_heartbeat_status(NocId /*noc_id*/) const override { return std::nullopt; }

    std::optional<std::vector<bool>> get_eth_retrain_status(NocId /*noc_id*/) const override { return std::nullopt; }

    std::optional<GddrTelemetry> get_aggregated_dram_telemetry(NocId /*noc_id*/) const override { return std::nullopt; }

    std::optional<uint16_t> get_dram_speed(NocId /*noc_id*/) const override { return std::nullopt; }

    std::optional<double> get_current_max_dram_temperature(NocId /*noc_id*/) const override { return std::nullopt; }

    std::optional<uint32_t> get_heartbeat(NocId /*noc_id*/) const override { return std::nullopt; }

    std::vector<DramTrainingStatus> get_dram_training_status(
        uint32_t /*num_dram_channels*/, NocId /*noc_id*/) const override {
        return {};
    }

    std::optional<GddrModuleTelemetry> get_dram_telemetry(GddrModule /*gddr_module*/, NocId /*noc_id*/) const override {
        return std::nullopt;
    }
};

/**
 * @brief Simulation implementation of DeviceFirmware.
 *
 * Simulators run no management firmware, so as the interface grows this implements each operation
 * as the appropriate no-op. Backends that need to differ get their own subclass when that need
 * arrives, not before.
 */
class SimulationDeviceFirmware : public DeviceFirmware {
public:
    /**
     * @brief Builds firmware for a simulated device of the given architecture.
     * @param arch Architecture being simulated; get_chip_info() reports harvesting per architecture.
     */
    explicit SimulationDeviceFirmware(tt::ARCH arch) : arch_(arch) {}

    // A simulated device's firmware is ready by construction, so there is nothing to wait for.
    void init_firmware(
        [[maybe_unused]] std::chrono::milliseconds timeout_ms,
        [[maybe_unused]] NocId noc_id = NocId::DEFAULT_NOC) override {}

    // There is no management firmware to command; report success with no return values so shared
    // flows that issue commands unconditionally keep working against a simulated device.
    DeviceCommandResult send_device_command(
        [[maybe_unused]] uint32_t msg_code,
        [[maybe_unused]] const std::vector<uint32_t>& args,
        [[maybe_unused]] std::chrono::milliseconds timeout,
        [[maybe_unused]] NocId noc_id = NocId::DEFAULT_NOC) override {
        return DeviceCommandResult{};
    }

    // Simulated devices have no controllable clock.
    void set_clock_state(
        [[maybe_unused]] ClockState state, [[maybe_unused]] NocId noc_id = NocId::DEFAULT_NOC) override {}

    // Simulated devices have no power domains to manage.
    void set_power_state(
        [[maybe_unused]] PowerState state, [[maybe_unused]] NocId noc_id = NocId::DEFAULT_NOC) override {}

    // Simulation backends operate on logical/virtual coordinates end-to-end; NOC translation is
    // never applied.
    bool get_noc_translation_enabled([[maybe_unused]] NocId noc_id = NocId::DEFAULT_NOC) override { return false; }

    // A simulator publishes no chip info, so this reports defaults. A Blackhole
    // SocDescriptor needs exactly 2 or 14 ETH channels harvested, so a value has to be assumed; this
    // one serves simulators that can't report their own harvesting (RTL simulation). TTSim reads its
    // harvesting through the architecture's firmware once its backend is up.
    ChipInfo get_chip_info([[maybe_unused]] NocId noc_id = NocId::DEFAULT_NOC) override {
        ChipInfo chip_info{};
        if (arch_ == tt::ARCH::BLACKHOLE) {
            chip_info.harvesting_masks.eth_harvesting_mask = 0x3000;
        }
        return chip_info;
    }

    // A simulated device has no management firmware core; callers that need a coordinate get the origin.
    tt_xy_pair get_firmware_noc_coord([[maybe_unused]] NocId noc_id = NocId::DEFAULT_NOC) const override {
        return tt_xy_pair{};
    }

    // Simulation runs no link training. The RTL backend's deleted TTDevice overrides reported
    // exactly this (no wait, SUCCESS); TTSim's threw "not supported", which nothing reached -- the
    // simulation chip flow never waits on training.
    bool wait_eth_core_training(
        [[maybe_unused]] tt_xy_pair eth_core,
        [[maybe_unused]] std::chrono::milliseconds timeout_ms,
        [[maybe_unused]] NocId noc_id = NocId::DEFAULT_NOC) override {
        return true;
    }

    EthTrainingStatus get_eth_core_training_status(
        [[maybe_unused]] tt_xy_pair eth_core, [[maybe_unused]] NocId noc_id = NocId::DEFAULT_NOC) override {
        return EthTrainingStatus::SUCCESS;
    }

    // No DRAM training in simulation either; report it as never completing rather than lying that
    // it succeeded, matching the "status not available" early-out of the silicon path.
    bool wait_dram_channel_training(
        [[maybe_unused]] uint32_t dram_channel,
        [[maybe_unused]] std::chrono::milliseconds timeout_ms,
        [[maybe_unused]] NocId noc_id = NocId::DEFAULT_NOC) override {
        return false;
    }

    // Same answer as silicon firmware that does not report the status, whose wait also returns false.
    DramTrainingStatus get_dram_channel_training_status(
        uint32_t dram_channel, [[maybe_unused]] NocId noc_id = NocId::DEFAULT_NOC) override {
        UMD_THROW(error::RuntimeError, fmt::format("DRAM channel {} training status is not available.", dram_channel));
    }

    // A simulated device has no ARC reset unit to read the counter from. Throwing matches the "ARC
    // APB access is not supported" failure the read produced before it moved here.
    uint64_t get_refclk_counter([[maybe_unused]] NocId noc_id = NocId::DEFAULT_NOC) override {
        UMD_THROW(error::RuntimeError, "The refclk counter is not available for a simulated device.");
    }

    // Owned here, as an architecture firmware owns its provider, so the model serves both the same way.
    FirmwareInfoProvider* get_firmware_info_provider() { return &info_provider_; }

private:
    tt::ARCH arch_ = tt::ARCH::Invalid;
    UnreportedFirmwareInfoProvider info_provider_;
};

}  // namespace tt::umd
