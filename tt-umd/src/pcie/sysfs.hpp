// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <fstream>
#include <limits>
#include <optional>
#include <sstream>
#include <string>
#include <type_traits>

namespace tt::umd {

// The first value of a single-value sysfs attribute, with integers in decimal or 0x-prefixed hex.
// nullopt if the attribute is missing or does not parse as T.
template <typename T>
std::optional<T> try_read_sysfs(const std::string &sysfs_path) {
    std::ifstream attribute_file(sysfs_path);
    std::string value_str;
    // operator>> reads single-byte types as characters, so those are parsed as numbers and range-checked.
    using ParsedT = std::conditional_t<sizeof(T) == 1, unsigned int, T>;
    ParsedT value;

    if (!attribute_file.is_open() || !std::getline(attribute_file, value_str)) {
        return std::nullopt;
    }

    std::istringstream iss(value_str);

    // Handle hexadecimal input for integer types.
    if constexpr (std::is_integral_v<T>) {
        if (value_str.substr(0, 2) == "0x") {
            iss >> std::hex;
        }
    }

    if (!(iss >> value)) {
        return std::nullopt;
    }

    if constexpr (sizeof(T) == 1) {
        if (value > std::numeric_limits<T>::max()) {
            return std::nullopt;
        }
    }

    return static_cast<T>(value);
}

// Whether an IOMMU translates DMA from the PCI function at bdf; false when sysfs reports no translating domain.
bool is_iommu_enabled_for_pcie_bdf(const std::string &bdf);

// The motherboard slot holding the PCI function at target_bdf, or nullopt if the platform reports none.
std::optional<int> get_physical_slot_for_pcie_bdf(const std::string &target_bdf);

}  // namespace tt::umd
