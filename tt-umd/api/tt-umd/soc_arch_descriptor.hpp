// SPDX-FileCopyrightText: (c) 2025 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <tuple>
#include <unordered_map>
#include <vector>

#include "tt-umd/types/arch.hpp"
#include "tt-umd/types/core_coordinates.hpp"
#include "tt-umd/types/xy_pair.hpp"

namespace tt {
enum class CoreType;
}  // namespace tt

namespace YAML {
class Node;
}

namespace tt::umd {

/**
 * Which address table a Grendel or Quasar package uses.
 *
 * ChipletLocal is the chiplet-local AXI map behind chippy. FullPackage is the qsr.s1 NOC address
 * translation table. A descriptor that omits the key is FullPackage, which is what the Quasar
 * simulation descriptors already are.
 */
enum class GrendelAddressSpace {
    FullPackage,
    ChipletLocal,
};

// D2D port on one DRAM chiplet that reaches another DRAM chiplet's SPA instance.
struct DramChipletD2dRoute {
    uint32_t peer_instance = 0;
    uint32_t d2d = 0;
};

// One DRAM channel's place in the package. channel is the UMD DRAM channel, instance is the SPA
// DRAM chiplet number, and chiplet is the chippy id ("m0"). These are not implied by the channel index.
// tap is the JTAG chain index from the chippy package config, not the digits of the chiplet id.
// Either every channel has a tap or none does.
struct DramChipletChannel {
    uint32_t channel = 0;
    uint32_t instance = 0;
    std::string chiplet;
    std::optional<uint32_t> tap;
    std::vector<DramChipletD2dRoute> routes;
};

// One ethernet core on the Peripheral I/O chiplet. coord is a package-local UMD handle, the same kind a
// DRAM chiplet core uses. hsio is the HSIO tile, and eth_cce is which CCE region on that tile. The
// handle is not a package NOC coordinate, and neither index is a package SPA address.
struct EtherChipletCore {
    tt_xy_pair coord = tt_xy_pair(0, 0);
    uint32_t hsio = 0;
    uint32_t eth_cce = 0;
};

// The Peripheral I/O chiplet of the package. An empty chiplet means the descriptor has none.
// tap is the JTAG chain index from the chippy package config, not the digits of the chiplet id.
// A core's chiplet-local SRAM is local_window + hsio * tile_stride + eth_cce * eth_l1_size.
// tap, local_window, tile_stride, and cores are recorded together, and cores is the eth list
// in the same order.
// Each CCE of an HSIO tile is its own ethernet core: eth_cce 0 and 1 are two cores with the same hsio.
struct EtherChiplet {
    std::string chiplet;
    std::optional<uint32_t> tap;
    std::optional<uint64_t> local_window;
    std::optional<uint64_t> tile_stride;
    std::vector<EtherChipletCore> cores;
};

//! CoreDescriptor contains information regarding a single core on the SOC.
struct CoreDescriptor {
    tt_xy_pair coord = tt_xy_pair(0, 0);
    CoreType type;

    std::size_t l1_size = 0;
};

// SocArchDescriptor contains the static, architecture-determined properties of a chip.
// This data is identical for every chip of a given architecture and does not depend on
// per-chip runtime state like harvesting masks or NOC translation settings.
class SocArchDescriptor {
public:
    virtual ~SocArchDescriptor() = default;

    // Create from architecture enum (uses hardcoded constants).
    SocArchDescriptor(tt::ARCH arch);

    // Create from a YAML SoC descriptor file.
    SocArchDescriptor(const std::string& soc_descriptor_path);

    // Populates the descriptor with the topology data selected at construction (architecture
    // constants or the YAML file) and rebuilds the derived data. The constructors invoke it
    // non-virtually (virtual dispatch does not reach derived overrides during base construction),
    // so it always runs this class' population. It is virtual to reserve an override point for
    // future TTDeviceModel compositions, which would invoke init() explicitly on a fully
    // constructed object rather than rely on the base constructor.
    virtual void init();

    // Helpers for extracting info from a YAML descriptor file without fully constructing.
    static tt::ARCH get_arch_from_path(const std::string& soc_descriptor_path);
    static tt_xy_pair get_grid_size_from_path(const std::string& soc_descriptor_path);

    // Calculate grid size from a list of cores.
    static tt_xy_pair calculate_grid_size(const std::vector<tt_xy_pair>& cores);

    // Architecture.
    tt::ARCH get_arch() const { return arch_; }

    // Full NOC grid size (unharvested).
    const tt_xy_pair& get_grid_size() const { return grid_size_; }

    // Core locations in NOC0 coordinates.
    const std::vector<tt_xy_pair>& get_tensix_cores() const { return tensix_cores_; }

    const std::vector<std::vector<tt_xy_pair>>& get_dram_cores() const { return dram_cores_; }

    const std::vector<tt_xy_pair>& get_eth_cores() const { return eth_cores_; }

    const std::vector<tt_xy_pair>& get_firmware_cores() const { return firmware_cores_; }

    const std::vector<tt_xy_pair>& get_pcie_cores() const { return pcie_cores_; }

    const std::vector<tt_xy_pair>& get_router_cores() const { return router_cores_; }

    const std::vector<tt_xy_pair>& get_security_cores() const { return security_cores_; }

    const std::vector<tt_xy_pair>& get_l2cpu_cores() const { return l2cpu_cores_; }

    const std::vector<tt_xy_pair>& get_dispatch_cores() const { return dispatch_cores_; }

    const std::vector<tt_xy_pair>& get_smc_cores() const { return smc_cores_; }

    GrendelAddressSpace get_grendel_address_space() const { return grendel_address_space_; }

    // Empty when the descriptor omits dram_chiplet_channels (Quasar simulation). Otherwise one entry per
    // DRAM channel, stored so index == channel.
    const std::vector<DramChipletChannel>& get_dram_chiplet_channels() const { return dram_chiplet_channels_; }

    // Empty chiplet when the descriptor omits ether_chiplet.
    const EtherChiplet& get_ether_chiplet() const { return ether_chiplet_; }

    // Memory sizes.
    uint32_t get_worker_l1_size() const { return worker_l1_size_; }

    uint32_t get_eth_l1_size() const { return eth_l1_size_; }

    uint64_t get_dram_bank_size() const { return dram_bank_size_; }

    // NOC0 to NOC1 coordinate translation tables.
    const std::vector<uint32_t>& get_noc0_x_to_noc1_x() const { return noc0_x_to_noc1_x_; }

    const std::vector<uint32_t>& get_noc0_y_to_noc1_y() const { return noc0_y_to_noc1_y_; }

    // Feature versions (populated from YAML; zero when created from arch enum).
    int get_overlay_version() const { return overlay_version_; }

    int get_unpacker_version() const { return unpacker_version_; }

    int get_dst_size_alignment() const { return dst_size_alignment_; }

    int get_packer_version() const { return packer_version_; }

    // IP variant, or std::nullopt for the default design of the arch.
    std::optional<tt::IpVariant> get_ip_variant() const { return ip_variant_; }

    // TRISC sizes.
    const std::vector<std::size_t>& get_trisc_sizes() const { return trisc_sizes_; }

    // Path to the source YAML descriptor file (empty when created from arch enum).
    const std::string& get_device_descriptor_file_path() const { return device_descriptor_file_path_; }

    // Derived data, computed at construction time.

    // Core descriptor map (NOC0 coord -> CoreDescriptor).
    const std::unordered_map<tt_xy_pair, CoreDescriptor>& get_cores() const { return cores_; }

    // Worker grid size (computed from tensix core locations).
    const tt_xy_pair& get_worker_grid_size() const { return worker_grid_size_; }

    // Channel maps.
    const std::unordered_map<tt_xy_pair, std::tuple<int, int>>& get_dram_core_channel_map() const {
        return dram_core_channel_map_;
    }

    const std::unordered_map<tt_xy_pair, int>& get_ethernet_core_channel_map() const {
        return ethernet_core_channel_map_;
    }

private:
    SocArchDescriptor() = default;

    // Build derived data (cores map, channel maps, worker_grid_size) from core location vectors.
    void build_derived_data();

    // Load from YAML node.
    void load_from_yaml(YAML::Node& device_descriptor_yaml);

    // Helper for YAML parsing.
    static std::vector<tt_xy_pair> convert_to_tt_xy_pair(const std::vector<std::string>& core_strings);
    static std::vector<std::vector<tt_xy_pair>> convert_dram_cores_from_yaml(
        YAML::Node& device_descriptor_yaml, const std::string& dram_core = "dram");

    tt::ARCH arch_;
    tt_xy_pair grid_size_;
    std::vector<tt_xy_pair> tensix_cores_;
    std::vector<std::vector<tt_xy_pair>> dram_cores_;
    std::vector<tt_xy_pair> eth_cores_;
    std::vector<tt_xy_pair> firmware_cores_;
    std::vector<tt_xy_pair> pcie_cores_;
    std::vector<tt_xy_pair> router_cores_;
    std::vector<tt_xy_pair> security_cores_;
    std::vector<tt_xy_pair> l2cpu_cores_;
    std::vector<tt_xy_pair> dispatch_cores_;
    std::vector<tt_xy_pair> smc_cores_;
    GrendelAddressSpace grendel_address_space_ = GrendelAddressSpace::FullPackage;
    std::vector<DramChipletChannel> dram_chiplet_channels_;
    EtherChiplet ether_chiplet_;
    uint32_t worker_l1_size_ = 0;
    uint32_t eth_l1_size_ = 0;
    uint64_t dram_bank_size_ = 0;
    std::vector<uint32_t> noc0_x_to_noc1_x_;
    std::vector<uint32_t> noc0_y_to_noc1_y_;
    int overlay_version_ = 0;
    int unpacker_version_ = 0;
    int dst_size_alignment_ = 0;
    int packer_version_ = 0;
    std::optional<tt::IpVariant> ip_variant_;
    std::vector<std::size_t> trisc_sizes_;
    std::string device_descriptor_file_path_;
    std::unordered_map<tt_xy_pair, CoreDescriptor> cores_;
    tt_xy_pair worker_grid_size_;
    std::unordered_map<tt_xy_pair, std::tuple<int, int>> dram_core_channel_map_;
    std::unordered_map<tt_xy_pair, int> ethernet_core_channel_map_;
};

}  // namespace tt::umd
