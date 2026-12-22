// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

// How the DRISC data mover program reaches host memory. The PCIe tile takes a host address in either of two forms: an
// IOVA, which it passes upstream untranslated, or a NOC window address, which one of the KMD's iATU windows
// translates. The other tests use windows; these use IOVAs, and a window high enough to need address bits 57:36.

#include <gtest/gtest.h>
#include <sys/mman.h>

#include <chrono>
#include <cstdint>
#include <cstring>
#include <memory>
#include <string>
#include <tt-logger/tt-logger.hpp>
#include <vector>

#include "drisc_fixture.hpp"
#include "tt-kmd-lib/tt_kmd_lib.h"

using namespace tt::umd;
using namespace tt::umd::drisc_test;

namespace {

constexpr uint32_t SEED = 0x35;
constexpr uint8_t UNTOUCHED = 0xCD;

// From one NOC flit to more than the program's arena holds.
const std::vector<uint32_t> SIZES = {64, 16 * 1024, 1024 * 1024, 4 * 1024 * 1024};

// Host memory mapped through a KMD window taken from the top of the window space, just below 2^58, so its NOC address
// needs bits 57:36. The mapping is on a device handle of its own and goes with it.
class TopDownWindow {
public:
    TopDownWindow(int pci_device_id, size_t size) : size_(size) {
        void* memory = mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        memory_ = memory == MAP_FAILED ? nullptr : memory;
        const std::string path = "/dev/tenstorrent/" + std::to_string(pci_device_id);
        if (memory_ == nullptr || tt_device_open(path.c_str(), &kmd_, 0) != 0 ||
            tt_dma_map(kmd_, memory_, size, TT_DMA_FLAG_NOC_TOP_DOWN, &dma_) != 0 ||
            tt_dma_get_noc_addr(dma_, &noc_address_) != 0) {
            release();
            throw std::runtime_error("Mapping host memory through a top-down KMD window failed.");
        }
    }

    ~TopDownWindow() { release(); }

    TopDownWindow(const TopDownWindow&) = delete;
    TopDownWindow& operator=(const TopDownWindow&) = delete;

    uint8_t* data() const { return static_cast<uint8_t*>(memory_); }

    uint64_t noc_address() const { return noc_address_; }

private:
    void release() {
        if (dma_ != nullptr) {
            tt_dma_unmap(kmd_, dma_);
        }
        if (kmd_ != nullptr) {
            tt_device_close(kmd_);
        }
        if (memory_ != nullptr) {
            munmap(memory_, size_);
        }
        dma_ = nullptr;
        kmd_ = nullptr;
        memory_ = nullptr;
    }

    size_t size_;
    void* memory_ = nullptr;
    tt_device_t* kmd_ = nullptr;
    tt_dma_t* dma_ = nullptr;
    uint64_t noc_address_ = 0;
};

}  // namespace

class DriscIovaTest : public DriscTest, public ::testing::WithParamInterface<uint32_t> {};

// One R command to an IOVA puts every byte there, and nothing past its end.
TEST_P(DriscIovaTest, Read) {
    const uint32_t size = GetParam();
    fill_dram(READ_SRC, size, SEED);
    SystemMemoryBuffer& host = iova_buffer(size + 64);
    auto* data = static_cast<uint8_t*>(host.get_va());
    std::memset(data, UNTOUCHED, size + 64);

    ASSERT_TRUE(run({command(mover::OP_D2H, size, READ_SRC, host.get_iova())}));

    EXPECT_EQ(find_pattern_mismatch(data, size, SEED), NO_MISMATCH);
    EXPECT_EQ(data[size], UNTOUCHED);
}

// One W command from an IOVA puts every byte in DRAM, and nothing past its end.
TEST_P(DriscIovaTest, Write) {
    const uint32_t size = GetParam();
    SystemMemoryBuffer& host = iova_buffer(size);
    fill_pattern(host.get_va(), size, SEED);
    fill_dram(WRITE_DST, size + 64, ~SEED);

    ASSERT_TRUE(run({command(mover::OP_H2D, size, WRITE_DST, host.get_iova())}));

    EXPECT_EQ(find_dram_mismatch(WRITE_DST, size, SEED), NO_MISMATCH);
    EXPECT_EQ(find_dram_mismatch(WRITE_DST + size, 64, ~SEED, size), NO_MISMATCH);
}

INSTANTIATE_TEST_SUITE_P(Drisc, DriscIovaTest, ::testing::ValuesIn(SIZES), [](const auto& info) {
    return std::to_string(info.param);
});

// A window above 2^36: the data lands only if the program sends address bits 57:36, which ABI v4 dropped.
TEST_F(DriscTest, ReadsThroughWindowAbove64GiB) {
    constexpr uint32_t SIZE = 1024 * 1024;
    constexpr uint64_t BITS_57_36 = 0x03FF'FFF0'0000'0000ULL;
    TopDownWindow window(PCIDevice::enumerate_devices().at(0), 2 * SIZE);
    ASSERT_NE(window.noc_address() & BITS_57_36, 0u) << "Window at 0x" << std::hex << window.noc_address();
    fill_dram(READ_SRC, SIZE, SEED);
    std::memset(window.data(), UNTOUCHED, 2 * SIZE);

    ASSERT_TRUE(run({command(mover::OP_D2H, SIZE, READ_SRC, window.noc_address())}));

    EXPECT_EQ(find_pattern_mismatch(window.data(), SIZE, SEED), NO_MISMATCH);
    EXPECT_EQ(window.data()[SIZE], UNTOUCHED);
}

// 1 GiB in one command each way through an IOVA, as RoundTripOneGiB does through a window.
TEST_F(DriscTest, RoundTripOneGiBAtIova) {
    constexpr uint32_t SIZE = 1u << 30;
    SystemMemoryBuffer* host = nullptr;
    try {
        host = &iova_buffer(SIZE);
    } catch (const std::exception& e) {
        GTEST_SKIP() << "No 1 GiB host buffer: " << e.what();
    }
    fill_pattern(host->get_va(), SIZE, SEED);

    const auto write_start = std::chrono::steady_clock::now();
    ASSERT_TRUE(run({command(mover::OP_H2D, SIZE, WRITE_DST, host->get_iova())}));
    const std::chrono::duration<double> write_time = std::chrono::steady_clock::now() - write_start;
    std::memset(host->get_va(), 0, SIZE);
    const auto read_start = std::chrono::steady_clock::now();
    ASSERT_TRUE(run({command(mover::OP_D2H, SIZE, WRITE_DST, host->get_iova())}));
    const std::chrono::duration<double> read_time = std::chrono::steady_clock::now() - read_start;

    EXPECT_EQ(find_pattern_mismatch(host->get_va(), SIZE, SEED), NO_MISMATCH);
    log_info(
        tt::LogUMD,
        "1 GiB round trip at an IOVA: W {:.1f} GB/s, R {:.1f} GB/s.",
        SIZE / write_time.count() / 1e9,
        SIZE / read_time.count() / 1e9);
}
