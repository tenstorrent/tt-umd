// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#include "tt_device/endpoint_options.hpp"

#include <fmt/format.h>
#include <fmt/ranges.h>

#include <set>
#include <string>

#include "coordinates/att/grendel_packages.hpp"
#include "tt-umd/utils/error.hpp"

namespace tt::umd {

// Names are prefixed: a unity build merges this anonymous namespace with those of its batch.
namespace {

std::string endpoint_bus_ids(const att::PackageMaps& package) {
    std::string ids;
    for (uint32_t i = 0; i < package.buses.size(); ++i) {
        ids += fmt::format("{}{}", i == 0 ? "" : ", ", package.buses[i].emu_axi_id);
    }
    return ids;
}

[[noreturn]] void endpoint_option_error(
    const std::string& field, const std::string& problem, const std::string& expected, const std::string& got) {
    UMD_THROW(error::RuntimeError, fmt::format("{}: {}; expected {}, got {}", field, problem, expected, got));
}

}  // namespace

void validate_endpoint_options(
    IODeviceType transport, const EndpointDiscoveryOptions& options, const att::PackageMaps& package) {
    if (transport != IODeviceType::AXI && transport != IODeviceType::JTAG) {
        endpoint_option_error(
            "transport", "not an endpoint transport", "AXI or JTAG", DeviceTypeToString.at(transport));
    }
    if (options.host.empty()) {
        endpoint_option_error("host", "empty", "a host name or address", "an empty string");
    }
    if (options.port == 0) {
        endpoint_option_error("port", "zero", "a TCP port from 1 to 65535", "0");
    }

    const std::string positions = fmt::format("{{{}}}", fmt::join(options.chain_positions, ", "));
    if (transport == IODeviceType::AXI) {
        if (!options.chain_positions.empty()) {
            endpoint_option_error(
                "chain_positions", "set for AXI, which has no scan chain", "an empty list", positions);
        }
        return;
    }

    if (options.jtag2axi_version != Jtag2AxiVersion::V1 && options.jtag2axi_version != Jtag2AxiVersion::V2) {
        endpoint_option_error(
            "jtag2axi_version",
            "not a JTAG2AXI version",
            "V1 or V2",
            std::to_string(static_cast<int>(options.jtag2axi_version)));
    }

    const uint32_t bus_count = package.buses.size();
    const std::string buses = endpoint_bus_ids(package);
    if (options.chain_positions.empty()) {
        if (bus_count != 1) {
            endpoint_option_error(
                "chain_positions",
                fmt::format("empty for package '{}', which has more than one bus", package.name),
                fmt::format("{} positions, one per bus ({})", bus_count, buses),
                positions);
        }
        return;
    }
    if (options.chain_positions.size() != bus_count) {
        endpoint_option_error(
            "chain_positions",
            fmt::format("wrong length for package '{}'", package.name),
            fmt::format("{} position{}, one per bus ({})", bus_count, bus_count == 1 ? "" : "s", buses),
            fmt::format("{} in {}", options.chain_positions.size(), positions));
    }
    const std::set<uint32_t> distinct(options.chain_positions.begin(), options.chain_positions.end());
    if (distinct.size() != options.chain_positions.size()) {
        endpoint_option_error(
            "chain_positions",
            "a position is repeated",
            fmt::format("a distinct position for each bus ({})", buses),
            positions);
    }
}

std::vector<uint32_t> resolve_chain_positions(
    IODeviceType transport, const EndpointDiscoveryOptions& options, const att::PackageMaps& package) {
    if (transport != IODeviceType::JTAG) {
        return {};
    }
    if (options.chain_positions.empty() && package.buses.size() == 1) {
        return {0};
    }
    return options.chain_positions;
}

}  // namespace tt::umd
