// SPDX-FileCopyrightText: © 2025 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#include "tt-umd/types/telemetry.hpp"

#include <fmt/format.h>

#include <chrono>
#include <cstdint>
#include <ctime>
#include <cxxopts.hpp>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <memory>
#include <optional>
#include <ostream>
#include <sstream>
#include <string>
#include <thread>
#include <tt-logger/tt-logger.hpp>

#include "common.hpp"
#include "tt-umd/firmware/firmware_info_provider.hpp"
#include "tt-umd/firmware_telemetry/firmware_telemetry_reader.hpp"
#include "tt-umd/topology/topology_discovery.hpp"
#include "tt-umd/types/cluster_descriptor_types.hpp"

using namespace tt::umd;

std::string run_default_telemetry(tt::ChipId chip_id, FirmwareInfoProvider* firmware_info_provider) {
    if (firmware_info_provider == nullptr) {
        return fmt::format("Could not get information for chip ID {}.", chip_id);
    }

    double asic_temperature = firmware_info_provider->get_asic_temperature().value_or(0.0);
    double board_temperature = firmware_info_provider->get_board_temperature().value_or(0);
    uint32_t aiclk = firmware_info_provider->get_aiclk().value_or(0);
    uint32_t axiclk = firmware_info_provider->get_axiclk().value_or(0);
    uint32_t arcclk = firmware_info_provider->get_arcclk().value_or(0);
    uint32_t tdp = firmware_info_provider->get_tdp().value_or(0);
    uint32_t tdc = firmware_info_provider->get_tdc().value_or(0);
    uint32_t vcore = firmware_info_provider->get_vcore().value_or(0);
    std::optional<uint32_t> tdp_limit = firmware_info_provider->get_tdp_limit();

    return fmt::format(
        "Chip ID {} - Chip {:.2f} °C, Board {:.2f} °C, AICLK {} MHz, AXICLK {} MHz, ARCCLK {} MHz, "
        "TDP {}/{} W, TDC {} A, VCORE {} mV",
        chip_id,
        asic_temperature,
        board_temperature,
        aiclk,
        axiclk,
        arcclk,
        tdp,
        tdp_limit.has_value() ? std::to_string(tdp_limit.value()) : "N/A",
        tdc,
        vcore);
}

int main(int argc, char* argv[]) {
    cxxopts::Options options("telemetry", "Poll telemetry values from devices.");

    options.add_options()(
        "t,tag",
        "Telemetry tag to read. If omitted, will run default telemetry mode which reads aiclk, "
        "power, temperature and vcore. See tt-umd/api/tt-umd/types/telemetry.hpp "
        "for all available tags.",
        cxxopts::value<uint8_t>())(
        "f,freq", "Frequency of polling in microseconds.", cxxopts::value<int>()->default_value("1000"))(
        "n,count",
        "Number of polling iterations. If set to 0, will poll indefinitely.",
        cxxopts::value<int>()->default_value("0"))(
        "o,outfile",
        "Output file to dump telemetry to. If omitted, will print out to stdout.",
        cxxopts::value<std::string>())("h,help", "Print usage");

    auto result = options.parse(argc, argv);

    if (result.count("help")) {
        std::cout << options.help() << std::endl;
        return 0;
    }

    int frequency_us = result["freq"].as<int>();
    std::optional<uint8_t> telemetry_tag;
    if (result.count("tag")) {
        telemetry_tag = result["tag"].as<uint8_t>();
    }
    int max_count = result["count"].as<int>();

    auto [cluster_desc, tt_devices_map] = TopologyDiscovery::discover();

    std::ofstream output_file;
    if (result.count("outfile")) {
        output_file.open(result["outfile"].as<std::string>());
        if (!output_file.is_open()) {
            std::cerr << "Failed to open output file: " << result["outfile"].as<std::string>() << std::endl;
        }
    }

    for (int iteration = 0; max_count == 0 || iteration < max_count; iteration++) {
        auto start_time = std::chrono::steady_clock::now();
        for (auto& [chip_id, tt_device] : tt_devices_map) {
            std::string telemetry_message;
            if (!telemetry_tag.has_value()) {
                auto arch = tt_device->get_arch();
                if (arch == tt::ARCH::WORMHOLE_B0 || arch == tt::ARCH::BLACKHOLE) {
                    telemetry_message = run_default_telemetry(chip_id, tt_device->get_firmware_info_provider());
                } else {
                    UMD_THROW(error::RuntimeError, "Unsupported device architecture.");
                }
            } else if (FirmwareTelemetryReader* telemetry_reader = tt_device->get_firmware_telemetry_reader()) {
                uint32_t telemetry_value = telemetry_reader->read_entry(telemetry_tag.value());
                telemetry_message = fmt::format("Chip ID {} - Telemetry value: 0x{:x}", chip_id, telemetry_value);
            } else {
                telemetry_message = fmt::format("Could not get information for chip ID {}.", chip_id);
            }
            if (output_file.is_open()) {
                auto timestamp = std::chrono::system_clock::now();
                auto time = std::chrono::system_clock::to_time_t(timestamp);
                auto fractional_seconds =
                    std::chrono::duration_cast<std::chrono::microseconds>(timestamp.time_since_epoch()) % 1000000;

                std::stringstream ss;
                ss << std::put_time(std::localtime(&time), "%F %T") << "." << std::setfill('0') << std::setw(6)
                   << fractional_seconds.count() << " - " << telemetry_message;
                output_file << ss.str() << std::endl;
            } else {
                log_info(tt::LogUMD, "{}", telemetry_message);
            }
        }

        auto end_time = std::chrono::steady_clock::now();
        auto time_passed = std::chrono::duration_cast<std::chrono::microseconds>(end_time - start_time).count();
        uint64_t time_to_wait = frequency_us - time_passed;
        if (time_to_wait > 0) {
            std::this_thread::sleep_for(std::chrono::microseconds(time_to_wait));
        }
    }

    return 0;
}
