// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include "tt-umd/io_window/io_window.hpp"
#include "tt-umd/simulation/simulation_server_protocol.hpp"
#include "tt-umd/soc_descriptor.hpp"
#include "tt-umd/topology/ip_block_layout.hpp"
#include "tt-umd/tt_device/protocol/device_protocol.hpp"
#include "tt-umd/types/arch.hpp"
#include "tt-umd/types/io_window_config.hpp"
#include "tt-umd/types/tlb.hpp"
#include "tt-umd/types/xy_pair.hpp"
#include "tt_device/protocol/io_window_factory.hpp"

namespace tt::umd {

class SimulationClient;
class SimulationTlbAllocator;

/**
 * @brief Transport for a simulated chip: a simulator this process runs, or, in client mode, the host process that
 * runs it, reached over a socket.
 *
 * Holds what every simulator backend shares -- the lock that serializes access, the TLB windows over the simulator's
 * BARs, client-mode forwarding and the socket that serves the chip to other processes -- and leaves the backend's own
 * accesses to the hooks below. Every access is synchronous and ordered, so the ctrl variants are the data ones, one
 * register wide.
 */
class SimulationProtocol : public DeviceProtocol, public IoWindowFactory {
public:
    ~SimulationProtocol() override;

    // --- DeviceProtocol ---
    //
    // The coordinate arrives translated for noc_id, so the access goes out on that NOC.
    void read_data(void* dst, tt_xy_pair core, uint64_t addr, size_t size, NocId noc_id, IoOrdering ordering) override;
    void write_data(
        const void* src, tt_xy_pair core, uint64_t addr, size_t size, NocId noc_id, IoOrdering ordering) override;
    void read_ctrl(
        void* dst, tt_xy_pair core, uint64_t addr, size_t size, NocId noc_id, RegisterAccessWidth width) override;
    void write_ctrl(
        const void* src, tt_xy_pair core, uint64_t addr, size_t size, NocId noc_id, RegisterAccessWidth width) override;

    // No hardware multicast unless the backend models one, so callers fall back to unicast.
    [[nodiscard]] bool write_to_core_range(
        const void* src, tt_xy_pair core_start, tt_xy_pair core_end, uint64_t addr, size_t size, NocId noc_id) override;

    // process_local_mmio_id() of the chip once the backend is up; -1 until then, and in client mode, whose
    // simulator another process serves.
    int get_mmio_id() override;

    // The id a simulated chip this process serves is addressed and locked by: the pid, with chip_id in
    // the low 5 bits. A simulated device exists only inside the process that brought its simulator up,
    // so its chip id alone means nothing outside it, and UMD names the cross-process locks keyed on
    // this id after it: every simulator run on a machine would contend with every other, and with
    // silicon's PCI device of the same number. Linux caps pids at 2^22, so the value fits an int.
    // Backends resolve it once their simulator is up rather than live, so a process which forks after
    // its devices are up keeps the names it registered.
    // @throws error::RuntimeError when chip_id does not fit 5 bits.
    static int process_local_mmio_id(int chip_id);

    // --- IoWindowFactory ---
    //
    // A window over a fresh TLB from the simulator's BARs. Throws error::RuntimeError in client mode, which has no
    // local simulator to map, or when no TLB of the size is free.
    std::unique_ptr<IoWindow> create_io_window(
        TargetIoWindowConfig target, HostIoWindowConfig host, IoOrdering ordering) override;

    // Which simulator this is (TTSim vs RTL). Served as part of the device identity so a remote client can build the
    // matching device, and reported by Cluster so a caller can tell what its simulation is backed by.
    virtual SimulationBackendType backend_type() const = 0;

    // Lets a simulator whose clock this process drives make progress while the host polls it.
    virtual void advance_device_execution() {}

    // What TTDeviceModel::get_access_points() and get_flat_address() answer for the chip. None unless the backend
    // models an IP layout.
    virtual std::vector<AccessPointId> get_access_points() const { return {}; }

    virtual std::optional<uint64_t> get_flat_address(
        AccessPointId /*access_point*/,
        tt_xy_pair /*core*/,
        WindowFlags /*flags*/,
        IoOrdering /*ordering*/,
        uint64_t /*offset*/) const {
        return std::nullopt;
    }

    // Serializes every access to the simulator. A component that reads, modifies and writes device state holds it
    // across all three.
    std::recursive_mutex& get_device_lock() { return device_lock_; }

    // Whether this protocol drives a chip another process hosts, over that host's socket, rather than a simulator of
    // its own. The two roles are disjoint.
    bool client_mode() const { return client_ != nullptr; }

    // The simulator behind the chip: the build this process opened or, in client mode, the build the host reports it
    // runs (empty for a host that does not report it).
    const std::filesystem::path& simulator_path() const { return simulator_directory_; }

    // In client mode, the socket this chip reaches its host through; empty for a host.
    std::filesystem::path socket_path() const;

protected:
    // Host mode: the simulator runs in this process, from simulator_directory.
    SimulationProtocol(tt::ARCH arch, std::filesystem::path simulator_directory);

    // Client mode: this process owns no simulator; every access is forwarded to the host over client.
    // simulator_directory is the simulator the host reports it runs, kept only to say what backs the chip.
    SimulationProtocol(
        tt::ARCH arch, std::filesystem::path simulator_directory, std::unique_ptr<SimulationClient> client);

    // A backend calls this once its simulator is up, which is when get_mmio_id() starts answering.
    void resolve_mmio_id(int chip_id);

    // Attach to / detach from the remote host in client mode.
    void attach_client();
    void detach_client();

    // Build tlb_allocator_ once the backend knows its BAR bases (0 for RTL, PCI-probed for TTSim). BAR4 carries the
    // 4GB TLB windows on Blackhole, so both bases are required rather than defaulted: a backend that leaves BAR4 at 0
    // would place its 4GB windows at address 0.
    void init_tlb_allocator(uint64_t bar0_base, uint64_t bar4_base);
    // Allocate the cached default TLB window for the current arch. Must be invoked once the backend can serve
    // create_tlb_window().
    void setup_cached_tlb_window();

    // Whether an access routes through cached_tlb_window_: there is one and the backend wants it used.
    bool uses_cached_tlb_window();

    // --- Backend hooks ---
    //
    // The `core` handed to every hook below is already a TRANSLATED coordinate -- do not translate it again.

    // Construct the backend-specific TLB-backed window for an already-allocated TLB index.
    virtual std::unique_ptr<IoWindow> create_tlb_window(int tlb_index, size_t size, TlbMapping mapping) = 0;

    // Direct tile (NOC unicast) access through the backend communicator.
    virtual void tile_read_bytes(tt_xy_pair core, uint64_t addr, void* mem_ptr, size_t size) = 0;
    virtual void tile_write_bytes(tt_xy_pair core, uint64_t addr, const void* mem_ptr, size_t size) = 0;

    virtual bool is_device_closed() { return false; }

    // Backend-specific fast paths handled entirely outside the cached-TLB / tile path. Return true if the access was
    // fully handled (and nothing further should run).
    virtual bool handle_special_read(void* mem_ptr, tt_xy_pair core, uint64_t addr, size_t size) { return false; }

    virtual bool handle_special_write(const void* mem_ptr, tt_xy_pair core, uint64_t addr, size_t size) {
        return false;
    }

    // The address an access to core carries. A NOC that resolves a flat address into a destination needs the
    // coordinate folded in; every other backend leaves the address core-local.
    virtual uint64_t resolve_noc_address(tt_xy_pair core, uint64_t addr, size_t size) { return addr; }

    // Whether read/write should route through cached_tlb_window_, when there is one.
    virtual bool should_use_cached_tlb_window() { return true; }

    // Post-read clocking hook.
    virtual void after_read() {}

    tt::ARCH arch_;
    std::shared_ptr<SimulationTlbAllocator> tlb_allocator_;
    std::unique_ptr<IoWindow> cached_tlb_window_ = nullptr;

private:
    // NOC access at an already-translated coordinate: the special-case fast paths, the TLB-window-or-tile choice, and
    // the post-read clocking, on the thread-selected NOC.
    void noc_read_translated(tt_xy_pair core, uint64_t addr, void* mem_ptr, size_t size);
    void noc_write_translated(tt_xy_pair core, uint64_t addr, const void* mem_ptr, size_t size);

    // A window over a fresh TLB of `size` bytes from this protocol's allocator, not yet pointed at any target. Throws
    // error::RuntimeError when there is no local allocator (client mode) or no TLB of that size is free.
    std::unique_ptr<IoWindow> allocate_tlb_window(size_t size, TlbMapping mapping);

    // Client-mode device memory access: send the encoded request to the host over client_, and apply the decoded
    // reply. The host runs the access against the real backend and answers. Serialized by
    // device_lock_ so concurrent callers don't interleave request/response on the one socket.
    void client_read(tt_xy_pair core, uint64_t addr, void* mem_ptr, size_t size);
    void client_write(tt_xy_pair core, uint64_t addr, const void* mem_ptr, size_t size);

    std::recursive_mutex device_lock_;
    std::filesystem::path simulator_directory_;
    int mmio_id_ = -1;

    // Set only in client mode: the remote host this protocol talks to, instead of a local backend. Null in host mode.
    std::unique_ptr<SimulationClient> client_;
};

}  // namespace tt::umd
