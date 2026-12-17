// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#include "tt_device_model/grendel_table_selection.hpp"

#include <fmt/format.h>

#include <optional>
#include <string>

#include "coordinates/att/grendel_packages.hpp"
#include "tt-umd/coordinates/att/configs/grendel_qsr1_att_map.hpp"
#include "tt-umd/soc_arch_descriptor.hpp"
#include "tt-umd/utils/error.hpp"

namespace tt::umd {

namespace {

std::string grendel_transport_name(IODeviceType transport) {
    switch (transport) {
        case IODeviceType::PCIe:
            return "the kernel driver (PCIe)";
        case IODeviceType::AXI:
            return "emu_axi (AXI)";
        case IODeviceType::JTAG:
            return "JTAG";
        case IODeviceType::UNDEFINED:
            break;
    }
    return "an undefined transport";
}

}  // namespace

std::string chiplet_package_over_kernel_driver_refusal(const std::string& package) {
    return fmt::format(
        "Grendel package '{}' over {} is not supported yet; open it at an emu_axi (AXI) or JTAG endpoint.",
        package,
        grendel_transport_name(IODeviceType::PCIe));
}

const att::MapData& select_address_table(const SocArchDescriptor& descriptor, IODeviceType transport) {
    const std::optional<std::string> package = descriptor.get_package_name();
    switch (transport) {
        case IODeviceType::PCIe:
            if (!package.has_value()) {
                return att::GRENDEL_QSR1_MAP;
            }
            UMD_THROW(error::RuntimeError, chiplet_package_over_kernel_driver_refusal(*package));
        case IODeviceType::AXI:
        case IODeviceType::JTAG: {
            if (!package.has_value()) {
                UMD_THROW(
                    error::RuntimeError,
                    fmt::format(
                        "A Grendel descriptor without `package` (plain Quasar) over {} is not supported yet.",
                        grendel_transport_name(transport)));
            }
            const att::PackageMaps& maps = att::find_package_maps(*package);
            UMD_ASSERT(
                maps.chiplet_local != nullptr,
                error::RuntimeError,
                fmt::format("Grendel package '{}' has no chiplet-local address table.", *package));
            return *maps.chiplet_local;
        }
        case IODeviceType::UNDEFINED:
            break;
    }
    UMD_THROW(
        error::RuntimeError,
        fmt::format("A Grendel device cannot be reached over {}.", grendel_transport_name(transport)));
}

}  // namespace tt::umd
