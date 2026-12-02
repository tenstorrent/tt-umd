// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#include "pcie/sysfs.hpp"

#include <fmt/format.h>

#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <optional>
#include <string>
#include <system_error>
#include <tt-logger/tt-logger.hpp>

#include "tt-umd-utils/internal/string_utils.hpp"
#include "tt-umd/tt_device/protocol/pcie_interface.hpp"
#include "tt-umd/tt_device/tt_device_factory.hpp"
#include "tt-umd/utils/error.hpp"
#include "tt-umd/utils/kmd_versions.hpp"
#include "tt-umd/utils/semver.hpp"

namespace tt::umd {

std::optional<int> get_physical_slot_for_pcie_bdf(const std::string &target_bdf) {
    std::string base_path = "/sys/bus/pci/slots";

    for (const auto &entry : std::filesystem::directory_iterator(base_path)) {
        if (!entry.is_directory()) {
            continue;
        }

        std::string dir_name = entry.path().filename().string();
        if (!tt::umd::utils::is_integer_string(dir_name)) {
            continue;
        }

        int slot_number = std::stoi(dir_name);
        std::string address_file_path = entry.path().string() + "/address";

        if (!std::filesystem::exists(address_file_path)) {
            continue;
        }

        std::ifstream address_file(address_file_path);
        if (!address_file.is_open()) {
            continue;
        }

        std::string bdf;
        if (!std::getline(address_file, bdf)) {
            continue;
        }

        bdf.erase(bdf.find_last_not_of(" \n\r\t") + 1);

        // Append the pci_function 0, as our PCI devices are single function.
        bdf += ".0";

        if (bdf == target_bdf) {
            return slot_number;
        }
    }

    return std::nullopt;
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
