// SPDX-FileCopyrightText: © 2025 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include "tt-umd/coordinates/att/att_resolver.hpp"
#include "tt-umd/io_window/io_window.hpp"
#include "tt-umd/simulation/simulation_server_protocol.hpp"
#include "tt-umd/system_memory/host_mem_channels.hpp"
#include "tt-umd/system_memory/system_memory_allocator.hpp"
#include "tt-umd/system_memory/system_memory_buffer.hpp"
#include "tt-umd/tt_device/tt_device.hpp"
#include "tt-umd/types/arch.hpp"
#include "tt-umd/types/cluster_types.hpp"
#include "tt-umd/types/core_coordinates.hpp"
#include "tt-umd/types/tlb.hpp"
#include "tt-umd/types/xy_pair.hpp"

namespace tt::umd {

class SimulationTlbAllocator;
class SimulationClient;
class SimulationTTDeviceModel;

// Common base class for the RTL simulation TTDevice. It translates coordinates, keeps the backend's
// hooks and serves everything else -- the NOC path, TLB windows, client mode and the serving socket --
// from the simulation protocol it installs in its model.
//
// The backend communicator is intentionally not owned here; the derived device keeps its own
// concretely-typed communicator.
class SimulationTTDevice : public TTDevice {
public:
    ~SimulationTTDevice() override;

    // --- TTDevice overrides whose behavior is identical across both simulation backends ---
    void read_data(
        void* mem_ptr,
        CoreCoord core,
        uint64_t addr,
        size_t size,
        NocId noc_id = NocId::DEFAULT_NOC,
        IoOrdering ordering = IoOrdering::STRICT) override;
    void write_data(
        const void* mem_ptr,
        CoreCoord core,
        uint64_t addr,
        size_t size,
        NocId noc_id = NocId::DEFAULT_NOC,
        IoOrdering ordering = IoOrdering::STRICT) override;

    // A simulation backend has no separate ordered-register transport: every access reaches the
    // simulator through the same entry points, clocked synchronously from the calling thread under
    // the device lock, so ordering is already guaranteed. Delegate to the bulk path.
    void read_ctrl(
        void* mem_ptr,
        CoreCoord core,
        uint64_t addr,
        size_t size,
        NocId noc_id = NocId::DEFAULT_NOC,
        RegisterAccessWidth width = RegisterAccessWidth::BITS32) override;
    void write_ctrl(
        const void* mem_ptr,
        CoreCoord core,
        uint64_t addr,
        size_t size,
        NocId noc_id = NocId::DEFAULT_NOC,
        RegisterAccessWidth width = RegisterAccessWidth::BITS32) override;

    void dma_write_to_core_range(
        const void* src,
        uint64_t dst_addr,
        size_t size,
        CoreCoord core_start,
        CoreCoord core_end,
        NocId noc_id = NocId::DEFAULT_NOC) override;

    void write_to_core_range(
        const void* src,
        size_t size,
        CoreCoord core_start,
        CoreCoord core_end,
        uint64_t addr,
        NocId noc_id = NocId::DEFAULT_NOC) override;
    void write_to_core_range(const void* src, size_t size, uint64_t addr, NocId noc_id) override;

    // Which simulator this device runs. Served through the protocol as part of the device identity.
    virtual SimulationBackendType backend_type() const = 0;

    // NOC access at an already-translated coordinate, without the coordinate translation read_data/write_data
    // do first. Exposed so a DeviceProtocol serving this backend can reach the same path the device uses rather
    // than reimplementing it.
    void noc_read_translated(tt_xy_pair core, uint64_t addr, void* mem_ptr, size_t size);
    void noc_write_translated(tt_xy_pair core, uint64_t addr, const void* mem_ptr, size_t size);

protected:
    // Carries the model together with a typed pointer to it, taken while this still owns it: the
    // TTDevice base takes ownership before any member is initialized, and it keeps the model as the
    // interface type.
    struct ModelHandle {
        explicit ModelHandle(std::unique_ptr<SimulationTTDeviceModel> simulation_model);

        // Declared before the owning pointer so it is taken before ownership moves on.
        SimulationTTDeviceModel* simulation_model;
        std::unique_ptr<TTDeviceModel> model;
    };

    SimulationTTDevice(ModelHandle model, const std::filesystem::path& simulator_directory);

    // Client-mode constructor: the device does not own a local simulator, so it has no simulator
    // directory or sysmem manager -- those live on the remote host reached over the socket.
    SimulationTTDevice(ModelHandle model, std::unique_ptr<SimulationClient> client);

    // The model this device was built with, for the components only the backend can finish wiring.
    SimulationTTDeviceModel* get_simulation_model() { return simulation_model_; }

    // Remote-backend constructor: the device owns neither a local simulator nor a UMD
    // SimulationClient. The backend is a server outside this process that the derived device
    // reaches through its own connection (chippy's emu_axi transport), so there is no simulator
    // directory, no sysmem manager and no client_ -- which keeps client_mode() false, so accesses
    // take the host path and resolve addresses here rather than being forwarded to a UMD host.
    explicit SimulationTTDevice(std::unique_ptr<TTDeviceModel> model);

    // Attach to / detach from the remote host in client mode.
    void attach_client();
    void detach_client();

    // Stops serving remote clients, which reach this device's backend. Call before tearing the backend down.
    void stop_serving();

    // Build the TLB allocator once the backend knows its BAR bases. See SimulationProtocol.
    void init_tlb_allocator(uint64_t bar0_base, uint64_t bar4_base);
    // Allocate the cached default TLB window for the current arch. Must be invoked from the derived
    // constructor once its communicator exists, since it reaches the backend through the virtual
    // create_tlb_window() hook.
    void setup_cached_tlb_window();

    // Serializes every access to the simulator.
    std::recursive_mutex& device_lock();

    // The allocator the TLB windows come from, for create_tlb_window().
    const std::shared_ptr<SimulationTlbAllocator>& tlb_allocator() const;

    // Construct the backend-specific TLB-backed window for an already-allocated TLB index.
    virtual std::unique_ptr<IoWindow> create_tlb_window(int tlb_index, size_t size, TlbMapping mapping) = 0;

    // --- read_data/write_data hooks ---
    //
    // read_data/write_data translate the CoreCoord once (via
    // translate_chip_coord_to_translated) before dispatching, so the `core` handed to every hook
    // below is already a TRANSLATED coordinate -- do not translate it again.

    // Direct tile (NOC unicast) access through the backend communicator.
    virtual void tile_read_bytes(tt_xy_pair core, uint64_t addr, void* mem_ptr, size_t size) = 0;
    virtual void tile_write_bytes(tt_xy_pair core, uint64_t addr, const void* mem_ptr, size_t size) = 0;

    virtual bool is_device_closed() { return false; }

    // Backend-specific fast paths handled entirely outside the cached-TLB / tile path. Return true if
    // the access was fully handled (and nothing further should run).
    virtual bool handle_special_read(void* mem_ptr, tt_xy_pair core, uint64_t addr, size_t size) { return false; }

    virtual bool handle_special_write(const void* mem_ptr, tt_xy_pair core, uint64_t addr, size_t size) {
        return false;
    }

    // Whether read/write should route through the cached TLB window, when there is one.
    virtual bool should_use_cached_tlb_window() { return true; }

    // Post-read clocking hook.
    virtual void after_read() {}

    // The model's simulation allocator, which the backends cast back to reach its simulation-only methods.
    // Owned by the model, which outlives every member here; null in client mode.
    SystemMemoryAllocator* sysmem_manager_ = nullptr;

    // Whether an access carries its destination in the address rather than alongside it. A NOC
    // that resolves a flat address into a destination core needs the coordinate folded in; every
    // other backend leaves the address core-local and sends the coordinate with it. Stated rather
    // than inferred from the resolver, because which addressing a target uses is a property of the
    // target, and a future one may be configured rather than implied.
    bool global_address_mode_ = false;

    // The map interpreter, present when global_address_mode_ is set.
    std::unique_ptr<att::EndpointResolver> noc_address_resolver_ = nullptr;

    SimulationTTDeviceModel* simulation_model_ = nullptr;

private:
    // The protocol this device installs in its model, with this device's hooks as its backend. Defined with the
    // implementation.
    class BackendProtocol;

    // Hands the model its protocol, keeping a typed pointer for the bring-up steps only the backend drives.
    void install_backend(std::unique_ptr<BackendProtocol> backend);

    // Owned by the model, which outlives every member here.
    BackendProtocol* backend_ = nullptr;
};

}  // namespace tt::umd
