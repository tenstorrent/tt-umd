/*
 * SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "tt_device/protocol/remote_protocol.hpp"

#include <fmt/format.h>

#include <limits>
#include <optional>
#include <tt-logger/tt-logger.hpp>
#include <utility>

#include "register_access.hpp"
#include "simulation/simulation_backend.hpp"
#include "tt-umd/arch/wormhole_implementation.hpp"
#include "tt-umd/simulation/simulation_server_protocol.hpp"
#include "tt-umd/tt_device/ethernet_broadcast.hpp"
#include "tt-umd/tt_device/remote_communication.hpp"
#include "tt-umd/tt_device/tt_device.hpp"
#include "tt-umd/types/arch.hpp"
#include "tt-umd/types/noc_id.hpp"
#include "tt-umd/utils/error.hpp"

namespace tt::umd {

namespace {

// TTSim's Ethernet firmware writes a broadcast to every Tensix of the targeted chip and ignores the exclusion masks.
bool ethernet_broadcast_ignores_exclusion_masks(TTDevice& gateway) {
    const std::optional<SimulationBackend::DeviceConnection> connection =
        simulation_backend().get_device_connection(gateway);
    return connection.has_value() && connection->backend == SimulationBackendType::TTSIM;
}

// The remote wire API carries the size as uint32_t; reject a transfer that would wrap instead of
// silently skipping or truncating it.
uint32_t to_wire_size(size_t size) {
    UMD_ASSERT(
        size <= std::numeric_limits<uint32_t>::max(),
        error::RuntimeError,
        fmt::format("Remote transfer size {} exceeds the protocol maximum of {} bytes", size, UINT32_MAX));
    return static_cast<uint32_t>(size);
}

}  // namespace

RemoteProtocol::RemoteProtocol(std::unique_ptr<RemoteCommunication> remote_communication) :
    remote_communication_(std::move(remote_communication)) {}

void RemoteProtocol::write_data(
    const void* mem_ptr,
    tt_xy_pair core,
    uint64_t addr,
    size_t size,
    NocId noc_id,
    [[maybe_unused]] IoOrdering ordering) {
    remote_communication_->write_to_non_mmio(core, mem_ptr, addr, to_wire_size(size), noc_id, noc_id);
}

void RemoteProtocol::read_data(
    void* mem_ptr, tt_xy_pair core, uint64_t addr, size_t size, NocId noc_id, [[maybe_unused]] IoOrdering ordering) {
    remote_communication_->read_non_mmio(core, mem_ptr, addr, to_wire_size(size), noc_id, noc_id);
}

void RemoteProtocol::write_ctrl(
    const void* mem_ptr, tt_xy_pair core, uint64_t addr, size_t size, NocId noc_id, RegisterAccessWidth width) {
    write_registers_individually(*this, mem_ptr, core, addr, size, noc_id, width);
}

void RemoteProtocol::read_ctrl(
    void* mem_ptr, tt_xy_pair core, uint64_t addr, size_t size, NocId noc_id, RegisterAccessWidth width) {
    read_registers_individually(*this, mem_ptr, core, addr, size, noc_id, width);
}

bool RemoteProtocol::write_to_core_range(
    const void* mem_ptr,
    tt_xy_pair core_start,
    tt_xy_pair core_end,
    uint64_t address,
    size_t size_in_bytes,
    NocId noc_id) {
    // Construct EthernetBroadcast lazily on the first use. During the constructor the sysmem might not be set yet.
    if (ethernet_broadcast_ == nullptr && remote_communication_->has_host_mem_channels() &&
        remote_communication_->get_local_device()->get_arch() == tt::ARCH::WORMHOLE_B0) {
        ethernet_broadcast_ = std::make_unique<EthernetBroadcast>(remote_communication_.get());
    }

    // If it is still not constructor, report failure by returning false.
    if (ethernet_broadcast_ == nullptr) {
        return false;
    }

    const bool use_translated_coords = core_start.x >= wormhole::tensix_translated_coordinate_start_x;

    std::set<size_t> rows_to_exclude;
    std::set<size_t> columns_to_exclude;

    if (!use_translated_coords) {
        // NOC0 coordinates: only the full tensix grid is supported.
        // Tensix grid is in range 1,1 to 9,11 as defined in wormhole_implementation.hpp.
        if (core_start.x > 1 || core_start.y > 1 || core_end.x < 9 || core_end.y < 11) {
            log_debug(
                LogUMD,
                "write_to_core_range: partial NOC0 range not supported for ethernet broadcast, falling back to "
                "unicast");
            return false;
        }
        // Always filter out the non-TENSIX cores.
        rows_to_exclude = {0, 6};
        columns_to_exclude = {0, 5};
    } else {
        // Translated coordinates only land correctly when NOC translation is enabled; otherwise the translated grid
        // is meaningless. Fall back to unicast rather than broadcasting to the wrong cores.
        if (!remote_communication_->get_local_device()->get_noc_translation_enabled()) {
            log_debug(
                LogUMD,
                "write_to_core_range: NOC translation is not enabled, translated ethernet broadcast not supported, "
                "falling back to unicast");
            return false;
        }
        // A gateway that ignores the exclusion masks is given only ranges that span the whole Tensix grid.
        const bool spans_tensix_grid =
            core_start.x <= wormhole::tensix_translated_coordinate_start_x &&
            core_start.y <= wormhole::tensix_translated_coordinate_start_y &&
            core_end.x >= wormhole::tensix_translated_coordinate_start_x + wormhole::TENSIX_GRID_SIZE.x - 1 &&
            core_end.y >= wormhole::tensix_translated_coordinate_start_y + wormhole::TENSIX_GRID_SIZE.y - 1;
        if (!spans_tensix_grid &&
            ethernet_broadcast_ignores_exclusion_masks(*remote_communication_->get_local_device())) {
            log_debug(
                LogUMD,
                "write_to_core_range: TTSim broadcasts to the whole Tensix grid, falling back to unicast for a partial "
                "range");
            return false;
        }
        // Always filter out the non-TENSIX cores.
        rows_to_exclude = {16, 17};
        columns_to_exclude = {16, 17};
        // Translated coordinates: exclude loop indices for any translated address outside [core_start, core_end].
        for (auto translated_x = wormhole::translated_coordinate_start_x;
             translated_x < wormhole::translated_coordinate_start_x + wormhole::GRID_SIZE.x;
             ++translated_x) {
            if (translated_x < core_start.x || translated_x > core_end.x) {
                columns_to_exclude.insert(translated_x);
            }
        }
        for (auto translated_y = wormhole::translated_coordinate_start_y;
             translated_y < wormhole::translated_coordinate_start_y + wormhole::GRID_SIZE.y;
             ++translated_y) {
            if (translated_y < core_start.y || translated_y > core_end.y) {
                rows_to_exclude.insert(translated_y);
            }
        }
    }

    ethernet_broadcast_->broadcast_write_to_cluster(
        mem_ptr, size_in_bytes, address, {}, rows_to_exclude, columns_to_exclude, use_translated_coords);

    return true;
}

int RemoteProtocol::get_mmio_id() { return remote_communication_->get_local_device()->get_communication_device_id(); }

RemoteCommunication* RemoteProtocol::get_remote_communication() { return remote_communication_.get(); }

void RemoteProtocol::wait_for_non_mmio_flush(NocId noc_id) { remote_communication_->wait_for_non_mmio_flush(noc_id); }

}  // namespace tt::umd
