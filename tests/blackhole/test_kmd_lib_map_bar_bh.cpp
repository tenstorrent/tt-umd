// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#include <gtest/gtest.h>
#include <unistd.h>

#include <cerrno>
#include <cstdint>
#include <string>
#include <vector>

#include "tt-kmd-lib/tt_kmd_lib.h"
#include "tt-umd/arch/architecture_tlbs.hpp"
#include "tt-umd/arch/blackhole_implementation.hpp"
#include "tt-umd/pcie/pci_device.hpp"

using namespace tt::umd;

// Not in an anonymous namespace: in a unity build, GCC rejects a TEST_F class deriving from one.
class KmdLibMapBarBh : public ::testing::Test {
protected:
    void SetUp() override {
        std::vector<int> pci_device_ids = PCIDevice::enumerate_devices();
        if (pci_device_ids.empty()) {
            GTEST_SKIP() << "No Tenstorrent devices found.";
        }
        const std::string chardev_path = "/dev/tenstorrent/" + std::to_string(pci_device_ids.front());
        ASSERT_EQ(tt_device_open(chardev_path.c_str(), &dev, 0), 0);
    }

    void TearDown() override {
        if (dev) {
            tt_device_close(dev);
        }
    }

    tt_device_t *dev = nullptr;
};

TEST_F(KmdLibMapBarBh, RangeOutsideTheResourceIsRejected) {
    tt_bar_mappings_t mappings;
    ASSERT_EQ(tt_device_query_bar_mappings(dev, &mappings), 0);
    const uint64_t resource_size = mappings.resource0_uc.size;
    const size_t page = getpagesize();
    void *ptr = nullptr;

    EXPECT_EQ(tt_device_map_bar(dev, TT_BAR_MAPPING_RESOURCE0_UC, 0, 0, &ptr), -EINVAL);
    EXPECT_EQ(tt_device_map_bar(dev, TT_BAR_MAPPING_RESOURCE0_UC, page / 2, page, &ptr), -EINVAL);
    EXPECT_EQ(tt_device_map_bar(dev, TT_BAR_MAPPING_RESOURCE0_UC, resource_size, page, &ptr), -EINVAL);
    EXPECT_EQ(tt_device_map_bar(dev, TT_BAR_MAPPING_RESOURCE0_UC, resource_size - page, 2 * page, &ptr), -EINVAL);
    EXPECT_EQ(tt_device_map_bar(dev, TT_BAR_MAPPING_UNUSED, 0, page, &ptr), -ENODEV);
}

TEST_F(KmdLibMapBarBh, NullPointersAreRejected) {
    const size_t page = getpagesize();
    void *ptr = nullptr;

    EXPECT_EQ(tt_device_map_bar(nullptr, TT_BAR_MAPPING_RESOURCE0_UC, 0, page, &ptr), -EINVAL);
    EXPECT_EQ(tt_device_map_bar(dev, TT_BAR_MAPPING_RESOURCE0_UC, 0, page, nullptr), -EINVAL);
    EXPECT_EQ(tt_device_unmap_bar(nullptr, page), -EINVAL);
}

// A peer window checks its static VC landed by reading the TLB's configuration register through this mapping.
TEST_F(KmdLibMapBarBh, TlbConfigurationRegisterReadsBackTheStaticVc) {
    const ArchitectureTlbs &tlbs = get_architecture_tlbs(tt::ARCH::BLACKHOLE);
    tt_tlb_t *tlb = nullptr;
    ASSERT_EQ(tt_tlb_alloc(dev, blackhole::TLB_2M_SIZE, TT_MMIO_CACHE_MODE_UC, &tlb), 0);
    void *tlb_config = nullptr;
    ASSERT_EQ(
        tt_device_map_bar(
            dev, TT_BAR_MAPPING_RESOURCE0_UC, tlbs.static_cfg_addr, PCIDevice::tlb_config_space_size, &tlb_config),
        0);
    uint32_t tlb_id = 0;
    ASSERT_EQ(tt_tlb_get_id(tlb, &tlb_id), 0);
    const volatile uint32_t *reg = reinterpret_cast<const volatile uint32_t *>(
        static_cast<const uint8_t *>(tlb_config) + tlb_id * tlbs.cfg_reg_size_bytes);
    const uint32_t static_vc_bit = blackhole::TLB_2M_OFFSET.static_vc - 64;

    for (const uint8_t static_vc : {uint8_t{1}, uint8_t{0}}) {
        tt_noc_addr_config_t config{};
        config.x_end = 1;
        config.y_end = 2;
        config.static_vc = static_vc;
        ASSERT_EQ(tt_tlb_map(dev, tlb, &config), 0);
        EXPECT_EQ((reg[2] >> static_vc_bit) & 1, static_vc);
    }

    EXPECT_EQ(tt_device_unmap_bar(tlb_config, PCIDevice::tlb_config_space_size), 0);
    EXPECT_EQ(tt_tlb_free(dev, tlb), 0);
}
