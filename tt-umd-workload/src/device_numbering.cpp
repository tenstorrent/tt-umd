// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#include "tt-umd-workload/device_numbering.hpp"

#include <vector>

#include "tt-umd/tt_device/tt_device_factory.hpp"

namespace tt::umd {

std::optional<int> logical_to_device_number(int logical_id, IODeviceType device_type) {
    const std::vector<int> device_numbers = enumerate_tt_devices(device_type);
    if (logical_id < 0 || logical_id >= static_cast<int>(device_numbers.size())) {
        return std::nullopt;
    }
    return device_numbers[logical_id];
}

}  // namespace tt::umd
