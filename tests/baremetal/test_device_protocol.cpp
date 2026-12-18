// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <type_traits>
#include <utility>

#include "tests/test_utils/protocol_mocks.hpp"
#include "tt-umd/tt_device/protocol/device_protocol.hpp"
#include "tt-umd/types/noc_id.hpp"
#include "tt-umd/types/register_access_width.hpp"
#include "tt-umd/types/xy_pair.hpp"
#include "tt_device/protocol/kmd_protocol.hpp"
#include "tt_device/protocol/pcie_protocol.hpp"
#include "tt_device/protocol/remote_protocol.hpp"
#include "tt_device/protocol/simulation_noc_protocol.hpp"
#include "tt_device/protocol/sw_emule_protocol.hpp"
#include "tt_device/protocol/tt_sim_protocol.hpp"

using namespace tt::umd;
using namespace tt::umd::test_utils;

namespace {

// True when the base API's width-less read_ctrl/write_ctrl can be called on Protocol itself, not only through a
// DeviceProtocol reference.
template <typename Protocol, typename = void>
struct HasWidthlessCtrl : std::false_type {};

template <typename Protocol>
struct HasWidthlessCtrl<
    Protocol,
    std::void_t<
        decltype(std::declval<Protocol&>().read_ctrl(
            std::declval<void*>(), tt_xy_pair{}, uint64_t{}, size_t{}, NocId::NOC0)),
        decltype(std::declval<Protocol&>().write_ctrl(
            std::declval<const void*>(), tt_xy_pair{}, uint64_t{}, size_t{}, NocId::NOC0))>> : std::true_type {};

static_assert(HasWidthlessCtrl<TTSimProtocol>::value);
static_assert(HasWidthlessCtrl<PcieProtocol>::value);
static_assert(HasWidthlessCtrl<KmdProtocol>::value);
static_assert(HasWidthlessCtrl<RemoteProtocol>::value);
static_assert(HasWidthlessCtrl<SWEmuleProtocol>::value);
static_assert(HasWidthlessCtrl<SimulationNocProtocol>::value);

}  // namespace

TEST(DeviceProtocol, ReadCtrlWithoutWidthReadsRegistersAs32Bit) {
    MockDeviceProtocol protocol;
    uint32_t value = 0;

    EXPECT_CALL(protocol, read_ctrl(&value, tt_xy_pair(1, 2), 0x100, 4, NocId::NOC1, RegisterAccessWidth::BITS32));
    protocol.read_ctrl(&value, tt_xy_pair(1, 2), 0x100, 4, NocId::NOC1);
}

TEST(DeviceProtocol, WriteCtrlWithoutWidthWritesRegistersAs32Bit) {
    MockDeviceProtocol protocol;
    const uint32_t value = 0xCAFE;

    EXPECT_CALL(protocol, write_ctrl(&value, tt_xy_pair(1, 2), 0x100, 4, NocId::NOC1, RegisterAccessWidth::BITS32));
    protocol.write_ctrl(&value, tt_xy_pair(1, 2), 0x100, 4, NocId::NOC1);
}
