// SPDX-FileCopyrightText: © 2026 Tenstorrent USA, Inc.
//
// SPDX-License-Identifier: Apache-2.0

#include <fmt/format.h>
#include <gtest/gtest.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <csignal>
#include <cstdint>
#include <cstdlib>
#include <exception>
#include <iostream>
#include <memory>
#include <vector>

#include "tests/test_utils/test_api_common.hpp"
#include "tt-kmd-lib/tt_kmd_lib.h"
#include "tt-umd/pcie/pci_device.hpp"
#include "tt-umd/soc_descriptor.hpp"
#include "tt-umd/tt_device/tt_device.hpp"
#include "tt-umd/tt_device/tt_device_factory.hpp"
#include "tt-umd/types/core_coordinates.hpp"
#include "tt-umd/utils/error.hpp"
#include "tt-umd/utils/kmd_versions.hpp"
#include "tt-umd/utils/noc_cleanup_write.hpp"

using namespace tt;
using namespace tt::umd;

class ApiNocCleanupWriteTest : public ::testing::Test {
protected:
    void SetUp() override {
        const std::vector<int> pci_device_ids = PCIDevice::enumerate_devices();
        if (pci_device_ids.empty()) {
            GTEST_SKIP() << "No Tenstorrent PCI devices found.";
        }
        if (PCIDevice::read_kmd_version() < KMD_NOC_CLEANUP) {
            GTEST_SKIP() << "KMD version " << PCIDevice::read_kmd_version().str() << " is below required "
                         << KMD_NOC_CLEANUP.str();
        }
        pci_device_id_ = pci_device_ids[0];
        tt_device_ = create_tt_device(pci_device_id_);
        tt_device_->set_power_state(PowerState::HIGH);
        tt_device_->init_device();
        core_ = tt_device_->get_soc_descriptor().get_cores(CoreType::TENSIX, CoordSystem::TRANSLATED)[0];
    }

    NocCleanupWrite make_cleanup_write(uint8_t noc, uint32_t data) {
        return NocCleanupWrite(pci_device_id_, core_, noc, SAFE_IO_L1_ADDRESS, data);
    }

    void reopen_device() {
        tt_device_ = create_tt_device(pci_device_id_);
        tt_device_->set_power_state(PowerState::HIGH);
        tt_device_->init_device();
    }

    int pci_device_id_ = 0;
    std::unique_ptr<TTDevice> tt_device_;
    CoreCoord core_;
};

TEST_F(ApiNocCleanupWriteTest, WritesWhenDestroyed) {
    for (uint8_t noc : {uint8_t{0}, uint8_t{1}}) {
        uint32_t value = 0;
        tt_device_->write_data(&value, core_, SAFE_IO_L1_ADDRESS, sizeof(value));
        {
            NocCleanupWrite cleanup_write = make_cleanup_write(noc, 0xc1ea4);
            tt_device_->read_data(&value, core_, SAFE_IO_L1_ADDRESS, sizeof(value));
            EXPECT_EQ(value, 0) << "NOC " << int{noc};
        }
        tt_device_->read_data(&value, core_, SAFE_IO_L1_ADDRESS, sizeof(value));
        EXPECT_EQ(value, 0xc1ea4) << "NOC " << int{noc};
    }
}

TEST_F(ApiNocCleanupWriteTest, WritesAfterTheClientDropsItsPowerVote) {
    uint32_t value = 0;
    tt_device_->write_data(&value, core_, SAFE_IO_L1_ADDRESS, sizeof(value));
    {
        NocCleanupWrite cleanup_write = make_cleanup_write(0, 0xc1ea4);
        tt_device_.reset();
    }
    reopen_device();
    tt_device_->read_data(&value, core_, SAFE_IO_L1_ADDRESS, sizeof(value));
    EXPECT_EQ(value, 0xc1ea4);
}

// The handle votes for no power domain for a DRAM core, so the device is idle when this write goes out.
TEST_F(ApiNocCleanupWriteTest, DramCoreWriteLandsWhenTheDeviceIsIdle) {
    if (tt_device_->get_arch() != tt::ARCH::BLACKHOLE) {
        GTEST_SKIP() << "DRISC L1 is a Blackhole DRAM core feature.";
    }
    // Channel 0, subchannel 1: MRISC, the GDDR firmware, runs on another of the channel's DRISCs.
    const CoreCoord noc0_core(0, 1, CoreType::DRAM, CoordSystem::NOC0);
    const std::vector<CoreCoord> dram_cores =
        tt_device_->get_soc_descriptor().get_cores(CoreType::DRAM, CoordSystem::NOC0);
    if (std::find(dram_cores.begin(), dram_cores.end(), noc0_core) == dram_cores.end()) {
        GTEST_SKIP() << "DRAM channel 0 is harvested.";
    }
    const CoreCoord core = tt_device_->get_soc_descriptor().translate_coord_to(noc0_core, CoordSystem::TRANSLATED);
    // A word near the top of the DRISC's L1, through the DRAM core's NOC window onto it.
    constexpr uint64_t drisc_l1_word = 0x2000000000ULL + 0x1F000;
    for (uint8_t noc : {uint8_t{0}, uint8_t{1}}) {
        uint32_t value = 0;
        tt_device_->write_data(&value, core, drisc_l1_word, sizeof(value));
        {
            NocCleanupWrite cleanup_write(pci_device_id_, core, noc, drisc_l1_word, 0xc1ea4);
            tt_device_.reset();
        }
        reopen_device();
        tt_device_->read_data(&value, core, drisc_l1_word, sizeof(value));
        EXPECT_EQ(value, 0xc1ea4) << "NOC " << int{noc};
    }
}

// The client is killed with memory pinned on the handle, so no destructor runs and only KMD's release of the
// dying process's handle can send the write.
TEST_F(ApiNocCleanupWriteTest, WritesWhenItsProcessIsKilledWithMemoryPinned) {
    uint32_t value = 0;
    tt_device_->write_data(&value, core_, SAFE_IO_L1_ADDRESS, sizeof(value));

    const pid_t pid = fork();
    ASSERT_GE(pid, 0);
    if (pid == 0) {
        // The child shares the parent's device handle, so it leaves the TTDevice alone. Its gtest results would never
        // reach the parent, so it reports to stderr and always ends in SIGKILL or _exit, never back in the test runner.
        try {
            const size_t page_size = getpagesize();
            std::unique_ptr<void, decltype(&std::free)> page(std::aligned_alloc(page_size, page_size), &std::free);
            NocCleanupWrite cleanup_write = make_cleanup_write(0, 0xc1ea4);
            cleanup_write.pin(page.get(), page_size);
            raise(SIGKILL);
        } catch (const std::exception& e) {
            std::cerr << "Child failed before it was killed: " << e.what() << std::endl;
        }
        _exit(1);
    }

    int status = 0;
    ASSERT_EQ(waitpid(pid, &status, 0), pid);
    ASSERT_TRUE(WIFSIGNALED(status)) << "Child exited with status " << WEXITSTATUS(status)
                                     << " before it was killed; see its stderr.";
    ASSERT_EQ(WTERMSIG(status), SIGKILL);
    tt_device_->read_data(&value, core_, SAFE_IO_L1_ADDRESS, sizeof(value));
    EXPECT_EQ(value, 0xc1ea4);
}

TEST_F(ApiNocCleanupWriteTest, ClearedWriteIsNotSent) {
    uint32_t value = 0;
    tt_device_->write_data(&value, core_, SAFE_IO_L1_ADDRESS, sizeof(value));
    tt_device_t* device = nullptr;
    ASSERT_EQ(tt_device_open(fmt::format("/dev/tenstorrent/{}", pci_device_id_).c_str(), &device, 0), 0);
    ASSERT_EQ(
        tt_device_set_noc_cleanup(
            device, static_cast<uint8_t>(core_.x), static_cast<uint8_t>(core_.y), 0, SAFE_IO_L1_ADDRESS, 0xc1ea4),
        0);
    EXPECT_EQ(tt_device_clear_noc_cleanup(device), 0);
    ASSERT_EQ(tt_device_close(device), 0);
    tt_device_->read_data(&value, core_, SAFE_IO_L1_ADDRESS, sizeof(value));
    EXPECT_EQ(value, 0);
}

TEST_F(ApiNocCleanupWriteTest, PinReturnsDmaAddress) {
    const size_t page_size = getpagesize();
    std::unique_ptr<void, decltype(&std::free)> buffer(std::aligned_alloc(page_size, page_size), &std::free);

    NocCleanupWrite cleanup_write = make_cleanup_write(0, 0);
    EXPECT_NE(cleanup_write.pin(buffer.get(), page_size), 0);
}

TEST_F(ApiNocCleanupWriteTest, RefusedPinThrows) {
    const size_t page_size = getpagesize();
    std::unique_ptr<void, decltype(&std::free)> buffer(std::aligned_alloc(page_size, 2 * page_size), &std::free);

    NocCleanupWrite cleanup_write = make_cleanup_write(0, 0);
    EXPECT_THROW(cleanup_write.pin(buffer.get(), 0), error::UmdException<error::RuntimeError>);
    EXPECT_THROW(
        cleanup_write.pin(static_cast<char*>(buffer.get()) + 4, page_size), error::UmdException<error::RuntimeError>);
}

TEST_F(ApiNocCleanupWriteTest, MissingDeviceThrows) {
    EXPECT_THROW(NocCleanupWrite(255, core_, 0, SAFE_IO_L1_ADDRESS, 0), error::UmdException<error::RuntimeError>);
}

TEST_F(ApiNocCleanupWriteTest, NonTranslatedCoreThrows) {
    const CoreCoord noc0_core = tt_device_->get_soc_descriptor().translate_coord_to(core_, CoordSystem::NOC0);
    EXPECT_THROW(
        NocCleanupWrite(pci_device_id_, noc0_core, 0, SAFE_IO_L1_ADDRESS, 0), error::UmdException<error::RuntimeError>);
}

TEST_F(ApiNocCleanupWriteTest, InvalidNocThrows) {
    EXPECT_THROW(make_cleanup_write(2, 0), error::UmdException<error::RuntimeError>);
}
