// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

// DMA reads through TTDevice::create_dma_queue(), which on Blackhole runs them on the DRISC data mover program of
// DRAM bank 0 and sleeps on the driver's counter wait until the program raises an MSI.

#include <gtest/gtest.h>

#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "drisc_fixture.hpp"
#include "tt-kmd-lib/tt_kmd_lib.h"
#include "tt-umd/tt_device/dma_queue.hpp"
#include "tt-umd/utils/error.hpp"

using namespace tt::umd;
using namespace tt::umd::drisc_test;
using namespace std::chrono_literals;

namespace {

constexpr uint32_t SEED = 0x47;
constexpr uint8_t UNTOUCHED = 0xCD;
constexpr uint64_t TAG = 7;
constexpr uint64_t SRC = 0x4000'0000;

// Whether the driver has the counter wait, which came with the query of the MSI target.
bool driver_has_counter_wait(int pci_device_id) {
    const std::string path = "/dev/tenstorrent/" + std::to_string(pci_device_id);
    tt_device_t* kmd = nullptr;
    if (tt_device_open(path.c_str(), &kmd, 0) != 0) {
        return false;
    }
    uint64_t address = 0;
    uint32_t data = 0;
    const bool has_counter_wait = tt_device_get_msi_target(kmd, 0, &address, &data) == 0;
    tt_device_close(kmd);
    return has_counter_wait;
}

}  // namespace

// A DMA queue on the first card. Skips unless TT_UMD_DRISC_ELF names the program, the card is a Blackhole, the IOMMU
// is on and the driver has the counter wait.
class DriscDmaQueueTest : public ::testing::Test {
protected:
    void SetUp() override {
        if (std::getenv(ENV_ELF) == nullptr) {
            GTEST_SKIP() << "Set " << ENV_ELF << " to the DRISC data mover program's ELF.";
        }
        const std::vector<int> pci_device_ids = PCIDevice::enumerate_devices();
        if (pci_device_ids.empty()) {
            GTEST_SKIP() << "No PCIe-attached Tenstorrent device.";
        }
        if (!PCIDevice(pci_device_ids.at(0)).is_iommu_enabled()) {
            GTEST_SKIP() << "The IOMMU is off.";
        }
        if (!driver_has_counter_wait(pci_device_ids.at(0))) {
            GTEST_SKIP() << "The kernel driver has no counter wait.";
        }
        tt_device_ = create_tt_device(pci_device_ids.at(0));
        if (tt_device_->get_arch() != tt::ARCH::BLACKHOLE) {
            GTEST_SKIP() << "DRISCs exist only on Blackhole.";
        }
        tt_device_->set_power_state(PowerState::HIGH);
        tt_device_->init_tt_device();
        tt_device_->set_clock_state(ClockState::BUSY);
        queue_ = tt_device_->create_dma_queue();
    }

    void TearDown() override {
        if (tt_device_ == nullptr) {
            return;
        }
        // The program writes to the host buffers until the queue is gone.
        queue_.reset();
        host_buffers_.clear();
        tt_device_->set_clock_state(ClockState::IDLE);
        tt_device_->set_power_state(PowerState::LOW);
    }

    // Host memory pinned for the device, reached by its IOVA, filled with UNTOUCHED.
    uint8_t* host_buffer(size_t size, uint64_t* iova) {
        host_buffers_.push_back(tt_device_->get_system_memory_allocator()->allocate_buffer(size));
        *iova = host_buffers_.back()->get_iova();
        auto* data = static_cast<uint8_t*>(host_buffers_.back()->get_va());
        std::memset(data, UNTOUCHED, size);
        return data;
    }

    void fill_bank0(uint64_t addr, size_t size) {
        std::vector<uint32_t> words(size / sizeof(uint32_t));
        fill_pattern(words.data(), size, SEED, addr);
        tt_device_->write_to_device(words.data(), BANK0_ENDPOINT, addr, size);
    }

    // Waits for each submitted batch in turn, as a caller would.
    std::vector<DmaCompletion> wait_all(size_t batches) {
        std::vector<DmaCompletion> all;
        while (all.size() < batches) {
            const std::vector<DmaCompletion> completions = queue_->wait(5s);
            if (completions.empty()) {
                break;
            }
            all.insert(all.end(), completions.begin(), completions.end());
        }
        return all;
    }

    std::unique_ptr<TTDevice> tt_device_;
    std::unique_ptr<DmaQueue> queue_;

private:
    std::vector<std::unique_ptr<SysmemBuffer>> host_buffers_;
};

class DriscDmaQueueReadTest : public DriscDmaQueueTest, public ::testing::WithParamInterface<size_t> {};

// One read puts every byte in host memory, and nothing past its end. 256 MiB takes long enough for wait() to sleep.
TEST_P(DriscDmaQueueReadTest, LandsInHostMemory) {
    const size_t size = GetParam();
    fill_bank0(SRC, size);
    uint64_t iova = 0;
    const uint8_t* data = host_buffer(size + 64, &iova);

    queue_->submit(std::vector<DmaRead>{{iova, SRC, size, BANK0_ENDPOINT}}, TAG);
    const std::vector<DmaCompletion> completions = queue_->wait(5s);

    ASSERT_EQ(completions.size(), 1u);
    EXPECT_EQ(completions[0].tag, TAG);
    EXPECT_EQ(completions[0].error, 0);
    EXPECT_EQ(find_pattern_mismatch(data, size, SEED, SRC), NO_MISMATCH);
    EXPECT_EQ(data[size], UNTOUCHED);
}

INSTANTIATE_TEST_SUITE_P(
    Drisc,
    DriscDmaQueueReadTest,
    ::testing::Values(64, 16 * 1024, 1024 * 1024, 256 * 1024 * 1024),
    [](const auto& info) { return std::to_string(info.param); });

// More batches than the program's command ring holds, two reads each: submit() waits for room, and the batches
// complete in order with their data in place.
TEST_F(DriscDmaQueueTest, BatchesCompleteInOrder) {
    constexpr size_t BATCHES = 100;
    constexpr size_t READ_SIZE = 512 * 1024;
    constexpr size_t BATCH_SIZE = 2 * READ_SIZE;
    fill_bank0(SRC, BATCHES * BATCH_SIZE);
    uint64_t iova = 0;
    const uint8_t* data = host_buffer(BATCHES * BATCH_SIZE, &iova);

    for (uint64_t batch = 0; batch < BATCHES; batch++) {
        const uint64_t offset = batch * BATCH_SIZE;
        queue_->submit(
            std::vector<DmaRead>{
                {iova + offset, SRC + offset, READ_SIZE, BANK0_ENDPOINT},
                {iova + offset + READ_SIZE, SRC + offset + READ_SIZE, READ_SIZE, BANK0_ENDPOINT}},
            batch);
    }
    const std::vector<DmaCompletion> completions = wait_all(BATCHES);

    ASSERT_EQ(completions.size(), BATCHES);
    for (uint64_t batch = 0; batch < BATCHES; batch++) {
        EXPECT_EQ(completions[batch].tag, batch);
        EXPECT_EQ(completions[batch].error, 0);
    }
    EXPECT_EQ(find_pattern_mismatch(data, BATCHES * BATCH_SIZE, SEED, SRC), NO_MISMATCH);
}

// A wait() that sleeps until the read is done takes exactly one interrupt: the program's MSI.
TEST_F(DriscDmaQueueTest, SleepingWaitTakesOneInterrupt) {
    constexpr size_t SIZE = 256 * 1024 * 1024;
    uint64_t iova = 0;
    host_buffer(SIZE, &iova);
    const int64_t before = interrupt_count();
    ASSERT_GE(before, 0) << "The KMD registered no interrupt.";

    queue_->submit(std::vector<DmaRead>{{iova, SRC, SIZE, BANK0_ENDPOINT}}, TAG);
    ASSERT_EQ(queue_->wait(5s).size(), 1u);
    std::this_thread::sleep_for(20ms);

    EXPECT_EQ(interrupt_count(), before + 1);
}

// A wait() with no time to wait returns nothing while the read is still running; a later one returns it.
TEST_F(DriscDmaQueueTest, ZeroTimeoutCollectsOnlyFinishedBatches) {
    constexpr size_t SIZE = 256 * 1024 * 1024;
    uint64_t iova = 0;
    host_buffer(SIZE, &iova);

    queue_->submit(std::vector<DmaRead>{{iova, SRC, SIZE, BANK0_ENDPOINT}}, TAG);

    EXPECT_TRUE(queue_->wait(0ms).empty());
    EXPECT_EQ(queue_->wait(5s).size(), 1u);
}

TEST_F(DriscDmaQueueTest, WritesAreRefused) {
    EXPECT_THROW(
        queue_->submit(std::vector<DmaWrite>{{0x1000, SRC, 64, BANK0_ENDPOINT}}, TAG),
        error::UmdException<error::RuntimeError>);
}

// The DRISC runs one program, so a device has one queue at a time.
TEST_F(DriscDmaQueueTest, SecondQueueIsRefused) {
    EXPECT_THROW(static_cast<void>(tt_device_->create_dma_queue()), error::UmdException<error::RuntimeError>);
}

struct RejectedBatch {
    std::string name;
    std::vector<DmaRead> reads;
};

class DriscDmaQueueRejectTest : public DriscDmaQueueTest, public ::testing::WithParamInterface<RejectedBatch> {};

// A batch the program can't run is refused before any of it is queued.
TEST_P(DriscDmaQueueRejectTest, SubmitThrows) {
    EXPECT_THROW(queue_->submit(GetParam().reads, TAG), error::UmdException<error::RuntimeError>);
}

INSTANTIATE_TEST_SUITE_P(
    Drisc,
    DriscDmaQueueRejectTest,
    ::testing::Values(
        RejectedBatch{"Empty", {}},
        RejectedBatch{"OtherBank", {{0x1000, SRC, 64, CoreCoord(0, 2, tt::CoreType::DRAM, tt::CoordSystem::NOC0)}}},
        RejectedBatch{"TensixCore", {{0x1000, SRC, 64, CoreCoord(1, 2, tt::CoreType::TENSIX, tt::CoordSystem::NOC0)}}},
        RejectedBatch{"ZeroSize", {{0x1000, SRC, 0, BANK0_ENDPOINT}}},
        RejectedBatch{"UnalignedSize", {{0x1000, SRC, 100, BANK0_ENDPOINT}}},
        RejectedBatch{"UnalignedSource", {{0x1000, SRC + 32, 64, BANK0_ENDPOINT}}},
        RejectedBatch{"UnalignedDestination", {{0x1020, SRC, 64, BANK0_ENDPOINT}}},
        RejectedBatch{"PastEndOfBank", {{0x1000, 0xFF00'0000 - 64, 128, BANK0_ENDPOINT}}},
        RejectedBatch{"UnreachableDestination", {{1ULL << 62, SRC, 64, BANK0_ENDPOINT}}}),
    [](const auto& info) { return info.param.name; });
