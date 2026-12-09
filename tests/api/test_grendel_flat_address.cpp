// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

// The address space picks the flat-address transport. chiplet_local folds a flat window back to a
// chiplet AXI address. full_package leaves the flat address on the wire as the SPA. No server.

#include <gtest/gtest.h>

#include <cstdint>
#include <memory>
#include <vector>

#include "grendel_flat_address.hpp"
#include "mimir.h"           // chippy
#include "mock_transport.h"  // chippy
#include "tests/test_utils/fetch_local_files.hpp"
#include "tt-umd/arch/grendel_implementation.hpp"
#include "tt-umd/coordinates/grendel_noc_address_resolver.hpp"
#include "tt-umd/soc_arch_descriptor.hpp"
#include "tt-umd/soc_descriptor.hpp"

namespace tt::umd::test {

TEST(GrendelFlatAddress, ChipletLocalTranslatesToChipletAxi) {
    const SocDescriptor soc_descriptor(
        std::make_shared<SocArchDescriptor>(test_utils::get_soc_desc_path("mimir_2x_package.yaml")));
    auto dram_chiplet0 = std::make_shared<chippy::transport::MockTransportInterface>();
    auto dram_chiplet1 = std::make_shared<chippy::transport::MockTransportInterface>();
    auto transport =
        make_grendel_flat_address_transport(soc_descriptor, {dram_chiplet0, dram_chiplet1}, "GrendelFlatAddress");

    // DRAM chiplet 1 CCE0. The flat slot is past DRAM chiplet 0; the chiplet AXI address is CCE0's local window.
    const GrendelAddressWindows windows = chiplet_local_address_windows(soc_descriptor);
    const uint32_t locations_per_channel = static_cast<uint32_t>(soc_descriptor.get_grid_size(CoreType::DRAM).y);
    constexpr uint32_t kChannel = 1;
    constexpr uint32_t kLocation = 0;
    constexpr uint64_t kOffset = 0x800;
    const uint32_t l1_index = kChannel * locations_per_channel + kLocation;
    const uint64_t flat = windows.dram_l1_base + static_cast<uint64_t>(l1_index) * windows.dram_l1_stride + kOffset;
    const uint64_t local = chippy::grendel::kMimirCce0SramLocalAddr + kOffset;
    const uint32_t value = 0xA1B2C3D4;

    transport->write(flat, &value, sizeof(value));

    EXPECT_EQ(dram_chiplet1->mem[local], value);
    EXPECT_EQ(dram_chiplet1->mem.count(flat), 0u);
    EXPECT_EQ(dram_chiplet0->mem.count(local), 0u);
    EXPECT_EQ(dram_chiplet0->mem.count(flat), 0u);
}

TEST(GrendelFlatAddress, EtherChipletSramAndControlUseTheK0Transport) {
    const SocDescriptor soc_descriptor(std::make_shared<SocArchDescriptor>(test_utils::get_soc_desc_path("mmk.yaml")));
    auto dram_chiplet0 = std::make_shared<chippy::transport::MockTransportInterface>();
    auto dram_chiplet1 = std::make_shared<chippy::transport::MockTransportInterface>();
    auto ether_chiplet = std::make_shared<chippy::transport::MockTransportInterface>();
    auto transport = make_grendel_flat_address_transport(
        soc_descriptor, {dram_chiplet0, dram_chiplet1, ether_chiplet}, "GrendelFlatAddress");

    const GrendelNocAddressResolver resolver(soc_descriptor, chiplet_local_address_windows(soc_descriptor));
    const CoreCoord eth = soc_descriptor.get_cores(CoreType::ETH).front();
    constexpr uint64_t kOffset = 0x800;
    const uint64_t sram = resolver.to_flat_address(eth, kOffset, NocId::NOC0);
    ASSERT_EQ(sram, 0x22800000ULL + kOffset);
    const uint32_t sram_value = 0xA1B2C3D4;
    transport->write(sram, &sram_value, sizeof(sram_value));
    EXPECT_EQ(ether_chiplet->mem[sram], sram_value);
    EXPECT_EQ(dram_chiplet0->mem.count(sram), 0u);
    EXPECT_EQ(dram_chiplet1->mem.count(sram), 0u);

    const uint64_t control = resolver.eth_cce_control_address(eth, grendel::ETH_CCE_PF_CTRL_RESET_OFFSET);
    ASSERT_EQ(control, 0x20200000ULL);
    const uint32_t control_value = 0x1;
    transport->write(control, &control_value, sizeof(control_value));
    EXPECT_EQ(ether_chiplet->mem[control], control_value);
    EXPECT_EQ(dram_chiplet0->mem.count(control), 0u);
    EXPECT_EQ(dram_chiplet1->mem.count(control), 0u);

    // CCE1 of the tile is its own core, (5, 0): its SRAM and control slot follow CCE0's, on the same socket.
    const std::vector<CoreCoord> eth_cores = soc_descriptor.get_cores(CoreType::ETH);
    const auto eth_cce1_it =
        std::find_if(eth_cores.begin(), eth_cores.end(), [](const CoreCoord& c) { return c.x == 5 && c.y == 0; });
    ASSERT_NE(eth_cce1_it, eth_cores.end());
    const CoreCoord eth_cce1 = *eth_cce1_it;
    const uint64_t eth_cce1_sram = resolver.to_flat_address(eth_cce1, kOffset, NocId::NOC0);
    ASSERT_EQ(eth_cce1_sram, 0x22C00800ULL);
    transport->write(eth_cce1_sram, &sram_value, sizeof(sram_value));
    EXPECT_EQ(ether_chiplet->mem[eth_cce1_sram], sram_value);
    const uint64_t eth_cce1_control = resolver.eth_cce_control_address(eth_cce1, grendel::ETH_CCE_PF_CTRL_RESET_OFFSET);
    ASSERT_EQ(eth_cce1_control, 0x21200000ULL);
    transport->write(eth_cce1_control, &control_value, sizeof(control_value));
    EXPECT_EQ(ether_chiplet->mem[eth_cce1_control], control_value);

    // A DRAM CCE address still belongs to that DRAM chiplet's socket.
    const CoreCoord dram_cce = soc_descriptor.get_dram_core_for_channel(1, 0, CoordSystem::NOC0);
    const uint64_t dram_cce_sram =
        resolver.to_flat_address(dram_cce, resolver.get_windows().dram_l1_noc_offset + kOffset, NocId::NOC0);
    const uint32_t dram_cce_value = 0x11223344;
    transport->write(dram_cce_sram, &dram_cce_value, sizeof(dram_cce_value));
    EXPECT_EQ(dram_chiplet1->mem[chippy::grendel::kMimirCce0SramLocalAddr + kOffset], dram_cce_value);
    EXPECT_EQ(ether_chiplet->mem.count(dram_cce_sram), 0u);
    EXPECT_EQ(dram_chiplet0->mem.count(dram_cce_sram), 0u);

    EXPECT_THROW(
        make_grendel_flat_address_transport(soc_descriptor, {dram_chiplet0, dram_chiplet1}, "GrendelFlatAddress"),
        std::exception);
}

TEST(GrendelFlatAddress, FullPackagePassesTheSpaThrough) {
    // Omitting address_space selects full_package. This Quasar descriptor does that.
    const SocDescriptor soc_descriptor(
        std::make_shared<SocArchDescriptor>(test_utils::get_soc_desc_path("quasar_simulation_1x1.yaml")));
    auto mock = std::make_shared<chippy::transport::MockTransportInterface>();
    auto transport = make_grendel_flat_address_transport(soc_descriptor, {mock}, "GrendelFlatAddress");

    constexpr uint64_t kSpa = 0x1280000800ULL;
    const uint32_t value = 0xC0FFEE11;
    transport->write(kSpa, &value, sizeof(value));

    uint32_t read_back = 0;
    transport->read(kSpa, &read_back, sizeof(read_back));
    EXPECT_EQ(read_back, value);
    EXPECT_EQ(mock->mem[kSpa], value);
}

TEST(GrendelFlatAddress, FullPackageUsesOneTransport) {
    const SocDescriptor soc_descriptor(
        std::make_shared<SocArchDescriptor>(test_utils::get_soc_desc_path("quasar_simulation_1x1.yaml")));
    auto first = std::make_shared<chippy::transport::MockTransportInterface>();
    auto second = std::make_shared<chippy::transport::MockTransportInterface>();
    EXPECT_THROW(
        make_grendel_flat_address_transport(soc_descriptor, {first, second}, "GrendelFlatAddress"), std::exception);
}

TEST(GrendelImplementation, CceHartMaskHoldsOnlyTheSelectedHart) {
    // ALL_NEO_DMS is DM0|..|DM7. A single DM must not take the all-hart path.
    EXPECT_EQ(grendel::cce_hart_release_bits(RiscType::DM0), 1ULL << 1);
    EXPECT_EQ(grendel::cce_hart_release_bits(RiscType::DM7), 1ULL << 8);
    EXPECT_EQ(grendel::cce_hart_release_bits(RiscType::ALL) >> 1, 0xFFULL);
    EXPECT_EQ(grendel::cce_hart_release_bits(RiscType::ALL_NEO_DMS) >> 1, 0xFFULL);
}

}  // namespace tt::umd::test
