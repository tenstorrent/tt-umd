// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#include "io_window/sw_emule_io_window.hpp"

#include <cstddef>
#include <cstdint>
#include <stdexcept>

#include "tt-umd/utils/error.hpp"
#include "tt_device/sw_emule_device_memory.hpp"

namespace tt::umd {

namespace {
// What a request of 0 gets. Any span works with nothing mapped behind it; a TLB window's common 2 MiB keeps chunked
// transfers, which step by get_size(), moving.
constexpr size_t SW_EMULE_DEFAULT_WINDOW_SIZE = size_t{1} << 21;
}  // namespace

SWEmuleIoWindow::SWEmuleIoWindow(
    SWEmuleDeviceMemory& memory,
    const TargetIoWindowConfig& target,
    const HostIoWindowConfig& host,
    IoOrdering ordering) :
    memory_(memory), host_(host) {
    if (host_.size == 0) {
        host_.size = SW_EMULE_DEFAULT_WINDOW_SIZE;
    }
    configure(target, ordering);
}

void SWEmuleIoWindow::configure(const TargetIoWindowConfig& config, IoOrdering ordering) {
    UMD_ASSERT(
        !config.core_end.has_value(), error::RuntimeError, "SWEmuleIoWindow: multicast windows are not supported");
    target_ = config;
    ordering_ = ordering;
    // The target names its core on the NOC the window routes over.
    noc_ = config.noc.value_or(get_selected_noc_id());
}

void SWEmuleIoWindow::validate(uint64_t offset, size_t size) const {
    // Written so that a huge offset or size cannot wrap past the check.
    if (offset > host_.size || size > host_.size - offset) {
        throw std::out_of_range("Out of bounds access");
    }
}

void SWEmuleIoWindow::write(uint64_t offset, const void* data, size_t size) {
    validate(offset, size);
    memory_.write(target_.core_start, noc_, target_.addr + offset, data, size);
}

void SWEmuleIoWindow::read(uint64_t offset, void* data, size_t size) {
    validate(offset, size);
    memory_.read(target_.core_start, noc_, target_.addr + offset, data, size);
}

}  // namespace tt::umd
