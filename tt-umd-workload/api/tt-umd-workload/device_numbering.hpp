// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <optional>

#include "tt-umd/types/communication_protocol.hpp"

namespace tt::umd {

/**
 * @brief Maps a logical device id (an index into enumerate_tt_devices()) to its device number.
 *
 * Logical ids depend on the enumeration of the calling process (e.g. TT_VISIBLE_DEVICES), while a
 * device number names the same device in every process on the host.
 * Requires enumerate_tt_devices() to be stable, returning devices in the same order on every call, so that a
 * logical id names the same device for the lifetime of the process.
 *
 * @return The device number, or std::nullopt if logical_id is out of range.
 */
std::optional<int> logical_to_device_number(int logical_id, IODeviceType device_type = IODeviceType::PCIe);

}  // namespace tt::umd
