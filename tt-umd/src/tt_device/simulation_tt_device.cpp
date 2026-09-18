// SPDX-FileCopyrightText: © 2025 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#include "tt-umd/tt_device/simulation_tt_device.hpp"

#include <cstdint>
#include <utility>

#include "noc_access.hpp"
#include "tt-umd/simulation/simulation_client.hpp"
#include "tt-umd/soc_descriptor.hpp"
#include "tt-umd/types/core_coordinates.hpp"
#include "tt-umd/utils/error.hpp"
#include "tt_device/protocol/simulation_protocol.hpp"
#include "tt_device_model/simulation_tt_device_model.hpp"
#include "utils.hpp"

namespace tt::umd {

SimulationTTDevice::ModelHandle::ModelHandle(std::unique_ptr<SimulationTTDeviceModel> simulation_model) :
    simulation_model(simulation_model.get()), model(std::move(simulation_model)) {}

// Serves this device from the shared simulation protocol, handing every backend-specific step to the device's hooks.
class SimulationTTDevice::BackendProtocol final : public SimulationProtocol {
public:
    BackendProtocol(SimulationTTDevice& device, const std::filesystem::path& simulator_directory) :
        SimulationProtocol(device.get_arch(), simulator_directory), device_(device) {}

    BackendProtocol(SimulationTTDevice& device, std::unique_ptr<SimulationClient> client) :
        SimulationProtocol(device.get_arch(), std::move(client)), device_(device) {}

    SimulationBackendType backend_type() const override { return device_.backend_type(); }

protected:
    std::unique_ptr<IoWindow> create_tlb_window(int tlb_index, size_t size, TlbMapping mapping) override {
        return device_.create_tlb_window(tlb_index, size, mapping);
    }

    void tile_read_bytes(tt_xy_pair core, uint64_t addr, void* mem_ptr, size_t size) override {
        device_.tile_read_bytes(core, addr, mem_ptr, size);
    }

    void tile_write_bytes(tt_xy_pair core, uint64_t addr, const void* mem_ptr, size_t size) override {
        device_.tile_write_bytes(core, addr, mem_ptr, size);
    }

    bool is_device_closed() override { return device_.is_device_closed(); }

    bool handle_special_read(void* mem_ptr, tt_xy_pair core, uint64_t addr, size_t size) override {
        return device_.handle_special_read(mem_ptr, core, addr, size);
    }

    bool handle_special_write(const void* mem_ptr, tt_xy_pair core, uint64_t addr, size_t size) override {
        return device_.handle_special_write(mem_ptr, core, addr, size);
    }

    uint64_t resolve_noc_address(tt_xy_pair core, uint64_t addr, size_t size) override {
        if (!device_.global_address_mode_) {
            return addr;
        }
        return att::resolve_translated(*device_.noc_address_resolver_, device_.get_soc_descriptor(), core, addr, size);
    }

    bool should_use_cached_tlb_window() override { return device_.should_use_cached_tlb_window(); }

    void after_read() override { device_.after_read(); }

private:
    // The device reaches the bring-up steps and the NOC path the protocol keeps for its backends.
    friend class SimulationTTDevice;

    SimulationTTDevice& device_;
};

SimulationTTDevice::SimulationTTDevice(ModelHandle model, const std::filesystem::path& simulator_directory) :
    TTDevice(std::move(model.model)),
    sysmem_manager_(model.simulation_model->get_system_memory_allocator()),
    simulation_model_(model.simulation_model) {
    install_backend(std::make_unique<BackendProtocol>(*this, simulator_directory));
}

SimulationTTDevice::SimulationTTDevice(ModelHandle model, std::unique_ptr<SimulationClient> client) :
    TTDevice(std::move(model.model)), simulation_model_(model.simulation_model) {
    install_backend(std::make_unique<BackendProtocol>(*this, std::move(client)));
}

void SimulationTTDevice::install_backend(std::unique_ptr<BackendProtocol> backend) {
    backend_ = backend.get();
    simulation_model_->set_device_protocol(std::move(backend));
}

SimulationTTDevice::SimulationTTDevice(std::unique_ptr<TTDeviceModel> model) : TTDevice(std::move(model)) {}

SimulationTTDevice::~SimulationTTDevice() = default;

void SimulationTTDevice::attach_client() { backend_->attach_client(); }

void SimulationTTDevice::detach_client() { backend_->detach_client(); }

void SimulationTTDevice::stop_serving() { backend_->stop_serving(); }

void SimulationTTDevice::init_tlb_allocator(uint64_t bar0_base, uint64_t bar4_base) {
    backend_->init_tlb_allocator(bar0_base, bar4_base);
}

void SimulationTTDevice::setup_cached_tlb_window() { backend_->setup_cached_tlb_window(); }

std::recursive_mutex& SimulationTTDevice::device_lock() { return backend_->get_device_lock(); }

const std::shared_ptr<SimulationTlbAllocator>& SimulationTTDevice::tlb_allocator() const {
    return backend_->tlb_allocator_;
}

void SimulationTTDevice::write_data(
    const void* mem_ptr, CoreCoord core, uint64_t addr, size_t size, NocId noc_id, IoOrdering ordering) {
    // This override replaces TTDevice::write_data wholesale, so the CCE reset-vector redirect
    // that lives there has to be repeated. Without it a vector write reaches the CCE's SRAM as
    // ordinary data and the harts keep booting from whatever the simulator's own bring-up left in
    // the SMC. The redirected write below targets the SMC core, which is not a DRAM core, so it
    // falls through here rather than recursing.
    if (apply_cce_reset_vector_write(mem_ptr, core, addr, size)) {
        return;
    }
    backend_->write_data(
        mem_ptr,
        get_soc_descriptor().translate_chip_coord_to_translated(core, get_selected_noc_id()),
        addr,
        size,
        get_selected_noc_id(),
        ordering);
}

void SimulationTTDevice::read_data(
    void* mem_ptr, CoreCoord core, uint64_t addr, size_t size, NocId noc_id, IoOrdering ordering) {
    backend_->read_data(
        mem_ptr,
        get_soc_descriptor().translate_chip_coord_to_translated(core, get_selected_noc_id()),
        addr,
        size,
        get_selected_noc_id(),
        ordering);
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
    backend_->noc_write_translated(core, addr, mem_ptr, size);
}

void SimulationTTDevice::noc_read_translated(tt_xy_pair core, uint64_t addr, void* mem_ptr, size_t size) {
    backend_->noc_read_translated(core, addr, mem_ptr, size);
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
