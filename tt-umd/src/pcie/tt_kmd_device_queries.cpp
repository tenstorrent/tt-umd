// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

// Host kernel-driver specific implementation of the pre-open device queries.
// A platform with a different kernel driver provides its own file in place of this one.

#include <fmt/format.h>

#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <optional>
#include <string>
#include <system_error>
#include <tt-logger/tt-logger.hpp>
#include <vector>

#include "pcie/sysfs.hpp"
#include "tt-umd/pcie/pci_device.hpp"
#include "tt-umd/pcie/pcie_device_info.hpp"
#include "tt-umd/tt_device/tt_device_factory.hpp"
#include "tt-umd/types/arch.hpp"
#include "tt-umd/utils/error.hpp"
#include "tt-umd/utils/kmd_versions.hpp"
#include "tt-umd/utils/semver.hpp"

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

// Read from sysfs rather than through the device node, so the query neither opens the device nor needs it free.
PcieDeviceInfo get_tt_device_pcie_info(int device_number) {
    // The KMD's class device links to the PCI function it drives, whose sysfs directory is named by its BDF.
    const std::filesystem::path pci_dir = fmt::format("/sys/class/tenstorrent/tenstorrent!{}/device", device_number);
    std::error_code link_error;
    const std::string bdf = std::filesystem::read_symlink(pci_dir, link_error).filename().string();

    PcieDeviceInfo info{};
    const bool bdf_parsed =
        std::sscanf(bdf.c_str(), "%hx:%hx:%hx.%hx", &info.domain, &info.bus, &info.device, &info.function) == 4;
    if (link_error || !bdf_parsed) {
        UMD_THROW(
            error::RuntimeError,
            fmt::format(
                "No Tenstorrent PCIe device {}: {} is not a link to a PCI device.", device_number, pci_dir.string()));
    }

    const std::optional<uint16_t> subsystem_id = try_read_sysfs<uint16_t>(pci_dir / "subsystem_device");
    UMD_ASSERT(
        subsystem_id.has_value(),
        error::RuntimeError,
        fmt::format("Failed reading the subsystem ID of Tenstorrent PCIe device {} at {}.", device_number, bdf));
    info.subsystem_id = *subsystem_id;
    info.numa_node = try_read_sysfs<int>(pci_dir / "numa_node").value_or(-1);
    info.physical_slot = get_physical_slot_for_pcie_bdf(bdf);
    info.lane_count = try_read_sysfs<uint32_t>(pci_dir / "current_link_width");
    info.iommu_enabled = is_iommu_enabled_for_pcie_bdf(bdf);
    return info;
}

SemVer get_kmd_version() {
    constexpr const char *version_path = "/sys/module/tenstorrent/version";
    const std::optional<std::string> version = try_read_sysfs<std::string>(version_path);
    if (!version.has_value()) {
        log_warning(LogUMD, "Failed to open file: {}", version_path);
        return SemVer{0, 0, 0};
    }
    return SemVer(*version);
}

}  // namespace tt::umd
