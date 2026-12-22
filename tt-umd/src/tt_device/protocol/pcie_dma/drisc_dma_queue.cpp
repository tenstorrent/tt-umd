// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#include "tt_device/protocol/pcie_dma/drisc_dma_queue.hpp"

#include <fmt/format.h>
#include <sys/mman.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstddef>
#include <cstring>
#include <exception>
#include <tt-logger/tt-logger.hpp>

#include "tt-umd/arch/blackhole_implementation.hpp"
#include "tt-umd/soc_descriptor.hpp"
#include "tt-umd/tt_device/tt_device.hpp"
#include "tt-umd/types/core_coordinates.hpp"
#include "tt-umd/types/xy_pair.hpp"
#include "tt-umd/utils/error.hpp"

namespace tt::umd {

namespace {

using std::chrono::milliseconds;
using std::chrono::steady_clock;

// The done page is the only DMA buffer of the queue's own driver handle.
constexpr uint8_t DONE_BUF_INDEX = 0;
constexpr uint32_t MSI_VECTOR = 0;
// The largest multiple of 64 a command's 32-bit size holds.
constexpr uint64_t MAX_COMMAND_SIZE = 0xFFFF'FFC0;
// The driver ends every counter wait by its own timeout; this covers the time its completion takes to arrive.
constexpr auto COUNTER_WAIT_SLACK = milliseconds(1000);
// How long destruction waits for the batches in flight before it stops the program anyway.
constexpr auto DRAIN_TIMEOUT = std::chrono::seconds(10);

}  // namespace

void DriscDmaQueue::Unmap::operator()(void* mapping) const { munmap(mapping, size); }

DriscDmaQueue::DriscDmaQueue(TTDevice* tt_device, const std::string& elf_path, std::chrono::nanoseconds spin_time) :
    tt_device_(tt_device), spin_time_(spin_time), ring_(2) {
    const std::string path = fmt::format("/dev/tenstorrent/{}", tt_device_->get_communication_device_id());
    tt_device_t* kmd = nullptr;
    int result = tt_device_open(path.c_str(), &kmd, 0);
    UMD_ASSERT(result == 0, error::RuntimeError, fmt::format("Opening {} failed: {}.", path, strerror(-result)));
    kmd_.reset(kmd);
    UMD_ASSERT(tt_device_get_fd(kmd, &fd_) == 0, error::RuntimeError, "The driver handle has no file descriptor.");

    uint64_t msi_address = 0;
    uint32_t msi_data = 0;
    result = tt_device_get_msi_target(kmd, MSI_VECTOR, &msi_address, &msi_data);
    UMD_ASSERT(
        result == 0,
        error::RuntimeError,
        fmt::format(
            "The driver can't tell where the device raises an MSI ({}); DMA reads need a driver with the counter wait.",
            strerror(-result)));

    const auto page_size = static_cast<size_t>(sysconf(_SC_PAGESIZE));
    void* mapping = nullptr;
    uint64_t done_iova = 0;
    result = tt_allocate_dma_buf(kmd, DONE_BUF_INDEX, page_size, TT_DMA_FLAG_NONE, &mapping, &done_iova, nullptr);
    UMD_ASSERT(
        result == 0, error::RuntimeError, fmt::format("Allocating the done page failed: {}.", strerror(-result)));
    done_page_ = std::unique_ptr<void, Unmap>(mapping, Unmap{page_size});
    std::memset(mapping, 0, page_size);
    UMD_ASSERT(
        DriscMover::reaches(done_iova),
        error::RuntimeError,
        fmt::format("The done page at 0x{:x} is out of the DRISC's reach.", done_iova));

    mover_ = std::make_unique<DriscMover>(tt_device_, DriscMover::read_elf(elf_path), done_iova);
    mover_->set_raw_write_target(msi_address, msi_data);
    log_debug(LogUMD, "DRISC DMA queue on device {} runs {}.", tt_device_->get_communication_device_id(), elf_path);
}

DriscDmaQueue::~DriscDmaQueue() {
    // Stopping the program cuts off batches in flight, whose destinations the caller may free right after.
    try {
        if (!batches_.empty() && !failed_ && !lost_) {
            wait_for_done(batches_.back().end, steady_clock::now() + DRAIN_TIMEOUT);
            if (!reached(batches_.back().end)) {
                log_warning(LogUMD, "DRISC DMA reads still in flight after {} s are cut off.", DRAIN_TIMEOUT.count());
            }
        }
    } catch (const std::exception& e) {
        log_warning(LogUMD, "Waiting for DRISC DMA reads in flight failed: {}", e.what());
    }
}

void DriscDmaQueue::submit(const std::vector<DmaWrite>& /*writes*/, uint64_t /*tag*/) {
    UMD_THROW(error::RuntimeError, "This DMA queue runs reads only.");
}

void DriscDmaQueue::submit(const std::vector<DmaRead>& reads, uint64_t tag) {
    UMD_ASSERT(!lost_, error::RuntimeError, "The device was reset; this DMA queue can't be used any more.");
    failed_ = failed_ || program_failed();
    UMD_ASSERT(!failed_, error::RuntimeError, "The DRISC program stopped on an error; create a new DMA queue.");
    UMD_ASSERT(!reads.empty(), error::RuntimeError, "A batch needs at least one read.");
    std::vector<drisc_mover::Cmd> cmds;
    for (const DmaRead& read : reads) {
        check_read(read);
        for (uint64_t offset = 0; offset < read.size; offset += MAX_COMMAND_SIZE) {
            const auto size = static_cast<uint32_t>(std::min<uint64_t>(read.size - offset, MAX_COMMAND_SIZE));
            cmds.push_back(
                DriscMover::command(drisc_mover::OP_D2H, size, read.src_addr + offset, read.dst_iova + offset));
        }
    }

    // The ring holds RING_SLOTS commands not yet done; the rest wait for room.
    size_t next = 0;
    while (next < cmds.size() && !program_failed()) {
        const uint32_t outstanding = mover_->issued() - done()->done;
        if (outstanding == drisc_mover::RING_SLOTS) {
            wait_for_done(mover_->issued() - drisc_mover::RING_SLOTS + 1, steady_clock::time_point::max());
            continue;
        }
        const size_t count = std::min<size_t>(cmds.size() - next, drisc_mover::RING_SLOTS - outstanding);
        const auto first = cmds.begin() + static_cast<std::ptrdiff_t>(next);
        mover_->submit({first, first + static_cast<std::ptrdiff_t>(count)});
        next += count;
    }
    // A batch cut short by a failure never reaches its end, and completes with an error.
    batches_.push_back({tag, mover_->issued() + static_cast<uint32_t>(cmds.size() - next)});
}

std::vector<DmaCompletion> DriscDmaQueue::wait(milliseconds timeout) {
    UMD_ASSERT(!lost_, error::RuntimeError, "The device was reset; this DMA queue can't be used any more.");
    std::vector<DmaCompletion> completions;
    collect(completions);
    if (completions.empty() && !batches_.empty() && timeout.count() > 0) {
        wait_for_done(batches_.front().end, steady_clock::now() + timeout);
        collect(completions);
    }
    return completions;
}

void DriscDmaQueue::check_read(const DmaRead& read) const {
    const CoreCoord core = tt_device_->get_soc_descriptor().translate_coord_to(read.core, CoordSystem::NOC0);
    const std::vector<tt_xy_pair>& bank0 = blackhole::DRAM_CORES_NOC0.at(0);
    UMD_ASSERT(
        core.core_type == CoreType::DRAM && std::find(bank0.begin(), bank0.end(), tt_xy_pair(core)) != bank0.end(),
        error::RuntimeError,
        fmt::format("DMA reads come only from DRAM bank 0, not from {}.", read.core.str()));
    UMD_ASSERT(
        read.size != 0 && read.size % 64 == 0 && read.src_addr % 64 == 0 && read.dst_iova % 64 == 0,
        error::RuntimeError,
        fmt::format(
            "DMA read of {} B from 0x{:x} to 0x{:x}: size, source and destination must be multiples of 64, the size "
            "non-zero.",
            read.size,
            read.src_addr,
            read.dst_iova));
    UMD_ASSERT(
        read.src_addr <= blackhole::DRAM_BANK_SIZE && read.size <= blackhole::DRAM_BANK_SIZE - read.src_addr,
        error::RuntimeError,
        fmt::format("DMA read of {} B from 0x{:x} runs past the end of the DRAM bank.", read.size, read.src_addr));
    UMD_ASSERT(
        DriscMover::reaches(read.dst_iova + read.size - 1),
        error::RuntimeError,
        fmt::format("DMA read destination 0x{:x} is out of the DRISC's reach.", read.dst_iova));
}

void DriscDmaQueue::collect(std::vector<DmaCompletion>& completions) {
    failed_ = failed_ || program_failed();
    // The callers read the data only after the done count that covers it.
    std::atomic_thread_fence(std::memory_order_acquire);
    while (!batches_.empty()) {
        const Batch& batch = batches_.front();
        const bool finished = reached(batch.end);
        if (!finished && !failed_) {
            break;
        }
        completions.push_back({batch.tag, finished ? 0 : EIO});
        batches_.pop_front();
    }
}

void DriscDmaQueue::wait_for_done(uint32_t target, steady_clock::time_point deadline) {
    const auto start = steady_clock::now();
    const auto spin_end = deadline - start <= spin_time_ ? deadline : start + spin_time_;
    while (!reached(target) && !program_failed() && steady_clock::now() < spin_end) {
    }
    while (!reached(target) && !program_failed()) {
        const auto now = steady_clock::now();
        if (now >= deadline) {
            return;
        }
        // Armed before the last check, so that a command finishing in between still raises its MSI.
        mover_->arm_wake(target);
        if (reached(target)) {
            return;
        }
        tt_wait_counter_cmd_t cmd{};
        cmd.buf_index = DONE_BUF_INDEX;
        // The wake count follows the done count, and is raised to the ticket if the program fails first.
        cmd.offset = offsetof(drisc_mover::Done, wake);
        cmd.target = target;
        cmd.timeout_ms = static_cast<uint32_t>(std::clamp<int64_t>(
            std::chrono::ceil<milliseconds>(deadline - now).count(), 1, TT_WAIT_COUNTER_MAX_TIMEOUT_MS));
        ring_.queue_command(fd_, TT_WAIT_COUNTER_URING_CMD_OP, cmd, 0);
        const std::vector<IoUring::Completion> completions =
            ring_.wait(milliseconds(cmd.timeout_ms) + COUNTER_WAIT_SLACK);
        UMD_ASSERT(!completions.empty(), error::RuntimeError, "The driver's counter wait outlived its timeout.");
        const int32_t wait_result = completions.front().result;
        if (wait_result == -ENODEV) {
            lose_device();
        }
        UMD_ASSERT(
            wait_result == 0 || wait_result == -ETIMEDOUT,
            error::RuntimeError,
            fmt::format("The driver's counter wait failed: {}.", strerror(-wait_result)));
    }
}

const volatile drisc_mover::Done* DriscDmaQueue::done() const {
    return static_cast<const volatile drisc_mover::Done*>(done_page_.get());
}

bool DriscDmaQueue::reached(uint32_t target) const {
    // The count wraps at 2^32, and is compared as the driver's counter wait compares it.
    return static_cast<int32_t>(done()->done - target) >= 0;
}

bool DriscDmaQueue::program_failed() const { return done()->status != drisc_mover::STATUS_OK; }

void DriscDmaQueue::lose_device() {
    lost_ = true;
    mover_->abandon();
    UMD_THROW(error::RuntimeError, "The device was reset; this DMA queue can't be used any more.");
}

}  // namespace tt::umd
