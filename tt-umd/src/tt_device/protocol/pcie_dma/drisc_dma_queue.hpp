// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>
#include <string>
#include <vector>

#include "tt-kmd-lib/tt_kmd_lib.h"
#include "tt-umd/tt_device/dma_queue.hpp"
#include "tt_device/protocol/pcie_dma/drisc_mover.hpp"
#include "tt_device/protocol/pcie_dma/io_uring.hpp"

namespace tt::umd {

class TTDevice;

/**
 * DmaQueue whose reads run on the DRISC data mover program of DRAM bank 0, on a local Blackhole.
 *
 * wait() spins on the program's done count for a short while, then sleeps on the driver's counter wait until the
 * program raises an MSI. Reads come from bank 0 only; writes throw. submit() blocks while the program's command ring
 * is full.
 *
 * A device reset that a sleeping wait sees makes every later call throw, and destruction leaves the device alone. A
 * reset the queue has not seen yet is not caught: like the rest of UMD, the queue must not be used once the device has
 * been reset.
 */
class DriscDmaQueue : public DmaQueue {
public:
    /**
     * How long wait() spins on the done count before it sleeps, unless the constructor is told otherwise: what a sleep
     * costs, about 9 us of extra latency plus 4 us of CPU time on a p150 host. Waits that end sooner are cheaper spun;
     * no wait costs more than twice what the better choice would have.
     */
    static constexpr std::chrono::nanoseconds DEFAULT_SPIN_TIME = std::chrono::microseconds(13);

    /**
     * Loads and starts the program from the ELF file at @p elf_path.
     * @param tt_device Must outlive the queue.
     * @param spin_time How long a wait spins before it sleeps: zero always sleeps, nanoseconds::max() never does.
     * @throws error::RuntimeError if the driver lacks the counter wait, or the program can't run (see DriscMover).
     */
    DriscDmaQueue(
        TTDevice* tt_device, const std::string& elf_path, std::chrono::nanoseconds spin_time = DEFAULT_SPIN_TIME);

    ~DriscDmaQueue() override;

    DriscDmaQueue(const DriscDmaQueue&) = delete;
    DriscDmaQueue& operator=(const DriscDmaQueue&) = delete;
    DriscDmaQueue(DriscDmaQueue&&) = delete;
    DriscDmaQueue& operator=(DriscDmaQueue&&) = delete;

    /** @throws error::RuntimeError always: this queue runs no writes. */
    void submit(const std::vector<DmaWrite>& writes, uint64_t tag) override;

    void submit(const std::vector<DmaRead>& reads, uint64_t tag) override;

    std::vector<DmaCompletion> wait(std::chrono::milliseconds timeout) override;

private:
    struct Batch {
        uint64_t tag;
        // The program's done count once the batch's last command is done.
        uint32_t end;
    };

    struct Unmap {
        size_t size;

        void operator()(void* mapping) const;
    };

    void check_read(const DmaRead& read) const;

    // Moves the finished batches, or all of them once the program has failed, to completions.
    void collect(std::vector<DmaCompletion>& completions);

    // Waits until the done count reaches target, the program fails, or the deadline passes.
    void wait_for_done(uint32_t target, std::chrono::steady_clock::time_point deadline);

    // The program's done record, in the done page.
    const volatile drisc_mover::Done* done() const;

    bool reached(uint32_t target) const;

    bool program_failed() const;

    // Marks the queue unusable after the driver reported a reset, and forgets the program, which the reset stopped.
    [[noreturn]] void lose_device();

    TTDevice* tt_device_;
    std::chrono::nanoseconds spin_time_;
    // The queue's own driver handle: it owns the done page and the counter waits on it.
    std::unique_ptr<tt_device_t, int (*)(tt_device_t*)> kmd_{nullptr, tt_device_close};
    std::unique_ptr<void, Unmap> done_page_{nullptr, Unmap{0}};
    int fd_ = -1;
    std::unique_ptr<DriscMover> mover_;
    IoUring ring_;
    std::deque<Batch> batches_;
    bool failed_ = false;
    bool lost_ = false;
};

}  // namespace tt::umd
