// SPDX-FileCopyrightText: © 2025 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#include <fcntl.h>
#include <gtest/gtest.h>
#include <unistd.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <numeric>
#include <stdexcept>
#include <string>
#include <vector>

#include "pcie/io_window_reconfigure.hpp"
#include "tests/test_utils/device_test_utils.hpp"
#include "tt-umd-utils/internal/host.hpp"
#include "tt-umd-workload/cluster.hpp"
#include "tt-umd/io_window/io_window.hpp"
#include "tt-umd/pcie/pci_device.hpp"
#include "tt-umd/pcie/silicon_tlb_window.hpp"
#include "tt-umd/soc_descriptor.hpp"
#include "tt-umd/tt_device/tt_device.hpp"
#include "tt-umd/types/cluster_descriptor_types.hpp"
#include "tt-umd/types/core_coordinates.hpp"
#include "tt-umd/types/io_window_config.hpp"
#include "tt-umd/types/noc_id.hpp"
#include "tt-umd/types/tlb.hpp"
#include "tt-umd/types/xy_pair.hpp"
#include "tt-umd/utils/kmd_versions.hpp"
#include "tt-umd/utils/mmio_timeout_config.hpp"
#include "tt-umd/utils/semver.hpp"
#include "tt-umd/utils/timeouts.hpp"

using namespace tt;
using namespace tt::umd;

bool is_kmd_version_good() {
    SemVer kmd_ver = PCIDevice::read_kmd_version();

    return kmd_ver.major > 1 || (kmd_ver.major == 1 && kmd_ver.minor >= 34);
}

// Every TestTlb case drives a TLB window directly (raw SiliconTlbWindow / static TLB window), so the
// op carries no hang-detector veto: a single MMIO transfer that stalls on a contended host would trip
// the tight default per-op budget and throw DeviceTimeoutError. Widen the budget for the duration of
// each test and restore the default afterwards so the override never leaks into other tests.
class TestTlb : public ::testing::Test {
protected:
    void SetUp() override { MmioTimeoutConfig::set_op_timeout(std::chrono::milliseconds(100)); }

    void TearDown() override { MmioTimeoutConfig::set_op_timeout(timeout::MMIO_OP_TIMEOUT); }
};

TEST_F(TestTlb, TestTlbWindowAllocateNew) {
    if (!is_kmd_version_good()) {
        GTEST_SKIP() << "Skipping test because of old KMD version. Required version of KMD is 1.34 or higher.";
    }
    constexpr uint64_t tensix_addr = 0;
    constexpr ChipId chip = 0;
    constexpr uint64_t two_mb_size = 1 << 21;

    std::unique_ptr<Cluster> cluster = test_utils::make_default_test_cluster();

    uint32_t val = 0;
    std::vector<CoreCoord> tensix_cores =
        cluster->get_soc_descriptor(chip).get_cores(CoreType::TENSIX, CoordSystem::TRANSLATED);
    for (CoreCoord core : tensix_cores) {
        cluster->write_to_device(&val, sizeof(uint32_t), chip, core, tensix_addr);
        val++;
    }

    PCIDevice pci_device(cluster->get_tt_device(chip)->get_communication_device_id());

    uint32_t value_check = 0;

    for (CoreCoord core : tensix_cores) {
        tlb_data config;
        config.local_offset = 0;
        config.x_end = core.x;
        config.y_end = core.y;
        config.x_start = 0;
        config.y_start = 0;
        config.noc_sel = 0;
        config.mcast = 0;
        config.ordering = tlb_data::Relaxed;
        config.linked = 0;
        config.static_vc = 1;

        std::unique_ptr<SiliconTlbWindow> tlb_window =
            std::make_unique<SiliconTlbWindow>(pci_device, two_mb_size, TlbMapping::WC, config);

        uint32_t readback_value = tlb_window->read32(0);

        EXPECT_EQ(readback_value, value_check);

        value_check++;
    }
}

TEST_F(TestTlb, TestClusterExportDmabuf) {
    if (PCIDevice::read_kmd_version() < KMD_TLB_DMABUF_EXPORT) {
        GTEST_SKIP() << "KMD version " << PCIDevice::read_kmd_version().str() << " is below required "
                     << KMD_TLB_DMABUF_EXPORT.str();
    }

    if (!tt::umd::utils::has_any_active_rdma_port()) {
        GTEST_SKIP() << "No active RDMA NIC (RoCE/InfiniBand) found under /sys/class/infiniband.";
    }

    constexpr ChipId chip = 0;
    constexpr uint64_t two_mb_size = 1 << 21;

    std::unique_ptr<Cluster> cluster = test_utils::make_default_test_cluster();

    std::vector<CoreCoord> tensix_cores =
        cluster->get_soc_descriptor(chip).get_cores(CoreType::TENSIX, CoordSystem::TRANSLATED);
    ASSERT_FALSE(tensix_cores.empty());
    CoreCoord core = tensix_cores.front();

    int fd = cluster->export_dmabuf(chip, core, 0, two_mb_size);
    EXPECT_GE(fd, 0);
    EXPECT_GE(fcntl(fd, F_GETFD), 0);
    close(fd);

    // An address that is page-aligned but not TLB-window-aligned: the TLB entry maps the size-aligned
    // address below it and the window base sits `addr % window_size` into the mapping, so the export
    // starts that far into the window, not at its base.
    const uint64_t page_size = static_cast<uint64_t>(getpagesize());
    fd = cluster->export_dmabuf(chip, core, page_size, page_size);
    EXPECT_GE(fd, 0);
    EXPECT_GE(fcntl(fd, F_GETFD), 0);
    close(fd);

    // Misaligned requests are rejected up front, before a window is allocated or an ioctl issued.
    EXPECT_THROW(cluster->export_dmabuf(chip, core, 1, page_size), std::runtime_error);
    EXPECT_THROW(cluster->export_dmabuf(chip, core, 0, page_size + 1), std::runtime_error);
}

TEST_F(TestTlb, TestTlbWindowReuse) {
    if (!is_kmd_version_good()) {
        GTEST_SKIP() << "Skipping test because of old KMD version. Required version of KMD is 1.34 or higher.";
    }
    constexpr uint64_t tensix_addr = 0;
    constexpr ChipId chip = 0;
    constexpr uint64_t two_mb_size = 1 << 21;

    std::unique_ptr<Cluster> cluster = test_utils::make_default_test_cluster();

    uint32_t val = 0;
    std::vector<CoreCoord> tensix_cores =
        cluster->get_soc_descriptor(chip).get_cores(CoreType::TENSIX, CoordSystem::TRANSLATED);
    for (CoreCoord core : tensix_cores) {
        cluster->write_to_device(&val, sizeof(uint32_t), chip, core, tensix_addr);
        val++;
    }

    PCIDevice pci_device(cluster->get_tt_device(chip)->get_communication_device_id());

    uint32_t value_check = 0;

    // Here it's not important how we have configured the TLB. For every read we will
    // do the reconfigure of the TLB window.
    tlb_data config{};
    std::unique_ptr<SiliconTlbWindow> tlb_window =
        std::make_unique<SiliconTlbWindow>(pci_device, two_mb_size, TlbMapping::WC, config);

    for (CoreCoord core : tensix_cores) {
        tlb_data config;
        config.local_offset = 0;
        config.x_end = core.x;
        config.y_end = core.y;
        config.x_start = 0;
        config.y_start = 0;
        config.noc_sel = 0;
        config.mcast = 0;
        config.ordering = tlb_data::Relaxed;
        config.linked = 0;
        config.static_vc = 1;

        tlb_window->configure(config);

        uint32_t readback_value = tlb_window->read32(0);

        EXPECT_EQ(readback_value, value_check);

        value_check++;
    }
}

// TODO: debug this test failing on T3K.
TEST_F(TestTlb, DISABLED_TestTlbWindowReadRegister) {
    if (!is_kmd_version_good()) {
        GTEST_SKIP() << "Skipping test because of old KMD version. Required version of KMD is 1.34 or higher.";
    }
    constexpr ChipId chip = 0;
    constexpr uint64_t two_mb_size = 1 << 21;

    // Point of the test is to read NOC0 node id register.
    // TLB needs to be aligned to 2MB so these base and offset values are
    // how TLB should be programmed in order to get to addr 0xFFB2002C.
    constexpr uint64_t tlb_base = 0xFFA00000;
    constexpr uint64_t noc_node_id_tlb_offset = 0x12002C;

    std::unique_ptr<Cluster> cluster = test_utils::make_default_test_cluster();

    PCIDevice pci_device(cluster->get_tt_device(0)->get_communication_device_id());

    const std::vector<CoreCoord> tensix_cores =
        cluster->get_soc_descriptor(chip).get_cores(CoreType::TENSIX, CoordSystem::TRANSLATED);
    for (CoreCoord core : tensix_cores) {
        tlb_data config;
        config.local_offset = tlb_base & ~(two_mb_size - 1);
        config.x_end = core.x;
        config.y_end = core.y;
        config.x_start = 0;
        config.y_start = 0;
        config.noc_sel = 0;
        config.mcast = 0;
        config.ordering = tlb_data::Strict;
        config.linked = 0;
        config.static_vc = 1;

        std::unique_ptr<SiliconTlbWindow> tlb_window =
            std::make_unique<SiliconTlbWindow>(pci_device, two_mb_size, TlbMapping::UC, config);

        tlb_window->configure(config);

        uint32_t noc_node_id_val = tlb_window->read32(noc_node_id_tlb_offset & (two_mb_size - 1));

        uint32_t x = noc_node_id_val & 0x3F;
        uint32_t y = (noc_node_id_val >> 6) & 0x3F;

        EXPECT_EQ(core.x, x);
        EXPECT_EQ(core.y, y);
    }
}

TEST_F(TestTlb, TestTlbWindowReadWrite) {
    if (!is_kmd_version_good()) {
        GTEST_SKIP() << "Skipping test because of old KMD version. Required version of KMD is 1.34 or higher.";
    }
    constexpr ChipId chip = 0;
    constexpr uint64_t two_mb_size = 1 << 21;

    std::unique_ptr<Cluster> cluster = test_utils::make_default_test_cluster();

    const std::vector<CoreCoord> tensix_cores =
        cluster->get_soc_descriptor(chip).get_cores(CoreType::TENSIX, CoordSystem::TRANSLATED);
    PCIDevice pci_device(cluster->get_tt_device(chip)->get_communication_device_id());

    for (CoreCoord core : tensix_cores) {
        tlb_data config_write;
        config_write.local_offset = 0;
        config_write.x_end = core.x;
        config_write.y_end = core.y;
        config_write.x_start = 0;
        config_write.y_start = 0;
        config_write.noc_sel = 0;
        config_write.mcast = 0;
        config_write.ordering = tlb_data::Relaxed;
        config_write.linked = 0;
        config_write.static_vc = 1;

        std::unique_ptr<SiliconTlbWindow> tlb_window_write =
            std::make_unique<SiliconTlbWindow>(pci_device, two_mb_size, TlbMapping::WC, config_write);

        tlb_window_write->write32(0, 4);
        tlb_window_write->write32(4, 0);

        tlb_data config_read = config_write;
        std::unique_ptr<SiliconTlbWindow> tlb_window_read =
            std::make_unique<SiliconTlbWindow>(pci_device, two_mb_size, TlbMapping::WC, config_read);

        uint32_t expect4 = tlb_window_read->read32(0);
        uint32_t expect0 = tlb_window_read->read32(4);

        EXPECT_EQ(expect4, 4);
        EXPECT_EQ(expect0, 0);
    }
}

TEST_F(TestTlb, TestTlbWindowReadWrite16) {
    if (!is_kmd_version_good()) {
        GTEST_SKIP() << "Skipping test because of old KMD version. Required version of KMD is 1.34 or higher.";
    }
    constexpr ChipId chip = 0;
    constexpr uint64_t two_mb_size = 1 << 21;

    std::unique_ptr<Cluster> cluster = test_utils::make_default_test_cluster();

    const std::vector<CoreCoord> tensix_cores =
        cluster->get_soc_descriptor(chip).get_cores(CoreType::TENSIX, CoordSystem::TRANSLATED);
    PCIDevice pci_device(cluster->get_tt_device(chip)->get_communication_device_id());

    for (CoreCoord core : tensix_cores) {
        tlb_data config;
        config.local_offset = 0;
        config.x_end = core.x;
        config.y_end = core.y;
        config.x_start = 0;
        config.y_start = 0;
        config.noc_sel = 0;
        config.mcast = 0;
        config.ordering = tlb_data::Relaxed;
        config.linked = 0;
        config.static_vc = 1;

        std::unique_ptr<SiliconTlbWindow> tlb_write =
            std::make_unique<SiliconTlbWindow>(pci_device, two_mb_size, TlbMapping::UC, config);
        std::unique_ptr<SiliconTlbWindow> tlb_read =
            std::make_unique<SiliconTlbWindow>(pci_device, two_mb_size, TlbMapping::UC, config);

        // Test basic write16/read16.
        tlb_write->write16(0, 0xABCD);
        uint16_t readback16 = tlb_read->read16(0);
        EXPECT_EQ(readback16, 0xABCD);

        tlb_write->write16(2, 0x1234);
        readback16 = tlb_read->read16(2);
        EXPECT_EQ(readback16, 0x1234);

        // Two write16 calls should be equivalent to one write32.
        // Write via two write16 at offset 0, then read back as write32.
        constexpr uint16_t low16 = 0xBEEF;
        constexpr uint16_t high16 = 0xDEAD;
        const uint32_t combined32 = (static_cast<uint32_t>(high16) << 16) | low16;

        tlb_write->write16(0, low16);
        tlb_write->write16(2, high16);
        uint32_t readback32 = tlb_read->read32(0);
        EXPECT_EQ(readback32, combined32);

        // Conversely, write32 and read back as two read16.
        constexpr uint32_t test_val32 = 0xCAFEBABE;
        tlb_write->write32(4, test_val32);
        uint16_t low_half = tlb_read->read16(4);
        uint16_t high_half = tlb_read->read16(6);
        EXPECT_EQ(low_half, static_cast<uint16_t>(test_val32 & 0xFFFF));
        EXPECT_EQ(high_half, static_cast<uint16_t>((test_val32 >> 16) & 0xFFFF));

        // Write a full 32-bit pattern via write16, then verify equivalence with a direct write32 on a different offset.
        tlb_write->write16(8, 0x1111);
        tlb_write->write16(10, 0x2222);
        tlb_write->write32(12, 0x22221111);
        uint32_t from_16 = tlb_read->read32(8);
        uint32_t from_32 = tlb_read->read32(12);
        EXPECT_EQ(from_16, from_32);
    }
}

TEST_F(TestTlb, TestTlbWrite16DoesNotCorruptAdjacentData) {
    if (!is_kmd_version_good()) {
        GTEST_SKIP() << "Skipping test because of old KMD version. Required version of KMD is 1.34 or higher.";
    }
    constexpr ChipId chip = 0;
    constexpr uint64_t two_mb_size = 1 << 21;

    std::unique_ptr<Cluster> cluster = test_utils::make_default_test_cluster();

    const std::vector<CoreCoord> tensix_cores =
        cluster->get_soc_descriptor(chip).get_cores(CoreType::TENSIX, CoordSystem::TRANSLATED);
    PCIDevice pci_device(cluster->get_tt_device(chip)->get_communication_device_id());

    for (CoreCoord core : tensix_cores) {
        tlb_data config;
        config.local_offset = 0;
        config.x_end = core.x;
        config.y_end = core.y;
        config.x_start = 0;
        config.y_start = 0;
        config.noc_sel = 0;
        config.mcast = 0;
        config.ordering = tlb_data::Relaxed;
        config.linked = 0;
        config.static_vc = 1;

        std::unique_ptr<SiliconTlbWindow> tlb_write =
            std::make_unique<SiliconTlbWindow>(pci_device, two_mb_size, TlbMapping::UC, config);
        std::unique_ptr<SiliconTlbWindow> tlb_read =
            std::make_unique<SiliconTlbWindow>(pci_device, two_mb_size, TlbMapping::UC, config);

        // Write a known 32-bit value, then overwrite only the low half with write16.
        tlb_write->write32(0, 0xAAAABBBB);
        tlb_write->write16(0, 0xCCCC);
        EXPECT_EQ(tlb_read->read16(0), 0xCCCC) << "Low half should be updated by write16";
        EXPECT_EQ(tlb_read->read16(2), 0xAAAA) << "High half should be untouched by write16 to low half";
        EXPECT_EQ(tlb_read->read32(0), 0xAAAACCCC);

        // Now overwrite only the high half with write16.
        tlb_write->write16(2, 0xDDDD);
        EXPECT_EQ(tlb_read->read16(2), 0xDDDD) << "High half should be updated by write16";
        EXPECT_EQ(tlb_read->read16(0), 0xCCCC) << "Low half should be untouched by write16 to high half";
        EXPECT_EQ(tlb_read->read32(0), 0xDDDDCCCC);

        // Verify across two adjacent 32-bit words: writing to one does not affect the other.
        tlb_write->write32(4, 0x11112222);
        tlb_write->write32(8, 0x33334444);
        tlb_write->write16(4, 0x5555);
        EXPECT_EQ(tlb_read->read32(4), 0x11115555) << "Only low half of first word should change";
        EXPECT_EQ(tlb_read->read32(8), 0x33334444) << "Second word should be completely untouched";
    }
}

TEST_F(TestTlb, TestTlbOffsetReadWrite) {
    if (!is_kmd_version_good()) {
        GTEST_SKIP() << "Skipping test because of old KMD version. Required version of KMD is 1.34 or higher.";
    }
    constexpr ChipId chip = 0;
    constexpr uint64_t two_mb = 1 << 21;
    constexpr uint64_t one_mb = 1 << 20;

    std::unique_ptr<Cluster> cluster = test_utils::make_default_test_cluster();

    const std::vector<CoreCoord> tensix_cores =
        cluster->get_soc_descriptor(chip).get_cores(CoreType::TENSIX, CoordSystem::TRANSLATED);
    PCIDevice pci_device(cluster->get_tt_device(chip)->get_communication_device_id());

    std::vector<uint8_t> write_pattern(0x100, 0);
    std::iota(write_pattern.begin(), write_pattern.end(), uint8_t{0});

    for (CoreCoord core : tensix_cores) {
        cluster->write_to_device(write_pattern.data(), write_pattern.size(), chip, core, one_mb);

        tlb_data config;
        config.local_offset = 0;
        config.x_end = core.x;
        config.y_end = core.y;
        config.x_start = 0;
        config.y_start = 0;
        config.noc_sel = 0;
        config.mcast = 0;
        config.ordering = tlb_data::Relaxed;
        config.linked = 0;
        config.static_vc = 1;

        std::unique_ptr<SiliconTlbWindow> read_aligned =
            std::make_unique<SiliconTlbWindow>(pci_device, two_mb, TlbMapping::WC, config);

        config.local_offset = one_mb;
        std::unique_ptr<SiliconTlbWindow> read_unaligned =
            std::make_unique<SiliconTlbWindow>(pci_device, two_mb, TlbMapping::WC, config);

        std::vector<uint8_t> readback_aligned(0x100, 0);
        read_aligned->read_block(one_mb, readback_aligned.data(), readback_aligned.size());

        EXPECT_EQ(readback_aligned, write_pattern)
            << "Readback data from aligned TLB window should match the written pattern";

        std::vector<uint8_t> readback_unaligned(0x100, 0);
        read_unaligned->read_block(0, readback_unaligned.data(), readback_unaligned.size());

        EXPECT_EQ(readback_aligned, readback_unaligned)
            << "Readback data from aligned and unaligned TLB windows should be the same";

        config.local_offset = (one_mb >> 1);
        read_unaligned->configure(config);
        std::vector<uint8_t> readback_unaligned_1(0x100, 0);
        read_unaligned->read_block(one_mb >> 1, readback_unaligned_1.data(), readback_unaligned_1.size());

        EXPECT_EQ(readback_unaligned_1, write_pattern)
            << "Readback data from unaligned TLB window with offset should match the written pattern";
    }
}

// A read that runs off the end of one TLB window has to continue in the next mapping. DRAM is the target because the
// boundary sits a whole window into the core's address space, beyond the end of Tensix L1.
TEST_F(TestTlb, TestTlbReadAcrossWindowBoundary) {
    constexpr ChipId chip = 0;
    constexpr size_t window_size = 1 << 21;
    // A multiple of the window size, so the window has to end exactly here.
    constexpr uint64_t boundary_addr = 0x30000000;

    std::unique_ptr<Cluster> cluster = test_utils::make_default_test_cluster();
    PCIDevice pci_device(cluster->get_tt_device(chip)->get_communication_device_id());
    const CoreCoord dram_core =
        cluster->get_soc_descriptor(chip).get_dram_core_for_channel(0, 0, CoordSystem::TRANSLATED);
    SiliconTlbWindow window(pci_device, window_size, TlbMapping::WC);

    // Covers both reads below, [boundary_addr - 4, boundary_addr + 32).
    std::vector<uint8_t> pattern(36);
    for (size_t i = 0; i < pattern.size(); ++i) {
        pattern[i] = static_cast<uint8_t>(i + 1);
    }
    cluster->write_to_device(pattern.data(), pattern.size(), chip, dram_core, boundary_addr - 4);

    // A read that wraps back to the start of the window instead of moving on would return these bytes.
    std::vector<uint8_t> window_start(32, 0xFF);
    cluster->write_to_device(window_start.data(), window_start.size(), chip, dram_core, boundary_addr - window_size);

    std::vector<uint8_t> straddling(32, 0);
    read_block_reconfigure(window, straddling.data(), dram_core, boundary_addr - 4, straddling.size(), NocId::NOC0);
    EXPECT_EQ(straddling, std::vector<uint8_t>(pattern.begin(), pattern.begin() + 32));

    std::vector<uint8_t> past_boundary(32, 0);
    read_block_reconfigure(window, past_boundary.data(), dram_core, boundary_addr, past_boundary.size(), NocId::NOC0);
    EXPECT_EQ(past_boundary, std::vector<uint8_t>(pattern.begin() + 4, pattern.end()));
}

TEST_F(TestTlb, TestTlbAccessOutofBounds) {
    if (!is_kmd_version_good()) {
        GTEST_SKIP() << "Skipping test because of old KMD version. Required version of KMD is 1.34 or higher.";
    }
    constexpr ChipId chip = 0;
    constexpr uint64_t two_mb = 1 << 21;
    constexpr uint64_t one_mb = 1 << 20;

    std::unique_ptr<Cluster> cluster = test_utils::make_default_test_cluster();

    const std::vector<CoreCoord> tensix_cores =
        cluster->get_soc_descriptor(chip).get_cores(CoreType::TENSIX, CoordSystem::TRANSLATED);
    PCIDevice pci_device(cluster->get_tt_device(chip)->get_communication_device_id());

    for (CoreCoord core : tensix_cores) {
        tlb_data config;
        config.local_offset = 0;
        config.x_end = core.x;
        config.y_end = core.y;
        config.x_start = 0;
        config.y_start = 0;
        config.noc_sel = 0;
        config.mcast = 0;
        config.ordering = tlb_data::Relaxed;
        config.linked = 0;
        config.static_vc = 1;

        std::unique_ptr<SiliconTlbWindow> read_aligned =
            std::make_unique<SiliconTlbWindow>(pci_device, two_mb, TlbMapping::WC, config);

        config.local_offset = one_mb;
        std::unique_ptr<SiliconTlbWindow> read_unaligned =
            std::make_unique<SiliconTlbWindow>(pci_device, two_mb, TlbMapping::WC, config);

        std::vector<uint8_t> readback_aligned(0x100, 0);
        read_aligned->read_block(one_mb, readback_aligned.data(), readback_aligned.size());

        std::vector<uint8_t> readback_unaligned(0x100, 0);
        read_unaligned->read_block(0, readback_unaligned.data(), readback_unaligned.size());

        EXPECT_EQ(readback_aligned, readback_unaligned)
            << "Readback data from aligned and unaligned TLB windows should be the same";

        std::vector<uint8_t> readback_out_of_bounds(two_mb + 1, 0);
        EXPECT_ANY_THROW(read_aligned->read_block(0, readback_out_of_bounds.data(), readback_out_of_bounds.size()))
            << "Reading out of bounds from TLB window should throw an exception";

        std::vector<uint8_t> readback_out_of_bounds_unaligned(one_mb + 1, 0);
        EXPECT_ANY_THROW(read_unaligned->read_block(
            0, readback_out_of_bounds_unaligned.data(), readback_out_of_bounds_unaligned.size()))
            << "Reading out of bounds from TLB window should throw an exception";
    }
}

// Exercises a TLB window purely through the Base API IoWindow interface: every call below goes
// through an IoWindow& rather than the concrete type, so this fails if SiliconTlbWindow ever stops
// satisfying the spec surface.
TEST_F(TestTlb, IoWindowInterface) {
    if (!is_kmd_version_good()) {
        GTEST_SKIP() << "Skipping test because of old KMD version. Required version of KMD is 1.34 or higher.";
    }
    constexpr ChipId chip = 0;
    // 2MB is a valid TLB size class on both Wormhole and Blackhole.
    constexpr size_t window_size = 1 << 21;
    // Unaligned within the window, so get_target_config() has to reconstruct the sub-window offset.
    constexpr uint64_t l1_addr = 0x100;

    std::unique_ptr<Cluster> cluster = test_utils::make_default_test_cluster();
    PCIDevice pci_device(cluster->get_tt_device(chip)->get_communication_device_id());
    const CoreCoord tensix_core =
        cluster->get_soc_descriptor(chip).get_cores(CoreType::TENSIX, CoordSystem::TRANSLATED)[0];

    SiliconTlbWindow tlb_window(pci_device, window_size, TlbMapping::WC);
    IoWindow& window = tlb_window;

    TargetIoWindowConfig target;
    target.core_start = tt_xy_pair(tensix_core.x, tensix_core.y);
    target.addr = l1_addr;
    target.noc = NocId::NOC0;
    window.configure(target);

    // Host-side properties come from the allocation, not from the target.
    EXPECT_EQ(window.get_memory_caching_type(), HostMemoryCaching::WC);
    EXPECT_EQ(window.get_size(), window_size - l1_addr);

    const TargetIoWindowConfig readback_target = window.get_target_config();
    EXPECT_EQ(readback_target.core_start, target.core_start);
    EXPECT_FALSE(readback_target.core_end.has_value()) << "Unicast target should not report a multicast grid";
    EXPECT_EQ(readback_target.addr, l1_addr);
    EXPECT_EQ(readback_target.noc, NocId::NOC0);

    // The single-argument configure() is documented to apply Strict.
    EXPECT_EQ(window.get_io_ordering(), IoOrdering::STRICT);

    window.write32(0, 0xabcd1234);
    EXPECT_EQ(window.read32(0), 0xabcd1234u);

    window.write16(4, 0x5678);
    EXPECT_EQ(window.read16(4), 0x5678u);

    std::vector<uint8_t> block_pattern(0x100);
    for (size_t i = 0; i < block_pattern.size(); i++) {
        block_pattern[i] = static_cast<uint8_t>(i);
    }
    std::vector<uint8_t> block_readback(block_pattern.size(), 0);
    window.write_block(0x200, block_pattern.data(), block_pattern.size());
    window.read_block(0x200, block_readback.data(), block_readback.size());
    EXPECT_EQ(block_readback, block_pattern);

    std::vector<uint32_t> aligned_pattern(0x40);
    for (size_t i = 0; i < aligned_pattern.size(); i++) {
        aligned_pattern[i] = static_cast<uint32_t>(i) | 0xa5000000;
    }
    std::vector<uint32_t> aligned_readback(aligned_pattern.size(), 0);
    const size_t aligned_bytes = aligned_pattern.size() * sizeof(uint32_t);
    window.write_aligned(0x400, aligned_pattern.data(), aligned_bytes);
    window.read_aligned(0x400, aligned_readback.data(), aligned_bytes);
    EXPECT_EQ(aligned_readback, aligned_pattern);

    // Posted is the mode tt-metal needs for the Blackhole DRAM window; make sure it survives configure().
    window.configure(target, IoOrdering::POSTED);
    EXPECT_EQ(window.get_io_ordering(), IoOrdering::POSTED);
    EXPECT_EQ(window.get_target_config().addr, l1_addr) << "Ordering change should not disturb the target";

    // A silicon TLB can express none of the WindowFlags -- AXI user bits belong to the kernel
    // driver -- so both must be rejected rather than silently dropped. RtlSimTlbWindow is the one
    // implementation that accepts Snoop; see baremetal RtlSimTlbWindow.* for that side.
    target.flags = WindowFlags::Atomic;
    EXPECT_ANY_THROW(window.configure(target));

    target.flags = WindowFlags::Snoop;
    EXPECT_ANY_THROW(window.configure(target));
}

// The Base API factory: a caller asks for the bytes it needs on a core and gets a window that
// covers them, without naming a window size the architecture happens to provide.
TEST_F(TestTlb, CreateIoWindow) {
    if (!is_kmd_version_good()) {
        GTEST_SKIP() << "Skipping test because of old KMD version. Required version of KMD is 1.34 or higher.";
    }
    constexpr ChipId chip = 0;
    constexpr uint64_t l1_addr = 0x100;
    // Not a size class on any architecture, so it can only be served by rounding up.
    constexpr size_t requested_size = 4096;

    std::unique_ptr<Cluster> cluster = test_utils::make_default_test_cluster();
    TTDevice* tt_device = cluster->get_tt_device(chip);
    const CoreCoord tensix_core =
        cluster->get_soc_descriptor(chip).get_cores(CoreType::TENSIX, CoordSystem::TRANSLATED)[0];

    // No NOC named, so the window is routed over the one selected for this thread.
    TargetIoWindowConfig target;
    target.core_start = tt_xy_pair(tensix_core.x, tensix_core.y);
    target.addr = l1_addr;

    std::unique_ptr<IoWindow> window =
        tt_device->create_io_window(target, {.mapping = HostMemoryCaching::WC, .size = requested_size});

    EXPECT_GE(window->get_size(), requested_size);
    EXPECT_EQ(window->get_memory_caching_type(), HostMemoryCaching::WC);
    // Ordering defaults to Strict when the caller does not ask for one.
    EXPECT_EQ(window->get_io_ordering(), IoOrdering::STRICT);

    const TargetIoWindowConfig readback = window->get_target_config();
    EXPECT_EQ(readback.core_start, target.core_start);
    EXPECT_EQ(readback.addr, l1_addr);
    EXPECT_EQ(readback.noc, get_selected_noc_id());

    window->write32(0, 0x5a5a5a5a);
    EXPECT_EQ(window->read32(0), 0x5a5a5a5au);

    // No architecture has a window this large, so the request cannot be served.
    EXPECT_ANY_THROW(tt_device->create_io_window(target, {.size = std::numeric_limits<size_t>::max()}));

    // A caller that needs another ordering mode gets it applied to the mapping it is handed, rather
    // than having to reconfigure the window itself once it has one.
    for (const IoOrdering ordering : {IoOrdering::RELAXED, IoOrdering::POSTED}) {
        std::unique_ptr<IoWindow> ordered_window =
            tt_device->create_io_window(target, {.size = requested_size}, ordering);
        EXPECT_EQ(ordered_window->get_io_ordering(), ordering);
        EXPECT_EQ(ordered_window->get_target_config().addr, l1_addr) << "Ordering should not disturb the target";
    }

    // The same factory reached by chip and CoreCoord, which is how clients that hold neither a
    // TTDevice nor translated coordinates ask for a window.
    std::unique_ptr<IoWindow> chip_window =
        cluster->create_io_window(chip, tensix_core, l1_addr, {.size = requested_size}, IoOrdering::RELAXED);
    ASSERT_NE(chip_window, nullptr);
    EXPECT_EQ(chip_window->get_target_config().core_start, target.core_start);
    EXPECT_EQ(chip_window->get_target_config().addr, l1_addr);
    EXPECT_EQ(chip_window->get_io_ordering(), IoOrdering::RELAXED);

    chip_window->write32(0, 0xa5a5a5a5);
    EXPECT_EQ(chip_window->read32(0), 0xa5a5a5a5u);
}

// A target naming two corners is a multicast grid, and the window comes back already programmed for
// it -- the caller never reconfigures to reach every core in the rectangle.
TEST_F(TestTlb, CreateMulticastIoWindow) {
    if (!is_kmd_version_good()) {
        GTEST_SKIP() << "Skipping test because of old KMD version. Required version of KMD is 1.34 or higher.";
    }
    constexpr ChipId chip = 0;
    constexpr uint64_t l1_addr = 0x100;
    constexpr uint32_t pattern = 0xc0ffee00;

    std::unique_ptr<Cluster> cluster = test_utils::make_default_test_cluster();
    if (!cluster->get_soc_descriptor(chip).get_noc_translation_enabled()) {
        GTEST_SKIP() << "Multicast requires NOC translation.";
    }
    const std::vector<CoreCoord> tensix_cores =
        cluster->get_soc_descriptor(chip).get_cores(CoreType::TENSIX, CoordSystem::TRANSLATED);
    ASSERT_GE(tensix_cores.size(), 2u);

    // The two ends of one row bound a rectangle a row tall. The corners have to be ordered, since a
    // grid is named upper-left first and get_cores() promises no particular order.
    std::vector<CoreCoord> row;
    for (const CoreCoord& core : tensix_cores) {
        if (core.y == tensix_cores[0].y) {
            row.push_back(core);
        }
    }
    ASSERT_GE(row.size(), 2u);
    const auto [left, right] =
        std::minmax_element(row.begin(), row.end(), [](const CoreCoord& a, const CoreCoord& b) { return a.x < b.x; });
    const CoreCoord grid_start = *left;
    const CoreCoord grid_end = *right;

    // Clear the targets first, so the readback can only be explained by the multicast.
    constexpr uint32_t zero = 0;
    for (const CoreCoord& core : {grid_start, grid_end}) {
        cluster->write_to_device(&zero, sizeof(zero), chip, core, l1_addr);
    }

    std::unique_ptr<IoWindow> window = cluster->create_io_window(
        chip,
        grid_start,
        l1_addr,
        {.size = sizeof(pattern)},
        IoOrdering::STRICT,
        grid_end,
        WindowFlags::MulticastWrite);
    ASSERT_NE(window, nullptr);

    window->write32(0, pattern);

    for (const CoreCoord& core : {grid_start, grid_end}) {
        uint32_t readback = 0;
        cluster->read_from_device(&readback, chip, core, l1_addr, sizeof(readback));
        EXPECT_EQ(readback, pattern) << "Core " << core.str() << " was not covered by the multicast grid";
    }
}

TEST_F(TestTlb, IoWindowTensixRoundTrip) {
    if (!is_kmd_version_good()) {
        GTEST_SKIP() << "Skipping test because of old KMD version. Required version of KMD is 1.34 or higher.";
    }
    std::unique_ptr<Cluster> cluster = test_utils::make_default_test_cluster();

    const CoreCoord tensix_core_0 = cluster->get_soc_descriptor(0).get_cores(CoreType::TENSIX)[0];
    constexpr int num_writes = 1024;
    std::vector<uint32_t> zero_out(num_writes, 0);
    std::vector<uint32_t> readback_zeros(num_writes, 0xFFFFFFFF);
    cluster->write_to_device(zero_out.data(), zero_out.size() * sizeof(uint32_t), 0, tensix_core_0, 0);
    cluster->read_from_device(readback_zeros.data(), 0, tensix_core_0, 0, readback_zeros.size() * sizeof(uint32_t));

    EXPECT_EQ(readback_zeros, zero_out);

    // Owned window, released at scope exit -- unlike the old static-TLB lookup, which was borrowed
    // from a manager that outlived the call and mapped every Tensix at once.
    std::unique_ptr<IoWindow> window =
        cluster->create_io_window(0, tensix_core_0, 0, {.size = num_writes * sizeof(uint32_t)});
    ASSERT_NE(window, nullptr);

    for (int i = 0; i < num_writes; i++) {
        window->write32(4 * i, i);
    }

    std::vector<uint32_t> readback(num_writes, 0);
    cluster->read_from_device(readback.data(), 0, tensix_core_0, 0, readback.size() * sizeof(uint32_t));

    for (int i = 0; i < num_writes; i++) {
        EXPECT_EQ(readback[i], i);
    }
}

// L1 accepts both access widths, so a round trip there exercises each width's register path on any silicon.
class TestTlbRegisterReconfigure : public TestTlb, public ::testing::WithParamInterface<RegisterAccessWidth> {};

TEST_P(TestTlbRegisterReconfigure, L1RoundTrip) {
    if (!is_kmd_version_good()) {
        GTEST_SKIP() << "Skipping test because of old KMD version. Required version of KMD is 1.34 or higher.";
    }
    constexpr ChipId chip = 0;
    constexpr uint64_t l1_start = 0x100;

    std::unique_ptr<Cluster> cluster = test_utils::make_default_test_cluster();
    PCIDevice pci_device(cluster->get_tt_device(chip)->get_communication_device_id());
    const auto& tensix_cores = cluster->get_soc_descriptor(chip).get_cores(CoreType::TENSIX, CoordSystem::TRANSLATED);

    const size_t num_words = ((1 << 20) + (1 << 17)) / sizeof(uint32_t);
    const size_t test_size = num_words * sizeof(uint32_t);
    constexpr size_t tlb_size = 1 << 21;

    std::vector<uint32_t> pattern(num_words);
    std::generate(pattern.begin(), pattern.end(), [i = uint32_t{0}]() mutable { return i++ * 0xDEAD0001; });

    const auto cores_end = tensix_cores.begin() + std::min(size_t{4}, tensix_cores.size());
    for (auto it = tensix_cores.begin(); it != cores_end; ++it) {
        tt_xy_pair xy{it->x, it->y};

        auto tlb_window = std::make_unique<SiliconTlbWindow>(pci_device, tlb_size, TlbMapping::UC);

        write_register_reconfigure(*tlb_window, pattern.data(), xy, l1_start, test_size, NocId::NOC0, GetParam());

        std::vector<uint32_t> readback(num_words, 0);
        read_register_reconfigure(*tlb_window, readback.data(), xy, l1_start, test_size, NocId::NOC0, GetParam());

        EXPECT_EQ(readback, pattern) << "Mismatch on core " << it->str();
    }
}

INSTANTIATE_TEST_SUITE_P(
    Widths, TestTlbRegisterReconfigure, ::testing::Values(RegisterAccessWidth::BITS32, RegisterAccessWidth::BITS64));

struct HostBaseCase {
    // Tensix L1 address the window is configured at.
    uint64_t target_addr;
    // target_addr + kHostBaseAccessOffset, the device address an access at that window offset reaches.
    uint64_t device_addr;
    // Distinct per case, so a value one case leaves on the device cannot satisfy another case's readback.
    uint32_t pattern;
};

// Window offset the host-base tests access at.
constexpr uint64_t kHostBaseAccessOffset = 0x40;

// A raw pointer from get_host_base() reaches the device address the window base maps to, both when the target is
// TLB-size aligned and when configure() places the window base partway into the mapping. The device side is checked
// through the cluster so the window's own read/write paths are not the reference.
class TestTlbHostBase : public TestTlb, public ::testing::WithParamInterface<HostBaseCase> {
protected:
    void SetUp() override {
        TestTlb::SetUp();
        if (!is_kmd_version_good()) {
            GTEST_SKIP() << "Skipping test because of old KMD version. Required version of KMD is 1.34 or higher.";
        }
        cluster_ = test_utils::make_default_test_cluster();
        core_ = cluster_->get_soc_descriptor(kChip).get_cores(CoreType::TENSIX, CoordSystem::TRANSLATED)[0];
        pci_device_ = std::make_unique<PCIDevice>(cluster_->get_tt_device(kChip)->get_communication_device_id());

        // Default-programmed first, so the configure() below is what positions the window base.
        window_ = std::make_unique<SiliconTlbWindow>(*pci_device_, 1 << 21, TlbMapping::UC);
        tlb_data config;
        config.local_offset = GetParam().target_addr;
        config.x_end = core_.x;
        config.y_end = core_.y;
        config.ordering = tlb_data::Strict;
        config.static_vc = 1;
        window_->configure(config);
    }

    // Zeroes the target word and confirms it, so a pattern left by an earlier run cannot pass the readback.
    void clear_device_word() {
        const uint32_t zero = 0;
        cluster_->write_to_device(&zero, sizeof(zero), kChip, core_, GetParam().device_addr);
        uint32_t readback = 0xFFFFFFFF;
        cluster_->read_from_device(&readback, kChip, core_, GetParam().device_addr, sizeof(readback));
        ASSERT_EQ(readback, 0u);
    }

    volatile uint32_t* host_word() const {
        return reinterpret_cast<volatile uint32_t*>(window_->get_host_base() + kHostBaseAccessOffset);
    }

    static constexpr ChipId kChip = 0;
    std::unique_ptr<Cluster> cluster_;
    CoreCoord core_;
    std::unique_ptr<PCIDevice> pci_device_;
    std::unique_ptr<SiliconTlbWindow> window_;
};

TEST_P(TestTlbHostBase, HostStoreReachesDevice) {
    clear_device_word();

    *host_word() = GetParam().pattern;

    uint32_t readback = 0;
    cluster_->read_from_device(&readback, kChip, core_, GetParam().device_addr, sizeof(readback));
    EXPECT_EQ(readback, GetParam().pattern);
}

TEST_P(TestTlbHostBase, HostLoadSeesDeviceWrite) {
    clear_device_word();

    const uint32_t pattern = GetParam().pattern;
    cluster_->write_to_device(&pattern, sizeof(pattern), kChip, core_, GetParam().device_addr);

    EXPECT_EQ(*host_word(), GetParam().pattern);
}

INSTANTIATE_TEST_SUITE_P(
    Targets,
    TestTlbHostBase,
    ::testing::Values(HostBaseCase{0x0, 0x40, 0xA5A5C3C3}, HostBaseCase{0x10010, 0x10050, 0x5A5A3C3C}),
    [](const ::testing::TestParamInfo<HostBaseCase>& info) {
        return info.param.target_addr == 0 ? std::string("Aligned") : std::string("Unaligned");
    });

// SiliconTlbWindow's configuration contract on Wormhole and Blackhole (window flags, ordering, size). Quasar's is
// covered by QuasarIoWindow in the api tests. Nothing here accesses the device through the window.
class TestTlbWindowConfig : public TestTlb {
protected:
    void SetUp() override {
        TestTlb::SetUp();
        if (!is_kmd_version_good()) {
            GTEST_SKIP() << "Skipping test because of old KMD version. Required version of KMD is 1.34 or higher.";
        }
        const std::vector<int> device_numbers = PCIDevice::enumerate_devices();
        if (device_numbers.empty()) {
            GTEST_SKIP() << "No PCIe device present.";
        }
        pci_device_ = std::make_unique<PCIDevice>(device_numbers.front());
        arch_ = pci_device_->get_arch();
        if (arch_ != tt::ARCH::WORMHOLE_B0 && arch_ != tt::ARCH::BLACKHOLE) {
            GTEST_SKIP() << "Only Wormhole and Blackhole windows are covered here.";
        }
        window_ = std::make_unique<SiliconTlbWindow>(*pci_device_, 1 << 21, TlbMapping::WC);
    }

    static TargetIoWindowConfig make_target(WindowFlags flags = WindowFlags::None) {
        TargetIoWindowConfig target;
        target.core_start = tt_xy_pair(1, 1);
        target.addr = 0x1000;
        target.noc = NocId::NOC0;
        target.flags = flags;
        return target;
    }

    std::unique_ptr<PCIDevice> pci_device_;
    tt::ARCH arch_ = tt::ARCH::Invalid;
    std::unique_ptr<SiliconTlbWindow> window_;
};

// Wormhole's and Blackhole's TLB entries have no field for any window flag, so asking for one is an
// error rather than a transaction that silently lacks the requested attribute.
class TestTlbWindowFlagsRefused : public TestTlbWindowConfig, public ::testing::WithParamInterface<WindowFlags> {};

TEST_P(TestTlbWindowFlagsRefused, ConfigureThrows) {
    EXPECT_THROW(window_->configure(make_target(GetParam())), std::runtime_error);
}

INSTANTIATE_TEST_SUITE_P(
    TestTlbWindowConfig,
    TestTlbWindowFlagsRefused,
    ::testing::Values(WindowFlags::Atomic, WindowFlags::Snoop, WindowFlags::NonCacheable),
    [](const ::testing::TestParamInfo<WindowFlags>& info) {
        switch (info.param) {
            case WindowFlags::Atomic:
                return std::string("Atomic");
            case WindowFlags::Snoop:
                return std::string("Snoop");
            default:
                return std::string("NonCacheable");
        }
    });

// The KMD refuses a window size no architecture offers.
TEST_F(TestTlbWindowConfig, UnsupportedSizeThrows) {
    EXPECT_THROW(SiliconTlbWindow(*pci_device_, 0x1000, TlbMapping::WC), std::runtime_error);
}

TEST_F(TestTlbWindowConfig, TargetWithoutFlagsIsAccepted) {
    window_->configure(make_target());

    EXPECT_EQ(window_->get_target_config().flags, WindowFlags::None);
}

TEST_F(TestTlbWindowConfig, OrderingDefaultsToStrict) {
    window_->configure(make_target());

    EXPECT_EQ(window_->get_io_ordering(), IoOrdering::STRICT);
}

TEST_F(TestTlbWindowConfig, ExplicitOrderingIsReportedBack) {
    window_->configure(make_target(), IoOrdering::POSTED);

    EXPECT_EQ(window_->get_io_ordering(), IoOrdering::POSTED);
}

// An unaligned target places the window base partway into the 2 MiB mapping, and the window
// reaches only from there to the end of the mapping.
struct UnalignedTarget {
    uint64_t addr;
    uint64_t expected_base_address;
    size_t expected_size;
};

class TestTlbWindowSize : public TestTlbWindowConfig, public ::testing::WithParamInterface<UnalignedTarget> {};

TEST_P(TestTlbWindowSize, SizeShrinksByTheOffsetIntoTheMapping) {
    tlb_data config;
    config.local_offset = GetParam().addr;
    config.x_end = 1;
    config.y_end = 1;

    window_->configure(config);

    EXPECT_EQ(window_->get_base_address(), GetParam().expected_base_address);
    EXPECT_EQ(window_->get_size(), GetParam().expected_size);
}

INSTANTIATE_TEST_SUITE_P(
    TestTlbWindowConfig,
    TestTlbWindowSize,
    ::testing::Values(
        UnalignedTarget{0x0, 0x0, 0x200000},
        UnalignedTarget{0x1000, 0x1000, 0x1FF000},
        UnalignedTarget{0x1FFFFC, 0x1FFFFC, 0x4},
        UnalignedTarget{0x200010, 0x200010, 0x1FFFF0}),
    [](const ::testing::TestParamInfo<UnalignedTarget>& info) { return "Addr" + std::to_string(info.param.addr); });
