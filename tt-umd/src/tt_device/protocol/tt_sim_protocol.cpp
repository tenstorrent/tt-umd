// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#include "tt_device/protocol/tt_sim_protocol.hpp"

#include <fmt/format.h>
#include <unistd.h>

#include <algorithm>
#include <limits>
#include <mutex>
#include <tt-logger/tt-logger.hpp>
#include <utility>

#include "pcie/io_window_reconfigure.hpp"
#include "pcie/simulation_tlb_allocator.hpp"
#include "pcie/tt_sim_tlb_handle.hpp"
#include "pcie/tt_sim_tlb_window.hpp"
#include "system_memory/simulation_sysmem_manager.hpp"
#include "tt-kmd-lib/pci_ids.h"
#include "tt-umd/simulation/simulation_client.hpp"
#include "tt-umd/simulation/tt_sim_communicator.hpp"
#include "tt-umd/soc_descriptor.hpp"
#include "tt-umd/types/arch.hpp"
#include "tt-umd/types/noc_id.hpp"
#include "tt-umd/utils/error.hpp"
#include "tt_device_model/simulation_tt_device_model.hpp"

namespace tt::umd {

TTSimProtocol::TTSimProtocol(
    const std::filesystem::path& simulator_directory,
    tt::ARCH arch,
    ChipId chip_id,
    size_t num_chips,
    std::optional<uint32_t> pci_bdf) :
    SimulationProtocol(arch, simulator_directory),
    // Pass chip_id and num_chips to the communicator. For a multi-chip cluster (num_chips > 1)
    // it uses shared-dlopen BDF mode: one libttsim image addressed per-chip by PCI device.
    // Single-chip loads the library on its own.
    communicator_(std::make_unique<TTSimCommunicator>(
        simulator_directory, static_cast<uint32_t>(chip_id), static_cast<uint32_t>(num_chips), pci_bdf)),
    chip_id_(chip_id) {
    // Host/local mode: the lifecycle drives the in-process .so backend (the communicator).
    setup_ = [this] { initialize_backend(); };
    teardown_ = [this] { communicator_->shutdown(); };
}

TTSimProtocol::TTSimProtocol(
    tt::ARCH arch, const std::filesystem::path& simulator_directory, std::unique_ptr<SimulationClient> client) :
    SimulationProtocol(arch, simulator_directory, std::move(client)) {
    // Client mode: the lifecycle drives the remote host over the socket.
    setup_ = [this] { attach_client(); };
    teardown_ = [this] { detach_client(); };
}

TTSimProtocol::~TTSimProtocol() {
    // Stop serving (and remove the socket) before tearing the backend down.
    stop_serving();
    // teardown_ is communicator_->shutdown() (host) or client_->detach() (client). The
    // destructor is implicitly noexcept, so this is best-effort -- a throw here would call
    // std::terminate during unwinding.
    if (!started_) {
        return;
    }
    try {
        teardown_();
    } catch (const std::exception& e) {
        log_warning(tt::LogEmulationDriver, "TTSim teardown failed: {}", e.what());
    }
}

void TTSimProtocol::start(SimulationTTDeviceModel& model) {
    model_ = &model;
    sysmem_manager_ = model.get_system_memory_allocator();
    setup_();
    started_ = true;
}

void TTSimProtocol::initialize_backend() {
    communicator_->initialize();
    initialize_sysmem_functions();
    communicator_->start_sim();
    // Read the PCI ID (first 32 bits of PCI config space).
    uint32_t pci_id = communicator_->pci_config_read32(0, 0);
    uint32_t vendor_id = pci_id & 0xFFFF;
    libttsim_pci_device_id = communicator_->pci_config_read32(0, 0) >> 16;
    log_info(
        tt::LogEmulationDriver,
        "TTSim chip_id={} PCI vendor_id=0x{:x} device_id=0x{:x}",
        chip_id_,
        vendor_id,
        libttsim_pci_device_id);
    UMD_ASSERT(vendor_id == TT_PCI_VENDOR_ID, error::RuntimeError, "Unexpected PCI vendor ID.");

    uint64_t bar0 = 0;
    uint64_t bar4 = 0;
    if ((libttsim_pci_device_id == TT_WORMHOLE_PCI_DEVICE_ID) ||
        (libttsim_pci_device_id == TT_BLACKHOLE_PCI_DEVICE_ID)) {
        bar0 = bar0_base();

        // BAR4 is a 64-bit memory BAR; its base address is split across two PCI config
        // registers -- 0x20 holds the low 32 bits, 0x24 holds the high 32 bits. The low 4 bits
        // of the low register encode BAR attributes (memory vs IO, prefetchable, 64-bit width)
        // and are masked off to leave the physical address.
        bar4 = communicator_->pci_config_read32(0, 0x20);
        bar4 |= uint64_t(communicator_->pci_config_read32(0, 0x24)) << 32;
        bar4 &= ~15ull;

        if (libttsim_pci_device_id == TT_WORMHOLE_PCI_DEVICE_ID) {
            tlb_region_size_ = 16 * 1024 * 1024;
        } else {
            tlb_region_size_ = 2 * 1024 * 1024;
        }
    }

    init_tlb_allocator(bar0, bar4);
    setup_cached_tlb_window();

    // The protocol is now usable: the backend is up, BAR bases are known, and the TLB window the
    // NOC path reads through exists. Handing the model its firmware here rather than at construction
    // is what lets the architecture firmware read this device through the same accesses silicon uses.
    mmio_id_ = process_local_mmio_id(static_cast<int>(chip_id_));
    model_->use_arch_device_firmware(*this);

    // Program this chip's outbound iATU exactly as UMD does on silicon (LocalChip::init_pcie_iatus):
    // one region per host-mem channel, mapping the NOC sysmem window onto this chip's distinct host
    // base. The simulator honors the iATU at DMA egress, so each chip's DMA lands in its own host
    // window by address alone -- no per-chip tag. region_size is the channel's actual mapping size
    // (WH channel 3 is 768 MiB, the rest 1 GiB); configure_iatu_region keeps the region base on the
    // fixed 1 GiB channel grid (matching SimulationSysmemManager's placement) and uses region_size only
    // to bound the limit, so a sub-1-GiB channel still starts at the right NOC offset.
    //
    // Programmed uniformly for single- and multi-chip: a single-chip sim simply has host_base 0, so
    // the mapping is an identity and routing degenerates to a no-op -- the init path is identical
    // regardless of num_chips. Requires a libttsim that models the BAR2 outbound iATU (WH, and BH as
    // of the multichip work), which is the behaviour of the stable simulator release.
    program_iatu_for_host_mem_channels();
}

void TTSimProtocol::program_iatu_for_host_mem_channels() {
    auto* sysmem = sysmem_manager_;
    if (arch_ != tt::ARCH::WORMHOLE_B0 && arch_ != tt::ARCH::BLACKHOLE) {
        return;
    }
    size_t nch = sysmem->get_num_host_mem_channels();
    for (size_t ch = 0; ch < nch; ch++) {
        HugepageMapping m = sysmem->get_hugepage_mapping(ch);
        configure_iatu_region(ch, m.physical_address, m.mapping_size);
    }
    const uint64_t arena_offset = sysmem->get_mapped_arena_offset();
    const uint64_t arena_size = sysmem->get_mapped_arena_size();
    if (arena_size > 0) {
        // Keep the arena above channels 0..3 and WH's silicon channel-3 slot 4.
        constexpr size_t MAPPED_ARENA_REGION = 5;
        configure_iatu_region_at(MAPPED_ARENA_REGION, arena_offset, sysmem->get_host_base() + arena_offset, arena_size);
    }
}

void TTSimProtocol::grow_host_mem_channels(uint32_t num_host_mem_channels) {
    auto* sysmem = sysmem_manager_;
    if (sysmem == nullptr || !sysmem->grow_host_mem_channels(num_host_mem_channels)) {
        return;
    }
    // The added channels need new regions, and the mapped-buffer arena moves up to start after them, so
    // its region must be re-programmed too. An existing channel's target is host_base_ + ch * 1 GiB,
    // which does not depend on where the mapping landed, so re-programming it is harmless and keeps one
    // path for programming the iATU.
    program_iatu_for_host_mem_channels();
}

std::unique_ptr<IoWindow> TTSimProtocol::create_tlb_window(int tlb_index, size_t size, TlbMapping mapping) {
    auto handle = TTSimTlbHandle::create(tlb_allocator_, communicator_.get(), tlb_index, size, mapping);
    return std::make_unique<TTSimTlbWindow>(std::move(handle), communicator_.get());
}

void TTSimProtocol::close_device() {
    // Client mode has no local backend (communicator_) to close; the host session is dropped by
    // detach_client() in the destructor (idempotent).
    if (communicator_ == nullptr) {
        return;
    }
    communicator_->mark_closed();
    communicator_->shutdown();
}

void TTSimProtocol::tile_read_bytes(tt_xy_pair core, uint64_t addr, void* mem_ptr, size_t size) {
    communicator_->tile_read_bytes(
        static_cast<uint32_t>(core.x), static_cast<uint32_t>(core.y), addr, mem_ptr, static_cast<uint32_t>(size));
}

void TTSimProtocol::tile_write_bytes(tt_xy_pair core, uint64_t addr, const void* mem_ptr, size_t size) {
    communicator_->tile_write_bytes(
        static_cast<uint32_t>(core.x), static_cast<uint32_t>(core.y), addr, mem_ptr, static_cast<uint32_t>(size));
}

void TTSimProtocol::set_soc_descriptor(const SocDescriptor* soc_descriptor) { soc_descriptor_ = soc_descriptor; }

bool TTSimProtocol::write_to_core_range(
    const void* src, tt_xy_pair core_start, tt_xy_pair core_end, uint64_t addr, size_t size, NocId noc_id) {
    // Without a TLB window there is no NOC multicast to reach, so the caller emulates it.
    if (!uses_cached_tlb_window() || soc_descriptor_ == nullptr) {
        return false;
    }
    if (is_device_closed()) {
        return true;
    }
    // Silicon delivers a multicast to Tensix cores only, while TTSim rejects a rectangle reaching past the
    // Tensix grid. Clipping the rectangle to that grid gives TTSim the cores silicon would write.
    const auto [tensix_first, tensix_last] = soc_descriptor_->get_bounding_rectangle();
    const tt_xy_pair clipped_start = {
        std::max(std::min(core_start.x, core_end.x), tensix_first.x),
        std::max(std::min(core_start.y, core_end.y), tensix_first.y)};
    const tt_xy_pair clipped_end = {
        std::min(std::max(core_start.x, core_end.x), tensix_last.x),
        std::min(std::max(core_start.y, core_end.y), tensix_last.y)};
    if (clipped_start.x > clipped_end.x || clipped_start.y > clipped_end.y) {
        return true;
    }
    std::lock_guard<std::recursive_mutex> lock(get_device_lock());
    noc_multicast_write_reconfigure(*cached_tlb_window_, src, size, clipped_start, clipped_end, addr, noc_id);
    return true;
}

bool TTSimProtocol::is_device_closed() { return communicator_->is_closed(); }

bool TTSimProtocol::should_use_cached_tlb_window() { return arch_ != tt::ARCH::QUASAR; }

void TTSimProtocol::after_read() {
    // Ideally we would not auto-clock on reads at all, but some clocking is required to avoid hangs
    // in the absence of an API reliably called from all spin loops polling the device.
    communicator_->advance_clock(1);
}

void TTSimProtocol::advance_device_execution() {
    // Simulator clocking is driven synchronously from the calling thread to keep the simulation
    // deterministic. A background clock thread would race with reads/writes and produce
    // non-reproducible runs, so we advance the clock here instead.
    // Ideally we would not auto-clock on reads at all, but some clocking is required to avoid
    // hangs in the absence of an API reliably called from all spin loops polling the device.
    if (communicator_) {
        communicator_->advance_clock(1);
    }
}

void TTSimProtocol::configure_iatu_region(size_t region, uint64_t target, size_t region_size) {
    constexpr uint64_t CHANNEL_STRIDE = 1ULL << 30;
    configure_iatu_region_at(region, uint64_t(region) * CHANNEL_STRIDE, target, region_size);
}

void TTSimProtocol::configure_iatu_region_at(size_t region, uint64_t base, uint64_t target, size_t region_size) {
    // CRAQ models 16 outbound regions, interleaved with 16 inbound regions in BAR2.
    constexpr size_t OUTBOUND_IATU_REGION_COUNT = 16;
    UMD_ASSERT(region < OUTBOUND_IATU_REGION_COUNT, error::RuntimeError, "Invalid simulator iATU region index.");
    // Configure the outbound iATU the silicon way: iATU register writes via BAR2 (BH writes these
    // directly on real HW at ATU_OFFSET_IN_BH_BAR2=0x1000; WH models its iATU regs at 0x1200). We issue
    // the same register sequence through the simulator's BAR2 MMIO path; the sim decodes it into the
    // modeled outbound iATU and honors it at DMA egress. `target` is this chip's host base for the
    // region (per-chip distinct); `base` is the region's offset within the chip's NOC sysmem window.
    const uint64_t iatu_bar2_off = (arch_ == tt::ARCH::BLACKHOLE) ? 0x1000 : 0x1200;
    uint64_t bar2_base = communicator_->pci_config_read32(0, 0x18);
    bar2_base |= uint64_t(communicator_->pci_config_read32(0, 0x1C)) << 32;
    bar2_base &= ~15ull;  // strip BAR type/attribute bits, leaving the physical address
    // The standard channel helper places channels on a fixed 1 GiB NOC-window grid. This lower-level
    // helper also accepts an arbitrary base for the mapped-buffer arena. In both cases region_size
    // bounds the backed range.
    UMD_ASSERT(region_size > 0, error::RuntimeError, "Cannot configure an empty iATU region.");
    UMD_ASSERT(
        base <= std::numeric_limits<uint64_t>::max() - (region_size - 1),
        error::RuntimeError,
        "iATU base plus region size overflows uint64_t.");
    const uint64_t limit = base + region_size - 1;
    // limit and base are written as 32-bit registers (limit hi shares base hi). This holds only while the
    // top of the region stays within 4 GiB; assert rather than silently truncate if stride/channel count
    // ever grows past that.
    UMD_ASSERT(
        limit < (1ULL << 32),
        error::RuntimeError,
        "iATU region exceeds 32-bit base/limit; extend the iATU register writes to cover the high bits.");
    const uint64_t iatu = bar2_base + iatu_bar2_off + uint64_t(region) * 0x200;
    auto wr = [&](uint64_t off, uint32_t val) { communicator_->pci_mem_write_bytes(iatu + off, &val, sizeof(val)); };
    wr(0x04, 0);                       // region_ctrl_2: disable while (re)programming the region
    wr(0x00, 0);                       // region_ctrl_1
    wr(0x08, uint32_t(base));          // base lo
    wr(0x0c, uint32_t(base >> 32));    // base hi
    wr(0x10, uint32_t(limit));         // limit (low 32b; upper bits share base hi)
    wr(0x14, uint32_t(target));        // target lo
    wr(0x18, uint32_t(target >> 32));  // target hi
    // Note: unlike the silicon Blackhole iATU programming this models (retired unused; see git
    // history), we do NOT write limit_hi (0x1c) or
    // region_ctrl_3 (0x20): the deployed ttsim iATU model does not implement those register offsets
    // (a write throws UnimplementedFunctionality). It's safe to omit them here -- the region top is
    // asserted to stay within 4 GiB, so limit_hi is never anything but 0. Regions are re-programmed when
    // grow_host_mem_channels() adds channels, but since no write ever sets the high bits, re-programming
    // cannot leave stale high bits behind.
    wr(0x04, 1u << 31);  // region_ctrl_2 = REGION_EN, written last so the sim validates a complete region
}

void TTSimProtocol::initialize_sysmem_functions() {
    auto* sysmem = sysmem_manager_;
    // Register this chip's distinct host window [host_base, host_base+size) so the simulator's host-side
    // DMA router (dma_route) routes each chip's DMA by address range -- the chip emits a host address
    // (via its outbound iATU), and the host finds the owning chip by which window contains it.
    communicator_->set_pcie_dma_mem_callbacks(
        [this](uint64_t a, void* p, uint32_t s) { pci_dma_read_bytes(a, p, s); },
        [this](uint64_t a, const void* p, uint32_t s) { pci_dma_write_bytes(a, p, s); },
        sysmem->get_host_base(),
        sysmem->get_host_region_size());
}

void TTSimProtocol::pci_dma_read_bytes(uint64_t paddr, void* p, uint32_t size) {
    auto* sysmem = sysmem_manager_;
    // craq-sim calls translate_pci_dma_addr() before invoking this callback,
    // which subtracts pcie_base from the NOC address.  So paddr here is an
    // OFFSET from pcie_base (not an absolute address).  Two backing stores:
    //
    //  1. Mapped-buffer arena: allocate_buffer / map_user_buffer
    //     assign synthetic IOVAs above the hugepage region.  The registry
    //     keys buffers by their absolute device IO address (pcie_base + offset),
    //     so convert paddr before the lookup.
    //
    //  2. Hugepage arena: traditional channel-stride layout.  paddr is already
    //     the within-hugepage-space offset, so decompose directly into
    //     (channel, within-channel offset) for read_from_sysmem.
    const uint64_t pcie_base = sysmem->get_noc_base();
    if (sysmem->read_mapped_buffer(pcie_base + paddr, p, size)) {
        return;
    }
    const uint16_t channel = static_cast<uint16_t>(paddr / (1ULL << 30));
    sysmem->read_from_sysmem(channel, p, paddr % (1ULL << 30), size);
}

void TTSimProtocol::pci_dma_write_bytes(uint64_t paddr, const void* p, uint32_t size) {
    auto* sysmem = sysmem_manager_;
    // See pci_dma_read_bytes for the offset-vs-absolute explanation.
    const uint64_t pcie_base = sysmem->get_noc_base();
    if (sysmem->write_mapped_buffer(pcie_base + paddr, p, size)) {
        return;
    }
    const uint16_t channel = static_cast<uint16_t>(paddr / (1ULL << 30));
    sysmem->write_to_sysmem(channel, p, paddr % (1ULL << 30), size);
}

std::optional<uint32_t> TTSimProtocol::get_pci_bdf() const {
    return communicator_ != nullptr ? communicator_->get_pci_bdf() : std::nullopt;
}

int TTSimProtocol::get_mmio_id() { return mmio_id_; }

/* static */ int TTSimProtocol::process_local_mmio_id(int chip_id) {
    UMD_ASSERT(
        chip_id >= 0 && chip_id < 32,
        error::RuntimeError,
        fmt::format("A simulated chip id has to fit the 5-bit BDF device field; got {}.", chip_id));
    return (static_cast<int>(getpid()) << 5) | chip_id;
}

uint64_t TTSimProtocol::bar0_base() {
    if (!bar0_base_read_) {
        // The 64-bit BAR0 base out of config space, with the attribute bits masked off.
        bar0_base_ = communicator_->pci_config_read32(0, 0x10);
        bar0_base_ |= static_cast<uint64_t>(communicator_->pci_config_read32(0, 0x14)) << 32;
        bar0_base_ &= ~15ull;
        bar0_base_read_ = true;
    }
    return bar0_base_;
}

void TTSimProtocol::bar_write32(uint32_t addr, uint32_t data) {
    communicator_->pci_mem_write_bytes(bar0_base() + addr, &data, sizeof(data));
}

uint32_t TTSimProtocol::bar_read32(uint32_t addr) {
    uint32_t data = 0;
    communicator_->pci_mem_read_bytes(bar0_base() + addr, &data, sizeof(data));
    return data;
}

int TTSimProtocol::get_numa_node() const { return -1; }

// A simulator has no physical link to train.
std::optional<uint32_t> TTSimProtocol::get_lane_count() const { return std::nullopt; }

std::optional<int> TTSimProtocol::get_physical_slot() const { return std::nullopt; }

// The address is the endpoint's BDF inside the simulator image; it reads 0:00.0 in client mode. The simulator
// sits on no board or host bus, so it has no subsystem ID, NUMA node, slot, trained link or IOMMU.
PcieDeviceInfo TTSimProtocol::get_device_info() const {
    const uint32_t bdf = get_pci_bdf().value_or(0);
    return PcieDeviceInfo{
        .domain = 0,
        .bus = static_cast<uint16_t>((bdf >> 8) & 0xFF),
        .device = static_cast<uint16_t>((bdf >> 3) & 0x1F),
        .function = static_cast<uint16_t>(bdf & 0x7),
        .subsystem_id = 0,
        .numa_node = -1,
        .physical_slot = std::nullopt,
        .lane_count = std::nullopt,
        .iommu_enabled = false,
    };
}

void TTSimProtocol::set_power_state(PowerState /*state*/) {
    // A simulator models no power domains. Silently ignored rather than thrown: the firmware sets a
    // power state during startup, and refusing would fail bringup over something inconsequential.
}

// A simulator models no power domains.
bool TTSimProtocol::supports_power_state_requests() const { return false; }

void TTSimProtocol::set_power_state(uint16_t /*flags*/, uint16_t /*valid_flags*/) {}

}  // namespace tt::umd
