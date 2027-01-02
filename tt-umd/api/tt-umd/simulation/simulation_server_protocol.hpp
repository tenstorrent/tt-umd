// SPDX-FileCopyrightText: © 2025 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "tt-umd/types/risc_type.hpp"

namespace tt::umd {

// The one place that defines the UMD <-> simulation host wire protocol: the messages a UMD
// client exchanges with a simulation host ("the card") over its per-chip UNIX socket, plus the
// helpers that (de)serialize them. See simulation_server_protocol.fbs for the schema.
//
// Scope today is device-memory access -- the bulk of the traffic. It grows one message at a time
// as the server work lands (session/attach, TLB windows, sysmem, run/reset, ...), at which point
// the socket-backed client and the host serving layer marshal their operations through here.
//
// FlatBuffers stays an implementation detail (it lives in the .cpp); callers see only these plain
// structs and free functions. Stream framing (length-prefixing messages on the socket) is a
// transport concern and lives with the socket send/recv helpers, not here.

// What a client asks the host to do: a device-memory access (READ/WRITE), an identity or topology
// query, or a graceful shutdown. Mirrors wire::SimulationServerCommand in the schema.
enum class SimulationServerCommand : int8_t {
    READ = 0,
    WRITE = 1,
    GET_DEVICE_INFO = 2,
    GET_CLUSTER_DESCRIPTOR = 3,
    // Asks the host to shut down gracefully; the host acks with a SimulationServerResponse then tears
    // down (closing every client connection). A host that didn't opt in acks as a no-op.
    SHUTDOWN = 4,
    // Forwards RiscReset operations to the host's RiscReset under the host's device lock.
    ASSERT_RISC_RESET = 5,
    DEASSERT_RISC_RESET = 6,
    GET_RISC_RESET_STATE = 7,
};

// Which simulator the host runs; mirrors wire::SimulationBackendType. Served as part of the device
// identity so a client can build the matching device class without a local simulator build.
enum class SimulationBackendType : int8_t {
    TTSIM = 0,
    RTL = 1,
};

// A device-memory access or RISC reset request addressed by core (x, y).
struct SimulationServerRequest {
    SimulationServerCommand command = SimulationServerCommand::READ;
    uint32_t x = 0;
    uint32_t y = 0;
    uint64_t address = 0;
    uint32_t size = 0;
    // Bytes to write (length == size) for Write; empty for Read.
    std::vector<uint8_t> data;
    // RISC selection bitmask for ASSERT_RISC_RESET / DEASSERT_RISC_RESET.
    RiscType selected_riscs = RiscType::NONE;
    // Staggered-start flag for DEASSERT_RISC_RESET.
    bool staggered_start = false;
};

// The response to a SimulationServerRequest.
struct SimulationServerResponse {
    // 0 on success; nonzero signals a host-side failure.
    int32_t status = 0;
    // Bytes read (length == size on success) for Read; empty for Write.
    std::vector<uint8_t> data;
    // Populated for GET_RISC_RESET_STATE when the host's RiscReset reports a state; nullopt otherwise.
    std::optional<RiscType> risc_reset_state;
};

// Device identity a host serves in reply to a GetDeviceInfo request; mirrors
// wire::SimulationServerDeviceInfo. Everything a client needs to build a matching SocDescriptor.
struct SimulationServerDeviceInfo {
    // 0 on success; nonzero signals a host-side failure.
    int32_t status = 0;
    // tt::ARCH value of the served device.
    int32_t arch = 0;
    // Which simulator the host runs, so the client instantiates the matching device class.
    SimulationBackendType backend_type = SimulationBackendType::TTSIM;
    // Full text of the host's SoC descriptor YAML file, so the client can build a matching one. Empty
    // when the host uses its architecture's built-in descriptor.
    std::string soc_descriptor_yaml;
    // Whether the host applies NOC translation.
    bool noc_translation_enabled = false;
    // Per-chip harvesting masks (logical-coordinate bitmasks; see HarvestingMasks).
    uint32_t tensix_harvesting_mask = 0;
    uint32_t dram_harvesting_mask = 0;
    uint32_t eth_harvesting_mask = 0;
    uint32_t l2cpu_harvesting_mask = 0;
    uint32_t pcie_harvesting_mask = 0;
    // The simulator the host runs (its .so path or RTL build directory), so a client can report
    // what it is attached to. Empty from a host that predates the field.
    std::string simulator_path;
};

// Cluster topology a host serves in reply to a GetClusterDescriptor request; mirrors
// wire::SimulationServerClusterDescriptor.
struct SimulationServerClusterDescriptor {
    // 0 on success; nonzero signals a host-side failure.
    int32_t status = 0;
    // The host's cluster-descriptor YAML text, so the client can rebuild the full ClusterDescriptor.
    // Empty when the host has no cluster descriptor (client falls back to a mock from the device info).
    std::string yaml;
};

// Serialize a message to a FlatBuffers payload.
std::vector<uint8_t> encode(const SimulationServerRequest& request);
std::vector<uint8_t> encode(const SimulationServerResponse& response);
std::vector<uint8_t> encode(const SimulationServerDeviceInfo& device_info);
std::vector<uint8_t> encode(const SimulationServerClusterDescriptor& cluster_descriptor);

// Parse a message back from a FlatBuffers payload. The buffer is verified against the schema
// before any field is read (it comes off a socket, so it may be malformed or truncated); a bad
// or empty buffer throws error::RuntimeError rather than risking an out-of-bounds read.
SimulationServerRequest decode_request(const uint8_t* data, size_t size);
SimulationServerResponse decode_response(const uint8_t* data, size_t size);
SimulationServerDeviceInfo decode_device_info(const uint8_t* data, size_t size);
SimulationServerClusterDescriptor decode_cluster_descriptor(const uint8_t* data, size_t size);
SimulationServerRequest decode_request(const std::vector<uint8_t>& bytes);
SimulationServerResponse decode_response(const std::vector<uint8_t>& bytes);
SimulationServerDeviceInfo decode_device_info(const std::vector<uint8_t>& bytes);
SimulationServerClusterDescriptor decode_cluster_descriptor(const std::vector<uint8_t>& bytes);

}  // namespace tt::umd
