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
#include "tt-umd/system_memory/sysmem_buffer.hpp"
#include "tt-umd/system_memory/system_memory_allocator.hpp"
#include "tt-umd/tt_device/tt_device.hpp"
#include "tt-umd/types/arch.hpp"
#include "tt-umd/types/cluster_types.hpp"
#include "tt-umd/types/core_coordinates.hpp"
#include "tt-umd/types/tlb.hpp"
#include "tt-umd/types/xy_pair.hpp"

namespace tt::umd {

class SimulationTlbAllocator;
class SimulationServerSocket;
class SimulationClient;
class SimulationTTDeviceModel;

// Common base class for the simulation TTDevice backends. It sits as an intermediary in the class
// hierarchy and owns the state shared by the derived simulation devices.
//
// The backend communicator is intentionally not owned here; each derived device keeps its own
// concretely-typed communicator.
class SimulationTTDevice : public TTDevice {
public:
    ~SimulationTTDevice() override;

    // Takes ownership of the serving socket that exposes this device (created by discovery) and
    // begins serving. cluster_descriptor_yaml is the host's own topology, served verbatim to every
    // client that asks, so a client sees exactly the cluster the host that opened this device does.
    // An optional shutdown_handler is invoked when a client sends SHUTDOWN: a
    // dedicated server (e.g. the sim_server tool) passes one to signal its main thread to exit and
    // tear this device down; a host that passes none acks SHUTDOWN as a no-op, so a simulation
    // embedded in another program can't be torn down by a stray client. The handler is fixed here,
    // before serving starts, and never mutated afterwards -- so it needs no locking.
    //
    // The handler runs on a serving thread and MUST be non-blocking -- it must only signal (set a
    // flag / notify a condition variable / write a self-pipe); tearing down from within it would
    // join the serving threads from one of them and deadlock. It must also be safe to call more than
    // once and concurrently: every attached client that sends SHUTDOWN invokes it.
    void adopt_socket(
        std::unique_ptr<SimulationServerSocket> socket,
        std::string cluster_descriptor_yaml,
        std::function<void()> shutdown_handler = {});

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
    // device_lock, so ordering is already guaranteed. Delegate to the bulk path -- the base
    // implementations would route through DeviceProtocol, which a simulation model does not provide.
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

    // Which simulator this device runs (TTSim vs RTL). Served as part of the device identity so a
    // remote client can build the matching device class, and reported by Cluster so a caller can
    // tell what its simulation is backed by.
    virtual SimulationBackendType backend_type() const = 0;

    // Whether this device drives a device another process hosts, over that host's socket, rather
    // than a simulator of its own. The two roles are disjoint.
    bool client_mode() const { return client_ != nullptr; }

    // The simulator behind this device: the build it opened or, in client mode, the build its host
    // reports it runs (empty for a host that does not report it).
    const std::filesystem::path& simulator_path() const { return simulator_directory_; }

    // The socket this device is served on to other processes (empty when it is not served) or, in
    // client mode, reaches its host through.
    std::filesystem::path socket_path() const;

    // NOC access at an already-translated coordinate: the special-case fast paths, the
    // TLB-window-or-tile choice, and the post-read clocking, without the coordinate translation
    // host_read/host_write do first. Exposed so a DeviceProtocol serving this backend can reach the
    // same path the device uses rather than reimplementing it -- the arch decision between the
    // cached TLB window and direct tile access lives here and is shared.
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

    // Client-mode constructor: the device does not own a local simulator, so it has no sysmem
    // manager -- that lives on the remote host reached over the socket. simulator_directory is the
    // simulator the host reports it runs, kept only to say what backs the device. Takes the client
    // here so client_ is initialized through the base, not written by each derived ctor.
    SimulationTTDevice(
        ModelHandle model, const std::filesystem::path& simulator_directory, std::unique_ptr<SimulationClient> client);

    // The model this device was built with, for the components only the backend can finish wiring.
    SimulationTTDeviceModel* get_simulation_model() { return simulation_model_; }

    // Attach to / detach from the remote host in client mode. Both derived devices drive their
    // client-mode lifecycle (setup_/teardown_) through these rather than touching client_ directly.
    void attach_client();
    void detach_client();

    // Build tlb_allocator_ once the backend knows its BAR bases (0 for RTL, PCI-probed for TTSim).
    // BAR4 carries the 4GB TLB windows on Blackhole, so both bases are required rather than
    // defaulted: a backend that leaves BAR4 at 0 would place its 4GB windows at address 0.
    void init_tlb_allocator(uint64_t bar0_base, uint64_t bar4_base);
    // Allocate the cached default TLB window for the current arch. Must be invoked from the derived
    // constructor once its communicator exists, since it reaches the backend through the virtual
    // create_tlb_window() hook.
    void setup_cached_tlb_window();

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

    // Whether read/write should route through cached_tlb_window_.
    virtual bool should_use_cached_tlb_window() { return cached_tlb_window_ != nullptr; }

    // Post-read clocking hook.
    virtual void after_read() {}

    std::recursive_mutex device_lock;
    std::filesystem::path simulator_directory_;
    // The model's simulation allocator, which the backends cast back to reach its simulation-only methods.
    // Owned by the model, which outlives every member here; null in client mode.
    SystemMemoryAllocator* sysmem_manager_ = nullptr;
    std::shared_ptr<SimulationTlbAllocator> tlb_allocator_;
    std::unique_ptr<IoWindow> cached_tlb_window_ = nullptr;

    // Whether an access carries its destination in the address rather than alongside it. A NOC
    // that resolves a flat address into a destination core needs the coordinate folded in; every
    // other backend leaves the address core-local and sends the coordinate with it. Stated rather
    // than inferred from the resolver, because which addressing a target uses is a property of the
    // target, and a future one may be configured rather than implied.
    bool global_address_mode_ = false;

    // The map interpreter, present when global_address_mode_ is set.
    std::unique_ptr<att::EndpointResolver> noc_address_resolver_ = nullptr;

    // Exposes this device on disk as a UNIX socket ("the card"), so other UMD clients can find it.
    // The host keeps its own direct in-process fast path; the socket is for remote clients.
    std::unique_ptr<SimulationServerSocket> socket_;

    // Set only in client mode: the remote host this device talks to, instead of owning a local
    // backend. Pulled up here from the derived devices (both held an identical member) since it is
    // the client-mode counterpart of the shared lifecycle; a follow-up wires read_data /
    // write_data to dispatch through it. Null in host/local mode.
    std::unique_ptr<SimulationClient> client_;

    SimulationTTDeviceModel* simulation_model_ = nullptr;

private:
    // The window factory this device installs in its model, so TTDevice::create_io_window reaches the
    // simulator's TLBs through the model like every other device. Defined with the implementation.
    class TlbWindowFactory;

    // A window over a fresh TLB of `size` bytes from this device's allocator, not yet pointed at any
    // target. Throws error::RuntimeError when the device has no local allocator (client mode) or no
    // TLB of that size is free.
    std::unique_ptr<IoWindow> allocate_tlb_window(size_t size, TlbMapping mapping);

    // Serves one socket request against this host device: decodes the wire request, runs it
    // through read_data/write_data -- the client has already translated coordinates,
    // so they are passed as LITERAL (no re-translation) -- and encodes the reply. Runs on the
    // socket's connection threads; read/write take device_lock, so concurrent host + client
    // access is serialized. The socket layer stays protocol-agnostic; this is where the protocol
    // is (de)serialized.
    std::vector<uint8_t> handle_request(
        const std::vector<uint8_t>& request_bytes, const std::function<void()>& shutdown_handler);

    // The host's topology, as handed to adopt_socket(). Set before serving starts and never changed
    // afterwards, so the serving threads read it without locking.
    std::string served_cluster_descriptor_yaml_;

    // Host-mode device memory access: run the transfer against the local backend (cached TLB
    // window or direct tile access), guarded by is_device_closed() and device_lock.
    void host_read(CoreCoord core, uint64_t addr, void* mem_ptr, size_t size);
    void host_write(CoreCoord core, uint64_t addr, const void* mem_ptr, size_t size);

    // Client-mode device memory access: translate the coordinate (client-side, stateless), send
    // the encoded request to the host over client_, and apply the decoded reply. The host runs
    // the access against the real backend and answers (see handle_request). Serialized by
    // device_lock so concurrent callers don't interleave request/response on the one socket.
    void client_read(CoreCoord core, uint64_t addr, void* mem_ptr, size_t size);
    void client_write(CoreCoord core, uint64_t addr, const void* mem_ptr, size_t size);
};

}  // namespace tt::umd
