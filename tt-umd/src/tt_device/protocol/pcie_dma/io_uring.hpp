// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <type_traits>
#include <vector>

namespace tt::umd {

/**
 * An io_uring for the kernel driver's io_uring commands (IORING_OP_URING_CMD on a device fd), used through the raw
 * system calls so that UMD needs no liburing.
 *
 * Not thread-safe: use one per thread. Destroying it doesn't cancel commands in flight; the driver ends each one by
 * its own rules.
 */
class IoUring {
public:
    /** Most payload bytes a command carries: the command area of a 64-byte SQE. */
    static constexpr size_t MAX_PAYLOAD = 16;

    struct Completion {
        /** The value given to queue_command(). */
        uint64_t user_data = 0;
        /** The command's result: 0 or a negative errno. */
        int32_t result = 0;
    };

    /**
     * @param entries Submission ring size, a power of two. The completion ring is twice as large.
     * @throws error::RuntimeError if the kernel can't set up the ring.
     */
    explicit IoUring(unsigned entries);
    ~IoUring();

    IoUring(const IoUring&) = delete;
    IoUring& operator=(const IoUring&) = delete;

    /**
     * Queues a command for the driver behind fd. It reaches the driver at the next submit(), or right away if the
     * submission ring is full.
     */
    template <typename Payload>
    void queue_command(int fd, uint32_t cmd_op, const Payload& payload, uint64_t user_data) {
        static_assert(std::is_trivially_copyable_v<Payload>);
        static_assert(sizeof(Payload) <= MAX_PAYLOAD, "The payload must fit the SQE's command area.");
        queue_raw_command(fd, cmd_op, &payload, sizeof(payload), user_data);
    }

    /** Hands the queued commands to the driver. */
    void submit();

    /**
     * Submits what is queued, then returns the completions that have arrived, waiting up to timeout for the first
     * one while commands are in flight. A zero timeout only collects what is there.
     */
    std::vector<Completion> wait(std::chrono::milliseconds timeout);

private:
    void queue_raw_command(int fd, uint32_t cmd_op, const void* payload, size_t size, uint64_t user_data);
    void reap(std::vector<Completion>& completions);
    void wait_for_completion(std::chrono::steady_clock::time_point deadline);
    void release();

    int ring_fd_ = -1;
    void* ring_map_ = nullptr;
    size_t ring_map_size_ = 0;
    void* sqes_map_ = nullptr;
    size_t sqes_map_size_ = 0;
    unsigned sq_entries_ = 0;
    unsigned* sq_tail_ = nullptr;
    unsigned* sq_array_ = nullptr;
    unsigned sq_mask_ = 0;
    unsigned* cq_head_ = nullptr;
    unsigned* cq_tail_ = nullptr;
    void* cqes_ = nullptr;
    unsigned cq_mask_ = 0;
    // Queued, not yet handed to the driver.
    unsigned unsubmitted_ = 0;
    // Queued or handed to the driver, whose completions are not reaped yet.
    unsigned in_flight_ = 0;
};

}  // namespace tt::umd
