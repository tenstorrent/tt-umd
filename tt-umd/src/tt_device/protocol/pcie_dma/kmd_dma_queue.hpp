// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <list>
#include <optional>
#include <vector>

#include "tt-kmd-lib/tt_kmd_lib.h"
#include "tt-umd/tt_device/dma_queue.hpp"
#include "tt_device/protocol/dma_interface.hpp"

namespace tt::umd {

/**
 * DmaQueue over the kernel driver's DMA write command.
 *
 * Each driver request is one io_uring command of at most TT_DMA_MAX_DESCS copies that touch at most TT_DMA_WINDOWS
 * regions of TT_DMA_WINDOW_SIZE. submit() cuts the caller's writes at window boundaries and packs them into such
 * requests in order.
 */
class KmdDmaQueue : public DmaQueue {
public:
    // Throws if the device or driver can't run DMA in the kernel.
    // The commands go out on device's own descriptor, since the driver accepts only sources that descriptor pinned.
    KmdDmaQueue(tt_device_t* device, DmaCoreResolver resolve_core);
    ~KmdDmaQueue() override;

    KmdDmaQueue(const KmdDmaQueue&) = delete;
    KmdDmaQueue& operator=(const KmdDmaQueue&) = delete;

    void submit(const std::vector<DmaWrite>& writes, uint64_t tag) override;
    std::vector<DmaCompletion> wait(std::chrono::milliseconds timeout) override;

private:
    struct Batch {
        uint64_t tag = 0;
        int error = 0;
        size_t requests_in_flight = 0;
        // The driver reads these until the request's completion.
        std::vector<tt_dma_write_desc_t> descs;
    };

    void setup_ring();
    void teardown_ring();
    void check_dma_support();

    std::vector<tt_dma_write_desc_t> build_descs(const std::vector<DmaWrite>& writes) const;
    // Number of leading descriptors of each request the descriptors are sent as.
    std::vector<uint32_t> split_into_requests(const std::vector<tt_dma_write_desc_t>& descs) const;
    void queue_request(Batch* batch, const tt_dma_write_desc_t* descs, uint32_t count);
    void write_sqe(const tt_dma_write_cmd_t& cmd, uint64_t user_data);
    // Hands the queued requests to the driver.
    void flush();
    // Takes finished requests off the ring and moves the batches they end to completed_.
    void reap();
    // Blocks until the ring has a completion or the deadline passes; no deadline waits as long as it takes.
    void wait_for_completion(std::optional<std::chrono::steady_clock::time_point> deadline);

    int device_fd_ = -1;
    DmaCoreResolver resolve_core_;

    int ring_fd_ = -1;
    void* ring_map_ = nullptr;
    size_t ring_map_size_ = 0;
    void* sqes_map_ = nullptr;
    size_t sqes_map_size_ = 0;
    unsigned* sq_tail_ = nullptr;
    unsigned* sq_array_ = nullptr;
    unsigned sq_mask_ = 0;
    unsigned* cq_head_ = nullptr;
    unsigned* cq_tail_ = nullptr;
    void* cqes_ = nullptr;
    unsigned cq_mask_ = 0;

    unsigned requests_unsubmitted_ = 0;
    // Requests queued or handed to the driver, whose completions are not reaped yet.
    unsigned requests_in_flight_ = 0;

    // A list, so that the address the driver hands back with each completion stays valid.
    std::list<Batch> batches_;
    std::vector<DmaCompletion> completed_;
};

}  // namespace tt::umd
