// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <vector>

#include "tt-umd/types/core_coordinates.hpp"
#include "tt-umd/types/noc_id.hpp"

namespace tt::umd {

/**
 * @brief One Host-to-Device copy.
 */
struct DmaWrite {
    /** IOVA of the source, inside host memory pinned for this device. */
    uint64_t src_iova = 0;
    /** Destination address on the target core. Must be a multiple of 4. */
    uint64_t dst_addr = 0;
    /** Number of bytes to copy. Non-zero multiple of 4. */
    size_t size = 0;
    /** Target core. */
    CoreCoord core;
    /** Physical network to route the copy over. */
    NocId noc = NocId::DEFAULT_NOC;
};

/**
 * @brief One Device-to-Host copy.
 */
struct DmaRead {
    /** IOVA of the destination, inside host memory pinned for this device. Must be a multiple of 64. */
    uint64_t dst_iova = 0;
    /** Source address on the source core. Must be a multiple of 64. */
    uint64_t src_addr = 0;
    /** Number of bytes to copy. Non-zero multiple of 64. */
    size_t size = 0;
    /** Source core: a DRAM core. */
    CoreCoord core;
};

/**
 * @brief The outcome of one DmaQueue::submit() call.
 */
struct DmaCompletion {
    /** The tag given to submit(). */
    uint64_t tag = 0;
    /**
     * 0 if the call succeeded, otherwise an errno value. A write batch succeeds once its writes are issued to the
     * device; a read batch once its data is in host memory.
     */
    int error = 0;
};

/**
 * @brief Queue of DMA copies between the host and one device, run in the background.
 *
 * Copies are handed over in batches. Several batches can be in flight at once, which is what makes this faster than
 * the blocking DMA calls for many small copies. Writes run in the order they were submitted, also relative to other
 * queues of the same device; reads run in the order they were submitted. Reads and writes are not ordered relative
 * to each other.
 *
 * A queue is not thread-safe: use one per thread. Destroying it waits for the batches still in flight.
 *
 * Optional: TTDevice::create_dma_queue() throws on devices and drivers that can run neither direction, and submit()
 * throws for a direction the queue can't run.
 */
class DmaQueue {
public:
    virtual ~DmaQueue() = default;

    /**
     * @brief Queues a batch of writes and returns without waiting for them.
     *
     * The batch gets exactly one DmaCompletion, carrying tag, from wait(). The source memory of every write must
     * stay pinned and unchanged until then.
     *
     * Writes may be of any size and go to any cores; UMD shapes them to what the driver accepts. A batch is not
     * atomic: if it fails, some of its writes may have reached the device.
     *
     * @param writes Writes to run, in order. Must not be empty.
     * @param tag Caller's value identifying the batch in its completion.
     */
    virtual void submit(const std::vector<DmaWrite>& writes, uint64_t tag) = 0;

    /**
     * @brief Queues a batch of reads and returns without waiting for them.
     *
     * The batch gets exactly one DmaCompletion, carrying tag, from wait(). The destination memory of every read must
     * stay pinned until then, and holds the data once the completion reports no error.
     *
     * Reads may be of any size the alignment rules of DmaRead allow. A batch is not atomic: if it fails, some of its
     * reads may have landed.
     *
     * @param reads Reads to run, in order. Must not be empty.
     * @param tag Caller's value identifying the batch in its completion.
     * @throws error::RuntimeError if a read breaks the rules of DmaRead or comes from a core this queue can't read.
     */
    virtual void submit(const std::vector<DmaRead>& reads, uint64_t tag) = 0;

    /**
     * @brief Waits for submitted batches to finish.
     *
     * @param timeout How long to wait for the first completion. Zero only collects what has already finished.
     * @return Completions of the batches that finished, in the order they finished. Empty if none did in time.
     */
    virtual std::vector<DmaCompletion> wait(std::chrono::milliseconds timeout) = 0;
};

}  // namespace tt::umd
