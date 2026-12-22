// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <cstddef>
#include <memory>
#include <string>

#include "tests/test_utils/protocol_mocks.hpp"
#include "tt-umd/arch/architecture_implementation.hpp"
#include "tt-umd/arch/architecture_implementation_factory.hpp"
#include "tt-umd/soc_arch_descriptor_factory.hpp"
#include "tt-umd/soc_descriptor.hpp"
#include "tt-umd/types/arch.hpp"
#include "tt-umd/types/cluster_descriptor_types.hpp"
#include "tt-umd/types/core_coordinates.hpp"
#include "tt_device/firmware/blackhole_device_firmware.hpp"
#include "tt_device/firmware/wormhole_device_firmware.hpp"
#include "tt_device/locks/simulation_device_locks.hpp"

using namespace tt::umd;
using namespace tt::umd::test_utils;
using ::testing::_;
using ::testing::NiceMock;
using ::testing::Return;

namespace {

struct ArcCoreCase {
    tt::ARCH arch;
    bool noc_translation_enabled;
    // A full Blackhole always has two ETH cores harvested; the ARC core does not depend on which.
    size_t eth_harvesting_mask = 0;
};

// Code without access to the device firmware finds the ARC core through the SocDescriptor; it must
// address the same core over each NOC as the firmware does.
class ArcCoreCoordinatesTest : public ::testing::TestWithParam<ArcCoreCase> {};

TEST_P(ArcCoreCoordinatesTest, SocDescriptorMatchesDeviceFirmware) {
    const auto [arch, noc_translation_enabled, eth_harvesting_mask] = GetParam();

    // Blackhole reads its NOC translation bit (14 of NIU_CFG) over the PCIe BAR.
    NiceMock<MockDeviceProtocol> protocol;
    NiceMock<MockPcieInterface> pcie;
    ON_CALL(pcie, bar_read32(_)).WillByDefault(Return(noc_translation_enabled ? 1u << 14 : 0u));
    // Resolving the ARC core takes no lock, so any backend serves; this one needs no hardware.
    SimulationDeviceLocks device_locks(&protocol);
    const std::unique_ptr<ArchitectureImplementation> architecture_impl = create_architecture_implementation(arch);
    std::unique_ptr<DeviceFirmware> firmware;
    if (arch == tt::ARCH::WORMHOLE_B0) {
        firmware =
            std::make_unique<WormholeDeviceFirmware>(&protocol, &pcie, nullptr, architecture_impl.get(), &device_locks);
    } else {
        firmware = std::make_unique<BlackholeDeviceFirmware>(&protocol, &pcie, architecture_impl.get(), &device_locks);
    }

    tt::ChipInfo chip_info;
    chip_info.noc_translation_enabled = noc_translation_enabled;
    chip_info.harvesting_masks.eth_harvesting_mask = eth_harvesting_mask;
    const SocDescriptor soc_descriptor(create_soc_arch_descriptor(arch), chip_info);
    const CoreCoord arc_core = soc_descriptor.get_cores(tt::CoreType::ARC).at(0);

    EXPECT_EQ(
        soc_descriptor.translate_chip_coord_to_translated(arc_core, NocId::NOC0),
        firmware->get_firmware_noc_coord(NocId::NOC0));
    EXPECT_EQ(
        soc_descriptor.translate_chip_coord_to_translated(arc_core, NocId::NOC1),
        firmware->get_firmware_noc_coord(NocId::NOC1));
}

INSTANTIATE_TEST_SUITE_P(
    Devices,
    ArcCoreCoordinatesTest,
    ::testing::Values(
        ArcCoreCase{tt::ARCH::WORMHOLE_B0, false},
        ArcCoreCase{tt::ARCH::WORMHOLE_B0, true},
        ArcCoreCase{tt::ARCH::BLACKHOLE, false, (1 << 8) | (1 << 5)},
        ArcCoreCase{tt::ARCH::BLACKHOLE, true, (1 << 8) | (1 << 5)}),
    [](const ::testing::TestParamInfo<ArcCoreCase>& info) {
        return tt::arch_to_str(info.param.arch) +
               (info.param.noc_translation_enabled ? "_translation_on" : "_translation_off");
    });

}  // namespace
