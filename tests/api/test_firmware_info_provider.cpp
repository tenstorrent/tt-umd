// SPDX-FileCopyrightText: © 2025 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#include <fmt/base.h>
#include <gtest/gtest.h>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <tt-logger/tt-logger.hpp>
#include <tt-umd/tt_device/firmware/device_firmware.hpp>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#include "tt-umd/arch/blackhole_implementation.hpp"
#include "tt-umd/arch/grendel_implementation.hpp"
#include "tt-umd/arch/wormhole_implementation.hpp"
#include "tt-umd/firmware/firmware_info_provider.hpp"
#include "tt-umd/firmware/firmware_utils.hpp"
#include "tt-umd/pcie/pci_device.hpp"
#include "tt-umd/tt_device/tt_device.hpp"
#include "tt-umd/tt_device/tt_device_factory.hpp"
#include "tt-umd/types/arch.hpp"
#include "tt-umd/types/cluster_descriptor_types.hpp"
#include "tt-umd/types/gddr_telemetry.hpp"
#include "tt-umd/types/telemetry.hpp"
#include "tt-umd/utils/semver.hpp"

using namespace tt;
using namespace tt::umd;

// Firmware version boundaries used across multiple tests.
static constexpr FirmwareBundleVersion FW_VERSION_18_3(18, 3, 0);
static constexpr FirmwareBundleVersion FW_VERSION_18_4(18, 4, 0);
static constexpr FirmwareBundleVersion FW_VERSION_18_5(18, 5, 0);
static constexpr FirmwareBundleVersion FW_VERSION_18_7(18, 7, 0);

template <typename T, std::enable_if_t<std::is_integral_v<T>, int> = 0>
static std::string opt_str(const std::optional<T>& v) {
    return v.has_value() ? std::to_string(v.value()) : "nullopt";
}

static std::string opt_str(const std::optional<uint32_t>& v) {
    return v.has_value() ? std::to_string(v.value()) : "nullopt";
}

static std::string opt_str(const std::optional<SemVer>& v) { return v.has_value() ? v.value().to_string() : "nullopt"; }

static std::string opt_str(const std::optional<double>& v, const std::string& fmt_spec = "{:.2f}") {
    return v.has_value() ? fmt::format(fmt::runtime(fmt_spec), v.value()) : "nullopt";
}

static std::string opt_str(const std::vector<std::optional<uint32_t>>& vs) {
    if (vs.empty()) {
        return "-";
    }
    std::string result;
    for (size_t i = 0; i < vs.size(); ++i) {
        if (i > 0) {
            result += ", ";
        }
        result += vs[i].has_value() ? std::to_string(vs[i].value()) : "nullopt";
    }
    return result;
}

static std::string fw_range_label(const FirmwareBundleVersion& fw_version) {
    if (fw_version <= FW_VERSION_18_3) {
        return "LEGACY (<= 18.3)";
    } else if (fw_version <= FW_VERSION_18_7) {
        return "TRANSITIONAL (18.4 - 18.7)";
    } else {
        return "MODERN (> 18.7)";
    }
}

class TestFirmwareInfoProvider : public ::testing::Test {
public:
    void SetUp() override {
        std::vector<int> pci_device_ids = PCIDevice::enumerate_devices();
        for (int pci_device_id : pci_device_ids) {
            auto tt_device = create_tt_device(pci_device_id);
            tt_device->set_power_state(PowerState::HIGH);
            tt_device->init_device();
            ASSERT_NE(tt_device->get_firmware_info_provider(), nullptr);
            tt_devices_.push_back(std::move(tt_device));
        }
    }

    void TearDown() override {
        for (auto& tt_device : tt_devices_) {
            tt_device->set_power_state(PowerState::LOW);
        }
    }

    const std::vector<std::unique_ptr<TTDevice>>& get_tt_devices() const { return tt_devices_; }

private:
    std::vector<std::unique_ptr<TTDevice>> tt_devices_;
};

TEST(TestFirmwareInfoProviderStatic, StaticVersionInfo) {
    // Test static methods that don't need a device.
    FirmwareBundleVersion wh_min = get_minimum_compatible_firmware_version(tt::ARCH::WORMHOLE_B0);
    FirmwareBundleVersion bh_min = get_minimum_compatible_firmware_version(tt::ARCH::BLACKHOLE);

    log_info(tt::LogUMD, "WH min compatible FW: {}", wh_min.to_string());
    log_info(tt::LogUMD, "BH min compatible FW: {}", bh_min.to_string());

    EXPECT_EQ(wh_min, FW_VERSION_18_3);
    EXPECT_EQ(bh_min, FW_VERSION_18_5);

    FirmwareBundleVersion wh_latest = get_latest_supported_firmware_version(tt::ARCH::WORMHOLE_B0);
    FirmwareBundleVersion bh_latest = get_latest_supported_firmware_version(tt::ARCH::BLACKHOLE);

    log_info(tt::LogUMD, "WH latest supported FW: {}", wh_latest.to_string());
    log_info(tt::LogUMD, "BH latest supported FW: {}", bh_latest.to_string());

    // The latest supported version must be at least the minimum compatible version for each architecture.
    EXPECT_GE(wh_latest, wh_min);
    EXPECT_GE(bh_latest, bh_min);
}

TEST_F(TestFirmwareInfoProvider, BoardId) {
    for (const auto& tt_device : get_tt_devices()) {
        FirmwareInfoProvider* fw_info = tt_device->get_firmware_info_provider();
        int pci_device_id = tt_device->get_communication_device_id();

        std::optional<uint64_t> board_id = fw_info->get_board_id();
        log_info(
            tt::LogUMD,
            "Device {}: board_id={}, fw_range={}",
            pci_device_id,
            opt_str(board_id),
            fw_range_label(fw_info->get_firmware_version()));

        EXPECT_NE(board_id, std::nullopt);
        EXPECT_NE(board_id, 0);

        // Board ID should map to a known board type.
        const BoardType board_type = get_board_type_from_board_id(board_id.value());
        EXPECT_NE(board_type, BoardType::CUSTOM_BOARD);

        log_info(tt::LogUMD, "board_type={}", board_type_to_string(board_type));
    }
}

TEST_F(TestFirmwareInfoProvider, Temperature) {
    for (const auto& tt_device : get_tt_devices()) {
        FirmwareInfoProvider* fw_info = tt_device->get_firmware_info_provider();
        int pci_device_id = tt_device->get_communication_device_id();

        FirmwareBundleVersion fw_version = fw_info->get_firmware_version();

        std::optional<double> asic_temp = fw_info->get_asic_temperature();
        std::optional<double> board_temp = fw_info->get_board_temperature();

        log_info(
            tt::LogUMD,
            "Device {}: fw_range={}, asic_temperature={} C, board_temperature={} C",
            pci_device_id,
            fw_range_label(fw_version),
            opt_str(asic_temp),
            opt_str(board_temp));

        tt::ARCH arch = tt_device->get_arch();

        // Temperature should be in a sane range for a running chip.
        EXPECT_GT(asic_temp, 0.0);
        EXPECT_LT(asic_temp, 120.0);

        // Board temperature is available on Wormhole and Blackhole, but the API
        // returns std::nullopt when the telemetry tag is absent, so only assert
        // ranges for architectures where the tag is known to be present.
        if (arch == tt::ARCH::BLACKHOLE) {
            // SysEng hasn't wired up the actual I2C board temp sensor yet.
            ASSERT_TRUE(board_temp.has_value());
            EXPECT_DOUBLE_EQ(board_temp.value(), 0.0);
        } else if (arch == tt::ARCH::WORMHOLE_B0) {
            ASSERT_TRUE(board_temp.has_value());
            EXPECT_GT(board_temp.value(), 0.0);
            EXPECT_LT(board_temp.value(), 120.0);
        }
    }
}

// AICLK the chip claims when busy, which is what firmware should report as the maximum.
static uint32_t expected_max_clock_freq(const tt::ARCH arch) {
    switch (arch) {
        case tt::ARCH::WORMHOLE_B0:
            return wormhole::AICLK_BUSY_VAL;
        case tt::ARCH::BLACKHOLE:
            return blackhole::AICLK_BUSY_VAL;
        case tt::ARCH::QUASAR:
            return grendel::AICLK_BUSY_VAL;
        default:
            throw std::runtime_error("No busy AICLK known for the tested architecture.");
    }
}

TEST_F(TestFirmwareInfoProvider, ClockFrequencies) {
    for (const auto& tt_device : get_tt_devices()) {
        FirmwareInfoProvider* fw_info = tt_device->get_firmware_info_provider();
        int pci_device_id = tt_device->get_communication_device_id();

        tt::ARCH arch = tt_device->get_arch();
        FirmwareBundleVersion fw_version = fw_info->get_firmware_version();

        std::string range = fw_range_label(fw_version);
        uint32_t aiclk_busy_val = expected_max_clock_freq(arch);

        std::optional<uint32_t> aiclk = fw_info->get_aiclk();
        std::optional<uint32_t> axiclk = fw_info->get_axiclk();
        std::optional<uint32_t> arcclk = fw_info->get_arcclk();
        std::optional<uint32_t> max_clock = fw_info->get_max_clock_freq();

        log_info(
            tt::LogUMD,
            "Device {}: arch={}, fw_range={}, aiclk={}, axiclk={}, arcclk={}, max_clock_freq={}, aiclk_busy_val={}",
            pci_device_id,
            arch_to_str(arch),
            range,
            opt_str(aiclk),
            opt_str(axiclk),
            opt_str(arcclk),
            opt_str(max_clock),
            aiclk_busy_val);

        // Max clock frequency should match the architecture's AICLK_BUSY_VAL.
        EXPECT_EQ(max_clock, aiclk_busy_val);

        if (aiclk.has_value()) {
            EXPECT_GT(aiclk.value(), 0u);
            EXPECT_LE(aiclk.value(), aiclk_busy_val);
        }

        // AXICLK and ARCCLK operate on different clock domains and typically run at lower
        // frequencies than AICLK. Using aiclk_busy_val as an upper bound is intentionally a
        // loose sanity check — it catches garbage values without requiring per-domain limits.
        if (axiclk.has_value()) {
            EXPECT_GT(axiclk.value(), 0u);
            EXPECT_LE(axiclk.value(), aiclk_busy_val);
        }

        if (arcclk.has_value()) {
            EXPECT_GT(arcclk.value(), 0u);
            EXPECT_LE(arcclk.value(), aiclk_busy_val);
        }
    }
}

TEST_F(TestFirmwareInfoProvider, EthFirmwareVersion) {
    for (const auto& tt_device : get_tt_devices()) {
        FirmwareInfoProvider* fw_info = tt_device->get_firmware_info_provider();
        int pci_device_id = tt_device->get_communication_device_id();

        tt::ARCH arch = tt_device->get_arch();
        FirmwareBundleVersion fw_version = fw_info->get_firmware_version();

        std::optional<SemVer> eth_fw_version_semver = fw_info->get_eth_fw_version_semver();

        log_info(
            tt::LogUMD,
            "Device {}: arch={}, fw_range={}, eth_fw_version_semver={}",
            pci_device_id,
            arch_to_str(arch),
            fw_range_label(fw_version),
            opt_str(eth_fw_version_semver));

        // Blackhole does not report ETH FW version via telemetry (NotAvailable across all FW ranges).
        if (arch == tt::ARCH::BLACKHOLE) {
            EXPECT_FALSE(eth_fw_version_semver.has_value());
        }

        // Wormhole should have ETH FW version available.
        if (arch == tt::ARCH::WORMHOLE_B0) {
            EXPECT_TRUE(eth_fw_version_semver.has_value());
        }
    }
}

TEST_F(TestFirmwareInfoProvider, SubcomponentFirmwareVersions) {
    for (const auto& tt_device : get_tt_devices()) {
        FirmwareInfoProvider* fw_info = tt_device->get_firmware_info_provider();
        int pci_device_id = tt_device->get_communication_device_id();

        tt::ARCH arch = tt_device->get_arch();
        FirmwareBundleVersion fw_version = fw_info->get_firmware_version();

        std::optional<SemVer> gddr_ver = fw_info->get_gddr_fw_version();
        std::optional<SemVer> cm_ver = fw_info->get_cm_fw_version();
        std::optional<SemVer> dm_app_ver = fw_info->get_dm_app_fw_version();
        std::optional<SemVer> dm_bl_ver = fw_info->get_dm_bl_fw_version();
        std::optional<SemVer> tt_flash_ver = fw_info->get_tt_flash_version();

        log_info(
            tt::LogUMD,
            "Device {}: arch={}, fw_range={}",
            pci_device_id,
            arch_to_str(arch),
            fw_range_label(fw_version));
        log_info(tt::LogUMD, "gddr_fw_version={}", opt_str(gddr_ver));
        log_info(tt::LogUMD, "cm_fw_version={}", opt_str(cm_ver));
        log_info(tt::LogUMD, "dm_app_fw_version={}", opt_str(dm_app_ver));
        log_info(tt::LogUMD, "dm_bl_fw_version={}", opt_str(dm_bl_ver));
        log_info(tt::LogUMD, "tt_flash_version={}", opt_str(tt_flash_ver));

        // Legacy Wormhole (<= 18.3) does not have GDDR or CM firmware reporting.
        if (arch == tt::ARCH::WORMHOLE_B0 && fw_version <= FW_VERSION_18_3) {
            EXPECT_FALSE(gddr_ver.has_value());
            EXPECT_FALSE(cm_ver.has_value());
        }
    }
}

TEST_F(TestFirmwareInfoProvider, PowerMetrics) {
    for (const auto& tt_device : get_tt_devices()) {
        FirmwareInfoProvider* fw_info = tt_device->get_firmware_info_provider();
        int pci_device_id = tt_device->get_communication_device_id();

        FirmwareBundleVersion fw_version = fw_info->get_firmware_version();

        auto fan_speed = fw_info->get_fan_speeds();
        std::optional<uint32_t> tdp = fw_info->get_tdp();
        std::optional<uint32_t> tdc = fw_info->get_tdc();
        std::optional<uint32_t> vcore = fw_info->get_vcore();

        tt::ARCH arch = tt_device->get_arch();

        log_info(
            tt::LogUMD,
            "Device {}: arch={}, fw_range={}",
            pci_device_id,
            arch_to_str(arch),
            fw_range_label(fw_version));
        log_info(tt::LogUMD, "fan_speed={} rpm", opt_str(fan_speed));
        log_info(tt::LogUMD, "tdp={} W", opt_str(tdp));
        log_info(tt::LogUMD, "tdc={} A", opt_str(tdc));
        log_info(tt::LogUMD, "vcore={} mV", opt_str(vcore));

        if (tdp.has_value()) {
            EXPECT_LT(tdp.value(), 500u);
        }
        if (vcore.has_value()) {
            EXPECT_GT(vcore.value(), 0u);
            EXPECT_LT(vcore.value(), 2000u);
        }
    }
}

TEST_F(TestFirmwareInfoProvider, DramTrainingStatus) {
    for (const auto& tt_device : get_tt_devices()) {
        FirmwareInfoProvider* fw_info = tt_device->get_firmware_info_provider();
        int pci_device_id = tt_device->get_communication_device_id();

        tt::ARCH arch = tt_device->get_arch();
        FirmwareBundleVersion fw_version = fw_info->get_firmware_version();

        auto arch_impl = tt_device->get_architecture_implementation();
        uint32_t num_channels = arch_impl->get_dram_banks_number();

        std::vector<DramTrainingStatus> statuses = fw_info->get_dram_training_status(num_channels);

        log_info(
            tt::LogUMD,
            "Device {}: arch={}, fw_range={}, num_dram_channels={}",
            pci_device_id,
            arch_to_str(arch),
            fw_range_label(fw_version),
            num_channels);

        // Wormhole has 6 DRAM channels, Blackhole has 8.
        EXPECT_EQ(statuses.size(), num_channels);
        if (arch == tt::ARCH::WORMHOLE_B0) {
            EXPECT_EQ(num_channels, 6u);
        } else if (arch == tt::ARCH::BLACKHOLE) {
            EXPECT_EQ(num_channels, 8u);
        }

        for (uint32_t ch = 0; ch < statuses.size(); ++ch) {
            log_info(tt::LogUMD, "DRAM channel {}: {}", ch, dram_training_status_to_str(statuses[ch]));
        }

        // IN_PROGRESS on Blackhole means the channel is either still training or has been harvested.
        // Note: WH FW <= 18.3 uses 4-bit-per-channel format, newer FW uses 2-bit-per-channel.
        for (uint32_t ch = 0; ch < statuses.size(); ++ch) {
            EXPECT_TRUE(statuses[ch] == DramTrainingStatus::SUCCESS || statuses[ch] == DramTrainingStatus::IN_PROGRESS)
                << "DRAM channel " << ch << " reported FAIL";
        }
    }
}

TEST_F(TestFirmwareInfoProvider, AsicLocation) {
    for (const auto& tt_device : get_tt_devices()) {
        FirmwareInfoProvider* fw_info = tt_device->get_firmware_info_provider();
        int pci_device_id = tt_device->get_communication_device_id();

        tt::ARCH arch = tt_device->get_arch();
        FirmwareBundleVersion fw_version = fw_info->get_firmware_version();

        std::optional<uint8_t> asic_location = fw_info->get_asic_location();

        log_info(
            tt::LogUMD,
            "Device {}: arch={}, fw_range={}, asic_location={}",
            pci_device_id,
            arch_to_str(arch),
            fw_range_label(fw_version),
            opt_str(std::optional<uint32_t>(asic_location)));

        // Wormhole FW <= 18.3 hardcodes ASIC_LOCATION to 0 (FixedValue).
        if (arch == tt::ARCH::WORMHOLE_B0 && fw_version <= FW_VERSION_18_3) {
            EXPECT_EQ(asic_location, 0);
        }
    }
}

TEST_F(TestFirmwareInfoProvider, Heartbeat) {
    for (const auto& tt_device : get_tt_devices()) {
        FirmwareInfoProvider* fw_info = tt_device->get_firmware_info_provider();
        int pci_device_id = tt_device->get_communication_device_id();

        FirmwareBundleVersion fw_version = fw_info->get_firmware_version();

        // Read heartbeat twice with a short delay to verify liveness (counter is advancing).
        // Heartbeat increments every 100ms, so wait at least that long.
        std::optional<uint32_t> heartbeat1 = fw_info->get_heartbeat();
        std::this_thread::sleep_for(std::chrono::milliseconds(150));
        std::optional<uint32_t> heartbeat2 = fw_info->get_heartbeat();

        log_info(
            tt::LogUMD,
            "Device {}: fw_range={}, heartbeat_1={}, heartbeat_2={}",
            pci_device_id,
            fw_range_label(fw_version),
            opt_str(heartbeat1),
            opt_str(heartbeat2));

        ASSERT_TRUE(heartbeat1.has_value());
        ASSERT_TRUE(heartbeat2.has_value());
        EXPECT_GT(heartbeat2, heartbeat1);
    }
}

TEST_F(TestFirmwareInfoProvider, GddrTelemetry) {
    for (const auto& tt_device : get_tt_devices()) {
        FirmwareInfoProvider* fw_info = tt_device->get_firmware_info_provider();
        int pci_device_id = tt_device->get_communication_device_id();
        tt::ARCH arch = tt_device->get_arch();

        log_info(tt::LogUMD, "Testing GDDR Telemetry with PCI ID {}.", pci_device_id);

        auto dram_speed = fw_info->get_dram_speed();

        // DRAM speed telemetry on Wormhole is available starting from firmware 18.4.0.
        if (arch == tt::ARCH::WORMHOLE_B0 && tt_device->get_firmware_version() < FirmwareBundleVersion(18, 4, 0)) {
            EXPECT_FALSE(dram_speed.has_value()) << "GDDR speed should not be available for Wormhole firmware version "
                                                 << tt_device->get_firmware_version().to_string() << " < 18.4.0";
            log_info(tt::LogUMD, "GDDR speed not available for Wormhole firmware < 18.4.0.");
            continue;
        }

        // For Wormhole with firmware >= 18.4.0 and all Blackhole firmware DRAM speed should be available.
        EXPECT_TRUE(dram_speed.has_value()) << "GDDR speed should be available.";
        log_info(tt::LogUMD, "GDDR speed: {} Mbps", opt_str(dram_speed));

        auto gddr_telemetry = fw_info->get_aggregated_dram_telemetry();

        // Only GDDR speed and status are populated on Wormhole and only speed is verified in this test.
        if (arch == tt::ARCH::WORMHOLE_B0) {
            ASSERT_FALSE(gddr_telemetry.has_value()) << "GDDR telemetry shouldn't be available on Wormhole.";
            continue;
        }

        ASSERT_TRUE(gddr_telemetry.has_value()) << "GDDR telemetry should be available on Blackhole.";

        // Max temperature is fetched from the same telemetry source (all GDDR module temperatures).
        auto max_temp = fw_info->get_current_max_dram_temperature();
        if (max_temp.has_value()) {
            log_info(tt::LogUMD, "Max GDDR temperature from all modules: {} ºC", max_temp.value());
        }

        log_info(tt::LogUMD, "Per-module GDDR telemetry:");
        for (const auto& [gddr_index, module_telemetry] : gddr_telemetry->modules) {
            log_info(
                tt::LogUMD,
                "GDDR_{}: top={} ºC bottom={} ºC corr_rd={} corr_wr={} uncorr_rd={} uncorr_wr={}",
                static_cast<int>(gddr_index),
                module_telemetry.dram_temperature_top,
                module_telemetry.dram_temperature_bottom,
                module_telemetry.corr_edc_rd_errors,
                module_telemetry.corr_edc_wr_errors,
                module_telemetry.uncorr_edc_rd_error,
                module_telemetry.uncorr_edc_wr_error);
        }

        // Not cross-checking against per-module values: reads can return spurious zeros, so only query validity is
        // tested.
        EXPECT_TRUE(max_temp.has_value()) << "Max GDDR temperature should be available on Blackhole.";

        // Test individual module telemetry access.
        log_info(tt::LogUMD, "Testing individual module access:");
        size_t num_modules = get_number_of_dram_modules(tt_device->get_arch());
        for (size_t i = num_modules; i > 0; --i) {
            GddrModule gddr_index = static_cast<GddrModule>(i - 1);
            auto module_telemetry = fw_info->get_dram_telemetry(gddr_index);
            ASSERT_TRUE(module_telemetry.has_value()) << "Individual GDDR module telemetry should be available.";

            log_info(
                tt::LogUMD,
                "GDDR_{}: top={} ºC bottom={} ºC",
                static_cast<int>(gddr_index),
                module_telemetry->dram_temperature_top,
                module_telemetry->dram_temperature_bottom);
        }
    }
}

TEST_F(TestFirmwareInfoProvider, FanSpeed) {
    for (const auto& tt_device : get_tt_devices()) {
        FirmwareInfoProvider* fw_info = tt_device->get_firmware_info_provider();
        int pci_device_id = tt_device->get_communication_device_id();

        tt::ARCH arch = tt_device->get_arch();
        FirmwareBundleVersion fw_version = fw_info->get_firmware_version();

        auto speed_percentage = fw_info->get_fan_speeds();
        auto speed_rpm = fw_info->get_fan_rpms();

        // Always report information about 2 fans.
        EXPECT_EQ(speed_percentage.size(), 2);
        EXPECT_EQ(speed_rpm.size(), 2);

        log_info(
            tt::LogUMD,
            "Device {}: arch={}, fw_range={}, fan_speed={} %, fan_rpm={} rpm",
            pci_device_id,
            arch_to_str(arch),
            fw_range_label(fw_version),
            opt_str(speed_percentage),
            opt_str(speed_rpm));

        for (auto percentage : speed_percentage) {
            if (percentage.has_value()) {
                EXPECT_GE(percentage, 0u);
                EXPECT_LE(percentage, 100u);
            }
        }

        for (auto rpm : speed_rpm) {
            if (rpm.has_value()) {
                EXPECT_LT(rpm, 20000u);
            }
        }

        // FAN_RPM is not available in legacy Wormhole (<= 18.3) SMBus telemetry;
        // only FAN_SPEED (percentage) is reported.
        if (arch == tt::ARCH::WORMHOLE_B0 && fw_version <= FirmwareBundleVersion(18, 3, 0)) {
            EXPECT_EQ(speed_rpm.at(0), std::nullopt);
        } else if (fw_version < FirmwareBundleVersion(19, 10, 0)) {
            // On modern firmware, both should be available or both absent
            // (nullopt when fans are not present on board or not controlled by FW).
            EXPECT_EQ(speed_percentage.at(0).has_value(), speed_rpm.at(0).has_value());
            EXPECT_EQ(speed_percentage.at(1).has_value(), speed_rpm.at(1).has_value());
        }  // 19.10 and later do not have this expectation.
    }
}

TEST_F(TestFirmwareInfoProvider, ThermalLimits) {
    for (const auto& tt_device : get_tt_devices()) {
        auto* fw_info = tt_device->get_firmware_info_provider();
        tt::ARCH arch = tt_device->get_arch();
        FirmwareBundleVersion fw_version = fw_info->get_firmware_version();
        auto shutdown = fw_info->get_thm_limit_shutdown();
        auto throttle = fw_info->get_thm_limit_throttle();

        // On Wormhole FW < 18.4, firmware doesn't populate these fields; expect nullopt.
        // Blackhole minimum FW is 18.5, so this case does not apply.
        if (arch == tt::ARCH::WORMHOLE_B0 && fw_version < FW_VERSION_18_4) {
            EXPECT_FALSE(shutdown.has_value());
            EXPECT_FALSE(throttle.has_value());
        } else {
            if (shutdown.has_value()) {
                // Stored as plain integer in °C (not 16.16 fixed-point).
                EXPECT_GE(shutdown.value(), 80.0);
                EXPECT_LE(shutdown.value(), 130.0);
            }

            // BH production spec (7.3): T_J_SHUTDOWN = 110 °C.
            if (arch == tt::ARCH::BLACKHOLE && shutdown.has_value()) {
                EXPECT_DOUBLE_EQ(shutdown.value(), 110.0);
            }

            if (throttle.has_value()) {
                EXPECT_GT(throttle.value(), 0.0);
                EXPECT_LE(throttle.value(), 130.0);
            }

            // Throttle threshold should never exceed the shutdown threshold.
            if (shutdown.has_value() && throttle.has_value()) {
                EXPECT_LE(throttle.value(), shutdown.value());
            }
        }
    }
}

TEST_F(TestFirmwareInfoProvider, BoardPowerLimit) {
    for (const auto& tt_device : get_tt_devices()) {
        auto* fw_info = tt_device->get_firmware_info_provider();

        tt::ARCH arch = tt_device->get_arch();
        auto power_limit = fw_info->get_board_power_limit();

        // On Blackhole, firmware defaults BOARD_POWER_LIMIT to 0 (no limit configured).
        if (arch == tt::ARCH::BLACKHOLE) {
            EXPECT_TRUE(power_limit.has_value());
        } else if (power_limit.has_value()) {
            EXPECT_GT(power_limit.value(), 0u);
            EXPECT_LT(power_limit.value(), 500u);
        }
    }
}

TEST_F(TestFirmwareInfoProvider, TdpLimit) {
    for (const auto& tt_device : get_tt_devices()) {
        auto* fw_info = tt_device->get_firmware_info_provider();

        auto tdp_limit = fw_info->get_tdp_limit();
        log_info(tt::LogUMD, "tdp_limit={} W", opt_str(tdp_limit));

        // Wormhole publishes the limit from 18.4 on, Blackhole from 19.8 on.
        FirmwareBundleVersion fw_version = fw_info->get_firmware_version();
        bool expect_available = tt_device->get_arch() == tt::ARCH::BLACKHOLE
                                    ? fw_version >= FirmwareBundleVersion(19, 8, 0)
                                    : fw_version >= FW_VERSION_18_4;
        if (!expect_available) {
            EXPECT_FALSE(tdp_limit.has_value());
            continue;
        }
        EXPECT_TRUE(tdp_limit.has_value());
        // Firmware seeds this from the board's SPI firmware table and keeps it inside the TDP
        // throttler's [50, 500] W range. A zero means the board never configured a limit.
        if (tdp_limit.has_value() && tdp_limit.value() != 0) {
            EXPECT_GE(tdp_limit.value(), 50u);
            EXPECT_LE(tdp_limit.value(), 500u);
        }
    }
}

TEST_F(TestFirmwareInfoProvider, SetTdpLimit) {
    for (const auto& tt_device : get_tt_devices()) {
        auto* fw_info = tt_device->get_firmware_info_provider();

        if (tt_device->get_arch() != tt::ARCH::BLACKHOLE ||
            fw_info->get_firmware_version() < FirmwareBundleVersion(19, 11, 0)) {
            // Unsupported devices reject every request, in range or not.
            EXPECT_THROW(set_tdp_limit(tt_device.get(), 100), std::runtime_error);
            EXPECT_THROW(restore_default_tdp_limit(tt_device.get()), std::runtime_error);
            continue;
        }

        std::optional<uint32_t> original_limit = fw_info->get_tdp_limit();
        ASSERT_TRUE(original_limit.has_value());
        log_info(tt::LogUMD, "original tdp_limit={} W", opt_str(original_limit));

        EXPECT_THROW(set_tdp_limit(tt_device.get(), 20), std::runtime_error);
        EXPECT_THROW(set_tdp_limit(tt_device.get(), 600), std::runtime_error);
        EXPECT_EQ(fw_info->get_tdp_limit(), original_limit);

        // 75 W is below the default limit of every Blackhole board, and lowering is always accepted.
        set_tdp_limit(tt_device.get(), 75);
        std::optional<uint32_t> lowered_limit = fw_info->get_tdp_limit();
        log_info(tt::LogUMD, "lowered tdp_limit={} W", opt_str(lowered_limit));
        EXPECT_EQ(lowered_limit, 75u);

        restore_default_tdp_limit(tt_device.get());
        std::optional<uint32_t> restored_limit = fw_info->get_tdp_limit();
        log_info(tt::LogUMD, "restored tdp_limit={} W", opt_str(restored_limit));
        EXPECT_EQ(restored_limit, original_limit);
    }
}

TEST_F(TestFirmwareInfoProvider, ThermTripCount) {
    for (const auto& tt_device : get_tt_devices()) {
        auto* fw_info = tt_device->get_firmware_info_provider();

        tt::ARCH arch = tt_device->get_arch();
        auto trip_count = fw_info->get_therm_trip_count();

        // Thermal trip count is Blackhole-only telemetry. Wormhole firmware never publishes the
        // THERM_TRIP_COUNT tag, at any bundle version, so the value is always unavailable there.
        if (arch == tt::ARCH::WORMHOLE_B0) {
            EXPECT_FALSE(trip_count.has_value());
            continue;
        }

        EXPECT_TRUE(trip_count.has_value());
        if (trip_count.has_value()) {
            // The count itself is not asserted: a device may have legitimately tripped before this run.
            log_info(tt::LogUMD, "therm_trip_count={}", trip_count.value());
        }
    }
}

TEST_F(TestFirmwareInfoProvider, EthHeartbeatStatus) {
    for (const auto& tt_device : get_tt_devices()) {
        auto* fw_info = tt_device->get_firmware_info_provider();

        tt::ARCH arch = tt_device->get_arch();
        auto fw_version = fw_info->get_firmware_version();
        auto heartbeats = fw_info->get_eth_heartbeat_status_per_core();

        // Available on Wormhole (all versions) and Blackhole >= 19.9.
        if (arch == tt::ARCH::BLACKHOLE && fw_version < FirmwareBundleVersion(19, 9, 0)) {
            EXPECT_FALSE(heartbeats.has_value());
        }

        if (arch == tt::ARCH::WORMHOLE_B0 ||
            (arch == tt::ARCH::BLACKHOLE && fw_version >= FirmwareBundleVersion(19, 9, 0))) {
            EXPECT_TRUE(heartbeats.has_value());
            if (heartbeats.has_value()) {
                size_t expected_size = (arch == tt::ARCH::BLACKHOLE) ? 14u : 16u;
                EXPECT_EQ(heartbeats.value().size(), expected_size);
                for (const auto& [coord, status] : heartbeats.value()) {
                    EXPECT_EQ(coord.core_type, CoreType::ETH);
                    EXPECT_EQ(coord.coord_system, CoordSystem::NOC0);
                }
            }
        }
    }
}

TEST_F(TestFirmwareInfoProvider, EthRetrainStatus) {
    for (const auto& tt_device : get_tt_devices()) {
        auto* fw_info = tt_device->get_firmware_info_provider();

        tt::ARCH arch = tt_device->get_arch();
        auto fw_version = fw_info->get_firmware_version();
        auto retrains = fw_info->get_eth_retrain_status_per_core();

        // Only available on Wormhole prior to 19.9.
        if (arch == tt::ARCH::BLACKHOLE || fw_version >= FirmwareBundleVersion(19, 9, 0)) {
            EXPECT_FALSE(retrains.has_value());
        }

        if (arch == tt::ARCH::WORMHOLE_B0 && fw_version < FirmwareBundleVersion(19, 9, 0)) {
            EXPECT_TRUE(retrains.has_value());
            if (retrains.has_value()) {
                EXPECT_EQ(retrains.value().size(), 16u);
                for (const auto& [coord, status] : retrains.value()) {
                    EXPECT_EQ(coord.core_type, CoreType::ETH);
                    EXPECT_EQ(coord.coord_system, CoordSystem::NOC0);
                }
            }
        }
    }
}

TEST_F(TestFirmwareInfoProvider, EthLinkStatus) {
    for (const auto& tt_device : get_tt_devices()) {
        auto* fw_info = tt_device->get_firmware_info_provider();

        tt::ARCH arch = tt_device->get_arch();
        auto fw_version = fw_info->get_firmware_version();
        auto links = fw_info->get_eth_link_status_per_core();

        // Available on firmware >= 19.9 for both Wormhole and Blackhole.
        if (fw_version < FirmwareBundleVersion(19, 9, 0)) {
            EXPECT_FALSE(links.has_value());
        }

        if (fw_version >= FirmwareBundleVersion(19, 9, 0)) {
            EXPECT_TRUE(links.has_value());
            if (links.has_value()) {
                size_t expected_size = (arch == tt::ARCH::BLACKHOLE) ? 14u : 16u;
                EXPECT_EQ(links.value().size(), expected_size);
                for (const auto& [coord, status] : links.value()) {
                    EXPECT_EQ(coord.core_type, CoreType::ETH);
                    EXPECT_EQ(coord.coord_system, CoordSystem::NOC0);
                }
            }
        }
    }
}

// Diagnostic-only: logs ETH status and the harvesting filter for manual inspection. Disabled by default (no
// assertions); run explicitly with --gtest_also_run_disabled_tests.
TEST_F(TestFirmwareInfoProvider, DISABLED_PrintEthStatus) {
    for (const auto& tt_device : get_tt_devices()) {
        auto* fw_info = tt_device->get_firmware_info_provider();
        tt::ARCH arch = tt_device->get_arch();
        const auto& soc_desc = tt_device->get_soc_descriptor();

        log_info(tt::LogUMD, "=== ETH Status for {} ===", (arch == tt::ARCH::BLACKHOLE) ? "Blackhole" : "Wormhole");
        log_info(
            tt::LogUMD,
            "Harvested ETH channels: {} / {}",
            soc_desc.get_num_harvested_eth_channels(),
            soc_desc.get_num_eth_channels());

        auto heartbeats = fw_info->get_eth_heartbeat_status_per_core();
        if (heartbeats.has_value()) {
            log_info(tt::LogUMD, "--- Heartbeat (all channels) ---");
            for (const auto& [coord, status] : heartbeats.value()) {
                log_info(tt::LogUMD, "  ({},{}) = {}", coord.x, coord.y, status ? "active" : "inactive");
            }

            auto filtered = filter_harvested_eth_status(heartbeats.value(), soc_desc);
            log_info(
                tt::LogUMD, "--- Heartbeat (non-harvested: {}/{}) ---", filtered.size(), heartbeats.value().size());
            for (const auto& [coord, status] : filtered) {
                log_info(tt::LogUMD, "  ({},{}) = {}", coord.x, coord.y, status ? "active" : "inactive");
            }
        } else {
            log_info(tt::LogUMD, "Heartbeat: unavailable");
        }

        auto links = fw_info->get_eth_link_status_per_core();
        if (links.has_value()) {
            log_info(tt::LogUMD, "--- Link status (all channels) ---");
            for (const auto& [coord, status] : links.value()) {
                log_info(tt::LogUMD, "  ({},{}) = {}", coord.x, coord.y, status ? "up" : "down");
            }

            auto filtered = filter_harvested_eth_status(links.value(), soc_desc);
            log_info(tt::LogUMD, "--- Link status (non-harvested: {}/{}) ---", filtered.size(), links.value().size());
            for (const auto& [coord, status] : filtered) {
                log_info(tt::LogUMD, "  ({},{}) = {}", coord.x, coord.y, status ? "up" : "down");
            }
        } else {
            log_info(tt::LogUMD, "Link status: unavailable");
        }
    }
}

TEST_F(TestFirmwareInfoProvider, RuntimeTelemetryBufferAddressAndSize) {
    std::vector<int> pci_device_ids = PCIDevice::enumerate_devices();

    for (int pci_device_id : pci_device_ids) {
        std::unique_ptr<TTDevice> tt_device = create_tt_device(pci_device_id);
        tt_device->set_power_state(PowerState::HIGH);
        tt_device->init_device();

        FirmwareInfoProvider* firmware_info_provider = tt_device->get_firmware_info_provider();
        const auto size = firmware_info_provider->get_runtime_telemetry_buffer_size();
        const auto address = firmware_info_provider->get_runtime_telemetry_buffer_address();

        // Address and size are published together behind the same firmware-version gate, so they must
        // be both present or both absent regardless of arch or firmware version.
        EXPECT_EQ(address.has_value(), size.has_value());

        // When the buffer is published, the locator must point somewhere and describe a non-empty,
        // word-aligned region.
        if (address.has_value() && size.has_value()) {
            EXPECT_NE(address.value(), 0u);
            EXPECT_NE(size.value(), 0u);
            EXPECT_EQ(size.value() % sizeof(uint32_t), 0u);

            // Wormhole firmware publishes an ARC-local address; the API must return it in ARC CSM NOC space,
            // otherwise accesses through the ARC tile land in DRAM.
            if (tt_device->get_arch() == tt::ARCH::WORMHOLE_B0) {
                EXPECT_GE(address.value(), wormhole::ARC_CSM_NOC_BASE_ADDRESS);
            }
        }
        tt_device->set_power_state(PowerState::LOW);
    }
}

TEST_F(TestFirmwareInfoProvider, VddLimits) {
    for (const auto& tt_device : get_tt_devices()) {
        auto* fw_info = tt_device->get_firmware_info_provider();

        std::optional<uint32_t> vdd_min = fw_info->get_vdd_min();
        std::optional<uint32_t> vdd_max = fw_info->get_vdd_max();
        log_info(tt::LogUMD, "vdd_min={} mV, vdd_max={} mV", opt_str(vdd_min), opt_str(vdd_max));

        if (tt_device->get_arch() != tt::ARCH::BLACKHOLE) {
            continue;
        }
        ASSERT_TRUE(vdd_min.has_value());
        ASSERT_TRUE(vdd_max.has_value());
        EXPECT_LT(vdd_min.value(), vdd_max.value());
    }
}

TEST_F(TestFirmwareInfoProvider, L2cpuClocks) {
    for (const auto& tt_device : get_tt_devices()) {
        auto* fw_info = tt_device->get_firmware_info_provider();

        std::vector<std::optional<uint32_t>> clocks = fw_info->get_l2cpu_clocks();
        log_info(tt::LogUMD, "l2cpu_clocks=[{}] MHz", opt_str(clocks));

        // Only Blackhole has L2CPU clusters.
        if (tt_device->get_arch() != tt::ARCH::BLACKHOLE) {
            EXPECT_TRUE(clocks.empty());
            continue;
        }
        ASSERT_EQ(clocks.size(), 4u);
        for (const std::optional<uint32_t>& clock : clocks) {
            EXPECT_TRUE(clock.has_value());
        }
    }
}

TEST_F(TestFirmwareInfoProvider, BlackholeEnabledUnits) {
    for (const auto& tt_device : get_tt_devices()) {
        if (tt_device->get_arch() != tt::ARCH::BLACKHOLE) {
            continue;
        }
        auto* fw_info = tt_device->get_firmware_info_provider();

        // Masks only cover the units Blackhole has: 14 Tensix columns, 14 ETH, 8 GDDR, 4 L2CPU.
        std::optional<uint32_t> tensix_columns = fw_info->get_enabled_tensix_columns();
        ASSERT_TRUE(tensix_columns.has_value());
        EXPECT_NE(tensix_columns.value(), 0u);
        EXPECT_EQ(tensix_columns.value() & ~0x3FFFu, 0u);

        std::optional<uint32_t> eth_cores = fw_info->get_enabled_eth_cores();
        ASSERT_TRUE(eth_cores.has_value());
        EXPECT_EQ(eth_cores.value() & ~0x3FFFu, 0u);

        std::optional<uint32_t> gddr = fw_info->get_enabled_gddr();
        ASSERT_TRUE(gddr.has_value());
        EXPECT_EQ(gddr.value() & ~0xFFu, 0u);

        std::optional<uint32_t> l2cpus = fw_info->get_enabled_l2cpus();
        ASSERT_TRUE(l2cpus.has_value());
        EXPECT_EQ(l2cpus.value() & ~0xFu, 0u);

        // Blackhole harvests Tensix by column.
        EXPECT_FALSE(fw_info->get_enabled_tensix_rows().has_value());
    }
}

TEST_F(TestFirmwareInfoProvider, BlackholePcieModes) {
    for (const auto& tt_device : get_tt_devices()) {
        if (tt_device->get_arch() != tt::ARCH::BLACKHOLE) {
            continue;
        }
        std::vector<PcieMode> modes = tt_device->get_firmware_info_provider()->get_pcie_modes();

        ASSERT_EQ(modes.size(), 2u);
        // The host reaches this chip over PCIe, so at least one instance must be an endpoint.
        EXPECT_TRUE(modes[0] == PcieMode::ENDPOINT || modes[1] == PcieMode::ENDPOINT);
    }
}

TEST_F(TestFirmwareInfoProvider, BlackholeAiclkArbitration) {
    for (const auto& tt_device : get_tt_devices()) {
        if (tt_device->get_arch() != tt::ARCH::BLACKHOLE) {
            continue;
        }
        auto* fw_info = tt_device->get_firmware_info_provider();
        FirmwareBundleVersion fw_version = fw_info->get_firmware_version();

        // Effective frequencies and enabled masks are published from 19.5, the winning arbiters and target reason
        // from 19.7, and the host limit from 19.8.
        bool has_arb_freqs = fw_version >= FirmwareBundleVersion(19, 5, 0);
        bool has_arbiters = fw_version >= FirmwareBundleVersion(19, 7, 0);
        bool has_host_limit = fw_version >= FirmwareBundleVersion(19, 8, 0);

        EXPECT_EQ(fw_info->get_host_aiclk_limit().has_value(), has_host_limit);

        std::optional<AiclkArbitration> arbitration = fw_info->get_aiclk_arbitration();
        ASSERT_EQ(arbitration.has_value(), has_arb_freqs);
        if (!arbitration.has_value()) {
            continue;
        }
        EXPECT_EQ(arbitration->min_arbiter.has_value(), has_arbiters);
        EXPECT_EQ(arbitration->max_arbiter.has_value(), has_arbiters);
        EXPECT_EQ(arbitration->target_reason.has_value(), has_arbiters);

        // The target arbiter is only set when the reason says an arbiter chose the target, and then holds the matching
        // arbiter type.
        if (arbitration->target_reason == AiclkTargetReason::MIN_ARBITER) {
            ASSERT_TRUE(arbitration->target_arbiter.has_value());
            EXPECT_TRUE(std::holds_alternative<AiclkMinArbiter>(arbitration->target_arbiter.value()));
        } else if (arbitration->target_reason == AiclkTargetReason::MAX_ARBITER) {
            ASSERT_TRUE(arbitration->target_arbiter.has_value());
            EXPECT_TRUE(std::holds_alternative<AiclkMaxArbiter>(arbitration->target_arbiter.value()));
        } else {
            EXPECT_FALSE(arbitration->target_arbiter.has_value());
        }
    }
}

TEST_F(TestFirmwareInfoProvider, BlackholeKernelNopThrottler) {
    for (const auto& tt_device : get_tt_devices()) {
        if (tt_device->get_arch() != tt::ARCH::BLACKHOLE) {
            continue;
        }
        auto* fw_info = tt_device->get_firmware_info_provider();
        FirmwareBundleVersion fw_version = fw_info->get_firmware_version();

        // The throttler and its counters are published from 19.12, the capability and active-config flags from 19.13.
        bool has_throttler = fw_version >= FirmwareBundleVersion(19, 12, 0);
        bool has_feature_flags = fw_version >= FirmwareBundleVersion(19, 13, 0);

        EXPECT_EQ(fw_info->get_nop_start_count().has_value(), has_throttler);
        EXPECT_EQ(fw_info->get_nop_on_duration().has_value(), has_throttler);

        // Only firmware that publishes the capability flags says whether the GDDR thermal-trip action is supported. The
        // kernel NOP throttler is also known to be supported on 19.12, before the flags exist.
        std::optional<bool> trip_action_supported =
            fw_info->is_capability_supported(FirmwareCapability::GDDR_THERMAL_TRIP_ACTION);
        EXPECT_EQ(trip_action_supported.has_value(), has_feature_flags);
        EXPECT_EQ(
            fw_info->is_capability_enabled(FirmwareCapability::GDDR_THERMAL_TRIP_ACTION).has_value(),
            trip_action_supported.value_or(false));

        std::optional<bool> supported = fw_info->is_capability_supported(FirmwareCapability::KERNEL_NOP_THROTTLER);
        EXPECT_EQ(supported.has_value(), has_throttler);
        if (!supported.value_or(false)) {
            EXPECT_FALSE(fw_info->is_capability_enabled(FirmwareCapability::KERNEL_NOP_THROTTLER).has_value());
            EXPECT_FALSE(fw_info->get_kernel_nop_throttler_stop_freq().has_value());
            continue;
        }
        EXPECT_TRUE(fw_info->is_capability_enabled(FirmwareCapability::KERNEL_NOP_THROTTLER).has_value());
        EXPECT_TRUE(fw_info->get_kernel_nop_throttler_stop_freq().has_value());
    }
}

TEST_F(TestFirmwareInfoProvider, BlackholeDeviceEvents) {
    for (const auto& tt_device : get_tt_devices()) {
        if (tt_device->get_arch() != tt::ARCH::BLACKHOLE) {
            continue;
        }
        auto* fw_info = tt_device->get_firmware_info_provider();
        bool has_device_events_flag = fw_info->get_firmware_version() >= FirmwareBundleVersion(19, 18, 0);

        std::optional<bool> supported = fw_info->is_capability_supported(FirmwareCapability::DEVICE_EVENTS);
        // Production firmware that has the flag always supports device events; only recovery builds clear it.
        EXPECT_EQ(supported, has_device_events_flag ? std::optional<bool>(true) : std::nullopt);
        EXPECT_EQ(
            fw_info->is_capability_enabled(FirmwareCapability::DEVICE_EVENTS).has_value(), supported.value_or(false));
    }
}

TEST_F(TestFirmwareInfoProvider, WormholeHasNoBlackholeOnlyTelemetry) {
    for (const auto& tt_device : get_tt_devices()) {
        if (tt_device->get_arch() != tt::ARCH::WORMHOLE_B0) {
            continue;
        }
        auto* fw_info = tt_device->get_firmware_info_provider();

        // Wormhole reuses tags 78 and 79 for fan telemetry, so the capability queries must not decode them.
        for (FirmwareCapability capability :
             {FirmwareCapability::KERNEL_NOP_THROTTLER,
              FirmwareCapability::GDDR_THERMAL_TRIP_ACTION,
              FirmwareCapability::DEVICE_EVENTS}) {
            EXPECT_FALSE(fw_info->is_capability_supported(capability).has_value());
            EXPECT_FALSE(fw_info->is_capability_enabled(capability).has_value());
        }
        EXPECT_FALSE(fw_info->get_enabled_l2cpus().has_value());
        EXPECT_TRUE(fw_info->get_pcie_modes().empty());
        EXPECT_FALSE(fw_info->get_aiclk_arbitration().has_value());
        EXPECT_FALSE(fw_info->get_nop_start_count().has_value());
    }
}
