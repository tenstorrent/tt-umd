// SPDX-FileCopyrightText: © 2025 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#include "tt-umd/simulation/simulation_server_protocol.hpp"

#include <flatbuffers/flatbuffers.h>
#include <fmt/format.h>

#include "simulation_server_protocol_generated.h"
#include "tt-umd/utils/error.hpp"

namespace tt::umd {

namespace {

// Verifies a FlatBuffers payload against schema table T (the buffer is untrusted socket input, so
// this must run before any field access) and returns the parsed root. Throws on an empty, null,
// or malformed/truncated buffer.
template <typename T>
const T* verify_and_get_root(const uint8_t* data, size_t size, const char* what) {
    flatbuffers::Verifier verifier(data, size);
    if (data == nullptr || !verifier.VerifyBuffer<T>(nullptr)) {
        UMD_THROW(
            error::RuntimeError,
            fmt::format("Failed to verify simulation server protocol {} message ({} bytes)", what, size));
    }
    return flatbuffers::GetRoot<T>(data);
}

std::vector<uint8_t> to_bytes(const flatbuffers::FlatBufferBuilder& builder) {
    return std::vector<uint8_t>(builder.GetBufferPointer(), builder.GetBufferPointer() + builder.GetSize());
}

NocId decode_noc_id(uint8_t raw_noc_id) {
    switch (static_cast<NocId>(raw_noc_id)) {
        case NocId::NOC0:
        case NocId::NOC1:
        case NocId::SYSTEM_NOC:
            return static_cast<NocId>(raw_noc_id);
    }
    UMD_THROW(
        error::RuntimeError,
        fmt::format("Invalid NOC id {} in simulation server protocol request", static_cast<unsigned>(raw_noc_id)));
}

}  // namespace

std::vector<uint8_t> encode(const SimulationServerRequest& request) {
    // Reject out-of-range NocId values on encode too so a corrupt value never hits the wire.
    const uint8_t noc_id = static_cast<uint8_t>(decode_noc_id(static_cast<uint8_t>(request.noc_id)));
    flatbuffers::FlatBufferBuilder builder;
    auto data = builder.CreateVector(request.data);
    builder.Finish(wire::CreateSimulationServerRequest(
        builder,
        static_cast<wire::SimulationServerCommand>(request.command),
        request.x,
        request.y,
        request.address,
        request.size,
        data,
        noc_id));
    return to_bytes(builder);
}

std::vector<uint8_t> encode(const SimulationServerResponse& response) {
    flatbuffers::FlatBufferBuilder builder;
    auto data = builder.CreateVector(response.data);
    builder.Finish(wire::CreateSimulationServerResponse(builder, response.status, data));
    return to_bytes(builder);
}

std::vector<uint8_t> encode(const SimulationServerDeviceInfo& device_info) {
    flatbuffers::FlatBufferBuilder builder;
    auto yaml = builder.CreateString(device_info.soc_descriptor_yaml);
    // Left absent when empty rather than written as an empty string, so a message carrying no
    // simulator path is indistinguishable from one produced before the field existed. decode()
    // reads both as empty.
    auto simulator_path = device_info.simulator_path.empty() ? flatbuffers::Offset<flatbuffers::String>()
                                                             : builder.CreateString(device_info.simulator_path);
    builder.Finish(wire::CreateSimulationServerDeviceInfo(
        builder,
        device_info.status,
        device_info.arch,
        static_cast<wire::SimulationBackendType>(device_info.backend_type),
        yaml,
        device_info.noc_translation_enabled,
        device_info.tensix_harvesting_mask,
        device_info.dram_harvesting_mask,
        device_info.eth_harvesting_mask,
        device_info.l2cpu_harvesting_mask,
        device_info.pcie_harvesting_mask,
        simulator_path));
    return to_bytes(builder);
}

std::vector<uint8_t> encode(const SimulationServerClusterDescriptor& cluster_descriptor) {
    flatbuffers::FlatBufferBuilder builder;
    auto yaml = builder.CreateString(cluster_descriptor.yaml);
    builder.Finish(wire::CreateSimulationServerClusterDescriptor(builder, cluster_descriptor.status, yaml));
    return to_bytes(builder);
}

SimulationServerRequest decode_request(const uint8_t* data, size_t size) {
    const auto* fb = verify_and_get_root<wire::SimulationServerRequest>(data, size, "request");
    SimulationServerRequest request;
    request.command = static_cast<SimulationServerCommand>(fb->command());
    request.x = fb->x();
    request.y = fb->y();
    request.address = fb->address();
    request.size = fb->size();
    if (fb->data() != nullptr) {
        request.data.assign(fb->data()->begin(), fb->data()->end());
    }
    request.noc_id = decode_noc_id(fb->noc_id());
    return request;
}

SimulationServerResponse decode_response(const uint8_t* data, size_t size) {
    const auto* fb = verify_and_get_root<wire::SimulationServerResponse>(data, size, "response");
    SimulationServerResponse response;
    response.status = fb->status();
    if (fb->data() != nullptr) {
        response.data.assign(fb->data()->begin(), fb->data()->end());
    }
    return response;
}

SimulationServerDeviceInfo decode_device_info(const uint8_t* data, size_t size) {
    const auto* fb = verify_and_get_root<wire::SimulationServerDeviceInfo>(data, size, "device info");
    SimulationServerDeviceInfo info;
    info.status = fb->status();
    info.arch = fb->arch();
    info.backend_type = static_cast<SimulationBackendType>(fb->backend_type());
    if (fb->soc_descriptor_yaml() != nullptr) {
        info.soc_descriptor_yaml = fb->soc_descriptor_yaml()->str();
    }
    info.noc_translation_enabled = fb->noc_translation_enabled();
    info.tensix_harvesting_mask = fb->tensix_harvesting_mask();
    info.dram_harvesting_mask = fb->dram_harvesting_mask();
    info.eth_harvesting_mask = fb->eth_harvesting_mask();
    info.l2cpu_harvesting_mask = fb->l2cpu_harvesting_mask();
    info.pcie_harvesting_mask = fb->pcie_harvesting_mask();
    if (fb->simulator_path() != nullptr) {
        info.simulator_path = fb->simulator_path()->str();
    }
    return info;
}

SimulationServerClusterDescriptor decode_cluster_descriptor(const uint8_t* data, size_t size) {
    const auto* fb = verify_and_get_root<wire::SimulationServerClusterDescriptor>(data, size, "cluster descriptor");
    SimulationServerClusterDescriptor cluster_descriptor;
    cluster_descriptor.status = fb->status();
    if (fb->yaml() != nullptr) {
        cluster_descriptor.yaml = fb->yaml()->str();
    }
    return cluster_descriptor;
}

SimulationServerRequest decode_request(const std::vector<uint8_t>& bytes) {
    return decode_request(bytes.data(), bytes.size());
}

SimulationServerResponse decode_response(const std::vector<uint8_t>& bytes) {
    return decode_response(bytes.data(), bytes.size());
}

SimulationServerDeviceInfo decode_device_info(const std::vector<uint8_t>& bytes) {
    return decode_device_info(bytes.data(), bytes.size());
}

SimulationServerClusterDescriptor decode_cluster_descriptor(const std::vector<uint8_t>& bytes) {
    return decode_cluster_descriptor(bytes.data(), bytes.size());
}

}  // namespace tt::umd
