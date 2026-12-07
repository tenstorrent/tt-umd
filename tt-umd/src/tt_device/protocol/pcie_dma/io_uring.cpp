// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#include "tt_device/protocol/pcie_dma/io_uring.hpp"

#include <fmt/format.h>
#include <linux/io_uring.h>
#include <linux/time_types.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <tt-logger/tt-logger.hpp>

#include "tt-umd/utils/error.hpp"

namespace tt::umd {

namespace {

// Older kernel headers know neither the opcode nor where the command sits in the SQE: cmd_op is the low half of
// `off`, and the payload starts at byte 48.
constexpr uint8_t OP_URING_CMD = 46;
constexpr size_t SQE_CMD_OFFSET = 48;
static_assert(sizeof(io_uring_sqe) == 64);
static_assert(SQE_CMD_OFFSET + IoUring::MAX_PAYLOAD == sizeof(io_uring_sqe));

// Caps a timeout meaning "forever", so that it doesn't overflow the clock.
constexpr std::chrono::hours MAX_WAIT{24 * 365};

int io_uring_enter(int ring_fd, unsigned to_submit, unsigned min_complete, unsigned flags, void* arg, size_t arg_size) {
    return static_cast<int>(syscall(__NR_io_uring_enter, ring_fd, to_submit, min_complete, flags, arg, arg_size));
}

template <typename T>
T* ring_ptr(void* ring, uint32_t offset) {
    return reinterpret_cast<T*>(static_cast<uint8_t*>(ring) + offset);
}

}  // namespace

IoUring::IoUring(unsigned entries) {
    io_uring_params params{};
    ring_fd_ = static_cast<int>(syscall(__NR_io_uring_setup, entries, &params));
    if (ring_fd_ < 0) {
        UMD_THROW(error::RuntimeError, fmt::format("io_uring_setup failed: {}.", strerror(errno)));
    }

    // Both are in every kernel the driver's io_uring commands run on (6.6 and newer).
    const uint32_t needed_features = IORING_FEAT_SINGLE_MMAP | IORING_FEAT_EXT_ARG;
    if ((params.features & needed_features) != needed_features) {
        release();
        UMD_THROW(error::RuntimeError, "The kernel's io_uring is too old for the driver's commands.");
    }

    ring_map_size_ = std::max<size_t>(
        params.sq_off.array + params.sq_entries * sizeof(unsigned),
        params.cq_off.cqes + params.cq_entries * sizeof(io_uring_cqe));
    sqes_map_size_ = params.sq_entries * sizeof(io_uring_sqe);
    const int prot = PROT_READ | PROT_WRITE;
    const int flags = MAP_SHARED | MAP_POPULATE;
    void* ring = mmap(nullptr, ring_map_size_, prot, flags, ring_fd_, IORING_OFF_SQ_RING);
    void* sqes = mmap(nullptr, sqes_map_size_, prot, flags, ring_fd_, IORING_OFF_SQES);
    ring_map_ = ring == MAP_FAILED ? nullptr : ring;
    sqes_map_ = sqes == MAP_FAILED ? nullptr : sqes;
    if (ring_map_ == nullptr || sqes_map_ == nullptr) {
        release();
        UMD_THROW(error::RuntimeError, "Mapping the io_uring rings failed.");
    }

    sq_entries_ = params.sq_entries;
    sq_tail_ = ring_ptr<unsigned>(ring_map_, params.sq_off.tail);
    sq_array_ = ring_ptr<unsigned>(ring_map_, params.sq_off.array);
    sq_mask_ = *ring_ptr<unsigned>(ring_map_, params.sq_off.ring_mask);
    cq_head_ = ring_ptr<unsigned>(ring_map_, params.cq_off.head);
    cq_tail_ = ring_ptr<unsigned>(ring_map_, params.cq_off.tail);
    cq_mask_ = *ring_ptr<unsigned>(ring_map_, params.cq_off.ring_mask);
    cqes_ = ring_ptr<void>(ring_map_, params.cq_off.cqes);

    log_debug(LogUMD, "Set up an io_uring of {} entries.", sq_entries_);
}

IoUring::~IoUring() { release(); }

void IoUring::release() {
    if (sqes_map_ != nullptr) {
        munmap(sqes_map_, sqes_map_size_);
    }
    if (ring_map_ != nullptr) {
        munmap(ring_map_, ring_map_size_);
    }
    if (ring_fd_ >= 0) {
        close(ring_fd_);
    }
}

void IoUring::queue_raw_command(int fd, uint32_t cmd_op, const void* payload, size_t size, uint64_t user_data) {
    if (unsubmitted_ == sq_entries_) {
        submit();
    }

    const unsigned tail = *sq_tail_;
    const unsigned index = tail & sq_mask_;
    auto* sqe = static_cast<io_uring_sqe*>(sqes_map_) + index;
    memset(sqe, 0, sizeof(*sqe));
    sqe->opcode = OP_URING_CMD;
    sqe->fd = fd;
    sqe->off = cmd_op;
    sqe->user_data = user_data;
    memcpy(reinterpret_cast<uint8_t*>(sqe) + SQE_CMD_OFFSET, payload, size);

    sq_array_[index] = index;
    // The kernel reads the tail from another context.
    __atomic_store_n(sq_tail_, tail + 1, __ATOMIC_RELEASE);
    unsubmitted_++;
    in_flight_++;
}

void IoUring::submit() {
    while (unsubmitted_ > 0) {
        const int submitted = io_uring_enter(ring_fd_, unsubmitted_, 0, 0, nullptr, 0);
        if (submitted >= 0) {
            unsubmitted_ -= submitted;
        } else if (errno != EINTR && errno != EAGAIN) {
            UMD_THROW(error::RuntimeError, fmt::format("Submitting io_uring commands failed: {}.", strerror(errno)));
        }
    }
}

std::vector<IoUring::Completion> IoUring::wait(std::chrono::milliseconds timeout) {
    const auto deadline = std::chrono::steady_clock::now() + std::min<std::chrono::milliseconds>(timeout, MAX_WAIT);
    std::vector<Completion> completions;

    submit();
    reap(completions);
    while (completions.empty() && in_flight_ > 0 && std::chrono::steady_clock::now() < deadline) {
        wait_for_completion(deadline);
        reap(completions);
    }

    return completions;
}

void IoUring::reap(std::vector<Completion>& completions) {
    unsigned head = *cq_head_;
    const unsigned tail = __atomic_load_n(cq_tail_, __ATOMIC_ACQUIRE);
    for (; head != tail; head++) {
        const io_uring_cqe& cqe = static_cast<io_uring_cqe*>(cqes_)[head & cq_mask_];
        completions.push_back({cqe.user_data, cqe.res});
        in_flight_--;
    }
    __atomic_store_n(cq_head_, head, __ATOMIC_RELEASE);
}

void IoUring::wait_for_completion(std::chrono::steady_clock::time_point deadline) {
    const auto left = std::max(deadline - std::chrono::steady_clock::now(), std::chrono::nanoseconds(0));
    const auto seconds = std::chrono::duration_cast<std::chrono::seconds>(left);
    __kernel_timespec timespec{};
    timespec.tv_sec = seconds.count();
    timespec.tv_nsec = std::chrono::duration_cast<std::chrono::nanoseconds>(left - seconds).count();
    io_uring_getevents_arg arg{};
    arg.ts = reinterpret_cast<uint64_t>(&timespec);

    const int ret = io_uring_enter(ring_fd_, 0, 1, IORING_ENTER_GETEVENTS | IORING_ENTER_EXT_ARG, &arg, sizeof(arg));
    if (ret < 0 && errno != ETIME && errno != EINTR) {
        UMD_THROW(error::RuntimeError, fmt::format("Waiting for io_uring completions failed: {}.", strerror(errno)));
    }
}

}  // namespace tt::umd
