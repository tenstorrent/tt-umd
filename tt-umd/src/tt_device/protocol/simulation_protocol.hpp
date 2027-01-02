// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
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

#include "tt-umd/io_window/io_window.hpp"
#include "tt-umd/simulation/simulation_server_protocol.hpp"
#include "tt-umd/soc_descriptor.hpp"
#include "tt-umd/topology/ip_block_layout.hpp"
#include "tt-umd/tt_device/protocol/device_protocol.hpp"
#include "tt-umd/types/arch.hpp"
#include "tt-umd/types/io_window_config.hpp"
#include "tt-umd/types/risc_type.hpp"
#include "tt-umd/types/tlb.hpp"
#include "tt-umd/types/xy_pair.hpp"
#include "tt_device/protocol/io_window_factory.hpp"

namespace tt::umd {

class RiscReset;
class SimulationClient;
class SimulationServerSocket;
class SimulationTTDeviceModel;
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

    // -1: a simulated chip has no MMIO endpoint unless its backend models one.
    int get_mmio_id() override;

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

    // Serializes every access to the simulator. A component that reads, modifies and writes device state holds it
    // across all three.
    std::recursive_mutex& get_device_lock() { return device_lock_; }

    // Whether this protocol talks to a remote host over a socket instead of driving a local backend.
    bool is_client_mode() const { return client_ != nullptr; }

    // Registers the host-side RiscReset that serves remote ASSERT_RISC_RESET / DEASSERT_RISC_RESET /
    // GET_RISC_RESET_STATE requests. Must be called before adopt_socket() starts serving, and the
    // caller must stop serving (via stop_serving()) before destroying the RiscReset.
    void set_host_risc_reset(RiscReset* risc_reset) { host_risc_reset_ = risc_reset; }

    // Client-mode RISC reset forwarding over the simulation server socket.
    void client_assert_risc_reset(tt_xy_pair core, RiscType selected_riscs, NocId noc_id);
    void client_deassert_risc_reset(tt_xy_pair core, RiscType selected_riscs, bool staggered_start, NocId noc_id);
    std::optional<RiscType> client_get_risc_reset_state(tt_xy_pair core, NocId noc_id);

    // Takes ownership of the serving socket that exposes this chip (created by discovery) and begins serving.
    // soc_descriptor is the device's, served to every client that asks for the device identity. cluster_descriptor_yaml
    // is the host's own topology, served verbatim to every client that asks, so a client sees exactly the cluster the
    // host that opened this chip does. An optional shutdown_handler is invoked when a client sends SHUTDOWN: a
    // dedicated server (e.g. the sim_server tool) passes one to signal its main thread to exit and tear this chip down;
    // a host that passes none acks SHUTDOWN as a no-op, so a simulation embedded in another program can't be torn down
    // by a stray client. The handler is fixed here, before serving starts, and never mutated afterwards -- so it needs
    // no locking.
    //
    // The handler runs on a serving thread and MUST be non-blocking -- it must only signal (set a flag / notify a
    // condition variable / write a self-pipe); tearing down from within it would join the serving threads from one of
    // them and deadlock. It must also be safe to call more than once and concurrently: every attached client that sends
    // SHUTDOWN invokes it.
    void adopt_socket(
        std::unique_ptr<SimulationServerSocket> socket,
        const SocDescriptor& soc_descriptor,
        std::string cluster_descriptor_yaml,
        std::function<void()> shutdown_handler = {});

protected:
    // Host mode: the simulator runs in this process, from simulator_directory.
    SimulationProtocol(tt::ARCH arch, std::filesystem::path simulator_directory);

    // Client mode: this process owns no simulator; every access is forwarded to the host over client.
    SimulationProtocol(tt::ARCH arch, std::unique_ptr<SimulationClient> client);

    // Attach to / detach from the remote host in client mode.
    void attach_client();
    void detach_client();

    // Stops serving remote clients, whose requests run through this protocol. A backend stops serving before it tears
    // itself down.
    friend class SimulationTTDeviceModel;
    void stop_serving();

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

    // Serves one socket request against this host chip: decodes the wire request, runs it through read_data/write_data
    // -- the client has already translated coordinates, so they are passed through verbatim -- and encodes the reply.
    // Runs on the socket's connection threads; read/write take device_lock_, so concurrent host + client access is
    // serialized. The socket layer stays protocol-agnostic; this is where the protocol is (de)serialized.
    std::vector<uint8_t> handle_request(
        const std::vector<uint8_t>& request_bytes, const std::function<void()>& shutdown_handler);

    // The protocol serves one of two disjoint roles; read_data/write_data dispatch on this rather than a bare client_
    // null-check so the intent is named at the call site.
    bool client_mode() const { return client_ != nullptr; }

    // Client-mode device memory access: send the encoded request to the host over client_, and apply the decoded
    // reply. The host runs the access against the real backend and answers (see handle_request). Serialized by
    // device_lock_ so concurrent callers don't interleave request/response on the one socket.
    void client_read(tt_xy_pair core, uint64_t addr, void* mem_ptr, size_t size);
    void client_write(tt_xy_pair core, uint64_t addr, const void* mem_ptr, size_t size);

    std::recursive_mutex device_lock_;
    std::filesystem::path simulator_directory_;

    // Set only in client mode: the remote host this protocol talks to, instead of a local backend. Null in host mode.
    std::unique_ptr<SimulationClient> client_;

    // Non-owning pointer to the host's RiscReset, set before serving starts and cleared/joined by
    // stop_serving() before the owner destroys the RiscReset.
    RiscReset* host_risc_reset_ = nullptr;

    // The device identity and host topology, as handed to adopt_socket(). Set before serving starts and never changed
    // afterwards, so the serving threads read them without locking. Copied rather than referenced, so a request that
    // arrives while the device is torn down still reads a live descriptor.
    std::optional<SocDescriptor> served_soc_descriptor_;
    std::string served_cluster_descriptor_yaml_;

    // Exposes this chip on disk as a UNIX socket ("the card"), so other UMD clients can find it. The host keeps its own
    // direct in-process fast path; the socket is for remote clients. Declared last, so the serving threads stop before
    // anything they read is destroyed.
    std::unique_ptr<SimulationServerSocket> socket_;
};

}  // namespace tt::umd
