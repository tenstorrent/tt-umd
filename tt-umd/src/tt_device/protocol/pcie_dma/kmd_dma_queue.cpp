// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#include "tt_device/protocol/pcie_dma/kmd_dma_queue.hpp"

#include <fmt/format.h>
#include <linux/io_uring.h>
#include <linux/time_types.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <exception>
#include <list>
#include <optional>
#include <tt-logger/tt-logger.hpp>
#include <utility>
#include <vector>

#include "tt-kmd-lib/tt_kmd_lib.h"
#include "tt-umd/tt_device/dma_queue.hpp"
#include "tt-umd/utils/error.hpp"

namespace tt::umd {

namespace {

// Submission ring size, and so the most requests kept in flight. The completion ring is twice as large, so it
// cannot overflow. Well under the driver's own limit of queued requests per device.
constexpr unsigned RING_ENTRIES = 64;

constexpr std::chrono::hours MAX_WAIT{24 * 365};

// Older kernel headers know neither the opcode nor where the command sits in the SQE: cmd_op is the low half of
// `off`, and the payload starts at byte 48.
constexpr uint8_t OP_URING_CMD = 46;
constexpr size_t SQE_CMD_OFFSET = 48;
static_assert(sizeof(io_uring_sqe) == 64);
static_assert(SQE_CMD_OFFSET + sizeof(tt_dma_write_cmd_t) <= sizeof(io_uring_sqe));

int io_uring_enter(int ring_fd, unsigned to_submit, unsigned min_complete, unsigned flags, void* arg, size_t arg_size) {
    return static_cast<int>(syscall(__NR_io_uring_enter, ring_fd, to_submit, min_complete, flags, arg, arg_size));
}

template <typename T>
T* ring_ptr(void* ring, uint32_t offset) {
    return reinterpret_cast<T*>(static_cast<uint8_t*>(ring) + offset);
}

}  // namespace

KmdDmaQueue::KmdDmaQueue(tt_device_t* device, DmaCoreResolver resolve_core) : resolve_core_(std::move(resolve_core)) {
    if (tt_device_get_fd(device, &device_fd_) != 0) {
        UMD_THROW(error::RuntimeError, "DMA queue needs an open device.");
    }
    setup_ring();
    try {
        check_dma_support();
    } catch (...) {
        teardown_ring();
        throw;
    }
}

KmdDmaQueue::~KmdDmaQueue() {
    // The driver still reads the descriptors of requests in flight. It times out a stuck one, so this ends.
    try {
        flush();
        while (requests_in_flight_ > 0) {
            wait_for_completion(std::nullopt);
            reap();
        }
    } catch (const std::exception& e) {
        log_warning(LogUMD, "DMA queue destroyed with requests in flight: {}", e.what());
        // Leaked on purpose: the driver may still read their descriptors.
        new std::list<Batch>(std::move(batches_));
    }
    teardown_ring();
}

void KmdDmaQueue::setup_ring() {
    io_uring_params params{};
    ring_fd_ = static_cast<int>(syscall(__NR_io_uring_setup, RING_ENTRIES, &params));
    if (ring_fd_ < 0) {
        UMD_THROW(error::RuntimeError, fmt::format("io_uring_setup failed: {}.", strerror(errno)));
    }

    // Both features are in every kernel the driver's DMA command runs on.
    const uint32_t needed_features = IORING_FEAT_SINGLE_MMAP | IORING_FEAT_EXT_ARG;
    if ((params.features & needed_features) != needed_features) {
        teardown_ring();
        UMD_THROW(error::RuntimeError, "The kernel's io_uring is too old for the DMA queue.");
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
        teardown_ring();
        UMD_THROW(error::RuntimeError, "Mapping the io_uring rings failed.");
    }

    sq_tail_ = ring_ptr<unsigned>(ring_map_, params.sq_off.tail);
    sq_array_ = ring_ptr<unsigned>(ring_map_, params.sq_off.array);
    sq_mask_ = *ring_ptr<unsigned>(ring_map_, params.sq_off.ring_mask);
    cq_head_ = ring_ptr<unsigned>(ring_map_, params.cq_off.head);
    cq_tail_ = ring_ptr<unsigned>(ring_map_, params.cq_off.tail);
    cq_mask_ = *ring_ptr<unsigned>(ring_map_, params.cq_off.ring_mask);
    cqes_ = ring_ptr<void>(ring_map_, params.cq_off.cqes);
}

void KmdDmaQueue::teardown_ring() {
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

void KmdDmaQueue::check_dma_support() {
    // A command without descriptors fails either way. This relies on the driver checking that it can run DMA before
    // it validates the payload, so that EOPNOTSUPP means no DMA and anything else means DMA is there.
    write_sqe(tt_dma_write_cmd_t{}, 0);
    flush();
    const unsigned head = *cq_head_;
    while (__atomic_load_n(cq_tail_, __ATOMIC_ACQUIRE) == head) {
        wait_for_completion(std::nullopt);
    }
    const int result = static_cast<io_uring_cqe*>(cqes_)[head & cq_mask_].res;
    __atomic_store_n(cq_head_, head + 1, __ATOMIC_RELEASE);
    if (result == -EOPNOTSUPP || result == -ENODEV) {
        UMD_THROW(error::RuntimeError, fmt::format("The device or driver can't run DMA: {}.", strerror(-result)));
    }
}

void KmdDmaQueue::submit(const std::vector<DmaWrite>& writes, uint64_t tag) {
    if (writes.empty()) {
        UMD_THROW(error::RuntimeError, "A DMA batch must have at least one write.");
    }

    Batch batch;
    batch.tag = tag;
    batch.descs = build_descs(writes);
    const std::vector<uint32_t> request_sizes = split_into_requests(batch.descs);
    // Counted up front, so that reaping while the batch is still being queued doesn't end it early.
    batch.requests_in_flight = request_sizes.size();
    batches_.push_back(std::move(batch));

    const tt_dma_write_desc_t* descs = batches_.back().descs.data();
    for (uint32_t count : request_sizes) {
        queue_request(&batches_.back(), descs, count);
        descs += count;
    }
    flush();
}

std::vector<DmaCompletion> KmdDmaQueue::wait(std::chrono::milliseconds timeout) {
    // Capped, so that a timeout meaning "forever" doesn't overflow the clock.
    const auto deadline = std::chrono::steady_clock::now() + std::min<std::chrono::milliseconds>(timeout, MAX_WAIT);
    reap();
    // One completion may not end a batch, so keep waiting until one does.
    while (completed_.empty() && requests_in_flight_ > 0 && std::chrono::steady_clock::now() < deadline) {
        wait_for_completion(deadline);
        reap();
    }
    return std::exchange(completed_, {});
}

std::vector<tt_dma_write_desc_t> KmdDmaQueue::build_descs(const std::vector<DmaWrite>& writes) const {
    std::vector<tt_dma_write_desc_t> descs;
    descs.reserve(writes.size());
    for (const DmaWrite& write : writes) {
        if (write.size == 0 || write.size % 4 != 0 || write.dst_addr % 4 != 0) {
            UMD_THROW(
                error::RuntimeError,
                fmt::format(
                    "DMA write of {} bytes to {:#x}: size and address must be multiples of 4.",
                    write.size,
                    write.dst_addr));
        }
        const tt_xy_pair core = resolve_core_(write.core, write.noc);

        // The driver takes no copy that crosses a window boundary.
        for (uint64_t done = 0; done < write.size;) {
            const uint64_t addr = write.dst_addr + done;
            const uint64_t window_left = TT_DMA_WINDOW_SIZE - addr % TT_DMA_WINDOW_SIZE;
            const uint64_t size = std::min(write.size - done, window_left);

            tt_dma_write_desc_t desc{};
            desc.src = write.src_iova + done;
            desc.addr = addr;
            desc.size = static_cast<uint32_t>(size);
            desc.x = static_cast<uint16_t>(core.x);
            desc.y = static_cast<uint16_t>(core.y);
            desc.noc = static_cast<uint8_t>(write.noc);
            descs.push_back(desc);
            done += size;
        }
    }
    return descs;
}

std::vector<uint32_t> KmdDmaQueue::split_into_requests(const std::vector<tt_dma_write_desc_t>& descs) const {
    struct Region {
        uint64_t base;
        uint16_t x;
        uint16_t y;
        uint8_t noc;
    };

    std::array<Region, TT_DMA_WINDOWS> regions;
    uint32_t region_count = 0;
    uint32_t desc_count = 0;

    std::vector<uint32_t> request_sizes;
    for (const tt_dma_write_desc_t& desc : descs) {
        const uint64_t base = desc.addr - desc.addr % TT_DMA_WINDOW_SIZE;
        const auto regions_end = regions.begin() + region_count;
        const bool new_region = std::none_of(regions.begin(), regions_end, [&](const Region& region) {
            return region.base == base && region.x == desc.x && region.y == desc.y && region.noc == desc.noc;
        });

        if (desc_count == TT_DMA_MAX_DESCS || (new_region && region_count == TT_DMA_WINDOWS)) {
            request_sizes.push_back(desc_count);
            desc_count = 0;
            region_count = 0;
        }
        if (new_region || region_count == 0) {
            regions[region_count++] = {base, desc.x, desc.y, desc.noc};
        }
        desc_count++;
    }
    request_sizes.push_back(desc_count);
    return request_sizes;
}

void KmdDmaQueue::queue_request(Batch* batch, const tt_dma_write_desc_t* descs, uint32_t count) {
    if (requests_in_flight_ == RING_ENTRIES) {
        flush();
    }
    while (requests_in_flight_ == RING_ENTRIES) {
        wait_for_completion(std::nullopt);
        reap();
    }

    tt_dma_write_cmd_t cmd{};
    cmd.descs = reinterpret_cast<uint64_t>(descs);
    cmd.count = count;
    write_sqe(cmd, reinterpret_cast<uint64_t>(batch));
    requests_in_flight_++;
}

void KmdDmaQueue::write_sqe(const tt_dma_write_cmd_t& cmd, uint64_t user_data) {
    const unsigned tail = *sq_tail_;
    const unsigned index = tail & sq_mask_;
    auto* sqe = static_cast<io_uring_sqe*>(sqes_map_) + index;
    memset(sqe, 0, sizeof(*sqe));
    sqe->opcode = OP_URING_CMD;
    sqe->fd = device_fd_;
    sqe->off = TT_DMA_WRITE_URING_CMD_OP;
    sqe->user_data = user_data;
    memcpy(reinterpret_cast<uint8_t*>(sqe) + SQE_CMD_OFFSET, &cmd, sizeof(cmd));

    sq_array_[index] = index;
    // The kernel reads the tail from another context.
    __atomic_store_n(sq_tail_, tail + 1, __ATOMIC_RELEASE);
    requests_unsubmitted_++;
}

void KmdDmaQueue::flush() {
    while (requests_unsubmitted_ > 0) {
        const int submitted = io_uring_enter(ring_fd_, requests_unsubmitted_, 0, 0, nullptr, 0);
        if (submitted >= 0) {
            requests_unsubmitted_ -= submitted;
        } else if (errno != EINTR && errno != EAGAIN) {
            UMD_THROW(error::RuntimeError, fmt::format("Submitting DMA requests failed: {}.", strerror(errno)));
        }
    }
}

void KmdDmaQueue::reap() {
    unsigned head = *cq_head_;
    const unsigned tail = __atomic_load_n(cq_tail_, __ATOMIC_ACQUIRE);
    for (; head != tail; head++) {
        const io_uring_cqe& cqe = static_cast<io_uring_cqe*>(cqes_)[head & cq_mask_];
        auto* batch = reinterpret_cast<Batch*>(cqe.user_data);
        if (cqe.res < 0 && batch->error == 0) {
            batch->error = -cqe.res;
        }
        requests_in_flight_--;
        if (--batch->requests_in_flight == 0) {
            completed_.push_back({batch->tag, batch->error});
            batches_.remove_if([batch](const Batch& other) { return &other == batch; });
        }
    }
    __atomic_store_n(cq_head_, head, __ATOMIC_RELEASE);
}

void KmdDmaQueue::wait_for_completion(std::optional<std::chrono::steady_clock::time_point> deadline) {
    __kernel_timespec timespec{};
    io_uring_getevents_arg arg{};
    if (deadline) {
        const auto left = std::max(*deadline - std::chrono::steady_clock::now(), std::chrono::nanoseconds(0));
        const auto seconds = std::chrono::duration_cast<std::chrono::seconds>(left);
        timespec.tv_sec = seconds.count();
        timespec.tv_nsec = std::chrono::duration_cast<std::chrono::nanoseconds>(left - seconds).count();
        arg.ts = reinterpret_cast<uint64_t>(&timespec);
    }

    const int ret = io_uring_enter(ring_fd_, 0, 1, IORING_ENTER_GETEVENTS | IORING_ENTER_EXT_ARG, &arg, sizeof(arg));
    if (ret < 0 && errno != ETIME && errno != EINTR) {
        UMD_THROW(error::RuntimeError, fmt::format("Waiting for DMA requests failed: {}.", strerror(errno)));
    }
}

}  // namespace tt::umd
