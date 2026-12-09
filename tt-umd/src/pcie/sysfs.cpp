// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#include "pcie/sysfs.hpp"

#include <filesystem>
#include <fstream>
#include <optional>
#include <string>

#include "tt-umd-utils/internal/string_utils.hpp"

namespace tt::umd {

bool is_iommu_enabled_for_pcie_bdf(const std::string &bdf) {
    const std::optional<std::string> iommu_type =
        try_read_sysfs<std::string>("/sys/bus/pci/devices/" + bdf + "/iommu_group/type");
    return iommu_type.has_value() && iommu_type->substr(0, 3) == "DMA";  // DMA or DMA-FQ
}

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

}  // namespace tt::umd
