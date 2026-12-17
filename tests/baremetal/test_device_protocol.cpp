// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <cstdint>

#include "tests/test_utils/protocol_mocks.hpp"
#include "tt-umd/tt_device/protocol/device_protocol.hpp"
#include "tt-umd/types/noc_id.hpp"
#include "tt-umd/types/register_access_width.hpp"
#include "tt-umd/types/xy_pair.hpp"

using namespace tt::umd;
using namespace tt::umd::test_utils;

TEST(DeviceProtocol, ReadCtrlWithoutWidthReadsRegistersAs32Bit) {
    MockDeviceProtocol mock;
    DeviceProtocol& protocol = mock;
    uint32_t value = 0;

    EXPECT_CALL(mock, read_ctrl(&value, tt_xy_pair(1, 2), 0x100, 4, NocId::NOC1, RegisterAccessWidth::BITS32));
    protocol.read_ctrl(&value, tt_xy_pair(1, 2), 0x100, 4, NocId::NOC1);
}

TEST(DeviceProtocol, WriteCtrlWithoutWidthWritesRegistersAs32Bit) {
    MockDeviceProtocol mock;
    DeviceProtocol& protocol = mock;
    const uint32_t value = 0xCAFE;

    EXPECT_CALL(mock, write_ctrl(&value, tt_xy_pair(1, 2), 0x100, 4, NocId::NOC1, RegisterAccessWidth::BITS32));
    protocol.write_ctrl(&value, tt_xy_pair(1, 2), 0x100, 4, NocId::NOC1);
}
