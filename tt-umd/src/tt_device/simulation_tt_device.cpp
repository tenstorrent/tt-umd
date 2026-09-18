// SPDX-FileCopyrightText: © 2025 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#include "tt-umd/tt_device/simulation_tt_device.hpp"

#include <fmt/format.h>

#include <cstdint>
#include <cstring>
#include <limits>
#include <tt-logger/tt-logger.hpp>

#include "arch/tlb_window_size.hpp"
#include "noc_access.hpp"
#include "pcie/io_window_reconfigure.hpp"
#include "pcie/simulation_tlb_allocator.hpp"
#include "simulation/simulation_server_socket.hpp"
#include "tt-umd/arch/architecture_implementation.hpp"
#include "tt-umd/simulation/simulation_client.hpp"
#include "tt-umd/simulation/simulation_device_identity.hpp"
#include "tt-umd/simulation/simulation_server_protocol.hpp"
#include "tt-umd/soc_descriptor.hpp"
#include "tt-umd/types/arch.hpp"
#include "tt-umd/types/core_coordinates.hpp"
#include "tt-umd/types/io_window_config.hpp"
#include "tt-umd/types/tlb.hpp"
#include "tt-umd/utils/error.hpp"
#include "tt_device/protocol/io_window_factory.hpp"
#include "tt_device_model/simulation_tt_device_model.hpp"
#include "utils.hpp"

namespace tt::umd {

// The constructor and destructor are defined out-of-line so that socket_
// (unique_ptr<SimulationServerSocket>) is constructed/destroyed where the type is complete; the
// public header only forward-declares SimulationServerSocket.
SimulationTTDevice::ModelHandle::ModelHandle(std::unique_ptr<SimulationTTDeviceModel> simulation_model) :
    simulation_model(simulation_model.get()), model(std::move(simulation_model)) {}

// Serves TTDevice::create_io_window for a simulated device. The model owns this factory and outlives the
// device's own members, so no window may be created during the device's teardown.
// TODO: serve windows from the simulation protocols, as PcieProtocol does on silicon, once the TLB allocator
// moves behind them; the model then holds a non-owning pointer and this back-reference goes away.
class SimulationTTDevice::TlbWindowFactory : public IoWindowFactory {
public:
    explicit TlbWindowFactory(SimulationTTDevice& device) : device_(device) {}

    std::unique_ptr<IoWindow> create_io_window(
        TargetIoWindowConfig target, HostIoWindowConfig host, IoOrdering ordering) override {
        const TlbMapping mapping = host.mapping == HostMemoryCaching::WC ? TlbMapping::WC : TlbMapping::UC;
        std::unique_ptr<IoWindow> window =
            device_.allocate_tlb_window(fit_tlb_window_size(device_.get_arch(), target.addr, host.size), mapping);
        window->configure(target, ordering);
        return window;
    }

private:
    SimulationTTDevice& device_;
};

SimulationTTDevice::SimulationTTDevice(ModelHandle model, const std::filesystem::path& simulator_directory) :
    TTDevice(std::move(model.model)),
    simulator_directory_(simulator_directory),
    sysmem_manager_(model.simulation_model->get_system_memory_allocator()),
    simulation_model_(model.simulation_model) {
    simulation_model_->set_io_window_factory(std::make_unique<TlbWindowFactory>(*this));
}

SimulationTTDevice::SimulationTTDevice(ModelHandle model, std::unique_ptr<SimulationClient> client) :
    TTDevice(std::move(model.model)), client_(std::move(client)), simulation_model_(model.simulation_model) {
    simulation_model_->set_io_window_factory(std::make_unique<TlbWindowFactory>(*this));
}

SimulationTTDevice::SimulationTTDevice(std::unique_ptr<TTDeviceModel> model) : TTDevice(std::move(model)) {}

SimulationTTDevice::~SimulationTTDevice() = default;

void SimulationTTDevice::attach_client() { client_->attach(); }

void SimulationTTDevice::detach_client() {
    if (client_) {
        client_->detach();
    }
}

void SimulationTTDevice::adopt_socket(
    std::unique_ptr<SimulationServerSocket> socket,
    std::string cluster_descriptor_yaml,
    std::function<void()> shutdown_handler) {
    socket_ = std::move(socket);
    served_cluster_descriptor_yaml_ = std::move(cluster_descriptor_yaml);
    // Begin serving remote clients now that the backend is up. The shutdown handler is captured into
    // the request handler here, before serving starts, so it is fixed for the socket's lifetime and
    // the serving threads read it without synchronization.
    socket_->serve([this, shutdown_handler = std::move(shutdown_handler)](const std::vector<uint8_t>& request_bytes) {
        return handle_request(request_bytes, shutdown_handler);
    });
}

std::vector<uint8_t> SimulationTTDevice::handle_request(
    const std::vector<uint8_t>& request_bytes, const std::function<void()>& shutdown_handler) {
    const SimulationServerRequest request = decode_request(request_bytes);

    // GetDeviceInfo returns a different wire message (SimulationServerDeviceInfo) than the
    // read/write skeleton below (SimulationServerResponse), so it is handled up front.
    if (request.command == SimulationServerCommand::GET_DEVICE_INFO) {
        try {
            return encode(describe_device(get_soc_descriptor(), backend_type(), simulator_directory_));
        } catch (const std::exception& e) {
            log_warning(tt::LogUMD, "Simulation host failed to serve device info: {}", e.what());
            SimulationServerDeviceInfo info;
            info.status = -1;
            return encode(info);
        }
    }

    // GetClusterDescriptor also returns its own wire message; serve the topology the host was handed
    // in adopt_socket(), rather than re-deriving one here, so every client sees the host's cluster.
    if (request.command == SimulationServerCommand::GET_CLUSTER_DESCRIPTOR) {
        SimulationServerClusterDescriptor cluster_descriptor;
        cluster_descriptor.status = 0;
        cluster_descriptor.yaml = served_cluster_descriptor_yaml_;
        return encode(cluster_descriptor);
    }

    // Shutdown: invoke the opt-in handler (a dedicated server passes one to adopt_socket() to signal
    // its main thread to exit and tear down; an embedded host passes none, making this a no-op) and
    // ack. The handler was fixed before serving started, so it is read here without locking; it must
    // only signal -- it must not tear down from this serving thread. The ack is sent before any
    // teardown, and this serving thread hits EOF and is joined during that teardown.
    if (request.command == SimulationServerCommand::SHUTDOWN) {
        if (shutdown_handler) {
            shutdown_handler();
        }
        return encode(SimulationServerResponse{});  // status 0
    }

    // The client already translated the coordinate (translation is stateless and client-side), so
    // pass it through verbatim as LITERAL -- the shared read/write skeleton must not translate
    // again. CoreCoord defaults to CoreType::UNSPECIFIED + CoordSystem::LITERAL.
    const CoreCoord core{request.x, request.y};

    SimulationServerResponse response;
    try {
        switch (request.command) {
            case SimulationServerCommand::READ:
                response.data.resize(request.size);
                read_data(response.data.data(), core, request.address, request.size);
                break;
            case SimulationServerCommand::WRITE:
                UMD_ASSERT(
                    request.data.size() >= request.size,
                    error::RuntimeError,
                    fmt::format(
                        "Write request payload ({} bytes) is smaller than its size field ({})",
                        request.data.size(),
                        request.size));
                write_data(request.data.data(), core, request.address, request.size);
                break;
            default:
                UMD_THROW(
                    error::RuntimeError,
                    fmt::format("Unknown simulation server command {}", static_cast<int>(request.command)));
        }
    } catch (const std::exception& e) {
        // A failed op surfaces to the client as a nonzero status rather than dropping the
        // connection, mirroring how a silicon access error is reported rather than fatal.
        log_warning(tt::LogUMD, "Simulation host failed to serve a client request: {}", e.what());
        response.status = -1;
        response.data.clear();
    }
    return encode(response);
}

void SimulationTTDevice::write_data(
    const void* mem_ptr,
    CoreCoord core,
    uint64_t addr,
    size_t size,
    NocId noc_id,
    [[maybe_unused]] IoOrdering ordering) {
    // This override replaces TTDevice::write_data wholesale, so the CCE reset-vector redirect
    // that lives there has to be repeated. Without it a vector write reaches the CCE's SRAM as
    // ordinary data and the harts keep booting from whatever the simulator's own bring-up left in
    // the SMC. The redirected write below targets the SMC core, which is not a DRAM core, so it
    // falls through here rather than recursing.
    if (apply_cce_reset_vector_write(mem_ptr, core, addr, size)) {
        return;
    }
    // Client and host are disjoint paths with nothing shared; dispatch on the named role rather
    // than a bare client_ null-check. Each helper takes device_lock itself (the client path always;
    // the host path after its is_device_closed() gate), so the lock is never dropped on either.
    if (client_mode()) {
        client_write(core, addr, mem_ptr, size);
    } else {
        host_write(core, addr, mem_ptr, size);
    }
}

void SimulationTTDevice::read_data(
    void* mem_ptr, CoreCoord core, uint64_t addr, size_t size, NocId noc_id, [[maybe_unused]] IoOrdering ordering) {
    if (client_mode()) {
        client_read(core, addr, mem_ptr, size);
    } else {
        host_read(core, addr, mem_ptr, size);
    }
}

// One access per register, as in register_access.hpp; this device reaches registers directly instead of through
// a DeviceProtocol. Temporary: goes away when simulation moves under the DeviceProtocol umbrella.
void SimulationTTDevice::read_ctrl(
    void* mem_ptr, CoreCoord core, uint64_t addr, size_t size, NocId noc_id, RegisterAccessWidth width) {
    validate_register_access_width(get_arch(), width);
    validate_register_access(addr, size, width);
    const size_t access_size = register_access_size(width);
    for (size_t offset = 0; offset < size; offset += access_size) {
        read_data(static_cast<uint8_t*>(mem_ptr) + offset, core, addr + offset, access_size, noc_id);
    }
}

void SimulationTTDevice::write_ctrl(
    const void* mem_ptr, CoreCoord core, uint64_t addr, size_t size, NocId noc_id, RegisterAccessWidth width) {
    validate_register_access_width(get_arch(), width);
    validate_register_access(addr, size, width);
    const size_t access_size = register_access_size(width);
    for (size_t offset = 0; offset < size; offset += access_size) {
        write_data(static_cast<const uint8_t*>(mem_ptr) + offset, core, addr + offset, access_size, noc_id);
    }
}

void SimulationTTDevice::noc_write_translated(tt_xy_pair core, uint64_t addr, const void* mem_ptr, size_t size) {
    if (is_device_closed()) {
        return;
    }
    std::lock_guard<std::recursive_mutex> lock(device_lock);
    if (handle_special_write(mem_ptr, core, addr, size)) {
        return;
    }
    if (global_address_mode_) {
        addr = att::resolve_translated(*noc_address_resolver_, get_soc_descriptor(), core, addr, size);
    }
    if (should_use_cached_tlb_window()) {
        write_block_reconfigure(*cached_tlb_window_, mem_ptr, core, addr, size, get_selected_noc_id());
    } else {
        tile_write_bytes(core, addr, mem_ptr, size);
    }
}

void SimulationTTDevice::noc_read_translated(tt_xy_pair core, uint64_t addr, void* mem_ptr, size_t size) {
    if (is_device_closed()) {
        return;
    }
    std::lock_guard<std::recursive_mutex> lock(device_lock);
    if (handle_special_read(mem_ptr, core, addr, size)) {
        return;
    }
    if (global_address_mode_) {
        addr = att::resolve_translated(*noc_address_resolver_, get_soc_descriptor(), core, addr, size);
    }
    if (should_use_cached_tlb_window()) {
        read_block_reconfigure(*cached_tlb_window_, mem_ptr, core, addr, size, get_selected_noc_id());
    } else {
        tile_read_bytes(core, addr, mem_ptr, size);
    }
    after_read();
}

void SimulationTTDevice::host_write(CoreCoord core, uint64_t addr, const void* mem_ptr, size_t size) {
    noc_write_translated(
        get_soc_descriptor().translate_chip_coord_to_translated(core, get_selected_noc_id()), addr, mem_ptr, size);
}

void SimulationTTDevice::host_read(CoreCoord core, uint64_t addr, void* mem_ptr, size_t size) {
    noc_read_translated(
        get_soc_descriptor().translate_chip_coord_to_translated(core, get_selected_noc_id()), addr, mem_ptr, size);
}

void SimulationTTDevice::client_write(CoreCoord core, uint64_t addr, const void* mem_ptr, size_t size) {
    // Serialized against the host's own access and other clients sharing the one socket.
    std::lock_guard<std::recursive_mutex> lock(device_lock);
    // Translation is client-side and stateless (same SoC descriptor the host used); the host
    // receives an already-translated coordinate and passes it through verbatim.
    // The wire protocol carries size as uint32; reject a transfer that would truncate rather than
    // silently corrupt it. (Device transfers are far below this bound in practice.)
    UMD_ASSERT(
        size <= std::numeric_limits<uint32_t>::max(),
        error::RuntimeError,
        fmt::format("Remote write size {} exceeds the protocol maximum of {} bytes", size, UINT32_MAX));
    const xy_pair translated_core =
        get_soc_descriptor().translate_chip_coord_to_translated(core, get_selected_noc_id());
    SimulationServerRequest request;
    request.command = SimulationServerCommand::WRITE;
    request.x = static_cast<uint32_t>(translated_core.x);
    request.y = static_cast<uint32_t>(translated_core.y);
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

void SimulationTTDevice::client_read(CoreCoord core, uint64_t addr, void* mem_ptr, size_t size) {
    // Serialized against the host's own access and other clients sharing the one socket.
    std::lock_guard<std::recursive_mutex> lock(device_lock);
    // The wire protocol carries size as uint32; reject a read that would truncate it.
    UMD_ASSERT(
        size <= std::numeric_limits<uint32_t>::max(),
        error::RuntimeError,
        fmt::format("Remote read size {} exceeds the protocol maximum of {} bytes", size, UINT32_MAX));
    const xy_pair translated_core =
        get_soc_descriptor().translate_chip_coord_to_translated(core, get_selected_noc_id());
    SimulationServerRequest request;
    request.command = SimulationServerCommand::READ;
    request.x = static_cast<uint32_t>(translated_core.x);
    request.y = static_cast<uint32_t>(translated_core.y);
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

void SimulationTTDevice::init_tlb_allocator(uint64_t bar0_base, uint64_t bar4_base) {
    tlb_allocator_ = std::make_shared<SimulationTlbAllocator>(bar0_base, get_arch(), bar4_base);
}

void SimulationTTDevice::setup_cached_tlb_window() {
    // Quasar has no real TLBs; the communicator handles all I/O underneath. The 4GB size for Quasar is
    // a dummy value -- it just needs to be large enough so that the window bounds check doesn't reject any
    // valid access (size 0 would cause division by zero in the TLB handle configure).
    static constexpr size_t SIZE_2MB = 2 * 1024 * 1024;
    static constexpr size_t SIZE_16MB = 16 * 1024 * 1024;
    static constexpr size_t SIZE_4GB = 4ULL * 1024 * 1024 * 1024;
    switch (get_arch()) {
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
                tt::arch_to_str(get_arch()));
            break;
    }
}

std::unique_ptr<IoWindow> SimulationTTDevice::allocate_tlb_window(size_t size, TlbMapping mapping) {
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
    size_t actual_size = (get_arch() == tt::ARCH::QUASAR) ? size : tlb_allocator_->get_tlb_size_from_index(tlb_index);
    return create_tlb_window(tlb_index, actual_size, mapping);
}

void SimulationTTDevice::write_to_core_range(
    const void* src, size_t size, CoreCoord core_start, CoreCoord core_end, uint64_t addr, NocId noc_id) {
    multicast_write_via_unicast(src, size, core_start, core_end, addr, noc_id);
}

void SimulationTTDevice::write_to_core_range(const void* src, size_t size, uint64_t addr, NocId noc_id) {
    auto [start, end] =
        get_soc_descriptor().get_bounding_rectangle(is_selected_noc1() ? CoordSystem::NOC1 : CoordSystem::NOC0);
    write_to_core_range(src, size, start, end, addr, noc_id);
}

void SimulationTTDevice::dma_write_to_core_range(
    const void* src, uint64_t dst_addr, size_t size, CoreCoord core_start, CoreCoord core_end, NocId noc_id) {
    UMD_THROW(error::RuntimeError, "DMA write to core range is not supported for simulation devices.");
}

}  // namespace tt::umd
