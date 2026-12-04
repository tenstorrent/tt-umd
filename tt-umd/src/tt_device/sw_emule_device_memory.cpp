// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#include "tt_device/sw_emule_device_memory.hpp"

#include <cstdlib>
#include <cstring>
#include <exception>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <tt-logger/tt-logger.hpp>
#include <type_traits>
#include <utility>

#include "tt-umd/soc_descriptor.hpp"
#include "tt-umd/tt_device/sw_emule_tt_device.hpp"
#include "tt-umd/types/arch.hpp"
#include "tt-umd/types/cluster_descriptor_types.hpp"
#include "tt-umd/types/core_coordinates.hpp"
#include "tt-umd/utils/error.hpp"
#include "tt_emule/device.hpp"
#include "tt_emule/l1_pool.hpp"

// The tt-emule this builds against may predate parts of its API, so each optional part is detected rather than
// assumed: overload resolution prefers the int overload, which exists only when the member does.
namespace tt::umd::sw_emule_compat {
namespace {

// Empty/unset and "0" disable sharing; any other nonempty value requests it.
bool shared_pool_requested() {
    const char* value = std::getenv("TT_EMULE_CHIP_SHM");
    return value != nullptr && value[0] != '\0' && std::strcmp(value, "0") != 0;
}

template <typename Pool>
std::unique_ptr<Pool> make_shared_pool(size_t slots, uint64_t uid, uint64_t harvest_mask) {
    if constexpr (std::is_constructible_v<Pool, size_t, uint64_t, uint64_t>) {
        return std::make_unique<Pool>(slots, uid, harvest_mask);
    } else {
        UMD_THROW(error::RuntimeError, "SWEmuleTTDevice: this tt-emule dependency does not support TT_EMULE_CHIP_SHM");
    }
}

// A tt-emule that sizes the pool's slots from the worker L1 takes the size; an older one has fixed slots.
template <typename Pool>
std::unique_ptr<Pool> make_private_pool(size_t slots, size_t worker_l1_size) {
    if constexpr (std::is_constructible_v<Pool, size_t, size_t>) {
        return std::make_unique<Pool>(slots, worker_l1_size);
    } else {
        return std::make_unique<Pool>(slots);
    }
}

template <typename Pool>
std::unique_ptr<Pool> make_sized_shared_pool(size_t slots, size_t worker_l1_size, uint64_t uid, uint64_t harvest_mask) {
    if constexpr (std::is_constructible_v<Pool, size_t, size_t, uint64_t, uint64_t>) {
        return std::make_unique<Pool>(slots, worker_l1_size, uid, harvest_mask);
    } else {
        return make_shared_pool<Pool>(slots, uid, harvest_mask);
    }
}

template <typename Pool, typename = void>
struct HasSlotSize : std::false_type {};

template <typename Pool>
struct HasSlotSize<Pool, std::void_t<decltype(std::declval<const Pool&>().slot_size())>> : std::true_type {};

template <typename Pool>
size_t pool_slot_size(const Pool& pool) {
    if constexpr (HasSlotSize<Pool>::value) {
        return pool.slot_size();
    } else {
        return Pool::SLOT_SIZE;
    }
}

template <typename Pool, typename = void>
struct HasSharedPoolQuery : std::false_type {};

template <typename Pool>
struct HasSharedPoolQuery<Pool, std::void_t<decltype(std::declval<const Pool&>().is_shared())>> : std::true_type {};

template <typename Pool>
bool is_shared_pool(const Pool& pool) {
    if constexpr (HasSharedPoolQuery<Pool>::value) {
        return pool.is_shared();
    } else {
        return false;
    }
}

// A core that observes host writes (a kernel parked on a word the host stores) is told of each one.
template <typename Core>
auto notify_host_write(Core& core, uint64_t addr, size_t size, int) -> decltype(core.notify_host_write(addr, size)) {
    return core.notify_host_write(addr, size);
}

template <typename Core>
void notify_host_write(Core&, uint64_t, size_t, long) {}

template <typename Core>
auto notify_host_read(Core& core, uint64_t addr, size_t size, int) -> decltype(core.notify_host_read(addr, size)) {
    return core.notify_host_read(addr, size);
}

template <typename Core>
void notify_host_read(Core&, uint64_t, size_t, long) {}

template <typename Core>
auto notify_host_poll(int) -> decltype(Core::notify_host_poll()) {
    return Core::notify_host_poll();
}

template <typename Core>
void notify_host_poll(long) {}

// A core that scopes the catch-up to its own chip gets the target core; an older one, the chip-blind hook.
template <typename Core>
auto notify_host_write_begin(Core& core, int) -> decltype(core.notify_host_store_begin()) {
    return core.notify_host_store_begin();
}

template <typename Core>
auto notify_host_write_begin(Core&, long) -> decltype(Core::notify_host_write_begin()) {
    return Core::notify_host_write_begin();
}

template <typename Core>
void notify_host_write_begin(Core&, ...) {}

// An access that starts in the core's memory must end there, whichever tt-emule API serves it; one past the memory
// reaches the register model, which bounds its own blocks.
template <typename Core>
void check_memory_end(Core& core, uint64_t addr, size_t size) {
    UMD_ASSERT(
        addr >= core.l1_size() || size <= core.l1_size() - addr,
        error::RuntimeError,
        "SWEmuleTTDevice: access at " + std::to_string(addr) + " of " + std::to_string(size) +
            " bytes runs past the core's memory");
}

// A core that models its register window takes the whole access; an older one has memory only, so the access is a
// copy within it.
template <typename Core>
auto core_write(Core& core, uint64_t addr, const void* src, size_t size, int)
    -> decltype(core.access(addr, std::declval<void*>(), size, true)) {
    check_memory_end(core, addr, size);
    // access() takes one buffer type for both directions and only reads it on a write.
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-const-cast)
    return core.access(addr, const_cast<void*>(src), size, /*is_write=*/true);
}

template <typename Core>
auto core_read(Core& core, uint64_t addr, void* dst, size_t size, int)
    -> decltype(core.access(addr, dst, size, false)) {
    check_memory_end(core, addr, size);
    return core.access(addr, dst, size, /*is_write=*/false);
}

template <typename Core>
void check_in_memory(Core& core, uint64_t addr, size_t size) {
    UMD_ASSERT(
        addr <= core.l1_size() && size <= core.l1_size() - addr,
        error::RuntimeError,
        "SWEmuleTTDevice: access at " + std::to_string(addr) + " of " + std::to_string(size) +
            " bytes is outside the core's memory, and this tt-emule has no register window");
}

// The address is within the core's memory, so it fits the 32-bit offset an older tt-emule takes.
template <typename Core>
void core_write(Core& core, uint64_t addr, const void* src, size_t size, long) {
    check_in_memory(core, addr, size);
    std::memcpy(core.l1_ptr(static_cast<uint32_t>(addr)), src, size);
}

template <typename Core>
void core_read(Core& core, uint64_t addr, void* dst, size_t size, long) {
    check_in_memory(core, addr, size);
    std::memcpy(dst, core.l1_ptr(static_cast<uint32_t>(addr)), size);
}

}  // namespace
}  // namespace tt::umd::sw_emule_compat

namespace tt::umd {

using namespace sw_emule_compat;

std::unordered_map<tt_xy_pair, size_t> build_worker_slot_map(const SocDescriptor& soc_descriptor) {
    // TRANSLATED, the naming a core's backing is looked up in. The descriptor's core order is a deterministic walk,
    // so this map is identical in every process given the same descriptor and harvesting masks, which is what makes
    // a slot index a portable identity.
    const auto tensix = soc_descriptor.get_cores(tt::CoreType::TENSIX, CoordSystem::TRANSLATED);
    std::unordered_map<tt_xy_pair, size_t> slot_of;
    slot_of.reserve(tensix.size());
    for (size_t i = 0; i < tensix.size(); ++i) {
        slot_of[tt_xy_pair(tensix[i].x, tensix[i].y)] = i;
    }
    return slot_of;
}

namespace {

// The harvesting masks name the shared segment, because a peer rebuilds this chip's SocDescriptor from the segment
// name alone and that rebuild must be constructible: Blackhole rejects an eth mask harvesting neither 2 nor 14
// channels. Only the tensix mask moves the slot layout. The masks are packed into disjoint 20-bit fields rather than
// folded, so two different core lists cannot share a key; pcie/l2cpu are left out since they do not change the worker
// list.
uint64_t fold_harvest_masks(const HarvestingMasks& masks) {
    constexpr uint64_t FIELD_BITS = 20;
    constexpr uint64_t FIELD_MASK = (1ull << FIELD_BITS) - 1;
    const uint64_t tensix_mask = masks.tensix_harvesting_mask;
    const uint64_t dram_mask = masks.dram_harvesting_mask;
    const uint64_t eth_mask = masks.eth_harvesting_mask;
    UMD_ASSERT(
        tensix_mask <= FIELD_MASK && dram_mask <= FIELD_MASK && eth_mask <= FIELD_MASK,
        error::RuntimeError,
        "SWEmuleTTDevice: harvesting mask exceeds the " + std::to_string(FIELD_BITS) +
            "-bit field width of the shared-segment key; widen the key before sharing this chip");
    return tensix_mask | (dram_mask << FIELD_BITS) | (eth_mask << (2 * FIELD_BITS));
}

// The core xy names on noc. Translation can leave a core in its NOC coordinates (translation off, or the cores an
// architecture leaves untranslated, such as Wormhole's DRAM), so a candidate is kept only if the translation the
// sender ran maps it back to xy. A coordinate the descriptor does not name stays LITERAL.
CoreCoord core_at_noc_xy(const SocDescriptor& soc, tt_xy_pair xy, NocId noc) {
    const CoordSystem noc_system = (noc == NocId::NOC1) ? CoordSystem::NOC1 : CoordSystem::NOC0;
    for (CoordSystem system : {CoordSystem::TRANSLATED, noc_system}) {
        try {
            const CoreCoord candidate = soc.get_coord_at(xy, system);
            if (soc.translate_chip_coord_to_translated(candidate, noc) == xy) {
                return candidate;
            }
        } catch (const std::exception&) {
        }
    }
    return CoreCoord(xy, CoreType::TENSIX, CoordSystem::LITERAL);
}

}  // namespace

SWEmuleDeviceMemory::SWEmuleDeviceMemory(const SocDescriptor& soc_descriptor, std::optional<uint64_t> chip_uid) :
    soc_descriptor_(soc_descriptor),
    l1_size_(soc_descriptor.worker_l1_size),
    // The full bank: DRAM backings are ordinary overcommitted mappings, and Wormhole views address up to 1 GB into a
    // 2 GB bank.
    dram_bank_size_(soc_descriptor.dram_bank_size),
    slot_of_(build_worker_slot_map(soc_descriptor)),
    shm_harvest_mask_(fold_harvest_masks(soc_descriptor.harvesting_masks)) {
    // Only Tensix workers use the pool, so their count bounds it exactly; the pool sits in the scarce low-4 GB window.
    const size_t pool_size = slot_of_.size();
    if (shared_pool_requested()) {
        // A process-private pool is invisible to peers, so a run would silently drop every cross-rank write.
        UMD_ASSERT(
            chip_uid.has_value(),
            error::RuntimeError,
            "SWEmuleTTDevice: TT_EMULE_CHIP_SHM requests shared chip backing, but this chip has no unique id in the "
            "cluster descriptor; a peer rank could never attach its L1");
        worker_pool_ = make_sized_shared_pool<tt_emule::L1Pool>(
            pool_size, static_cast<size_t>(l1_size_), *chip_uid, shm_harvest_mask_);
    } else {
        worker_pool_ = make_private_pool<tt_emule::L1Pool>(pool_size, static_cast<size_t>(l1_size_));
    }
    // A worker L1 larger than the slot stride would overrun into the next core's slot.
    UMD_ASSERT(
        static_cast<size_t>(l1_size_) <= pool_slot_size(*worker_pool_),
        error::RuntimeError,
        "SWEmuleTTDevice: worker_l1_size " + std::to_string(l1_size_) + " exceeds the L1Pool slot stride " +
            std::to_string(pool_slot_size(*worker_pool_)) + "; adjacent cores' L1 would overlap");
}

// Out of line, where tt_emule::Core and L1Pool are complete.
SWEmuleDeviceMemory::~SWEmuleDeviceMemory() = default;

void SWEmuleDeviceMemory::write(tt_xy_pair xy, NocId noc, uint64_t addr, const void* src, size_t size) {
    // Nothing to store; past the core's memory a zero-length access would still reach the register model.
    if (size == 0) {
        return;
    }
    tt_emule::Core& core = resolve(xy, noc);
    // The device first catches up with the work it can already do, so the store does not overtake it.
    notify_host_write_begin(core, 0);
    core_write(core, addr, src, size, 0);
    if (addr < core.l1_size()) {
        notify_host_write(core, addr, size, 0);
    }
}

void SWEmuleDeviceMemory::read(tt_xy_pair xy, NocId noc, uint64_t addr, void* dst, size_t size) {
    if (size == 0) {
        return;
    }
    tt_emule::Core& core = resolve(xy, noc);
    // Work the device is still running first reaches the state silicon would have by now.
    notify_host_read(core, addr, size, 0);
    core_read(core, addr, dst, size, 0);
}

void SWEmuleDeviceMemory::advance_execution() { notify_host_poll<tt_emule::Core>(0); }

tt_emule::Core& SWEmuleDeviceMemory::resolve(tt_xy_pair xy, NocId noc) {
    const CoreCoord core = core_at_noc_xy(soc_descriptor_, xy, noc);
    if (core.core_type == CoreType::DRAM) {
        return *get_dram_channel_backing(static_cast<uint32_t>(soc_descriptor_.get_dram_channel_for_core(core).first));
    }
    const bool named = core.coord_system != CoordSystem::LITERAL;
    return *get_core(named ? soc_descriptor_.translate_coord_to(core, CoordSystem::TRANSLATED).to_pair() : xy);
}

std::optional<size_t> SWEmuleDeviceMemory::slot_of(tt_xy_pair translated_core_xy) const {
    auto it = slot_of_.find(translated_core_xy);
    return (it == slot_of_.end()) ? std::nullopt : std::optional<size_t>(it->second);
}

size_t SWEmuleDeviceMemory::num_pool_slots() const { return worker_pool_->num_slots(); }

// Every NOC endpoint of a channel addresses the same bank on silicon, so they all alias one backing: a noc=1 read
// sees a noc=0 or host write.
tt_emule::Core* SWEmuleDeviceMemory::get_dram_channel_backing(uint32_t channel) {
    std::lock_guard<std::mutex> lock(core_mutex_);
    auto it = dram_channel_core_.find(channel);
    if (it != dram_channel_core_.end()) {
        return it->second;
    }
    auto dram_core = std::make_unique<tt_emule::Core>(
        tt_emule::CoreCoord{channel, 0}, tt_emule::CoreRole::DRAM, static_cast<size_t>(dram_bank_size_));
    tt_emule::Core* raw_ptr = dram_core.get();
    dram_channel_core_[channel] = raw_ptr;
    dram_backings_.push_back(std::move(dram_core));
    return raw_ptr;
}

tt_emule::Core* SWEmuleDeviceMemory::get_core(tt_xy_pair translated_core_xy) {
    std::lock_guard<std::mutex> lock(core_mutex_);
    auto it = cores_.find(translated_core_xy);
    if (it != cores_.end()) {
        return it->second.get();
    }

    // Created on first touch, but at the core's pre-assigned slot: the backing address belongs to its identity.
    const tt_emule::CoreCoord coord{translated_core_xy.x, translated_core_xy.y};
    std::unique_ptr<tt_emule::Core> core;
    auto slot = slot_of_.find(translated_core_xy);
    if (slot != slot_of_.end()) {
        // A shared pool takes its slot count from the segment, so a peer that computed another layout under the same
        // key would leave this slot out of range.
        UMD_ASSERT(
            slot->second < worker_pool_->num_slots(),
            error::RuntimeError,
            "SWEmuleTTDevice: slot " + std::to_string(slot->second) + " for core (" +
                std::to_string(translated_core_xy.x) + "," + std::to_string(translated_core_xy.y) +
                ") is outside the " + std::to_string(worker_pool_->num_slots()) + "-slot worker pool");
        core = std::make_unique<tt_emule::Core>(
            coord, worker_pool_->slot_ptr(slot->second), static_cast<size_t>(l1_size_));
    } else {
        // Ethernet, PCIe and ARC cores have no slot. Only a shared pool makes that matter: peers cannot see the
        // private mapping.
        if (is_shared_pool(*worker_pool_)) {
            static std::once_flag warned;
            std::call_once(warned, [&]() {
                log_warning(
                    LogUMD,
                    "{} core ({},{}) has no slot in the SHARED worker pool; backing it with a private mmap that peer "
                    "ranks cannot see (warned once)",
                    tt::arch_to_str(soc_descriptor_.arch),
                    translated_core_xy.x,
                    translated_core_xy.y);
            });
        } else {
            log_debug(
                LogUMD,
                "core ({},{}) is not a pooled Tensix core; backing it with an individual mmap",
                translated_core_xy.x,
                translated_core_xy.y);
        }
        core = std::make_unique<tt_emule::Core>(coord, tt_emule::CoreRole::WORKER, static_cast<size_t>(l1_size_));
    }

    tt_emule::Core* raw_ptr = core.get();
    cores_[translated_core_xy] = std::move(core);
    return raw_ptr;
}

}  // namespace tt::umd
