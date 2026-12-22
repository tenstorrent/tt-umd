// SPDX-FileCopyrightText: © 2025 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "tt-umd/firmware/firmware_info_provider.hpp"
#include "tt-umd/firmware/firmware_telemetry_mapping.hpp"
#include "tt-umd/types/cluster_descriptor_types.hpp"
#include "tt-umd/types/core_coordinates.hpp"
#include "tt-umd/types/gddr_telemetry.hpp"
#include "tt-umd/types/noc_id.hpp"
#include "tt-umd/types/telemetry.hpp"
#include "tt-umd/utils/semver.hpp"

namespace tt {
enum class ARCH;
}  // namespace tt

namespace tt::umd {
class DeviceProtocol;
class FirmwareTelemetryReader;

/*
 * FirmwareInfoProvider is a data-driven class that abstracts away the details of specific firmware
 * versions while maintaining backward compatibility. It provides information about the firmware
 * running on the device, such as version, board ID, ethernet firmware version, ASIC temperature,
 * and DRAM training status.
 *
 */
class FirmwareInfoProviderImplementation : public FirmwareInfoProvider {
public:
    // Reads from the ARC region where the firmware publishes the runtime telemetry buffer locator: CSM on Wormhole,
    // APB scratch on Blackhole. arc_addr_offset is relative to that region.
    using ArcReader = std::function<void(void* mem_ptr, uint64_t arc_addr_offset, size_t size, NocId noc_id)>;

    // legacy_telemetry_noc_addr is where the firmware reported it published the legacy Wormhole
    // telemetry block. Some 18.4-18.7 features have no new-telemetry equivalent and are read from
    // that block, so the address is kept for as long as those reads can happen. Without it the block
    // is assumed to be at SmBusArcTelemetryReader::DEFAULT_TELEMETRY_NOC_ADDR.
    //
    // noc_id is the NOC the firmware version is read on.
    static std::unique_ptr<FirmwareInfoProvider> create_firmware_info_provider(
        tt::ARCH arch,
        DeviceProtocol* device_protocol,
        xy_pair arc_core_noc0,
        xy_pair arc_core_noc1,
        FirmwareTelemetryReader* telemetry,
        ArcReader read_arc,
        std::optional<uint64_t> legacy_telemetry_noc_addr = std::nullopt,
        NocId noc_id = NocId::DEFAULT_NOC);

    FirmwareInfoProviderImplementation(
        FirmwareBundleVersion firmware_version,
        tt::ARCH arch,
        DeviceProtocol* device_protocol,
        xy_pair arc_core_noc0,
        xy_pair arc_core_noc1,
        FirmwareTelemetryReader* telemetry,
        ArcReader read_arc,
        std::optional<uint64_t> legacy_telemetry_noc_addr = std::nullopt);

    virtual FirmwareBundleVersion get_firmware_version([[maybe_unused]] NocId noc_id = NocId::DEFAULT_NOC) const;

    virtual std::optional<uint64_t> get_board_id([[maybe_unused]] NocId noc_id = NocId::DEFAULT_NOC) const;

    virtual std::optional<std::string> get_extended_board_id([[maybe_unused]] NocId noc_id = NocId::DEFAULT_NOC) const;

    // TODO: Will be removed in UMD Base API 2.0.0 (#3181)
    [[deprecated("Use get_eth_fw_version_semver()")]] virtual std::optional<uint32_t> get_eth_fw_version(
        [[maybe_unused]] NocId noc_id = NocId::DEFAULT_NOC) const;

    virtual std::optional<SemVer> get_eth_fw_version_semver([[maybe_unused]] NocId noc_id = NocId::DEFAULT_NOC) const;

    virtual std::optional<SemVer> get_gddr_fw_version([[maybe_unused]] NocId noc_id = NocId::DEFAULT_NOC) const;

    virtual std::optional<SemVer> get_cm_fw_version([[maybe_unused]] NocId noc_id = NocId::DEFAULT_NOC) const;

    virtual std::optional<SemVer> get_dm_app_fw_version([[maybe_unused]] NocId noc_id = NocId::DEFAULT_NOC) const;

    virtual std::optional<SemVer> get_dm_bl_fw_version([[maybe_unused]] NocId noc_id = NocId::DEFAULT_NOC) const;

    virtual std::optional<SemVer> get_tt_flash_version([[maybe_unused]] NocId noc_id = NocId::DEFAULT_NOC) const;

    virtual std::optional<double> get_asic_temperature([[maybe_unused]] NocId noc_id = NocId::DEFAULT_NOC) const;

    virtual std::optional<uint32_t> get_aiclk([[maybe_unused]] NocId noc_id = NocId::DEFAULT_NOC) const;

    virtual std::optional<uint32_t> get_clock_freq([[maybe_unused]] NocId noc_id = NocId::DEFAULT_NOC) const;

    virtual std::optional<uint32_t> get_axiclk([[maybe_unused]] NocId noc_id = NocId::DEFAULT_NOC) const;

    virtual std::optional<uint32_t> get_arcclk([[maybe_unused]] NocId noc_id = NocId::DEFAULT_NOC) const;

    [[deprecated("use get_fan_speeds()")]] virtual std::optional<uint32_t> get_fan_speed(
        [[maybe_unused]] NocId noc_id = NocId::DEFAULT_NOC) const;

    [[deprecated("use get_fan_rpms()")]] virtual std::optional<uint32_t> get_fan_rpm(
        [[maybe_unused]] NocId noc_id = NocId::DEFAULT_NOC) const;

    virtual std::vector<std::optional<uint32_t>> get_fan_speeds(
        [[maybe_unused]] NocId noc_id = NocId::DEFAULT_NOC) const;

    virtual std::vector<std::optional<uint32_t>> get_fan_rpms([[maybe_unused]] NocId noc_id = NocId::DEFAULT_NOC) const;

    virtual std::optional<uint32_t> get_tdp([[maybe_unused]] NocId noc_id = NocId::DEFAULT_NOC) const;

    virtual std::optional<uint32_t> get_tdc([[maybe_unused]] NocId noc_id = NocId::DEFAULT_NOC) const;

    virtual std::optional<uint32_t> get_vcore([[maybe_unused]] NocId noc_id = NocId::DEFAULT_NOC) const;

    virtual std::optional<double> get_board_temperature([[maybe_unused]] NocId noc_id = NocId::DEFAULT_NOC) const;

    virtual std::optional<double> get_thm_limit_shutdown([[maybe_unused]] NocId noc_id = NocId::DEFAULT_NOC) const;

    virtual std::optional<uint32_t> get_tdp_limit([[maybe_unused]] NocId noc_id = NocId::DEFAULT_NOC) const;

    virtual std::optional<uint32_t> get_board_power_limit([[maybe_unused]] NocId noc_id = NocId::DEFAULT_NOC) const;

    virtual std::optional<double> get_thm_limit_throttle([[maybe_unused]] NocId noc_id = NocId::DEFAULT_NOC) const;

    virtual std::optional<uint32_t> get_therm_trip_count([[maybe_unused]] NocId noc_id = NocId::DEFAULT_NOC) const;

    [[deprecated("Use get_eth_heartbeat_status_per_core()")]] virtual std::optional<std::vector<bool>>
    get_eth_heartbeat_status([[maybe_unused]] NocId noc_id = NocId::DEFAULT_NOC) const;

    [[deprecated("Use get_eth_retrain_status_per_core()")]] virtual std::optional<std::vector<bool>>
    get_eth_retrain_status([[maybe_unused]] NocId noc_id = NocId::DEFAULT_NOC) const;

    virtual std::optional<std::vector<std::pair<CoreCoord, bool>>> get_eth_heartbeat_status_per_core(
        [[maybe_unused]] NocId noc_id = NocId::DEFAULT_NOC) const;

    virtual std::optional<std::vector<std::pair<CoreCoord, bool>>> get_eth_retrain_status_per_core(
        [[maybe_unused]] NocId noc_id = NocId::DEFAULT_NOC) const;

    virtual std::optional<std::vector<std::pair<CoreCoord, bool>>> get_eth_link_status_per_core(
        [[maybe_unused]] NocId noc_id = NocId::DEFAULT_NOC) const;

    virtual std::vector<DramTrainingStatus> get_dram_training_status(
        uint32_t num_dram_channels, [[maybe_unused]] NocId noc_id = NocId::DEFAULT_NOC) const;

    virtual std::optional<uint32_t> get_max_clock_freq([[maybe_unused]] NocId noc_id = NocId::DEFAULT_NOC) const;

    virtual std::optional<uint32_t> get_min_clock_freq([[maybe_unused]] NocId noc_id = NocId::DEFAULT_NOC) const;

    virtual std::optional<uint8_t> get_asic_location([[maybe_unused]] NocId noc_id = NocId::DEFAULT_NOC) const;

    virtual std::optional<uint32_t> get_heartbeat([[maybe_unused]] NocId noc_id = NocId::DEFAULT_NOC) const;

    virtual std::optional<GddrTelemetry> get_aggregated_dram_telemetry(
        [[maybe_unused]] NocId noc_id = NocId::DEFAULT_NOC) const;

    virtual std::optional<GddrModuleTelemetry> get_dram_telemetry(
        GddrModule gddr_module, [[maybe_unused]] NocId noc_id = NocId::DEFAULT_NOC) const;

    virtual std::optional<uint16_t> get_dram_speed([[maybe_unused]] NocId noc_id = NocId::DEFAULT_NOC) const;

    virtual std::optional<double> get_current_max_dram_temperature(
        [[maybe_unused]] NocId noc_id = NocId::DEFAULT_NOC) const;

    virtual std::optional<uint32_t> get_vdd_max([[maybe_unused]] NocId noc_id = NocId::DEFAULT_NOC) const;

    virtual std::optional<uint32_t> get_vdd_min([[maybe_unused]] NocId noc_id = NocId::DEFAULT_NOC) const;

    virtual std::vector<std::optional<uint32_t>> get_l2cpu_clocks(
        [[maybe_unused]] NocId noc_id = NocId::DEFAULT_NOC) const;

    virtual std::optional<uint32_t> get_enabled_tensix_columns(
        [[maybe_unused]] NocId noc_id = NocId::DEFAULT_NOC) const;

    virtual std::optional<uint32_t> get_enabled_tensix_rows([[maybe_unused]] NocId noc_id = NocId::DEFAULT_NOC) const;

    virtual std::optional<uint32_t> get_enabled_eth_cores([[maybe_unused]] NocId noc_id = NocId::DEFAULT_NOC) const;

    virtual std::optional<uint32_t> get_enabled_gddr([[maybe_unused]] NocId noc_id = NocId::DEFAULT_NOC) const;

    virtual std::optional<uint32_t> get_enabled_l2cpus([[maybe_unused]] NocId noc_id = NocId::DEFAULT_NOC) const;

    virtual std::vector<PcieMode> get_pcie_modes([[maybe_unused]] NocId noc_id = NocId::DEFAULT_NOC) const;

    virtual std::optional<uint32_t> get_input_power([[maybe_unused]] NocId noc_id = NocId::DEFAULT_NOC) const;

    virtual std::optional<uint32_t> get_tdc_limit([[maybe_unused]] NocId noc_id = NocId::DEFAULT_NOC) const;

    virtual std::optional<uint32_t> get_gddr_west_io_power([[maybe_unused]] NocId noc_id = NocId::DEFAULT_NOC) const;

    virtual std::optional<uint32_t> get_gddr_east_io_power([[maybe_unused]] NocId noc_id = NocId::DEFAULT_NOC) const;

    virtual std::optional<AiclkArbitration> get_aiclk_arbitration(
        [[maybe_unused]] NocId noc_id = NocId::DEFAULT_NOC) const;

    virtual std::optional<uint32_t> get_host_aiclk_limit([[maybe_unused]] NocId noc_id = NocId::DEFAULT_NOC) const;

    virtual std::optional<uint32_t> get_smbus_error_count([[maybe_unused]] NocId noc_id = NocId::DEFAULT_NOC) const;

    virtual std::optional<bool> is_capability_supported(
        FirmwareCapability capability, [[maybe_unused]] NocId noc_id = NocId::DEFAULT_NOC) const;

    virtual std::optional<bool> is_capability_enabled(
        FirmwareCapability capability, [[maybe_unused]] NocId noc_id = NocId::DEFAULT_NOC) const;

    virtual std::optional<uint32_t> get_kernel_nop_throttler_stop_freq(
        [[maybe_unused]] NocId noc_id = NocId::DEFAULT_NOC) const;

    virtual std::optional<uint32_t> get_nop_start_count([[maybe_unused]] NocId noc_id = NocId::DEFAULT_NOC) const;

    virtual std::optional<uint32_t> get_nop_on_duration([[maybe_unused]] NocId noc_id = NocId::DEFAULT_NOC) const;

    virtual std::optional<uint64_t> get_runtime_telemetry_buffer_address(
        [[maybe_unused]] NocId noc_id = NocId::DEFAULT_NOC) const;

    virtual std::optional<uint32_t> get_runtime_telemetry_buffer_size(
        [[maybe_unused]] NocId noc_id = NocId::DEFAULT_NOC) const;

private:
    /**
     * Parse a 16-bit bitmask into per-core status using the arch-specific bit-to-NOC0 mapping.
     */
    std::vector<std::pair<CoreCoord, bool>> parse_eth_status_bitmask(uint16_t bitmask) const;

    tt::ARCH arch_ = ARCH::Invalid;
    DeviceProtocol* device_protocol_ = nullptr;
    FirmwareTelemetryReader* telemetry_ = nullptr;
    ArcReader read_arc_;
    xy_pair arc_core_noc0_;
    xy_pair arc_core_noc1_;

    // Base of the legacy Wormhole telemetry block, for the SmBusTag features that are read from it.
    uint64_t legacy_telemetry_noc_addr_ = 0;

    FirmwareBundleVersion firmware_version = FirmwareBundleVersion(0, 0, 0);

    // Configuration map that drives the data-driven behavior.
    FirmwareFeatures firmware_feature_map;

    // Factory helpers for creating telemetry feature configuration maps.
    static FirmwareFeatures create_firmware_feature_map(tt::ARCH arch, const FirmwareBundleVersion& fw_version);
    static FirmwareFeatures create_18_4_new_telemetry_base();
    static FirmwareFeatures create_wormhole_18_3_base();
    static FirmwareFeatures create_wormhole_18_4_base();
    static FirmwareFeatures create_blackhole_18_5_base();
    static FirmwareFeatures create_wormhole_18_8_base();
    static FirmwareFeatures create_wormhole_19_9_base();
    static FirmwareFeatures create_blackhole_18_8_base();
    static FirmwareFeatures create_blackhole_19_5_base();
    static FirmwareFeatures create_blackhole_19_7_base();
    static FirmwareFeatures create_blackhole_19_8_base();
    static FirmwareFeatures create_blackhole_19_9_base();
    static FirmwareFeatures create_blackhole_19_12_base();
    static FirmwareFeatures create_blackhole_19_13_base();
    static FirmwareFeatures create_blackhole_19_18_base();

    // Engine methods for reading and transforming telemetry data.
    uint32_t read_raw_telemetry(const FeatureKey& key, NocId noc_id) const;

    bool is_feature_available(FirmwareFeature feature, NocId noc_id) const;

    // Reads the raw telemetry word behind a feature once, or std::nullopt if the feature is not available.
    std::optional<uint32_t> read_raw(FirmwareFeature feature, NocId noc_id) const;

    // Decodes a raw telemetry word with a feature's converter. Several features can be packed into one telemetry word;
    // reading the word once with read_raw() and decoding each of them with convert_raw() guarantees that all of them
    // come from the same read.
    template <typename T>
    std::optional<T> convert_raw(FirmwareFeature feature, uint32_t raw) const;

    template <typename T>
    std::optional<T> read_scalar(FirmwareFeature feature, NocId noc_id) const;

    /**
     * @brief Maximum number of fans supported by the device.
     * TODO: SysEng should provide a proper way of querying the number of fans on the device.
     */
    static constexpr size_t MAX_NUMBER_OF_FANS = 2U;
};

}  // namespace tt::umd
