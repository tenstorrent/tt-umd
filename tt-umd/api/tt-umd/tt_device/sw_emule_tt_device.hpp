// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <unordered_map>

#include "tt-umd/tt_device/tt_device.hpp"
#include "tt-umd/types/xy_pair.hpp"

namespace tt_emule {
class Core;
}  // namespace tt_emule

namespace tt::umd {

class SocDescriptor;
class SWEmuleDeviceMemory;
class SWEmuleTTDeviceModel;
class HostMemChannels;
class SimulationSysmemManager;

// TRANSLATED Tensix core -> worker-pool slot, in the SoC descriptor's deterministic order.
//
// A free function: a rank resolving a fabric write into a chip another process owns has that chip's SocDescriptor
// but no device for it, and must derive the same layout to index the peer's shared segment.
std::unordered_map<tt_xy_pair, size_t> build_worker_slot_map(const SocDescriptor& soc_descriptor);

/**
 * A chip tt-emule emulates in this process. The device owns the emulated memory: one tt_emule::Core per core, worker
 * L1 carved out of one pool at slots the SoC descriptor fixes, so a slot index is an identity another process can
 * resolve when the pool is shared (TT_EMULE_CHIP_SHM). Host memory is laid out as a simulated device's.
 */
class SWEmuleTTDevice : public TTDevice {
public:
    // chip_uid is the chip's globally stable unique id, which names the shared L1 segment under TT_EMULE_CHIP_SHM. It
    // must not be the ChipId, which each process renumbers from 0 for its visible chips, and it is std::nullopt when
    // the chip has no stable identity: an id synthesized per process would name a colliding segment.
    explicit SWEmuleTTDevice(
        const SocDescriptor& soc_descriptor,
        std::optional<uint64_t> chip_uid = std::nullopt,
        uint32_t num_host_mem_channels = 0);
    ~SWEmuleTTDevice() override;

    SimulationSysmemManager* get_sysmem_manager() override;

    // A host polling the device lets the emulated chip run, as a simulator's clock does.
    void advance_device_execution() override;

    // The host-memory channels the device was built with, inside its system memory.
    const HostMemChannels* get_host_mem_channels();

    // The host address behind the NOC address of a live buffer from get_system_memory_allocator(), or nullptr. An
    // emulated core's access to host memory resolves through this.
    void* get_mapped_host_ptr(uint64_t noc_addr);

    uint32_t l1_size() const;
    uint64_t dram_bank_size() const;

    // The backing of a worker core in TRANSLATED coordinates, created on first use.
    tt_emule::Core* get_core(tt_xy_pair translated_core_xy);

    // The single backing of a DRAM channel, which every NOC endpoint of the channel reaches.
    tt_emule::Core* get_dram_channel_backing(uint32_t channel);

    // Pool slot of a worker core in TRANSLATED coordinates, or nullopt if it has none.
    std::optional<size_t> slot_of(tt_xy_pair translated_core_xy) const;

    // Slots in the worker pool; times the pool's slot size this is the shared segment's exact size.
    size_t num_pool_slots() const;

    // The harvesting masks as they name this chip's shared segment.
    uint64_t shm_harvest_mask() const;

private:
    // Taken before the TTDevice base owns the model, so the device keeps a typed view of it.
    struct ModelHandle {
        explicit ModelHandle(std::unique_ptr<SWEmuleTTDeviceModel> sw_emule_model);

        SWEmuleTTDeviceModel* sw_emule_model;
        std::unique_ptr<TTDeviceModel> model;
    };

    SWEmuleTTDevice(ModelHandle model, const SocDescriptor& soc_descriptor);

    SWEmuleTTDeviceModel* sw_emule_model_;
};

}  // namespace tt::umd
