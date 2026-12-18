// SPDX-FileCopyrightText: © 2025 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#include "topology/topology_discovery_blackhole.hpp"

#include <cstddef>
#include <memory>
#include <optional>
#include <set>
#include <tt-logger/tt-logger.hpp>
#include <utility>
#include <vector>

#include "firmware/erisc_firmware.hpp"
#include "tt-umd/arch/blackhole_implementation.hpp"
#include "tt-umd/firmware/firmware_info_provider.hpp"
#include "tt-umd/firmware/firmware_utils.hpp"
#include "tt-umd/firmware_telemetry/arc_telemetry_reader.hpp"
#include "tt-umd/soc_descriptor.hpp"
#include "tt-umd/topology/topology_discovery.hpp"
#include "tt-umd/topology/topology_discovery_options.hpp"
#include "tt-umd/tt_device/tt_device.hpp"
#include "tt-umd/types/blackhole_eth.hpp"
#include "tt-umd/types/cluster_descriptor_types.hpp"
#include "tt-umd/types/core_coordinates.hpp"
#include "tt-umd/types/telemetry.hpp"
#include "tt-umd/types/xy_pair.hpp"
#include "tt-umd/utils/error.hpp"
#include "tt-umd/utils/semver.hpp"

namespace tt::umd {
enum class IODeviceType;

std::unique_ptr<TTDevice> TopologyDiscoveryBlackhole::create_remote_device(
    std::optional<EthCoord> eth_coord,
    TTDevice* gateway_device,
    std::set<uint32_t> gateway_eth_channels,
    const std::shared_ptr<SocArchDescriptor>& soc_arch_descriptor) {
    return nullptr;
}

std::optional<EthCoord> TopologyDiscoveryBlackhole::get_local_eth_coord(TTDevice* tt_device, CoreCoord eth_core) {
    return std::nullopt;
}

std::optional<EthCoord> TopologyDiscoveryBlackhole::get_remote_eth_coord(TTDevice* tt_device, CoreCoord eth_core) {
    return std::nullopt;
}

uint64_t TopologyDiscoveryBlackhole::get_remote_board_id(TTDevice* tt_device, CoreCoord eth_core) {
    if (galaxy_mode) {
        return get_remote_asic_id(tt_device, eth_core);
    }

    uint32_t board_id_lo;
    tt_device->read_data(&board_id_lo, eth_core, 0x7CFE8, sizeof(board_id_lo), options.noc);

    uint32_t board_id_hi;
    tt_device->read_data(&board_id_hi, eth_core, 0x7CFE4, sizeof(board_id_hi), options.noc);

    return (static_cast<uint64_t>(board_id_hi) << 32) | board_id_lo;
}

uint64_t TopologyDiscoveryBlackhole::get_local_board_id(TTDevice* tt_device, CoreCoord eth_core) {
    if (galaxy_mode) {
        return get_local_asic_id(tt_device, eth_core);
    }

    uint32_t board_id_lo;
    tt_device->read_data(&board_id_lo, eth_core, 0x7CFC8, sizeof(board_id_lo), options.noc);

    uint32_t board_id_hi;
    tt_device->read_data(&board_id_hi, eth_core, 0x7CFC4, sizeof(board_id_hi), options.noc);

    return (static_cast<uint64_t>(board_id_hi) << 32) | board_id_lo;
}

uint64_t TopologyDiscoveryBlackhole::get_local_asic_id(TTDevice* tt_device, CoreCoord eth_core) {
    if (galaxy_mode) {
        uint32_t asic_id_hi;
        tt_device->read_data(&asic_id_hi, eth_core, 0x7CFD4, sizeof(asic_id_hi), options.noc);

        uint32_t asic_id_lo;
        tt_device->read_data(&asic_id_lo, eth_core, 0x7CFD8, sizeof(asic_id_lo), options.noc);

        return ((uint64_t)asic_id_hi << 32) | asic_id_lo;
    }

    uint64_t board_id = get_local_board_id(tt_device, eth_core);
    uint8_t asic_location;
    tt_device->read_data(&asic_location, eth_core, 0x7CFC1, sizeof(asic_location), options.noc);

    return mangle_asic_id(board_id, asic_location);
}

uint64_t TopologyDiscoveryBlackhole::get_remote_asic_id(TTDevice* tt_device, CoreCoord eth_core) {
    if (galaxy_mode) {
        uint32_t asic_id_hi;
        tt_device->read_data(&asic_id_hi, eth_core, 0x7CFF4, sizeof(asic_id_hi), options.noc);

        uint32_t asic_id_lo;
        tt_device->read_data(&asic_id_lo, eth_core, 0x7CFF8, sizeof(asic_id_lo), options.noc);

        return ((uint64_t)asic_id_hi << 32) | asic_id_lo;
    }

    uint64_t board_id = get_remote_board_id(tt_device, eth_core);
    uint8_t asic_location;
    tt_device->read_data(&asic_location, eth_core, 0x7CFE1, sizeof(asic_location), options.noc);

    return mangle_asic_id(board_id, asic_location);
}

uint32_t TopologyDiscoveryBlackhole::get_remote_eth_channel(TTDevice* tt_device, CoreCoord local_eth_core) {
    uint8_t remote_eth_channel = 0;
    tt_device->read_data(&remote_eth_channel, local_eth_core, 0x7CFE2, sizeof(remote_eth_channel), options.noc);
    return remote_eth_channel;
}

uint32_t TopologyDiscoveryBlackhole::get_logical_remote_eth_channel(TTDevice* tt_device, CoreCoord local_eth_core) {
    uint8_t remote_logical_eth_id;
    tt_device->read_data(&remote_logical_eth_id, local_eth_core, 0x7CFE3, sizeof(remote_logical_eth_id), options.noc);

    // For FW Versions older than 18.12.0, querying remote eth channels in logical space is only supported
    // for P150 Board Types (with a  SW workaround).
    if (first_fw_bundle_version >= FirmwareBundleVersion(18, 12, 0)) {
        return remote_logical_eth_id;
    }
    if (tt_device->get_chip_info(options.noc).board_type != BoardType::P150) {
        UMD_THROW(
            error::RuntimeError,
            "Querying Logical Eth Channels on a Remote Host is only supported for P150 Board Types.");
    }
    // Adding 4 here, since for P150, the logical eth chan id stored at address 0x7CFE3 hides
    // the first 4 ethernet channels (these channels are using SerDes for PCIe)
    // These channels are visible to UMD, and are thus accounted for in this API.
    return remote_logical_eth_id + 4;
}

bool TopologyDiscoveryBlackhole::is_using_eth_coords() { return false; }

uint64_t TopologyDiscoveryBlackhole::mangle_asic_id(uint64_t board_id, uint8_t asic_location) {
    return ((board_id << 5) | (asic_location & 0x1F));
}

void TopologyDiscoveryBlackhole::patch_eth_connections() {
    std::set<std::pair<std::pair<uint64_t, uint32_t>, std::pair<uint64_t, uint32_t>>> ethernet_connections_fixed;
    for (auto& eth_connections_original : ethernet_connections) {
        auto& [local_device, local_channel] = eth_connections_original.first;
        auto& [remote_device, remote_channel] = eth_connections_original.second;

        TTDevice* remote_device_ptr = get_tt_device(remote_device);

        auto eth_core_noc0 = blackhole::ETH_CORES_NOC0[remote_channel];
        CoreCoord eth_core_coord = CoreCoord(eth_core_noc0.x, eth_core_noc0.y, CoreType::ETH, CoordSystem::NOC0);
        CoreCoord logical_coord =
            remote_device_ptr->get_soc_descriptor().translate_coord_to(eth_core_coord, CoordSystem::LOGICAL);

        ethernet_connections_fixed.insert({{local_device, local_channel}, {remote_device, logical_coord.y}});
    }

    ethernet_connections.clear();
    for (auto& eth_connections_fixed : ethernet_connections_fixed) {
        auto& [local_device, local_channel] = eth_connections_fixed.first;
        auto& [remote_device, remote_channel] = eth_connections_fixed.second;
        ethernet_connections.push_back({{local_device, local_channel}, {remote_device, remote_channel}});
    }
}

void TopologyDiscoveryBlackhole::init_first_device(TTDevice* tt_device) {
    const BoardType board_type = tt_device->get_board_type();
    // Galaxy 2 board IDs aren't guaranteed unique per chip (the legacy ID drops a serial digit), so like 6U it
    // identifies chips by the ASIC IDs ethernet firmware writes into eth L1.
    galaxy_mode = board_type == BoardType::UBB_BLACKHOLE || board_type == BoardType::UBB_BLACKHOLE_CF ||
                  board_type == BoardType::UBB_BLACKHOLE_2;
}

uint64_t TopologyDiscoveryBlackhole::get_unconnected_device_id(TTDevice* tt_device) {
    uint32_t asic_id_lo =
        tt_device->get_firmware_telemetry_reader()->read_entry(TelemetryTag::ASIC_ID_LOW, options.noc);
    uint32_t asic_id_hi =
        tt_device->get_firmware_telemetry_reader()->read_entry(TelemetryTag::ASIC_ID_HIGH, options.noc);
    return (static_cast<uint64_t>(asic_id_hi) << 32) | asic_id_lo;
}

uint32_t TopologyDiscoveryBlackhole::get_eth_heartbeat(TTDevice* tt_device, CoreCoord eth_core) {
    uint32_t heartbeat_value = 0;
    tt_device->read_data(
        &heartbeat_value,
        eth_core,
        blackhole::BOOT_RESULTS_ADDR + offsetof(blackhole::eth_status_t, heartbeat[0]),
        sizeof(uint32_t),
        options.noc);
    return heartbeat_value;
}

uint32_t TopologyDiscoveryBlackhole::get_eth_postcode(TTDevice* tt_device, CoreCoord eth_core) {
    uint32_t postcode = 0;
    tt_device->read_data(
        &postcode,
        eth_core,
        blackhole::BOOT_RESULTS_ADDR + offsetof(blackhole::eth_status_t, postcode),
        sizeof(uint32_t),
        options.noc);  // eth_status.postcode
    return postcode;
}

uint32_t TopologyDiscoveryBlackhole::get_execution_stage_breadcrumb(
    TTDevice* tt_device, CoreCoord eth_core, int erisc_no) {
    if (erisc_no < 0 || erisc_no >= 2) {
        UMD_THROW(error::RuntimeError, fmt::format("erisc_no must be 0 or 1, got {}", erisc_no));
    }
    uint32_t stage = 0;
    tt_device->read_data(
        &stage,
        eth_core,
        blackhole::BOOT_RESULTS_ADDR + offsetof(blackhole::eth_status_t, eth_fw_stage.stage[0]) +
            erisc_no * sizeof(uint32_t),
        sizeof(uint32_t),
        options.noc);
    return stage;
}

SemVer TopologyDiscoveryBlackhole::get_eth_fw_version_from_core(TTDevice* tt_device, CoreCoord eth_core) {
    uint8_t major = 0;
    uint8_t minor = 0;
    uint8_t patch = 0;
    tt_device->read_data(&major, eth_core, blackhole::ETH_FW_MAJOR_ADDR, sizeof(uint8_t), options.noc);
    tt_device->read_data(&minor, eth_core, blackhole::ETH_FW_MINOR_ADDR, sizeof(uint8_t), options.noc);
    tt_device->read_data(&patch, eth_core, blackhole::ETH_FW_PATCH_ADDR, sizeof(uint8_t), options.noc);
    return SemVer(major, minor, patch);
}

void TopologyDiscoveryBlackhole::retrain_eth_cores() {
    log_debug(LogUMD, "Retraining ETH cores skipped for Blackhole.");
}

}  // namespace tt::umd
