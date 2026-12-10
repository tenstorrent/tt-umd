// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#include <gtest/gtest.h>

#include <optional>
#include <vector>

#include "tt-umd-workload/device_numbering.hpp"
#include "tt-umd/tt_device/tt_device_factory.hpp"

using namespace tt::umd;

TEST(ApiDeviceNumberingTest, FirstLogicalIdMapsToFirstEnumeratedDevice) {
    const std::vector<int> device_numbers = enumerate_tt_devices();
    if (device_numbers.empty()) {
        GTEST_SKIP() << "No devices found.";
    }
    EXPECT_EQ(logical_to_device_number(0), device_numbers.at(0));
}

TEST(ApiDeviceNumberingTest, OutOfRangeLogicalIdHasNoDeviceNumber) {
    EXPECT_EQ(logical_to_device_number(-1), std::nullopt);
}
