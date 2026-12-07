// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

// The kernel driver's part in waking a reader that sleeps on io_uring: the counter wait and the MSI target. The host
// plays the device: it advances the counter in a driver-allocated buffer, then has ARC raise an MSI, as a core on the
// device would after writing a completion record.

#include <gtest/gtest.h>
#include <sys/mman.h>
#include <unistd.h>

#include <cerrno>
#include <chrono>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "tt-kmd-lib/tt_kmd_lib.h"
#include "tt-umd/pcie/pci_device.hpp"
#include "tt-umd/tt_device/tt_device.hpp"
#include "tt-umd/tt_device/tt_device_factory.hpp"
#include "tt-umd/types/arch.hpp"
#include "tt-umd/types/blackhole_arc.hpp"
#include "tt_device/protocol/pcie_dma/io_uring.hpp"

using namespace tt::umd;
using namespace std::chrono_literals;

namespace {

// The test's own driver handle, so its buffer index can't collide with UMD's.
constexpr uint8_t COUNTER_BUF_INDEX = 0;
// Where a DRISC done record keeps its count.
constexpr uint32_t COUNTER_OFFSET = 4;
constexpr uint64_t USER_DATA = 7;
constexpr uint32_t MSI_VECTOR = 0;

tt_wait_counter_cmd_t wait_for(uint32_t target, uint32_t timeout_ms) {
    tt_wait_counter_cmd_t cmd{};
    cmd.buf_index = COUNTER_BUF_INDEX;
    cmd.offset = COUNTER_OFFSET;
    cmd.target = target;
    cmd.timeout_ms = timeout_ms;
    return cmd;
}

}  // namespace

class KmdWakeTest : public ::testing::Test {
protected:
    void SetUp() override {
        const std::vector<int> pci_device_ids = PCIDevice::enumerate_devices();
        if (pci_device_ids.empty()) {
            GTEST_SKIP() << "No PCIe-attached Tenstorrent device.";
        }
        tt_device_ = create_tt_device(pci_device_ids.at(0));
        if (tt_device_->get_arch() != tt::ARCH::BLACKHOLE) {
            GTEST_SKIP() << "The test raises MSIs with a Blackhole firmware message.";
        }
        tt_device_->init_tt_device();

        const std::string path = "/dev/tenstorrent/" + std::to_string(pci_device_ids.at(0));
        ASSERT_EQ(tt_device_open(path.c_str(), &kmd_, 0), 0);
        ASSERT_EQ(tt_device_get_fd(kmd_, &fd_), 0);
        buffer_size_ = static_cast<size_t>(getpagesize());
        ASSERT_EQ(
            tt_allocate_dma_buf(kmd_, COUNTER_BUF_INDEX, buffer_size_, TT_DMA_FLAG_NONE, &buffer_, nullptr, nullptr),
            0);

        // With the counter at 0, a target of 0 is already reached, so a driver with the command answers at once.
        ring_.queue_command(fd_, TT_WAIT_COUNTER_URING_CMD_OP, wait_for(0, 1000), USER_DATA);
        const std::vector<IoUring::Completion> completions = ring_.wait(1s);
        ASSERT_EQ(completions.size(), 1u);
        if (completions[0].result == -EOPNOTSUPP || completions[0].result == -EINVAL) {
            GTEST_SKIP() << "The kernel driver has no counter wait.";
        }
        ASSERT_EQ(completions[0].result, 0);
    }

    void TearDown() override {
        if (buffer_ != nullptr) {
            munmap(buffer_, buffer_size_);
        }
        if (kmd_ != nullptr) {
            tt_device_close(kmd_);
        }
    }

    void set_counter(uint32_t value) {
        auto* counter = reinterpret_cast<uint32_t*>(static_cast<uint8_t*>(buffer_) + COUNTER_OFFSET);
        __atomic_store_n(counter, value, __ATOMIC_RELEASE);
    }

    void raise_msi() {
        const DeviceCommandResult result = tt_device_->send_device_command(
            static_cast<uint32_t>(blackhole::ArcMessageType::SEND_PCIE_MSI), {MSI_VECTOR});
        ASSERT_EQ(result.exit_code, 0u);
    }

    std::unique_ptr<TTDevice> tt_device_;
    tt_device_t* kmd_ = nullptr;
    int fd_ = -1;
    void* buffer_ = nullptr;
    size_t buffer_size_ = 0;
    IoUring ring_{8};
};

// The reader's path: it sleeps until the device advances the counter and raises an MSI.
TEST_F(KmdWakeTest, CounterWaitCompletesOnMsi) {
    ring_.queue_command(fd_, TT_WAIT_COUNTER_URING_CMD_OP, wait_for(1, 5000), USER_DATA);
    EXPECT_TRUE(ring_.wait(100ms).empty());

    set_counter(1);
    raise_msi();

    const std::vector<IoUring::Completion> completions = ring_.wait(1s);
    ASSERT_EQ(completions.size(), 1u);
    EXPECT_EQ(completions[0].user_data, USER_DATA);
    EXPECT_EQ(completions[0].result, 0);
}

TEST_F(KmdWakeTest, CounterWaitTimesOut) {
    ring_.queue_command(fd_, TT_WAIT_COUNTER_URING_CMD_OP, wait_for(1, 100), USER_DATA);

    const std::vector<IoUring::Completion> completions = ring_.wait(1s);
    ASSERT_EQ(completions.size(), 1u);
    EXPECT_EQ(completions[0].user_data, USER_DATA);
    EXPECT_EQ(completions[0].result, -ETIMEDOUT);
}

// The pair a core on the device writes to raise an MSI.
TEST_F(KmdWakeTest, MsiTargetIsInX86MsiRange) {
#if !defined(__x86_64__)
    GTEST_SKIP() << "0xFEEx_xxxx is x86's MSI range.";
#endif
    uint64_t address = 0;
    uint32_t data = 0;
    ASSERT_EQ(tt_device_get_msi_target(kmd_, MSI_VECTOR, &address, &data), 0);
    EXPECT_EQ(address >> 20, 0xFEEu);
}
