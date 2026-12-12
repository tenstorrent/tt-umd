// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#include "tt_device/protocol/chippy_bus_transports.hpp"

#include <fmt/format.h>

#include "tt-umd/utils/error.hpp"

namespace tt::umd {

std::vector<std::unique_ptr<BusTransport>> make_chippy_bus_transports(
    IODeviceType transport,
    const EndpointDiscoveryOptions& options,
    const att::PackageMaps& package,
    const std::vector<uint32_t>& chain_positions) {
    switch (transport) {
        case IODeviceType::AXI:
            return make_emu_axi_bus_transports(options, package);
        case IODeviceType::JTAG:
            return make_jtag2axi_bus_transports(options, package, chain_positions);
        default:
            break;
    }
    UMD_THROW(
        error::RuntimeError,
        fmt::format("There are no bus transports for a {} endpoint.", DeviceTypeToString.at(transport)));
}

}  // namespace tt::umd
