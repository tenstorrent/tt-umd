// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

// Host kernel-driver specific implementation of the pre-open device queries.
// A platform with a different kernel driver provides its own file in place of this one.

#include <fmt/format.h>

#include <vector>

#include "tt-umd/pcie/pci_device.hpp"
#include "tt-umd/tt_device/tt_device_factory.hpp"
#include "tt-umd/types/arch.hpp"
#include "tt-umd/utils/error.hpp"

namespace tt::umd {

std::vector<int> enumerate_tt_devices(IODeviceType device_type) {
    switch (device_type) {
        case IODeviceType::PCIe:
            return PCIDevice::enumerate_devices();
        default:
            UMD_THROW(
                error::RuntimeError,
                fmt::format(
                    "Unsupported device type {} for enumerate_tt_devices.", DeviceTypeToString.at(device_type)));
    }
}

tt::ARCH get_tt_device_arch(int device_number, IODeviceType device_type) {
    switch (device_type) {
        case IODeviceType::PCIe:
            return PCIDevice::read_device_info(fmt::format("/dev/tenstorrent/{}", device_number)).get_arch();
        default:
            UMD_THROW(
                error::RuntimeError,
                fmt::format("Unsupported device type {} for get_tt_device_arch.", DeviceTypeToString.at(device_type)));
    }
}

}  // namespace tt::umd
