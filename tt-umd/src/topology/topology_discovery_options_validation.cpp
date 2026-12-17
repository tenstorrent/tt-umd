// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#include "topology/topology_discovery_options_validation.hpp"

#include <fmt/format.h>

#include <string>

#include "tt-umd/types/communication_protocol.hpp"
#include "tt-umd/utils/error.hpp"

namespace tt::umd {

// Names are prefixed: a unity build merges this anonymous namespace with those of its batch.
namespace {

[[noreturn]] void discovery_option_error(
    const std::string& field, const std::string& problem, const std::string& expected, const std::string& got) {
    UMD_THROW(error::RuntimeError, fmt::format("{}: {}; expected {}, got {}", field, problem, expected, got));
}

}  // namespace

void validate_discovery_options(const TopologyDiscoveryOptions& options) {
    const bool endpoint_transport =
        options.io_device_type == IODeviceType::AXI || options.io_device_type == IODeviceType::JTAG;
    const std::string transport = DeviceTypeToString.at(options.io_device_type);

    if (!options.endpoint.has_value()) {
        // The simulation path reports a transport it does not model itself.
        if (endpoint_transport && !options.simulation.has_value()) {
            discovery_option_error(
                "endpoint",
                fmt::format("unset for io_device_type {}, which is reached through a register endpoint", transport),
                "the endpoint's options",
                "none");
        }
        return;
    }

    if (!endpoint_transport) {
        discovery_option_error(
            "io_device_type", "not an endpoint transport, while endpoint is set", "AXI or JTAG", transport);
    }
    if (options.simulation.has_value()) {
        discovery_option_error("endpoint", "set together with simulation", "one of endpoint and simulation", "both");
    }
    if (options.use_safe_api) {
        discovery_option_error(
            "use_safe_api", "set for an endpoint, and the safe API exists for PCIe only", "false", "true");
    }
    if (options.soc_descriptor_path.empty()) {
        discovery_option_error(
            "soc_descriptor_path",
            "empty for an endpoint, which has no bus to probe an architecture from",
            "the path of the package's SoC descriptor",
            "an empty string");
    }
}

}  // namespace tt::umd
