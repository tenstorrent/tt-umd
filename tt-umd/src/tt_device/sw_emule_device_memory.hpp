// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <unordered_map>
#include <vector>

#include "tt-umd/soc_descriptor.hpp"
#include "tt-umd/types/noc_id.hpp"
#include "tt-umd/types/xy_pair.hpp"

namespace tt_emule {
class Core;
class L1Pool;
}  // namespace tt_emule

namespace tt::umd {

// The memory of a chip tt-emule emulates: one tt_emule::Core per core. Worker L1 is carved out of one L1Pool, at
// slots fixed by the SoC descriptor; each DRAM channel has a single backing; every other core gets its own mapping
// on first touch. Accesses reach it the way the NOC does, by a core's NOC coordinates.
class SWEmuleDeviceMemory {
public:
    SWEmuleDeviceMemory(const SocDescriptor& soc_descriptor, std::optional<uint64_t> chip_uid);
    ~SWEmuleDeviceMemory();

    SWEmuleDeviceMemory(const SWEmuleDeviceMemory&) = delete;
    SWEmuleDeviceMemory& operator=(const SWEmuleDeviceMemory&) = delete;

    // TRANSLATED Tensix core -> worker-pool slot, in the SoC descriptor's deterministic order.
    static std::unordered_map<tt_xy_pair, size_t> worker_slot_map(const SocDescriptor& soc_descriptor);

    // A host store into the core at xy, as named on noc. Past the core's memory the store reaches tt-emule's
    // register model when it has one.
    void write(tt_xy_pair xy, NocId noc, uint64_t addr, const void* src, size_t size);
    void read(tt_xy_pair xy, NocId noc, uint64_t addr, void* dst, size_t size);

    // Lets a tt-emule run make progress while the host polls the device, as a simulator's clock does.
    static void advance_execution();

    const SocDescriptor& get_soc_descriptor() const { return soc_descriptor_; }

    uint32_t l1_size() const { return l1_size_; }

    uint64_t dram_bank_size() const { return dram_bank_size_; }

    tt_emule::Core* get_core(tt_xy_pair translated_core_xy);
    tt_emule::Core* get_dram_channel_backing(uint32_t channel);
    std::optional<size_t> slot_of(tt_xy_pair translated_core_xy) const;
    size_t num_pool_slots() const;

    uint64_t shm_harvest_mask() const { return shm_harvest_mask_; }

private:
    // The backing a NOC access to xy reaches. A tile's names share one backing, so it is looked up by the tile's
    // TRANSLATED coordinate, and a DRAM endpoint by its channel.
    tt_emule::Core& resolve(tt_xy_pair xy, NocId noc);

    const SocDescriptor soc_descriptor_;
    const uint32_t l1_size_;
    const uint64_t dram_bank_size_;

    std::mutex core_mutex_;
    std::unique_ptr<tt_emule::L1Pool> worker_pool_;

    // Built once from the SoC descriptor, not on first touch: touch order differs between processes, and a shared
    // pool needs every process to give a core the same slot.
    std::unordered_map<tt_xy_pair, size_t> slot_of_;

    // Folded once, so the segment key and a peer's lookup cannot drift apart.
    uint64_t shm_harvest_mask_ = 0;

    std::unordered_map<tt_xy_pair, std::unique_ptr<tt_emule::Core>> cores_;
    std::unordered_map<uint32_t, tt_emule::Core*> dram_channel_core_;
    std::vector<std::unique_ptr<tt_emule::Core>> dram_backings_;
};

}  // namespace tt::umd
