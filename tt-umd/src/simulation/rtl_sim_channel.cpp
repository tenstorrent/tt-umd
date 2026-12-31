// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#include "simulation/rtl_sim_channel.hpp"

#include <flatbuffers/buffer.h>
#include <flatbuffers/vector.h>
#include <fmt/format.h>
#include <nng/nng.h>

#include <cstring>
#include <exception>
#include <tt-logger/tt-logger.hpp>
#include <utility>
#include <vector>

#include "simulation_device_generated.h"
#include "tt-umd/utils/error.hpp"

namespace tt::umd {

namespace {

// As the communicator builds its messages: a size of 0 stands for the payload's size.
flatbuffers::FlatBufferBuilder create_message(
    DEVICE_COMMAND command, const std::vector<uint32_t> &data, uint64_t x, uint64_t addr, uint64_t size) {
    flatbuffers::FlatBufferBuilder builder;
    auto payload = builder.CreateVector(data);
    const tt_vcs_core core(x, 0);
    builder.Finish(CreateDeviceRequestResponse(
        builder,
        command,
        payload,
        &core,
        addr,
        static_cast<uint32_t>(size == 0 ? data.size() * sizeof(uint32_t) : size)));
    return builder;
}

}  // namespace

RtlSimChannel::CancellableRecv::CancellableRecv(SimulationHost &host) : host_(host) {
    const int rv = nng_aio_alloc(&aio_, nullptr, nullptr);
    UMD_ASSERT(rv == 0, error::RuntimeError, fmt::format("Failed to allocate NNG AIO: {}", nng_strerror(rv)));
}

RtlSimChannel::CancellableRecv::~CancellableRecv() {
    if (aio_ != nullptr) {
        nng_aio_stop(aio_);
        nng_aio_free(aio_);
    }
}

size_t RtlSimChannel::CancellableRecv::recv(void **data_ptr) {
    *data_ptr = nullptr;
    {
        // Serialize submission against cancel() so a cancellation arriving between the cancelled_
        // check and nng_recv_aio() cannot be missed.
        std::lock_guard<std::mutex> lock(state_mutex_);
        if (cancelled_) {
            return 0;
        }
        nng_aio_set_timeout(aio_, NNG_DURATION_INFINITE);
        nng_recv_aio(*host_.host_socket, aio_);
    }

    nng_aio_wait(aio_);

    const int rv = nng_aio_result(aio_);
    if (rv == NNG_ECANCELED) {
        log_debug(tt::LogEmulationDriver, "Receive canceled.");
        return 0;
    }
    if (rv != 0) {
        log_info(tt::LogEmulationDriver, "Failed to receive message from remote: {}", nng_strerror(rv));
        return 0;
    }

    nng_msg *msg = nng_aio_get_msg(aio_);
    nng_aio_set_msg(aio_, nullptr);
    if (msg == nullptr) {
        return 0;
    }

    const size_t data_size = nng_msg_len(msg);
    if (data_size == 0) {
        nng_msg_free(msg);
        return 0;
    }

    void *buf = nng_alloc(data_size);
    if (buf == nullptr) {
        log_error(tt::LogEmulationDriver, "Failed to allocate {} bytes for received message.", data_size);
        nng_msg_free(msg);
        return 0;
    }

    std::memcpy(buf, nng_msg_body(msg), data_size);
    nng_msg_free(msg);
    *data_ptr = buf;
    log_debug(tt::LogEmulationDriver, "Message received.");
    return data_size;
}

void RtlSimChannel::CancellableRecv::cancel() {
    std::lock_guard<std::mutex> lock(state_mutex_);
    cancelled_ = true;
    nng_aio_cancel(aio_);
}

void RtlSimChannel::CancellableRecv::reset() {
    std::lock_guard<std::mutex> lock(state_mutex_);
    cancelled_ = false;
}

RtlSimChannel::RtlSimChannel(SimulationHost &host) : host_(host), receiver_(host) {}

RtlSimChannel::~RtlSimChannel() {
    stop_receiving();
    std::lock_guard<std::mutex> lock(responses_mutex_);
    while (!responses_.empty()) {
        const auto msg = responses_.front();
        responses_.pop();
        if (msg.data != nullptr && msg.size > 0) {
            nng_free(msg.data, msg.size);
        }
    }
}

void RtlSimChannel::start() {
    std::lock_guard<std::mutex> lock(users_mutex_);
    UMD_ASSERT(!started_, error::RuntimeError, "RtlSimChannel::start() called twice.");
    started_ = true;
    if (users_ > 0) {
        start_receiving();
    }
}

void RtlSimChannel::attach() {
    std::lock_guard<std::mutex> lock(users_mutex_);
    if (users_++ == 0 && started_) {
        start_receiving();
    }
}

void RtlSimChannel::start_receiving() {
    log_info(tt::LogEmulationDriver, "Starting notification handler thread.");
    receiver_.reset();
    receiving_.store(true);
    receive_thread_ = std::thread(&RtlSimChannel::receive_loop, this);
}

void RtlSimChannel::detach(bool send_exit) {
    std::lock_guard<std::mutex> lock(users_mutex_);
    UMD_ASSERT(users_ > 0, error::RuntimeError, "RtlSimChannel::detach() without a matching attach().");
    if (--users_ > 0) {
        return;
    }
    log_info(tt::LogEmulationDriver, "Stopping notification handler thread.");
    stop_receiving();
    if (send_exit && started_) {
        log_info(tt::LogEmulationDriver, "Sending exit signal to remote...");
        send(create_message(DEVICE_COMMAND_EXIT, {0}, 0, 0, 0));
        sent_exit_.store(true);
    }
}

bool RtlSimChannel::sent_exit() const { return sent_exit_.load(); }

void RtlSimChannel::stop_receiving() {
    const bool was_receiving = receiving_.exchange(false);
    receiver_.cancel();
    if (was_receiving) {
        responses_cv_.notify_all();
    }
    if (receive_thread_.joinable()) {
        receive_thread_.join();
    }
}

void RtlSimChannel::send(const flatbuffers::FlatBufferBuilder &message) {
    std::lock_guard<std::mutex> lock(send_mutex_);
    host_.send_to_device(message.GetBufferPointer(), message.GetSize());
}

RtlSimCommunicator::ReceivedMessage RtlSimChannel::wait_for_response() {
    std::unique_lock<std::mutex> lock(responses_mutex_);
    responses_cv_.wait(lock, [this] { return !responses_.empty() || !receiving_.load(); });
    if (responses_.empty()) {
        return {nullptr, 0};
    }
    const auto msg = responses_.front();
    responses_.pop();
    return msg;
}

void RtlSimChannel::set_ram_callbacks(
    const RtlSimCommunicator *owner,
    RtlSimCommunicator::RamWriteCallback write_cb,
    RtlSimCommunicator::RamReadCallback read_cb) {
    std::lock_guard<std::mutex> lock(callbacks_mutex_);
    if (ram_callbacks_owner_ != nullptr) {
        log_warning(
            tt::LogEmulationDriver,
            "Host memory callbacks are already set on this socket; its host memory requests keep going to the first "
            "device that set them.");
        return;
    }
    ram_callbacks_owner_ = owner;
    ram_write_callback_ = std::move(write_cb);
    ram_read_callback_ = std::move(read_cb);
}

void RtlSimChannel::clear_ram_callbacks(const RtlSimCommunicator *owner) {
    // Under callbacks_mutex_, so a request being served finishes before its callbacks go.
    std::lock_guard<std::mutex> lock(callbacks_mutex_);
    if (ram_callbacks_owner_ != owner) {
        return;
    }
    ram_callbacks_owner_ = nullptr;
    ram_write_callback_ = nullptr;
    ram_read_callback_ = nullptr;
}

void RtlSimChannel::receive_loop() {
    log_info(tt::LogEmulationDriver, "Notification handler thread started.");

    while (receiving_.load()) {
        void *buf_ptr = nullptr;
        size_t buf_size = 0;

        try {
            buf_size = receiver_.recv(&buf_ptr);
            if (buf_size == 0 || buf_ptr == nullptr) {
                continue;
            }

            const auto cmd = GetDeviceRequestResponse(buf_ptr)->command();
            if (cmd == DEVICE_COMMAND_AXI_RAM_WRITE_NOTIFICATION) {
                handle_ram_write(buf_ptr);
                nng_free(buf_ptr, buf_size);
            } else if (cmd == DEVICE_COMMAND_AXI_RAM_READ_NOTIFICATION) {
                handle_ram_read(buf_ptr);
                nng_free(buf_ptr, buf_size);
            } else {
                // A response to the request in flight: queue it for the communicator waiting on it.
                log_debug(
                    tt::LogEmulationDriver,
                    "Notification thread received regular command: {}, queueing.",
                    static_cast<int>(cmd));
                {
                    std::lock_guard<std::mutex> lock(responses_mutex_);
                    responses_.push({buf_ptr, buf_size});
                }
                responses_cv_.notify_one();
            }
        } catch (const std::exception &e) {
            log_error(tt::LogEmulationDriver, "Error in notification handler thread: {}", e.what());
            if (buf_ptr != nullptr && buf_size > 0) {
                nng_free(buf_ptr, buf_size);
            }
        }
    }

    log_info(tt::LogEmulationDriver, "Notification handler thread stopped.");
}

void RtlSimChannel::handle_ram_write(const void *notification) {
    const auto *buf = GetDeviceRequestResponse(notification);
    const uint64_t address = buf->address();
    const uint32_t size = buf->size();

    log_debug(tt::LogEmulationDriver, "[AXI_RAM_WRITE] @ 0x{:016x} size={}.", address, size);

    std::lock_guard<std::mutex> lock(callbacks_mutex_);
    if (ram_write_callback_ && buf->data() && buf->data()->size() > 0) {
        const uint32_t payload_bytes = buf->data()->size() * sizeof(uint32_t);
        UMD_ASSERT(
            payload_bytes >= size,
            error::RuntimeError,
            fmt::format("RAM write notification payload {} is smaller than reported size {}.", payload_bytes, size));
        ram_write_callback_(address, buf->data()->data(), size);
    } else if (!ram_write_callback_) {
        log_warning(tt::LogEmulationDriver, "[AXI_RAM_WRITE] No callback registered, dropping write.");
    }
}

void RtlSimChannel::handle_ram_read(const void *notification) {
    const auto *buf = GetDeviceRequestResponse(notification);
    const uint64_t address = buf->address();
    const uint32_t size = buf->size();

    log_debug(tt::LogEmulationDriver, "[AXI_RAM_READ] @ 0x{:016x} size={}.", address, size);

    // Flatbuffer data field is [uint32], so round up byte size to uint32 count.
    std::vector<uint32_t> read_data((size + 3) / 4, 0);
    {
        std::lock_guard<std::mutex> lock(callbacks_mutex_);
        if (ram_read_callback_) {
            ram_read_callback_(address, read_data.data(), size);
        } else {
            log_warning(tt::LogEmulationDriver, "[AXI_RAM_READ] No callback registered, returning zeros.");
        }
    }

    // Echo back the core from the request so the simulator can route the response.
    send(create_message(DEVICE_COMMAND_AXI_RAM_READ_NOTIFICATION, read_data, buf->core()->x(), address, size));
}

}  // namespace tt::umd
