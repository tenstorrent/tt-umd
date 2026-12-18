// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#include "tt_device/protocol/simulation_protocol.hpp"

#include <fmt/format.h>
#include <unistd.h>

#include <cstdint>
#include <cstring>
#include <limits>
#include <tt-logger/tt-logger.hpp>
#include <utility>

#include "arch/tlb_window_size.hpp"
#include "noc_access.hpp"
#include "pcie/io_window_reconfigure.hpp"
#include "pcie/simulation_tlb_allocator.hpp"
#include "register_access.hpp"
#include "simulation/simulation_client.hpp"
#include "tt-umd/types/core_coordinates.hpp"
#include "tt-umd/types/noc_id.hpp"
#include "tt-umd/utils/error.hpp"

namespace tt::umd {

namespace {

// A client request carries no NOC and the host serves it on NOC0, so a NOC1 access would reach the mirrored core.
void require_client_access_on_noc0() {
    UMD_ASSERT(
        get_selected_noc_id() == NocId::NOC0,
        error::RuntimeError,
        "A simulation client can access the device over NOC0 only.");
}

}  // namespace

SimulationProtocol::SimulationProtocol(tt::ARCH arch, std::filesystem::path simulator_directory) :
    arch_(arch), simulator_directory_(std::move(simulator_directory)) {}

SimulationProtocol::SimulationProtocol(
    tt::ARCH arch, std::filesystem::path simulator_directory, std::unique_ptr<SimulationClient> client) :
    arch_(arch), simulator_directory_(std::move(simulator_directory)), client_(std::move(client)) {}

// Out-of-line: client_ holds a type the header only forward-declares.
SimulationProtocol::~SimulationProtocol() = default;

std::filesystem::path SimulationProtocol::socket_path() const {
    return client_mode() ? client_->socket_path() : std::filesystem::path{};
}

void SimulationProtocol::attach_client() { client_->attach(); }

void SimulationProtocol::detach_client() {
    if (client_) {
        client_->detach();
    }
}

void SimulationProtocol::read_data(
    void* dst, tt_xy_pair core, uint64_t addr, size_t size, NocId noc_id, [[maybe_unused]] IoOrdering ordering) {
    NocIdSwitcher noc_switcher(noc_id);
    // Client and host are disjoint paths with nothing shared; dispatch on the named role rather
    // than a bare client_ null-check. Each path takes device_lock_ itself (the client path always;
    // the host path after its is_device_closed() gate), so the lock is never dropped on either.
    if (client_mode()) {
        client_read(core, addr, dst, size);
    } else {
        noc_read_translated(core, addr, dst, size);
    }
}

void SimulationProtocol::write_data(
    const void* src, tt_xy_pair core, uint64_t addr, size_t size, NocId noc_id, [[maybe_unused]] IoOrdering ordering) {
    NocIdSwitcher noc_switcher(noc_id);
    if (client_mode()) {
        client_write(core, addr, src, size);
    } else {
        noc_write_translated(core, addr, src, size);
    }
}

void SimulationProtocol::read_ctrl(
    void* dst, tt_xy_pair core, uint64_t addr, size_t size, NocId noc_id, RegisterAccessWidth width) {
    read_registers_individually(*this, dst, core, addr, size, noc_id, width);
}

void SimulationProtocol::write_ctrl(
    const void* src, tt_xy_pair core, uint64_t addr, size_t size, NocId noc_id, RegisterAccessWidth width) {
    write_registers_individually(*this, src, core, addr, size, noc_id, width);
}

bool SimulationProtocol::write_to_core_range(
    const void* /*src*/,
    tt_xy_pair /*core_start*/,
    tt_xy_pair /*core_end*/,
    uint64_t /*addr*/,
    size_t /*size*/,
    NocId /*noc_id*/) {
    return false;
}

int SimulationProtocol::get_mmio_id() { return mmio_id_; }

void SimulationProtocol::resolve_mmio_id(int chip_id) { mmio_id_ = process_local_mmio_id(chip_id); }

/* static */ int SimulationProtocol::process_local_mmio_id(int chip_id) {
    UMD_ASSERT(
        chip_id >= 0 && chip_id < 32,
        error::RuntimeError,
        fmt::format("A simulated chip id has to fit the 5 bits it takes in a communication id; got {}.", chip_id));
    return (static_cast<int>(getpid()) << 5) | chip_id;
}

bool SimulationProtocol::uses_cached_tlb_window() {
    return cached_tlb_window_ != nullptr && should_use_cached_tlb_window();
}

void SimulationProtocol::noc_write_translated(tt_xy_pair core, uint64_t addr, const void* mem_ptr, size_t size) {
    if (is_device_closed()) {
        return;
    }
    std::lock_guard<std::recursive_mutex> lock(device_lock_);
    if (handle_special_write(mem_ptr, core, addr, size)) {
        return;
    }
    addr = resolve_noc_address(core, addr, size);
    if (uses_cached_tlb_window()) {
        write_block_reconfigure(*cached_tlb_window_, mem_ptr, core, addr, size, get_selected_noc_id());
    } else {
        tile_write_bytes(core, addr, mem_ptr, size);
    }
}

void SimulationProtocol::noc_read_translated(tt_xy_pair core, uint64_t addr, void* mem_ptr, size_t size) {
    if (is_device_closed()) {
        return;
    }
    std::lock_guard<std::recursive_mutex> lock(device_lock_);
    if (handle_special_read(mem_ptr, core, addr, size)) {
        return;
    }
    addr = resolve_noc_address(core, addr, size);
    if (uses_cached_tlb_window()) {
        read_block_reconfigure(*cached_tlb_window_, mem_ptr, core, addr, size, get_selected_noc_id());
    } else {
        tile_read_bytes(core, addr, mem_ptr, size);
    }
    after_read();
}

void SimulationProtocol::client_write(tt_xy_pair core, uint64_t addr, const void* mem_ptr, size_t size) {
    require_client_access_on_noc0();
    // Serialized against the host's own access and other clients sharing the one socket.
    std::lock_guard<std::recursive_mutex> lock(device_lock_);
    // The wire protocol carries size as uint32; reject a transfer that would truncate rather than
    // silently corrupt it. (Device transfers are far below this bound in practice.)
    UMD_ASSERT(
        size <= std::numeric_limits<uint32_t>::max(),
        error::RuntimeError,
        fmt::format("Remote write size {} exceeds the protocol maximum of {} bytes", size, UINT32_MAX));
    SimulationServerRequest request;
    request.command = SimulationServerCommand::WRITE;
    request.x = static_cast<uint32_t>(core.x);
    request.y = static_cast<uint32_t>(core.y);
    request.address = addr;
    request.size = static_cast<uint32_t>(size);
    const auto* bytes = static_cast<const uint8_t*>(mem_ptr);
    request.data.assign(bytes, bytes + size);

    const SimulationServerResponse response = decode_response(client_->transact(encode(request)));
    UMD_ASSERT(
        response.status == 0,
        error::RuntimeError,
        fmt::format("Remote simulation host failed the write (status {})", response.status));
}

void SimulationProtocol::client_read(tt_xy_pair core, uint64_t addr, void* mem_ptr, size_t size) {
    require_client_access_on_noc0();
    // Serialized against the host's own access and other clients sharing the one socket.
    std::lock_guard<std::recursive_mutex> lock(device_lock_);
    // The wire protocol carries size as uint32; reject a read that would truncate it.
    UMD_ASSERT(
        size <= std::numeric_limits<uint32_t>::max(),
        error::RuntimeError,
        fmt::format("Remote read size {} exceeds the protocol maximum of {} bytes", size, UINT32_MAX));
    SimulationServerRequest request;
    request.command = SimulationServerCommand::READ;
    request.x = static_cast<uint32_t>(core.x);
    request.y = static_cast<uint32_t>(core.y);
    request.address = addr;
    request.size = static_cast<uint32_t>(size);

    const SimulationServerResponse response = decode_response(client_->transact(encode(request)));
    UMD_ASSERT(
        response.status == 0,
        error::RuntimeError,
        fmt::format("Remote simulation host failed the read (status {})", response.status));
    UMD_ASSERT(
        response.data.size() == size,
        error::RuntimeError,
        fmt::format("Remote read returned {} bytes, expected {}", response.data.size(), size));
    if (size > 0) {
        std::memcpy(mem_ptr, response.data.data(), size);
    }
}

std::unique_ptr<IoWindow> SimulationProtocol::create_io_window(
    TargetIoWindowConfig target, HostIoWindowConfig host, IoOrdering ordering) {
    const TlbMapping mapping = host.mapping == HostMemoryCaching::WC ? TlbMapping::WC : TlbMapping::UC;
    std::unique_ptr<IoWindow> window = allocate_tlb_window(fit_tlb_window_size(arch_, target.addr, host.size), mapping);
    window->configure(target, ordering);
    return window;
}

void SimulationProtocol::init_tlb_allocator(uint64_t bar0_base, uint64_t bar4_base) {
    tlb_allocator_ = std::make_shared<SimulationTlbAllocator>(bar0_base, arch_, bar4_base);
}

void SimulationProtocol::setup_cached_tlb_window() {
    // Quasar has no real TLBs; the communicator handles all I/O underneath. The 4GB size for Quasar is
    // a dummy value -- it just needs to be large enough so that the window bounds check doesn't reject any
    // valid access (size 0 would cause division by zero in the TLB handle configure).
    static constexpr size_t SIZE_2MB = 2 * 1024 * 1024;
    static constexpr size_t SIZE_16MB = 16 * 1024 * 1024;
    static constexpr size_t SIZE_4GB = 4ULL * 1024 * 1024 * 1024;
    switch (arch_) {
        case tt::ARCH::BLACKHOLE:
            cached_tlb_window_ = allocate_tlb_window(SIZE_2MB, TlbMapping::WC);
            break;
        case tt::ARCH::WORMHOLE_B0:
            cached_tlb_window_ = allocate_tlb_window(SIZE_16MB, TlbMapping::WC);
            break;
        case tt::ARCH::QUASAR:
            cached_tlb_window_ = allocate_tlb_window(SIZE_4GB, TlbMapping::WC);
            break;
        default:
            log_debug(
                LogUMD,
                "Architecture {} does not support TLB allocation, leaving cached_tlb_window_ null.",
                tt::arch_to_str(arch_));
            break;
    }
}

std::unique_ptr<IoWindow> SimulationProtocol::allocate_tlb_window(size_t size, TlbMapping mapping) {
    // tlb_allocator_ is only built by init_tlb_allocator(), which the client-mode path never calls
    // (it runs no local backend). Fail loudly instead of dereferencing a null allocator.
    UMD_ASSERT(
        tlb_allocator_ != nullptr,
        error::RuntimeError,
        "TLB allocator is not initialized; I/O windows are unavailable (e.g. in client mode).");
    int tlb_index = tlb_allocator_->allocate_tlb_index(size);
    if (tlb_index == -1) {
        UMD_THROW(error::RuntimeError, "No available TLB of requested size.");
    }
    // QUASAR bypasses the bitmap allocator (pools are empty by design); pass the requested size
    // through, since get_tlb_size_from_index has no pool to look up for the bypass index.
    size_t actual_size = (arch_ == tt::ARCH::QUASAR) ? size : tlb_allocator_->get_tlb_size_from_index(tlb_index);
    return create_tlb_window(tlb_index, actual_size, mapping);
}

}  // namespace tt::umd
