// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <fmt/format.h>
#include <gtest/gtest.h>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <limits>
#include <memory>
#include <sstream>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "tt-umd/pcie/pci_device.hpp"
#include "tt-umd/system_memory/sysmem_buffer.hpp"
#include "tt-umd/system_memory/system_memory_allocator.hpp"
#include "tt-umd/tt_device/tt_device.hpp"
#include "tt-umd/tt_device/tt_device_factory.hpp"
#include "tt-umd/types/arch.hpp"
#include "tt-umd/types/core_coordinates.hpp"
#include "tt-umd/types/power_state.hpp"
#include "tt_device/protocol/pcie_dma/drisc_mover.hpp"

namespace tt::umd::drisc_test {

// While the program runs on DRISC (0,0), a host access to (0,0) over NOC0 reaches its L1, not DRAM, so the host fills
// and checks bank 0 through another of the bank's endpoints.
inline const CoreCoord BANK0_ENDPOINT = CoreCoord(0, 11, CoreType::DRAM, CoordSystem::NOC0);

// Environment variables that point the tests at the DRISC program and, for the MSI tests, at the MSI the host
// assigned to the card (only root can read it from config space).
inline constexpr const char* ENV_ELF = DriscMover::ENV_ELF;
inline constexpr const char* ENV_MSI_ADDR = "TT_UMD_MSI_ADDR";
inline constexpr const char* ENV_MSI_DATA = "TT_UMD_MSI_DATA";

// The program's layout and protocol, under the name the tests use.
namespace mover = ::tt::umd::drisc_mover;

// Sum over CPUs of the tenstorrent line in /proc/interrupts, or -1 if the KMD registered no interrupt.
inline int64_t interrupt_count() {
    std::ifstream file("/proc/interrupts");
    std::string line;
    while (std::getline(file, line)) {
        if (line.find("tenstorrent") == std::string::npos) {
            continue;
        }
        std::istringstream fields(line);
        std::string irq;
        fields >> irq;
        int64_t sum = 0;
        std::string field;
        while (fields >> field && field.find_first_not_of("0123456789") == std::string::npos) {
            sum += std::stoll(field);
        }
        return sum;
    }
    return -1;
}

// Test data whose every word depends on its byte offset in the transfer, so data that lands in the wrong place cannot
// pass for right.
inline uint32_t pattern_word(uint32_t seed, uint64_t byte_offset) {
    uint32_t v = static_cast<uint32_t>(byte_offset / sizeof(uint32_t)) ^ seed;
    v *= 0x9E37'79B1u;
    return v ^ (v >> 15);
}

inline void fill_pattern(void* dst, size_t size, uint32_t seed, uint64_t offset = 0) {
    auto* words = static_cast<uint32_t*>(dst);
    for (size_t i = 0; i < size / sizeof(uint32_t); i++) {
        words[i] = pattern_word(seed, offset + i * sizeof(uint32_t));
    }
}

inline constexpr size_t NO_MISMATCH = std::numeric_limits<size_t>::max();

// Byte offset of the first word that differs from the pattern, or NO_MISMATCH.
inline size_t find_pattern_mismatch(const void* src, size_t size, uint32_t seed, uint64_t offset = 0) {
    const auto* words = static_cast<const uint32_t*>(src);
    for (size_t i = 0; i < size / sizeof(uint32_t); i++) {
        if (words[i] != pattern_word(seed, offset + i * sizeof(uint32_t))) {
            return i * sizeof(uint32_t);
        }
    }
    return NO_MISMATCH;
}

// Runs the DRISC data mover program (tests/drisc/program) on DRISC (0,0) of the first card, for the length of one test.
//
// Skips unless TT_UMD_DRISC_ELF names the program, the card is a Blackhole with (0,0) free and the IOMMU is on: the
// host buffers are pinned in 4 KiB pages, which needs the IOMMU.
class DriscTest : public ::testing::Test {
public:
    using TxnConfig = DriscMover::TxnConfig;

    static constexpr TxnConfig DEFAULT_TXN_CONFIG = DriscMover::DEFAULT_TXN_CONFIG;

protected:
    // Regions of bank 0 the tests read from and write to.
    static constexpr uint64_t READ_SRC = 0x4000'0000;
    static constexpr uint64_t WRITE_DST = 0x8000'0000;

    void SetUp() override {
        const char* elf_path = std::getenv(ENV_ELF);
        if (elf_path == nullptr) {
            GTEST_SKIP() << "Set " << ENV_ELF << " to the DRISC data mover program's ELF.";
        }
        const std::vector<int> pci_device_ids = PCIDevice::enumerate_devices();
        if (pci_device_ids.empty()) {
            GTEST_SKIP() << "No PCIe-attached Tenstorrent device.";
        }
        if (!PCIDevice(pci_device_ids.at(0)).is_iommu_enabled()) {
            GTEST_SKIP() << "The IOMMU is off.";
        }
        tt_device_ = create_tt_device(pci_device_ids.at(0));
        if (tt_device_->get_arch() != tt::ARCH::BLACKHOLE) {
            GTEST_SKIP() << "DRISCs exist only on Blackhole.";
        }
        tt_device_->set_power_state(PowerState::HIGH);
        tt_device_->init_device();
        // The power state leaves AICLK alone; the program's throughput depends on it being at its maximum.
        tt_device_->set_clock_state(ClockState::BUSY);

        done_buf_ = &host_buffer(4096);
        std::memset(done_buf_->get_va(), 0, done_buf_->get_size());
        try {
            mover_ = std::make_unique<DriscMover>(
                tt_device_.get(), DriscMover::read_elf(elf_path), done_buf_->get_noc_address().value());
        } catch (const std::exception& e) {
            FAIL() << e.what();
        }
    }

    void TearDown() override {
        if (tt_device_ == nullptr) {
            return;
        }
        // The DRISC must stop writing to host memory before the buffers are unpinned.
        if (mover_ != nullptr && mover_->running()) {
            stop_program();
        }
        mover_.reset();
        done_buf_ = nullptr;
        host_buffers_.clear();
        tt_device_->set_clock_state(ClockState::IDLE);
        tt_device_->set_power_state(PowerState::LOW);
    }

    // A pinned host buffer the DRISC can reach through its NOC window address, held until the program has stopped.
    SystemMemoryBuffer& host_buffer(size_t size) {
        SystemMemoryBuffer& buffer = pinned_buffer(size, true);
        check_reach(buffer.get_noc_address().value());
        return buffer;
    }

    // A pinned host buffer without a NOC window: the DRISC reaches it through its IOVA. Held until the program has
    // stopped.
    SystemMemoryBuffer& iova_buffer(size_t size) {
        SystemMemoryBuffer& buffer = pinned_buffer(size, false);
        check_reach(buffer.get_iova());
        return buffer;
    }

    void stop_program() { EXPECT_TRUE(mover_->stop()) << "The program did not stop. " << describe(); }

    void configure(const TxnConfig& config) { mover_->configure(config); }

    static mover::Cmd command(uint32_t op, uint32_t size, uint64_t dram, uint64_t host) {
        return DriscMover::command(op, size, dram, host);
    }

    void submit(std::vector<mover::Cmd> cmds) { mover_->submit(std::move(cmds)); }

    // Waits until every submitted command is done. On an error or a timeout, adds a failure with the program's state.
    bool wait_done(std::chrono::milliseconds timeout = std::chrono::seconds(10)) {
        const auto deadline = std::chrono::steady_clock::now() + timeout;
        while (done_count() != issued() && done_record()->status == mover::STATUS_OK &&
               std::chrono::steady_clock::now() < deadline) {
        }
        if (done_count() == issued() && done_record()->status == mover::STATUS_OK) {
            return true;
        }
        ADD_FAILURE() << "Done " << done_count() << " of " << issued() << ", status " << done_record()->status
                      << " at command " << done_record()->err_cmd << ". " << describe();
        return false;
    }

    bool run(std::vector<mover::Cmd> cmds) {
        submit(std::move(cmds));
        return wait_done();
    }

    uint32_t issued() const { return mover_->issued(); }

    volatile mover::Done* done_record() const { return static_cast<volatile mover::Done*>(done_buf_->get_va()); }

    uint32_t done_count() const { return done_record()->done; }

    void fill_dram(uint64_t addr, uint32_t size, uint32_t seed, uint64_t pattern_offset = 0) {
        std::vector<uint32_t> words(size / sizeof(uint32_t));
        fill_pattern(words.data(), size, seed, pattern_offset);
        tt_device_->write_data(words.data(), BANK0_ENDPOINT, addr, size);
    }

    size_t find_dram_mismatch(uint64_t addr, uint32_t size, uint32_t seed, uint64_t pattern_offset = 0) {
        std::vector<uint32_t> words(size / sizeof(uint32_t));
        tt_device_->read_data(words.data(), BANK0_ENDPOINT, addr, size);
        return find_pattern_mismatch(words.data(), size, seed, pattern_offset);
    }

    mover::Ctrl read_ctrl() { return mover_->read_ctrl(); }

    void set_raw_write_target(uint64_t addr, uint32_t data) { mover_->set_raw_write_target(addr, data); }

    // Sends one raw write and waits until the PCIe tile acknowledges it.
    bool kick() {
        mover_->kick();
        return wait_raw_writes_acked();
    }

    void arm_wake(uint32_t ticket) { mover_->arm_wake(ticket); }

    bool wait_raw_writes_acked(std::chrono::milliseconds timeout = std::chrono::seconds(1)) {
        const uint32_t expected = mover_->raw_writes();
        const auto deadline = std::chrono::steady_clock::now() + timeout;
        mover::Wake wake = mover_->read_wake();
        while ((wake.sent != expected || wake.acked != expected) && std::chrono::steady_clock::now() < deadline) {
            wake = mover_->read_wake();
        }
        if (wake.sent == expected && wake.acked == expected) {
            return true;
        }
        ADD_FAILURE() << "Expected " << expected << " raw writes sent and acknowledged; the program sent " << wake.sent
                      << " and has " << wake.acked << " acknowledged. " << describe();
        return false;
    }

    std::unique_ptr<TTDevice> tt_device_;
    SystemMemoryBuffer* done_buf_ = nullptr;

private:
    SystemMemoryBuffer& pinned_buffer(size_t size, bool bind_to_noc) {
        host_buffers_.push_back(tt_device_->get_system_memory_allocator()->allocate_buffer(size, bind_to_noc));
        return *host_buffers_.back();
    }

    static void check_reach(uint64_t host_address) {
        if (!DriscMover::reaches(host_address)) {
            throw std::runtime_error(fmt::format("Host address 0x{:x} is out of the DRISC's reach.", host_address));
        }
    }

    std::string describe() { return DriscMover::describe(mover_->read_ctrl()); }

    std::unique_ptr<DriscMover> mover_;
    std::vector<std::unique_ptr<SystemMemoryBuffer>> host_buffers_;
};

}  // namespace tt::umd::drisc_test
