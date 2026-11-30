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
 * @brief What a caller knows about the Host-to-Device DMA traffic it is going to send.
 *
 * The driver sends DMA through a limited set of windows into device memory. UMD chooses that set from this
 * description, so it should cover everything the queue will be asked to write. Writes outside it still work, but may
 * be slower.
 */
struct DmaTraffic {
    /** Cores the writes will target. */
    std::vector<CoreCoord> endpoints;
    /** First address written on each endpoint. */
    uint64_t address = 0;
    /** Bytes of address space, from address, written on each endpoint. */
    uint64_t size = 0;
};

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
 * @brief The outcome of one DmaQueue::submit() call.
 */
struct DmaCompletion {
    /** The tag given to submit(). */
    uint64_t tag = 0;
    /** 0 if every write of the call was issued to the device, otherwise an errno value. */
    int error = 0;
};

/**
 * @brief Queue of Host-to-Device DMA writes to one device, run by the kernel driver.
 *
 * Writes are handed over in batches and run in the background, in the order they were submitted, also relative to
 * other queues of the same device. Several batches can be in flight at once, which is what makes this faster than
 * the blocking DMA calls for many small writes.
 *
 * A queue is not thread-safe: use one per thread. Destroying it waits for the batches still in flight.
 *
 * Optional: available only on devices and drivers that run DMA in the kernel; TTDevice::create_dma_queue() throws
 * otherwise.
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
     * @brief Waits for submitted batches to finish.
     *
     * @param timeout How long to wait for the first completion. Zero only collects what has already finished.
     * @return Completions of the batches that finished, in the order they finished. Empty if none did in time.
     */
    virtual std::vector<DmaCompletion> wait(std::chrono::milliseconds timeout) = 0;
};

}  // namespace tt::umd
