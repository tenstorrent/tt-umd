// SPDX-FileCopyrightText: © 2025 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#include <nanobind/nanobind.h>
#include <nanobind/stl/map.h>
#include <nanobind/stl/optional.h>
#include <nanobind/stl/pair.h>
#include <nanobind/stl/string.h>
#include <nanobind/stl/unique_ptr.h>
#include <nanobind/stl/unordered_map.h>
#include <nanobind/stl/vector.h>

#include "tt-umd/firmware/firmware_info_provider.hpp"
#include "tt-umd/firmware/firmware_utils.hpp"
#include "tt-umd/firmware_telemetry/arc_telemetry_reader.hpp"
#include "tt-umd/firmware_telemetry/firmware_telemetry_reader.hpp"
#include "tt-umd/firmware_telemetry/smbus_arc_telemetry_reader.hpp"
#include "tt-umd/soc_descriptor.hpp"
#include "tt-umd/tt_device/tt_device.hpp"
#include "tt-umd/types/core_coordinates.hpp"
#include "tt-umd/types/gddr_telemetry.hpp"
#include "tt-umd/types/noc_id.hpp"
#include "tt-umd/types/telemetry.hpp"
#include "tt-umd/types/wormhole_telemetry.hpp"

namespace nb = nanobind;
// Releases Python's Global Interpreter Lock (GIL) for the duration of the C++ call,
// allowing other Python threads to run in parallel while this binding executes. Pass
// release_gil() as a call guard to nb::class_::def() on methods that don't touch the
// Python interpreter (e.g. blocking device I/O), so callers can drive UMD concurrently
// from multiple Python threads.
using release_gil = nb::call_guard<nb::gil_scoped_release>;

using namespace tt::umd;

// Wraps a method whose last parameter is a NocId so that omitting noc_id from Python routes on the
// thread-selected NOC (set_thread_noc_id()), which Python callers rely on until they pass it
// explicitly. Leading lists the parameters before the NocId.
template <typename... Leading>
struct OnThreadNocByDefault {
    template <typename Class, typename Ret>
    auto operator()(Ret (Class::*method)(Leading..., NocId)) const {
        return [method](Class& self, Leading... args, std::optional<NocId> noc_id) {
            return (self.*method)(args..., noc_id.value_or(get_selected_noc_id()));
        };
    }

    template <typename Class, typename Ret>
    auto operator()(Ret (Class::*method)(Leading..., NocId) const) const {
        return [method](const Class& self, Leading... args, std::optional<NocId> noc_id) {
            return (self.*method)(args..., noc_id.value_or(get_selected_noc_id()));
        };
    }
};

template <typename... Leading>
constexpr OnThreadNocByDefault<Leading...> on_thread_noc_by_default{};

void bind_telemetry(nb::module_& m) {
    // Create a submodule for wormhole, so that we can expose telemetry through it.
    // The submodule matches namespace used in C++.
    auto wormhole = m.def_submodule("wormhole", "Wormhole-related functionality");

    nb::enum_<wormhole::LegacyTelemetryTag>(wormhole, "TelemetryTag")
        .value("ENUM_VERSION", wormhole::LegacyTelemetryTag::ENUM_VERSION)
        .value("DEVICE_ID", wormhole::LegacyTelemetryTag::DEVICE_ID)
        .value("ASIC_RO", wormhole::LegacyTelemetryTag::ASIC_RO)
        .value("ASIC_IDD", wormhole::LegacyTelemetryTag::ASIC_IDD)
        .value("BOARD_ID_HIGH", wormhole::LegacyTelemetryTag::BOARD_ID_HIGH)
        .value("BOARD_ID_LOW", wormhole::LegacyTelemetryTag::BOARD_ID_LOW)
        .value("ARC0_FW_VERSION", wormhole::LegacyTelemetryTag::ARC0_FW_VERSION)
        .value("ARC1_FW_VERSION", wormhole::LegacyTelemetryTag::ARC1_FW_VERSION)
        .value("ARC2_FW_VERSION", wormhole::LegacyTelemetryTag::ARC2_FW_VERSION)
        .value("ARC3_FW_VERSION", wormhole::LegacyTelemetryTag::ARC3_FW_VERSION)
        .value("SPIBOOTROM_FW_VERSION", wormhole::LegacyTelemetryTag::SPIBOOTROM_FW_VERSION)
        .value("ETH_FW_VERSION", wormhole::LegacyTelemetryTag::ETH_FW_VERSION)
        .value("DM_BL_FW_VERSION", wormhole::LegacyTelemetryTag::DM_BL_FW_VERSION)
        .value("DM_APP_FW_VERSION", wormhole::LegacyTelemetryTag::DM_APP_FW_VERSION)
        .value("DDR_STATUS", wormhole::LegacyTelemetryTag::DDR_STATUS)
        .value("ETH_STATUS0", wormhole::LegacyTelemetryTag::ETH_STATUS0)
        .value("ETH_STATUS1", wormhole::LegacyTelemetryTag::ETH_STATUS1)
        .value("PCIE_STATUS", wormhole::LegacyTelemetryTag::PCIE_STATUS)
        .value("FAULTS", wormhole::LegacyTelemetryTag::FAULTS)
        .value("ARC0_HEALTH", wormhole::LegacyTelemetryTag::ARC0_HEALTH)
        .value("ARC1_HEALTH", wormhole::LegacyTelemetryTag::ARC1_HEALTH)
        .value("ARC2_HEALTH", wormhole::LegacyTelemetryTag::ARC2_HEALTH)
        .value("ARC3_HEALTH", wormhole::LegacyTelemetryTag::ARC3_HEALTH)
        .value("FAN_SPEED", wormhole::LegacyTelemetryTag::FAN_SPEED)
        .value("AICLK", wormhole::LegacyTelemetryTag::AICLK)
        .value("AXICLK", wormhole::LegacyTelemetryTag::AXICLK)
        .value("ARCCLK", wormhole::LegacyTelemetryTag::ARCCLK)
        .value("THROTTLER", wormhole::LegacyTelemetryTag::THROTTLER)
        .value("VCORE", wormhole::LegacyTelemetryTag::VCORE)
        .value("ASIC_TEMPERATURE", wormhole::LegacyTelemetryTag::ASIC_TEMPERATURE)
        .value("VREG_TEMPERATURE", wormhole::LegacyTelemetryTag::VREG_TEMPERATURE)
        .value("BOARD_TEMPERATURE", wormhole::LegacyTelemetryTag::BOARD_TEMPERATURE)
        .value("TDP", wormhole::LegacyTelemetryTag::TDP)
        .value("TDC", wormhole::LegacyTelemetryTag::TDC)
        .value("VDD_LIMITS", wormhole::LegacyTelemetryTag::VDD_LIMITS)
        .value("THM_LIMITS", wormhole::LegacyTelemetryTag::THM_LIMITS)
        .value("WH_FW_DATE", wormhole::LegacyTelemetryTag::WH_FW_DATE)
        .value("ASIC_TMON0", wormhole::LegacyTelemetryTag::ASIC_TMON0)
        .value("ASIC_TMON1", wormhole::LegacyTelemetryTag::ASIC_TMON1)
        .value("MVDDQ_POWER", wormhole::LegacyTelemetryTag::MVDDQ_POWER)
        .value("GDDR_TRAIN_TEMP0", wormhole::LegacyTelemetryTag::GDDR_TRAIN_TEMP0)
        .value("GDDR_TRAIN_TEMP1", wormhole::LegacyTelemetryTag::GDDR_TRAIN_TEMP1)
        .value("BOOT_DATE", wormhole::LegacyTelemetryTag::BOOT_DATE)
        .value("RT_SECONDS", wormhole::LegacyTelemetryTag::RT_SECONDS)
        .value("ETH_DEBUG_STATUS0", wormhole::LegacyTelemetryTag::ETH_DEBUG_STATUS0)
        .value("ETH_DEBUG_STATUS1", wormhole::LegacyTelemetryTag::ETH_DEBUG_STATUS1)
        .value("TT_FLASH_VERSION", wormhole::LegacyTelemetryTag::TT_FLASH_VERSION)
        .value("ETH_LOOPBACK_STATUS", wormhole::LegacyTelemetryTag::ETH_LOOPBACK_STATUS)
        .value("ETH_LIVE_STATUS", wormhole::LegacyTelemetryTag::ETH_LIVE_STATUS)
        .value("FW_BUNDLE_VERSION", wormhole::LegacyTelemetryTag::FW_BUNDLE_VERSION)
        .value("NUMBER_OF_TAGS", wormhole::LegacyTelemetryTag::NUMBER_OF_TAGS)
        .def(
            "__int__", [](wormhole::LegacyTelemetryTag tag) { return static_cast<int>(tag); }, release_gil());

    // Universal telemetry tags for all archs for newer firmware.
    nb::enum_<TelemetryTag>(m, "TelemetryTag")
        .value("BOARD_ID_HIGH", TelemetryTag::BOARD_ID_HIGH)
        .value("BOARD_ID_LOW", TelemetryTag::BOARD_ID_LOW)
        .value("ASIC_ID", TelemetryTag::ASIC_ID)
        .value("HARVESTING_STATE", TelemetryTag::HARVESTING_STATE)
        .value("UPDATE_TELEM_SPEED", TelemetryTag::UPDATE_TELEM_SPEED)
        .value("VCORE", TelemetryTag::VCORE)
        .value("TDP", TelemetryTag::TDP)
        .value("TDC", TelemetryTag::TDC)
        .value("VDD_LIMITS", TelemetryTag::VDD_LIMITS)
        .value("THM_LIMIT_SHUTDOWN", TelemetryTag::THM_LIMIT_SHUTDOWN)
        .value("ASIC_TEMPERATURE", TelemetryTag::ASIC_TEMPERATURE)
        .value("VREG_TEMPERATURE", TelemetryTag::VREG_TEMPERATURE)
        .value("BOARD_TEMPERATURE", TelemetryTag::BOARD_TEMPERATURE)
        .value("AICLK", TelemetryTag::AICLK)
        .value("AXICLK", TelemetryTag::AXICLK)
        .value("ARCCLK", TelemetryTag::ARCCLK)
        .value("L2CPUCLK0", TelemetryTag::L2CPUCLK0)
        .value("L2CPUCLK1", TelemetryTag::L2CPUCLK1)
        .value("L2CPUCLK2", TelemetryTag::L2CPUCLK2)
        .value("L2CPUCLK3", TelemetryTag::L2CPUCLK3)
        .value("ETH_LIVE_STATUS", TelemetryTag::ETH_LIVE_STATUS)
        .value("DDR_STATUS", TelemetryTag::GDDR_STATUS)
        .value("DDR_SPEED", TelemetryTag::GDDR_SPEED)
        .value("ETH_FW_VERSION", TelemetryTag::ETH_FW_VERSION)
        .value("GDDR_FW_VERSION", TelemetryTag::GDDR_FW_VERSION)
        .value("DM_APP_FW_VERSION", TelemetryTag::DM_APP_FW_VERSION)
        .value("DM_BL_FW_VERSION", TelemetryTag::DM_BL_FW_VERSION)
        .value("FLASH_BUNDLE_VERSION", TelemetryTag::FLASH_BUNDLE_VERSION)
        .value("CM_FW_VERSION", TelemetryTag::CM_FW_VERSION)
        .value("L2CPU_FW_VERSION", TelemetryTag::L2CPU_FW_VERSION)
        .value("FAN_SPEED", TelemetryTag::FAN_SPEED)
        .value("TIMER_HEARTBEAT", TelemetryTag::TIMER_HEARTBEAT)
        .value("TELEMETRY_ENUM_COUNT", TelemetryTag::TELEMETRY_ENUM_COUNT)
        .value("ENABLED_TENSIX_COL", TelemetryTag::ENABLED_TENSIX_COL)
        .value("ENABLED_ETH", TelemetryTag::ENABLED_ETH)
        .value("ENABLED_GDDR", TelemetryTag::ENABLED_GDDR)
        .value("ENABLED_L2CPU", TelemetryTag::ENABLED_L2CPU)
        .value("PCIE_USAGE", TelemetryTag::PCIE_USAGE)
        .value("NOC_TRANSLATION", TelemetryTag::NOC_TRANSLATION)
        .value("FAN_RPM", TelemetryTag::FAN_RPM)
        .value("GDDR_0_1_TEMP", TelemetryTag::GDDR_0_1_TEMP)
        .value("GDDR_2_3_TEMP", TelemetryTag::GDDR_2_3_TEMP)
        .value("GDDR_4_5_TEMP", TelemetryTag::GDDR_4_5_TEMP)
        .value("GDDR_6_7_TEMP", TelemetryTag::GDDR_6_7_TEMP)
        .value("GDDR_0_1_CORR_ERRS", TelemetryTag::GDDR_0_1_CORR_ERRS)
        .value("GDDR_2_3_CORR_ERRS", TelemetryTag::GDDR_2_3_CORR_ERRS)
        .value("GDDR_4_5_CORR_ERRS", TelemetryTag::GDDR_4_5_CORR_ERRS)
        .value("GDDR_6_7_CORR_ERRS", TelemetryTag::GDDR_6_7_CORR_ERRS)
        .value("GDDR_UNCORR_ERRS", TelemetryTag::GDDR_UNCORR_ERRS)
        .value("MAX_GDDR_TEMP", TelemetryTag::MAX_GDDR_TEMP)
        .value("ASIC_LOCATION", TelemetryTag::ASIC_LOCATION)
        .value("BOARD_POWER_LIMIT", TelemetryTag::BOARD_POWER_LIMIT)
        .value("TDC_LIMIT_MAX", TelemetryTag::TDC_LIMIT_MAX)
        .value("THM_LIMIT_THROTTLE", TelemetryTag::THM_LIMIT_THROTTLE)
        .value("TT_FLASH_VERSION", TelemetryTag::TT_FLASH_VERSION)
        .value("THERM_TRIP_COUNT", TelemetryTag::THERM_TRIP_COUNT)
        .value("ASIC_ID_HIGH", TelemetryTag::ASIC_ID_HIGH)
        .value("ASIC_ID_LOW", TelemetryTag::ASIC_ID_LOW)
        .value("AICLK_LIMIT_MAX", TelemetryTag::AICLK_LIMIT_MAX)
        .value("TDP_LIMIT_MAX", TelemetryTag::TDP_LIMIT_MAX)
        .value("AICLK_ARB_MIN", TelemetryTag::AICLK_ARB_MIN)
        .value("AICLK_ARB_MAX", TelemetryTag::AICLK_ARB_MAX)
        .value("ENABLED_MIN_ARB", TelemetryTag::ENABLED_MIN_ARB)
        .value("ENABLED_MAX_ARB", TelemetryTag::ENABLED_MAX_ARB)
        .value("NUMBER_OF_TAGS", TelemetryTag::NUMBER_OF_TAGS)
        .def(
            "__int__", [](TelemetryTag tag) { return static_cast<int>(tag); }, release_gil());

    nb::enum_<GddrModule>(m, "GddrModule", "GDDR module indices for Blackhole")
        .value("GDDR_0", GddrModule::GDDR_0)
        .value("GDDR_1", GddrModule::GDDR_1)
        .value("GDDR_2", GddrModule::GDDR_2)
        .value("GDDR_3", GddrModule::GDDR_3)
        .value("GDDR_4", GddrModule::GDDR_4)
        .value("GDDR_5", GddrModule::GDDR_5)
        .value("GDDR_6", GddrModule::GDDR_6)
        .value("GDDR_7", GddrModule::GDDR_7)
        .def(
            "__int__", [](GddrModule gddr) { return static_cast<int>(gddr); }, release_gil());

    nb::class_<GddrModuleTelemetry>(m, "GddrModuleTelemetry", "Per-module GDDR telemetry (temp, errors, status).")
        .def_ro("dram_temperature_top", &GddrModuleTelemetry::dram_temperature_top)
        .def_ro("dram_temperature_bottom", &GddrModuleTelemetry::dram_temperature_bottom)
        .def_ro("corr_edc_rd_errors", &GddrModuleTelemetry::corr_edc_rd_errors)
        .def_ro("corr_edc_wr_errors", &GddrModuleTelemetry::corr_edc_wr_errors)
        .def_ro("uncorr_edc_rd_error", &GddrModuleTelemetry::uncorr_edc_rd_error)
        .def_ro("uncorr_edc_wr_error", &GddrModuleTelemetry::uncorr_edc_wr_error);

    nb::class_<GddrTelemetry>(
        m, "GddrTelemetry", "Aggregated GDDR telemetry for monitoring/early warning of DRAM failure.")
        .def_prop_ro("modules", [](const GddrTelemetry& t) {
            nb::dict d;
            for (const auto& [key, value] : t.modules) {
                d[nb::cast(key)] = nb::cast(value);
            }
            return d;
        });

    nb::class_<FirmwareTelemetryReader>(m, "FirmwareTelemetryReader")
        .def(
            "read_entry",
            on_thread_noc_by_default<uint8_t>(&FirmwareTelemetryReader::read_entry),
            nb::arg("telemetry_tag"),
            nb::arg("noc_id") = nb::none(),
            release_gil())
        .def(
            "is_entry_available",
            on_thread_noc_by_default<uint8_t>(&FirmwareTelemetryReader::is_entry_available),
            nb::arg("telemetry_tag"),
            nb::arg("noc_id") = nb::none(),
            release_gil());

    nb::class_<ArcTelemetryReader, FirmwareTelemetryReader>(m, "ArcTelemetryReader")
        .def(
            "read_entry",
            on_thread_noc_by_default<uint8_t>(&ArcTelemetryReader::read_entry),
            nb::arg("telemetry_tag"),
            nb::arg("noc_id") = nb::none(),
            release_gil())
        .def(
            "is_entry_available",
            on_thread_noc_by_default<uint8_t>(&ArcTelemetryReader::is_entry_available),
            nb::arg("telemetry_tag"),
            nb::arg("noc_id") = nb::none(),
            release_gil());

    // SmBusArcTelemetryReader binding - for direct instantiation when SMBUS telemetry is needed.
    nb::class_<SmBusArcTelemetryReader, ArcTelemetryReader>(m, "SmBusArcTelemetryReader")
        .def(
            "__init__",
            [](SmBusArcTelemetryReader* self, TTDevice* tt_device, std::optional<NocId> noc_id) {
                const SocDescriptor& soc_descriptor = tt_device->get_soc_descriptor();
                const CoreCoord arc_core = soc_descriptor.get_cores(tt::CoreType::ARC).at(0);
                new (self) SmBusArcTelemetryReader(
                    tt_device->get_device_protocol(),
                    soc_descriptor.translate_chip_coord_to_translated(arc_core, NocId::NOC0),
                    soc_descriptor.translate_chip_coord_to_translated(arc_core, NocId::NOC1),
                    SmBusArcTelemetryReader::DEFAULT_TELEMETRY_NOC_ADDR,
                    noc_id.value_or(get_selected_noc_id()));
            },
            nb::arg("tt_device"),
            nb::arg("noc_id") = nb::none(),
            release_gil())
        .def(
            "read_entry",
            on_thread_noc_by_default<uint8_t>(&SmBusArcTelemetryReader::read_entry),
            nb::arg("telemetry_tag"),
            nb::arg("noc_id") = nb::none(),
            release_gil())
        .def(
            "is_entry_available",
            on_thread_noc_by_default<uint8_t>(&SmBusArcTelemetryReader::is_entry_available),
            nb::arg("telemetry_tag"),
            nb::arg("noc_id") = nb::none(),
            release_gil());

    nb::enum_<tt::DramTrainingStatus>(m, "DramTrainingStatus")
        .value("IN_PROGRESS", tt::DramTrainingStatus::IN_PROGRESS)
        .value("FAIL", tt::DramTrainingStatus::FAIL)
        .value("SUCCESS", tt::DramTrainingStatus::SUCCESS)
        .def(
            "__int__", [](tt::DramTrainingStatus status) { return static_cast<int>(status); }, release_gil());

    nb::class_<FirmwareInfoProvider>(m, "FirmwareInfoProvider")
        .def(
            "get_firmware_version",
            on_thread_noc_by_default<>(&FirmwareInfoProvider::get_firmware_version),
            nb::arg("noc_id") = nb::none(),
            release_gil())
        .def(
            "get_board_id",
            on_thread_noc_by_default<>(&FirmwareInfoProvider::get_board_id),
            nb::arg("noc_id") = nb::none(),
            release_gil())
        .def(
            "get_extended_board_id",
            on_thread_noc_by_default<>(&FirmwareInfoProvider::get_extended_board_id),
            nb::arg("noc_id") = nb::none(),
            release_gil())
        .def(
            "get_eth_fw_version",
            on_thread_noc_by_default<>(&FirmwareInfoProvider::get_eth_fw_version_semver),
            nb::arg("noc_id") = nb::none(),
            release_gil())
        .def(
            "get_asic_location",
            on_thread_noc_by_default<>(&FirmwareInfoProvider::get_asic_location),
            nb::arg("noc_id") = nb::none(),
            release_gil())
        .def(
            "get_aiclk",
            on_thread_noc_by_default<>(&FirmwareInfoProvider::get_aiclk),
            nb::arg("noc_id") = nb::none(),
            release_gil())
        .def(
            "get_axiclk",
            on_thread_noc_by_default<>(&FirmwareInfoProvider::get_axiclk),
            nb::arg("noc_id") = nb::none(),
            release_gil())
        .def(
            "get_arcclk",
            on_thread_noc_by_default<>(&FirmwareInfoProvider::get_arcclk),
            nb::arg("noc_id") = nb::none(),
            release_gil())
        .def(
            "get_fan_speeds",
            on_thread_noc_by_default<>(&FirmwareInfoProvider::get_fan_speeds),
            nb::arg("noc_id") = nb::none(),
            release_gil())
        .def(
            "get_fan_rpms",
            on_thread_noc_by_default<>(&FirmwareInfoProvider::get_fan_rpms),
            nb::arg("noc_id") = nb::none(),
            release_gil())
        .def(
            "get_tdp",
            on_thread_noc_by_default<>(&FirmwareInfoProvider::get_tdp),
            nb::arg("noc_id") = nb::none(),
            release_gil())
        .def(
            "get_tdc",
            on_thread_noc_by_default<>(&FirmwareInfoProvider::get_tdc),
            nb::arg("noc_id") = nb::none(),
            release_gil())
        .def(
            "get_vcore",
            on_thread_noc_by_default<>(&FirmwareInfoProvider::get_vcore),
            nb::arg("noc_id") = nb::none(),
            release_gil())
        .def(
            "get_board_temperature",
            on_thread_noc_by_default<>(&FirmwareInfoProvider::get_board_temperature),
            nb::arg("noc_id") = nb::none(),
            release_gil())
        .def(
            "get_dram_training_status",
            on_thread_noc_by_default<uint32_t>(&FirmwareInfoProvider::get_dram_training_status),
            nb::arg("num_dram_channels"),
            nb::arg("noc_id") = nb::none(),
            release_gil())
        .def(
            "get_max_clock_freq",
            on_thread_noc_by_default<>(&FirmwareInfoProvider::get_max_clock_freq),
            nb::arg("noc_id") = nb::none(),
            release_gil())
        .def(
            "get_asic_location",
            on_thread_noc_by_default<>(&FirmwareInfoProvider::get_asic_location),
            nb::arg("noc_id") = nb::none(),
            release_gil())
        .def(
            "get_heartbeat",
            on_thread_noc_by_default<>(&FirmwareInfoProvider::get_heartbeat),
            nb::arg("noc_id") = nb::none(),
            release_gil())
        .def(
            "get_aggregated_dram_telemetry",
            on_thread_noc_by_default<>(&FirmwareInfoProvider::get_aggregated_dram_telemetry),
            nb::arg("noc_id") = nb::none(),
            release_gil())
        .def(
            "get_dram_telemetry",
            on_thread_noc_by_default<GddrModule>(&FirmwareInfoProvider::get_dram_telemetry),
            nb::arg("gddr_module"),
            nb::arg("noc_id") = nb::none(),
            release_gil())
        .def(
            "get_dram_speed",
            on_thread_noc_by_default<>(&FirmwareInfoProvider::get_dram_speed),
            nb::arg("noc_id") = nb::none(),
            release_gil())
        .def(
            "get_current_max_dram_temperature",
            on_thread_noc_by_default<>(&FirmwareInfoProvider::get_current_max_dram_temperature),
            nb::arg("noc_id") = nb::none(),
            release_gil())
        .def(
            "get_thm_limit_shutdown",
            on_thread_noc_by_default<>(&FirmwareInfoProvider::get_thm_limit_shutdown),
            nb::arg("noc_id") = nb::none(),
            release_gil())
        .def(
            "get_tdp_limit",
            on_thread_noc_by_default<>(&FirmwareInfoProvider::get_tdp_limit),
            nb::arg("noc_id") = nb::none(),
            release_gil())
        .def(
            "get_board_power_limit",
            on_thread_noc_by_default<>(&FirmwareInfoProvider::get_board_power_limit),
            nb::arg("noc_id") = nb::none(),
            release_gil())
        .def(
            "get_thm_limit_throttle",
            on_thread_noc_by_default<>(&FirmwareInfoProvider::get_thm_limit_throttle),
            nb::arg("noc_id") = nb::none(),
            release_gil())
        .def(
            "get_therm_trip_count",
            on_thread_noc_by_default<>(&FirmwareInfoProvider::get_therm_trip_count),
            nb::arg("noc_id") = nb::none(),
            release_gil())
        .def(
            "get_eth_heartbeat_status_per_core",
            on_thread_noc_by_default<>(&FirmwareInfoProvider::get_eth_heartbeat_status_per_core),
            nb::arg("noc_id") = nb::none(),
            release_gil())
        .def(
            "get_eth_retrain_status_per_core",
            on_thread_noc_by_default<>(&FirmwareInfoProvider::get_eth_retrain_status_per_core),
            nb::arg("noc_id") = nb::none(),
            release_gil())
        .def(
            "get_eth_link_status_per_core",
            on_thread_noc_by_default<>(&FirmwareInfoProvider::get_eth_link_status_per_core),
            nb::arg("noc_id") = nb::none(),
            release_gil())
        .def_static(
            "create_firmware_info_provider",
            // The device's own provider is the one built with its ARC access, so hand that out rather than a copy.
            [](TTDevice* tt_device) { return tt_device->get_firmware_info_provider(); },
            nb::arg("tt_device"),
            nb::rv_policy::reference,
            nb::keep_alive<0, 1>(),
            release_gil());

    m.def(
        "get_minimum_compatible_firmware_version",
        &get_minimum_compatible_firmware_version,
        nb::arg("arch"),
        release_gil());
    m.def(
        "get_latest_supported_firmware_version",
        &get_latest_supported_firmware_version,
        nb::arg("arch"),
        release_gil());
}
