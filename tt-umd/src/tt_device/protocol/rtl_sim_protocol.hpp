// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "simulation/rtl_sim_session.hpp"
#include "tt-umd/coordinates/att/att_resolver.hpp"
#include "tt-umd/soc_descriptor.hpp"
#include "tt-umd/topology/ip_block_layout.hpp"
#include "tt-umd/types/cluster_descriptor_types.hpp"
#include "tt_device/protocol/simulation_protocol.hpp"

namespace tt::umd {

class RtlSimCommunicator;
class SimulationSysmemManager;

/**
 * One of a device's access points: its id in the build's ip_layout.yaml, the socket that reaches it, and
 * the flat address the file states for it.
 */
struct RtlSimAccessPoint {
    AccessPointId id;
    std::string host_access;
    std::optional<uint64_t> flat_address;
};

/** A device of the build's ip_layout.yaml: its id and its access points, in the order the file lists them. */
struct RtlSimDeviceAccess {
    IpDeviceId device;
    std::vector<RtlSimAccessPoint> access_points;
};

/**
 * @brief Transport for a chip of an RTL simulation or emulation build.
 *
 * Behind an ATT (TT_UMD_NOC_ATT names its map) an access carries a flat address that names its destination, and the
 * coordinate is folded into it here; otherwise the coordinate travels with the core-local address. NocId::SYSTEM_NOC
 * reaches a Quasar tile over the system NOC, by coordinate either way.
 *
 * Owns the simulator connection for its chip: it brings it up in start() and shuts it down when destroyed, which tells
 * the simulator to exit once the last device on its socket is gone.
 */
class RtlSimProtocol : public SimulationProtocol {
public:
    // Host mode, over a session of its own on the build at simulator_directory, as chip chip_id of this process.
    RtlSimProtocol(
        const std::filesystem::path& simulator_directory, const SocDescriptor& soc_descriptor, ChipId chip_id);

    // Host mode, as device layout_device of the build's ip_layout.yaml, in session, and chip chip_id of this process.
    // The device talks over one of its access points, and adds only that one's socket to the session, so the session
    // starts once every device in it has been constructed. Devices talking over the same socket share it.
    RtlSimProtocol(
        const std::shared_ptr<RtlSimSession>& session,
        const RtlSimDeviceAccess& layout_device,
        const std::filesystem::path& simulator_directory,
        const SocDescriptor& soc_descriptor,
        ChipId chip_id);

    // Client mode: this process does not own a simulator; every access goes to a remote host through client.
    // simulator_directory is the simulator the host reports it runs.
    RtlSimProtocol(
        const SocDescriptor& soc_descriptor,
        const std::filesystem::path& simulator_directory,
        std::unique_ptr<SimulationClient> client);

    ~RtlSimProtocol() override;

    // Brings the backend up, serving the simulator's host-memory accesses from sysmem_manager, which outlives this
    // protocol. Null in client mode, whose host memory lives in the remote host's process.
    void start(SimulationSysmemManager* sysmem_manager);

    // Null in client mode.
    RtlSimCommunicator* get_communicator() { return communicator_.get(); }

    // The device's access points, in its ip_layout.yaml's order; empty outside one.
    std::vector<AccessPointId> get_access_points() const;

    // Answers from TT_UMD_NOC_ATT's map, without IO; nullopt without a map.
    std::optional<uint64_t> get_flat_address(
        AccessPointId access_point, tt_xy_pair core, WindowFlags flags, IoOrdering ordering, uint64_t offset) const;

    /**
     * Checks that the build's ATT reaches every Tensix and Dispatch tile, through each of the device's
     * access points, where TT_UMD_NOC_ATT's map puts it. Only for a Horizon device and a map with a
     * table per access point; otherwise it does nothing. Does IO: call it once the session serves the
     * device and the build's ATT programming is in, before any core runs.
     *
     * @throws error::RuntimeError naming the first tile the ATT sends elsewhere.
     */
    void check_att_matches_map();

    // process_local_mmio_id() of the chip once start() has brought the simulator up; -1 before that and in client
    // mode, whose simulator another process serves.
    int get_mmio_id() override { return mmio_id_; }

    // --- SimulationProtocol ---
    SimulationBackendType backend_type() const override { return SimulationBackendType::RTL; }

protected:
    std::unique_ptr<IoWindow> create_tlb_window(int tlb_index, size_t size, TlbMapping mapping) override;
    void tile_read_bytes(tt_xy_pair core, uint64_t addr, void* mem_ptr, size_t size) override;
    void tile_write_bytes(tt_xy_pair core, uint64_t addr, const void* mem_ptr, size_t size) override;
    bool handle_special_read(void* mem_ptr, tt_xy_pair core, uint64_t addr, size_t size) override;
    bool handle_special_write(const void* mem_ptr, tt_xy_pair core, uint64_t addr, size_t size) override;
    uint64_t resolve_noc_address(tt_xy_pair core, uint64_t addr, size_t size) override;
    bool should_use_cached_tlb_window() override;

private:
    // Host mode over socket, one of an RtlSimSession's, as device layout_device of its layout.
    RtlSimProtocol(
        const RtlSimSocket& socket,
        const RtlSimDeviceAccess& layout_device,
        const std::filesystem::path& simulator_directory,
        const SocDescriptor& soc_descriptor,
        ChipId chip_id);
    // Host mode over communicator; socket is empty when the communicator owns its socket.
    RtlSimProtocol(
        const std::filesystem::path& simulator_directory,
        const SocDescriptor& soc_descriptor,
        ChipId chip_id,
        std::optional<RtlSimSocket> socket,
        std::optional<RtlSimDeviceAccess> layout_device,
        std::unique_ptr<RtlSimCommunicator> communicator);

    // Install the flat-address resolvers when the environment names an ATT map: each access point's,
    // and the one this device talks over for its own IO. Host mode only: a client hands the host a
    // translated coordinate and a core-local address, and the host resolves it, so resolving here as
    // well would fold the coordinate in twice.
    void setup_noc_address_resolver();

    // System NOC (SMN) fast path (Quasar only). `core` is a TRANSLATED coordinate; returns true when
    // the access was routed over the system NOC. These back handle_special_read/write and can grow to
    // dispatch additional special cases later.
    bool smn_read(void* mem_ptr, tt_xy_pair core, uint64_t addr, size_t size);
    bool smn_write(const void* mem_ptr, tt_xy_pair core, uint64_t addr, size_t size);

    // Host-mode backend bring-up (communicator init, sysmem callbacks, TLB setup).
    void initialize_backend();

    // The device's SoC descriptor, which every coordinate this protocol folds or checks is resolved against.
    SocDescriptor soc_descriptor_;

    // setup_ runs at start(), teardown_ at destruction -- the one real host-vs-client difference:
    // host mode drives the in-process RTL backend (communicator_), client mode drives the remote host
    // (attach_client()/detach_client()).
    std::function<void()> setup_;
    std::function<void()> teardown_;

    // Declared before communicator_ so the session outlives the communicator using its socket.
    std::optional<RtlSimSocket> session_socket_;

    // Null in client mode.
    std::unique_ptr<RtlSimCommunicator> communicator_;

    // Set by start(). Null in client mode.
    SimulationSysmemManager* sysmem_manager_ = nullptr;

    // The chip this device is in this process; what get_mmio_id() is resolved from. Unused in client mode.
    ChipId chip_id_ = 0;
    int mmio_id_ = -1;

    // This device's place in the build's ip_layout.yaml, when it has one.
    std::optional<RtlSimDeviceAccess> layout_device_;

    // Whether an access carries its destination in the address rather than alongside it. A NOC
    // that resolves a flat address into a destination core needs the coordinate folded in; every
    // other backend leaves the address core-local and sends the coordinate with it. Stated rather
    // than inferred from the resolver, because which addressing a target uses is a property of the
    // target, and a future one may be configured rather than implied.
    bool global_address_mode_ = false;

    // The map interpreter, present when global_address_mode_ is set.
    // TODO(#4382): not in Base API spec 1.1.0, where TTDevice folds flat addresses through
    // TTDeviceModel::get_endpoint_resolver(). Move RTL there, which needs SYSTEM_NOC callers to pass LITERAL
    // coordinates.
    std::unique_ptr<att::EndpointResolver> noc_address_resolver_ = nullptr;

    // Each access point's flat addresses, when the environment names an ATT map.
    std::map<AccessPointId, att::EndpointResolver> access_point_resolvers_;
    // Whether TT_UMD_NOC_ATT's map has a table per access point, so each access point has addresses
    // of its own.
    bool per_access_point_tables_ = false;
};

}  // namespace tt::umd
