// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

// A Grendel (Quasar) device reached through the kernel driver is a PCIe device: it reports PCIe, serves a
// PcieInterface, and a LocalChip over it takes the device's chip-in-use lock and moves data like on any other
// PCIe-attached architecture.
//
// These need a Grendel device bound to the driver and skip when there is none. Writes go only to SMC cold
// SCRATCH 1, saved and restored (lesson hw-safety-quasar-scratch-registers); the BAR calls are refused before any
// access reaches the device.

#include <gtest/gtest.h>

#include <cstdint>
#include <memory>
#include <optional>

#include "tt-umd-utils/error.hpp"
#include "tt-umd-workload/chip/local_chip.hpp"
#include "tt-umd/pcie/pci_device.hpp"
#include "tt-umd/tt_device/device_locks.hpp"
#include "tt-umd/tt_device/protocol/pcie_interface.hpp"
#include "tt-umd/tt_device/tt_device.hpp"
#include "tt-umd/tt_device/tt_device_factory.hpp"
#include "tt-umd/types/arch.hpp"
#include "tt-umd/types/cluster_types.hpp"
#include "tt-umd/types/core_coordinates.hpp"
#include "tt-umd/utils/mutex_type.hpp"

using namespace tt::umd;

namespace {

// SMC cold SCRATCH 1, plain RW storage nothing watches (see test_grendel_device_io.cpp for its provenance).
constexpr uint64_t SMC_COLD_SCRATCH_1 = 0x1202002804ULL;

// Grendel addresses are flat and carry their own target, so every access names the LITERAL origin.
constexpr CoreCoord LITERAL_ORIGIN{0, 0, tt::CoreType::UNSPECIFIED, tt::CoordSystem::LITERAL};

class GrendelPcieInterfaceTest : public ::testing::Test {
protected:
    void SetUp() override {
        for (int device_id : PCIDevice::enumerate_devices()) {
            if (PCIDevice(device_id).get_arch() == tt::ARCH::QUASAR) {
                device_ = create_tt_device(device_id, IODeviceType::PCIe);
                return;
            }
        }
        GTEST_SKIP() << "No Grendel device is bound to the driver.";
    }

    /** A started LocalChip over the Grendel device, with no host memory channels. */
    std::unique_ptr<LocalChip> start_local_chip() {
        device_->init_device();
        std::unique_ptr<LocalChip> chip = LocalChip::create(std::move(device_));
        chip->start_device();
        return chip;
    }

    std::unique_ptr<TTDevice> device_;
};

TEST_F(GrendelPcieInterfaceTest, ReportsPcie) {
    EXPECT_EQ(device_->get_communication_device_type(), IODeviceType::PCIe);
    EXPECT_NE(device_->get_pcie_interface(), nullptr);
}

TEST_F(GrendelPcieInterfaceTest, NumaNodeMatchesTheInterface) {
    PcieInterface* pcie = device_->get_pcie_interface();
    ASSERT_NE(pcie, nullptr);

    EXPECT_EQ(device_->get_numa_node(), pcie->get_numa_node());
}

TEST_F(GrendelPcieInterfaceTest, RefusesBarRead) {
    PcieInterface* pcie = device_->get_pcie_interface();
    ASSERT_NE(pcie, nullptr);

    EXPECT_THROW(pcie->bar_read32(0), error::UmdException<error::RuntimeError>);
}

TEST_F(GrendelPcieInterfaceTest, RefusesBarWrite) {
    PcieInterface* pcie = device_->get_pcie_interface();
    ASSERT_NE(pcie, nullptr);

    EXPECT_THROW(pcie->bar_write32(0, 0), error::UmdException<error::RuntimeError>);
}

// A PCIe device without a bus hang detector must still initialize.
TEST_F(GrendelPcieInterfaceTest, InitializesTheDevice) { EXPECT_NO_THROW(device_->init_device()); }

TEST_F(GrendelPcieInterfaceTest, StartedLocalChipHoldsTheChipInUseLock) {
    std::unique_ptr<LocalChip> chip = start_local_chip();
    MutexInterface& chip_in_use = chip->get_tt_device()->get_device_locks()->get_mutex(MutexType::CHIP_IN_USE);

    EXPECT_TRUE(chip_in_use.probe().has_value());

    // Released by destroying the chip: close_device() reads the AICLK through firmware Quasar does not serve yet.
    // The mutex outlives the chip, as DeviceLocks guarantees.
    chip.reset();
    EXPECT_FALSE(chip_in_use.probe().has_value());
}

TEST_F(GrendelPcieInterfaceTest, LocalChipRoundTripsDataThroughScratch) {
    std::unique_ptr<LocalChip> chip = start_local_chip();
    uint32_t original = 0;
    chip->read_from_device(LITERAL_ORIGIN, &original, SMC_COLD_SCRATCH_1, sizeof(original));

    const uint32_t pattern = 0xa5a5a5a5;
    chip->write_to_device(LITERAL_ORIGIN, &pattern, SMC_COLD_SCRATCH_1, sizeof(pattern));
    uint32_t seen = 0;
    chip->read_from_device(LITERAL_ORIGIN, &seen, SMC_COLD_SCRATCH_1, sizeof(seen));
    EXPECT_EQ(seen, 0xa5a5a5a5u);

    chip->write_to_device(LITERAL_ORIGIN, &original, SMC_COLD_SCRATCH_1, sizeof(original));
}

TEST_F(GrendelPcieInterfaceTest, LocalChipRoundTripsARegisterThroughScratch) {
    std::unique_ptr<LocalChip> chip = start_local_chip();
    uint32_t original = 0;
    chip->read_from_device_reg(LITERAL_ORIGIN, &original, SMC_COLD_SCRATCH_1, sizeof(original));

    const uint32_t pattern = 0x5a5a5a5a;
    chip->write_to_device_reg(LITERAL_ORIGIN, &pattern, SMC_COLD_SCRATCH_1, sizeof(pattern));
    uint32_t seen = 0;
    chip->read_from_device_reg(LITERAL_ORIGIN, &seen, SMC_COLD_SCRATCH_1, sizeof(seen));
    EXPECT_EQ(seen, 0x5a5a5a5au);

    chip->write_to_device_reg(LITERAL_ORIGIN, &original, SMC_COLD_SCRATCH_1, sizeof(original));
}

}  // namespace
