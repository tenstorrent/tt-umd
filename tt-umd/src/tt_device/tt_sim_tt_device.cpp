// SPDX-FileCopyrightText: © 2025 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#include "tt-umd/tt_device/tt_sim_tt_device.hpp"

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <functional>
#include <limits>
#include <string>
#include <string_view>
#include <tt-logger/tt-logger.hpp>
#include <type_traits>
#include <utility>
#include <vector>

#include "pcie/io_window_reconfigure.hpp"
#include "pcie/simulation_tlb_allocator.hpp"
#include "pcie/tt_sim_tlb_handle.hpp"
#include "pcie/tt_sim_tlb_window.hpp"
#include "simulation/simulation_server_socket.hpp"
#include "simulation/simulator_paths.hpp"
#include "tt-kmd-lib/pci_ids.h"
#include "tt-umd/arch/architecture_implementation.hpp"
#include "tt-umd/arch/grendel_implementation.hpp"
#include "tt-umd/simulation/simulation_client.hpp"
#include "tt-umd/simulation/simulation_device_identity.hpp"
#include "tt-umd/simulation/tt_sim_communicator.hpp"
#include "tt-umd/soc_descriptor.hpp"
#include "tt-umd/system_memory/simulation_sysmem_manager.hpp"
#include "tt-umd/tt_device/protocol/tt_sim_protocol.hpp"
#include "tt-umd/types/arch.hpp"
#include "tt-umd/types/core_coordinates.hpp"
#include "tt-umd/types/tlb.hpp"
#include "tt-umd/utils/error.hpp"
#include "tt_device/reset/tt_sim_risc_reset.hpp"
#include "tt_device_model/simulation_tt_device_model.hpp"

namespace tt::umd {

static_assert(!std::is_abstract<TTSimTTDevice>(), "TTSimChip must be non-abstract.");

namespace {

// PCI config dword 0x04 holds the command register in its low 16 bits and status in the high 16.
constexpr uint32_t PCI_COMMAND_STATUS_OFFSET = 0x04;
constexpr uint32_t PCI_COMMAND_MASK = 0xFFFF;
constexpr uint32_t PCI_COMMAND_MEMORY_SPACE = 1 << 1;
constexpr uint32_t PCI_COMMAND_BUS_MASTER = 1 << 2;

bool sim_dram_teleport_enabled() {
    // Cache the result since this is called on every device read/write.
    static const bool enabled = [] {
        const char* env = std::getenv("TT_SIMULATOR_DRAM_TELEPORT");
        if (env == nullptr) {
            return false;
        }
        std::string_view value(env);
        return value == "1" || value == "true" || value == "TRUE" || value == "on" || value == "ON";
    }();
    return enabled;
}

// Searches the DRAM cores rather than looking the coordinate up, so a coordinate the descriptor doesn't
// know, or a harvested DRAM core, is simply not DRAM instead of throwing.
bool is_dram_core(const SocDescriptor& soc_descriptor, tt_xy_pair core) {
    const std::vector<CoreCoord> dram_cores = soc_descriptor.get_cores(CoreType::DRAM, CoordSystem::TRANSLATED);
    return std::any_of(dram_cores.begin(), dram_cores.end(), [&core](const CoreCoord& dram_core) {
        return dram_core.x == core.x && dram_core.y == core.y;
    });
}

}  // namespace

std::unique_ptr<TTSimTTDevice> TTSimTTDevice::create(
    const std::filesystem::path& simulator_directory, int num_host_mem_channels) {
    return TTSimTTDevice::create_for_chip(
        simulator_directory, /* chip_id= */ static_cast<ChipId>(0), num_host_mem_channels);
}

std::unique_ptr<TTSimTTDevice> TTSimTTDevice::create_for_chip(
    const std::filesystem::path& simulator_directory,
    ChipId chip_id,
    int num_host_mem_channels,
    size_t num_chips,
    std::optional<uint32_t> pci_bdf) {
    const tt::ARCH arch = get_simulator_arch(simulator_directory);
    ChipInfo chip_info{};
    if (arch == tt::ARCH::BLACKHOLE) {
        // Blackhole SocDescriptor construction rejects an empty eth_harvesting_mask, and this runs
        // before there is a device to ask, so a value has to be assumed. It is the one the simulator
        // reports: TTSim models ETH tiles 12 and 13 as harvested, so its ENABLED_ETH telemetry reads
        // 0x0FFF and the mask derived from it is 0x3000. Assuming anything else would have the
        // descriptor built here disagree with the one discovery builds from telemetry.
        chip_info.harvesting_masks.eth_harvesting_mask = 0x3000;
    }
    const std::string soc_desc_path = find_simulator_soc_descriptor_path(simulator_directory);
    auto soc_arch_descriptor = soc_desc_path.empty() ? std::make_shared<SocArchDescriptor>(arch)
                                                     : std::make_shared<SocArchDescriptor>(soc_desc_path);
    SocDescriptor soc_descriptor = SocDescriptor(soc_arch_descriptor, chip_info);
    return std::make_unique<TTSimTTDevice>(
        simulator_directory, soc_descriptor, chip_id, num_host_mem_channels, num_chips, pci_bdf);
}

std::unique_ptr<TTSimTTDevice> TTSimTTDevice::create_client(
    ChipId chip_id, std::unique_ptr<SimulationClient> client, const SimulationServerDeviceInfo& device_info) {
    UMD_ASSERT(
        client != nullptr, error::RuntimeError, "Client-mode TTSimTTDevice requires a non-null SimulationClient.");
    UMD_ASSERT(
        device_info.status == 0,
        error::RuntimeError,
        fmt::format("Cannot build a client device from failed device info (status {}).", device_info.status));
    // The connector already fetched the device identity over the socket (it needed the backend type
    // to pick this class); build the SoC descriptor from it -- a client does not read a local build.
    SocDescriptor soc_descriptor = build_soc_descriptor(device_info);
    // make_unique can't reach the private client-mode constructor; this static factory can via new.
    return std::unique_ptr<TTSimTTDevice>(new TTSimTTDevice(soc_descriptor, chip_id, std::move(client)));
}

TTSimTTDevice::TTSimTTDevice(
    const std::filesystem::path& simulator_directory,
    const SocDescriptor& soc_descriptor,
    ChipId chip_id,
    int num_host_mem_channels,
    size_t num_chips,
    std::optional<uint32_t> pci_bdf) :
    // Each chip gets a distinct host base derived from chip_id, so its outbound-iATU DMA routes to its
    // own host window by address (see configure_iatu_region / SimulationSysmemManager).
    SimulationTTDevice(
        ModelHandle(std::make_unique<SimulationTTDeviceModel>(
            soc_descriptor,
            std::make_unique<SimulationSysmemManager>(
                num_host_mem_channels, soc_descriptor.arch, static_cast<uint32_t>(chip_id)))),
        simulator_directory),
    // Pass chip_id and num_chips to the communicator. If the .so supports the multichip
    // ABI (libttsim_create_device_by_id + libttsim_select_device_by_id), the communicator
    // auto-detects at initialize() and uses select_device_by_id. Otherwise, for a
    // multi-chip cluster (num_chips > 1) it uses shared-dlopen BDF mode: one libttsim
    // image addressed per-chip by PCI device. Single-chip loads the library on its own.
    communicator_(std::make_unique<TTSimCommunicator>(
        simulator_directory, static_cast<uint32_t>(chip_id), static_cast<uint32_t>(num_chips), pci_bdf)),
    chip_id_(chip_id) {
    set_soc_descriptor(soc_descriptor);
    install_risc_reset();
    // Host/local mode: the lifecycle drives the in-process .so backend (the communicator).
    setup_ = [this] { initialize_backend(); };
    teardown_ = [this] { communicator_->shutdown(); };
    setup_();
}

void TTSimTTDevice::install_risc_reset() {
    // Quasar holds its DM cores in reset with the bit cleared, which is all the register write
    // differs by between architectures.
    const bool inverted_reset_polarity = get_soc_descriptor().arch == tt::ARCH::QUASAR;
    get_simulation_model()->set_risc_reset(std::make_unique<TTSimRiscReset>(
        this, get_architecture_implementation(), inverted_reset_polarity, device_lock));
}

void TTSimTTDevice::initialize_backend() {
    communicator_->initialize();
    initialize_sysmem_functions();
    communicator_->start_sim();
    // Read the PCI ID (first 32 bits of PCI config space).
    uint32_t pci_id = communicator_->pci_config_read32(0, 0);
    uint32_t vendor_id = pci_id & 0xFFFF;
    libttsim_pci_device_id = communicator_->pci_config_read32(0, 0) >> 16;
    log_info(
        tt::LogEmulationDriver,
        "TTSimTTDevice chip_id={} PCI vendor_id=0x{:x} device_id=0x{:x}",
        chip_id_,
        vendor_id,
        libttsim_pci_device_id);
    UMD_ASSERT(vendor_id == TT_PCI_VENDOR_ID, error::RuntimeError, "Unexpected PCI vendor ID.");

    uint64_t bar2_base = 0;
    if (libttsim_pci_device_id == TT_QUASAR_PCI_DEVICE_ID) {
        bar0_base = read_bar_base(0x10);
        bar2_base = read_bar_base(0x18);
        // The chip's replies to host reads, and sysmem DMA, are outbound requests, which need Bus Master Enable.
        // Status bits are write-one-to-clear, so they are written back as zero to leave them alone.
        const uint32_t command = communicator_->pci_config_read32(0, PCI_COMMAND_STATUS_OFFSET) & PCI_COMMAND_MASK;
        communicator_->pci_config_write32(
            0, PCI_COMMAND_STATUS_OFFSET, command | PCI_COMMAND_MEMORY_SPACE | PCI_COMMAND_BUS_MASTER);
        init_quasar_inbound_routes();
    }

    if ((libttsim_pci_device_id == TT_WORMHOLE_PCI_DEVICE_ID) ||
        (libttsim_pci_device_id == TT_BLACKHOLE_PCI_DEVICE_ID)) {
        bar0_base = read_bar_base(0x10);

        bar4_base = read_bar_base(0x20);

        if (libttsim_pci_device_id == TT_WORMHOLE_PCI_DEVICE_ID) {
            tlb_region_size_ = 16 * 1024 * 1024;
        } else {
            tlb_region_size_ = 2 * 1024 * 1024;
        }
    }

    // BAR2 configures the Quasar windows; without it Quasar has none.
    tlb_allocator_ = std::make_shared<SimulationTlbAllocator>(bar0_base, get_arch(), bar4_base, bar2_base);
    setup_cached_tlb_window();

    // The protocol is now usable: the backend is up, BAR bases are known, and the TLB window the
    // NOC path reads through exists. Attaching it here rather than at construction is what lets the
    // architecture firmware read this device through the same accesses silicon uses.
    if (auto* protocol = dynamic_cast<TTSimProtocol*>(get_device_protocol())) {
        protocol->attach(this, communicator_.get(), static_cast<int>(chip_id_));
    }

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

uint64_t TTSimTTDevice::read_bar_base(uint32_t config_offset) {
    // A 64-bit memory BAR splits its base across two config registers; the low 4 bits of the low
    // register encode BAR attributes (memory vs IO, prefetchable, 64-bit width), not address.
    uint64_t base = communicator_->pci_config_read32(0, config_offset);
    base |= uint64_t(communicator_->pci_config_read32(0, config_offset + 4)) << 32;
    return base & ~15ull;
}

void TTSimTTDevice::program_iatu_for_host_mem_channels() {
    if (get_arch() != tt::ARCH::WORMHOLE_B0 && get_arch() != tt::ARCH::BLACKHOLE) {
        return;
    }
    size_t nch = sysmem_manager_->get_num_host_mem_channels();
    for (size_t ch = 0; ch < nch; ch++) {
        HugepageMapping m = sysmem_manager_->get_hugepage_mapping(ch);
        TTSimTTDevice::configure_iatu_region(ch, m.physical_address, m.mapping_size);
    }
    const uint64_t arena_offset = sysmem_manager_->get_mapped_arena_offset();
    const uint64_t arena_size = sysmem_manager_->get_mapped_arena_size();
    if (arena_size > 0) {
        // Keep the arena above channels 0..3 and WH's silicon channel-3 slot 4.
        constexpr size_t MAPPED_ARENA_REGION = 5;
        configure_iatu_region_at(
            MAPPED_ARENA_REGION, arena_offset, sysmem_manager_->get_host_base() + arena_offset, arena_size);
    }
}

void TTSimTTDevice::grow_host_mem_channels(uint32_t num_host_mem_channels) {
    if (sysmem_manager_ == nullptr || !sysmem_manager_->grow_host_mem_channels(num_host_mem_channels)) {
        return;
    }
    // The added channels need new regions, and the mapped-buffer arena moves up to start after them, so
    // its region must be re-programmed too. An existing channel's target is host_base_ + ch * 1 GiB,
    // which does not depend on where the mapping landed, so re-programming it is harmless and keeps one
    // path for programming the iATU.
    program_iatu_for_host_mem_channels();
}

TTSimTTDevice::TTSimTTDevice(
    const SocDescriptor& soc_descriptor, ChipId chip_id, std::unique_ptr<SimulationClient> client) :
    SimulationTTDevice(
        ModelHandle(std::make_unique<SimulationTTDeviceModel>(soc_descriptor, /*sysmem_manager=*/nullptr)),
        std::move(client)),
    chip_id_(chip_id) {
    set_soc_descriptor(soc_descriptor);
    install_risc_reset();

    // Client mode: the lifecycle drives the remote host over the socket. read/write are not wired
    // here -- the SimulationClient has no device I/O yet -- so those throw until the API grows.
    // create_client() has already validated that client_ is non-null.
    setup_ = [this] { attach_client(); };
    teardown_ = [this] { detach_client(); };
    setup_();
}

std::unique_ptr<TlbWindow> TTSimTTDevice::create_tlb_window(
    int tlb_index, size_t size, TlbMapping mapping, tlb_data config) {
    auto handle = TTSimTlbHandle::create(
        tlb_allocator_, communicator_.get(), tlb_index, size, mapping, [this](tt_xy_pair core, uint64_t addr) {
            return get_quasar_inbound_address(core, addr);
        });
    return std::make_unique<TTSimTlbWindow>(std::move(handle), communicator_.get(), config);
}

TTSimTTDevice::~TTSimTTDevice() {
    // Stop serving (and remove the socket) before tearing the backend down.
    socket_.reset();
    // teardown_ is communicator_->shutdown() (host) or client_->detach() (client). The
    // destructor is implicitly noexcept, so this is best-effort -- a throw here would call
    // std::terminate during unwinding.
    if (teardown_) {
        try {
            teardown_();
        } catch (const std::exception& e) {
            log_warning(tt::LogEmulationDriver, "TTSimTTDevice teardown failed: {}", e.what());
        }
    }
}

void TTSimTTDevice::start_device() {}

void TTSimTTDevice::close_device() {
    // Client mode has no local backend (communicator_) to close; the host session is dropped by
    // client_->detach() in the destructor (idempotent), keeping teardown symmetric with
    // RtlSimulationTTDevice, which has no close_device() override.
    if (client_) {
        return;
    }
    communicator_->mark_closed();
    communicator_->shutdown();
}

void TTSimTTDevice::tile_read_bytes(tt_xy_pair core, uint64_t addr, void* mem_ptr, size_t size) {
    communicator_->tile_read_bytes(
        static_cast<uint32_t>(core.x), static_cast<uint32_t>(core.y), addr, mem_ptr, static_cast<uint32_t>(size));
}

void TTSimTTDevice::tile_write_bytes(tt_xy_pair core, uint64_t addr, const void* mem_ptr, size_t size) {
    communicator_->tile_write_bytes(
        static_cast<uint32_t>(core.x), static_cast<uint32_t>(core.y), addr, mem_ptr, static_cast<uint32_t>(size));
}

void TTSimTTDevice::noc_multicast_write(
    const void* src, size_t size, CoreCoord core_start, CoreCoord core_end, uint64_t addr, NocId noc_id) {
    // Without a TLB window there is no NOC multicast to reach, so emulate it. Quasar's TLB_APP_IN0
    // windows are unicast.
    if (!should_use_cached_tlb_window() || get_arch() == tt::ARCH::QUASAR) {
        multicast_write_via_unicast(src, size, core_start, core_end, addr, noc_id);
        return;
    }
    if (is_device_closed()) {
        return;
    }
    // Silicon delivers a multicast to Tensix cores only, while TTSim rejects a rectangle reaching past the
    // Tensix grid. Clipping the rectangle to that grid gives TTSim the cores silicon would write.
    const SocDescriptor& soc_descriptor = get_soc_descriptor();
    const tt_xy_pair start = soc_descriptor.translate_chip_coord_to_translated(core_start, noc_id);
    const tt_xy_pair end = soc_descriptor.translate_chip_coord_to_translated(core_end, noc_id);
    const auto [tensix_first, tensix_last] = soc_descriptor.get_bounding_rectangle();
    const tt_xy_pair clipped_start = {
        std::max(std::min(start.x, end.x), tensix_first.x), std::max(std::min(start.y, end.y), tensix_first.y)};
    const tt_xy_pair clipped_end = {
        std::min(std::max(start.x, end.x), tensix_last.x), std::min(std::max(start.y, end.y), tensix_last.y)};
    if (clipped_start.x > clipped_end.x || clipped_start.y > clipped_end.y) {
        return;
    }
    std::lock_guard<std::recursive_mutex> lock(device_lock);
    noc_multicast_write_reconfigure(*cached_tlb_window_, src, size, clipped_start, clipped_end, addr, noc_id);
}

bool TTSimTTDevice::is_device_closed() { return communicator_->is_closed(); }

void TTSimTTDevice::init_quasar_inbound_routes() {
    const SocDescriptor& soc_descriptor = get_soc_descriptor();
    const std::vector<CoreCoord> pcie_cores = soc_descriptor.get_cores(CoreType::PCIE, CoordSystem::TRANSLATED);
    if (!pcie_cores.empty()) {
        quasar_pcie_core_ = pcie_cores.front();
    }
    // ttsim's boot model programs NEO window k for Tensix k in row-major order over the unharvested Tensix
    // grid. With Tensix harvested, the TRANSLATED grid no longer follows that numbering.
    UMD_ASSERT(
        soc_descriptor.harvesting_masks.tensix_harvesting_mask == 0,
        error::RuntimeError,
        fmt::format(
            "The TTSim Quasar NEO-window route assumes an unharvested, row-major Tensix grid, but the Tensix "
            "harvesting mask is 0x{:x}.",
            soc_descriptor.harvesting_masks.tensix_harvesting_mask));
    const auto [tensix_first, tensix_last] = soc_descriptor.get_bounding_rectangle();
    const uint64_t columns = tensix_last.x - tensix_first.x + 1;
    for (const CoreCoord& tensix : soc_descriptor.get_cores(CoreType::TENSIX, CoordSystem::TRANSLATED)) {
        const uint64_t tensix_index = (tensix.y - tensix_first.y) * columns + (tensix.x - tensix_first.x);
        quasar_neo_windows_[tensix] = grendel::NEO_WINDOWS_BASE + tensix_index * grendel::NEO_WINDOW_SIZE;
    }
}

std::optional<uint64_t> TTSimTTDevice::get_quasar_inbound_address(tt_xy_pair core, uint64_t addr) const {
    if (core == quasar_pcie_core_) {
        // There is no outbound iATU to add the chip's host base, so it goes into the APP_IN0 address.
        const uint64_t sysmem_window_base = sysmem_manager_->get_pcie_base();
        if (addr < sysmem_window_base) {
            return std::nullopt;
        }
        const uint64_t host_address = sysmem_manager_->get_host_base() + (addr - sysmem_window_base);
        if (host_address >= grendel::APP_OUT0_ENTRY_SIZE) {
            return std::nullopt;
        }
        return grendel::KERAUNOS_IO_BASE + host_address;
    }
    // Tensix addresses above the first 16 MiB, and every other core, have no boot ATT set, so they stay
    // on the tile API.
    const auto neo_window = quasar_neo_windows_.find(core);
    if (neo_window == quasar_neo_windows_.end() || addr >= grendel::NEO_WINDOW_SIZE) {
        return std::nullopt;
    }
    return neo_window->second + addr;
}

void TTSimTTDevice::after_read() {
    // Ideally we would not auto-clock on reads at all, but some clocking is required to avoid hangs
    // in the absence of an API reliably called from all spin loops polling the device.
    communicator_->advance_clock(1);
}

bool TTSimTTDevice::handle_special_write(const void* mem_ptr, tt_xy_pair core, uint64_t addr, size_t size) {
    return special_dram_write(mem_ptr, core, addr, size);
}

bool TTSimTTDevice::handle_special_read(void* mem_ptr, tt_xy_pair core, uint64_t addr, size_t size) {
    return special_dram_read(mem_ptr, core, addr, size);
}

bool TTSimTTDevice::special_dram_write(const void* mem_ptr, tt_xy_pair core, uint64_t addr, size_t size) {
    if (!sim_dram_teleport_enabled()) {
        return false;
    }
    if (!is_dram_core(get_soc_descriptor(), core)) {
        return false;
    }
    const auto x = static_cast<uint32_t>(core.x);
    const auto y = static_cast<uint32_t>(core.y);
    const auto n = static_cast<uint32_t>(size);
    if (communicator_->dram_write_bytes(x, y, addr, mem_ptr, n)) {
        return true;
    }
    communicator_->tile_write_bytes(x, y, addr, mem_ptr, n);
    return true;
}

bool TTSimTTDevice::special_dram_read(void* mem_ptr, tt_xy_pair core, uint64_t addr, size_t size) {
    if (!sim_dram_teleport_enabled()) {
        return false;
    }
    if (!is_dram_core(get_soc_descriptor(), core)) {
        return false;
    }
    const auto x = static_cast<uint32_t>(core.x);
    const auto y = static_cast<uint32_t>(core.y);
    const auto n = static_cast<uint32_t>(size);
    if (!communicator_->dram_read_bytes(x, y, addr, mem_ptr, n)) {
        communicator_->tile_read_bytes(x, y, addr, mem_ptr, n);
    }
    // Side effect: this path advances the simulation clock by 10 cycles (rather than the single
    // cycle after_read() applies), and it returns before after_read() would otherwise run.
    communicator_->advance_clock(10);
    return true;
}

void TTSimTTDevice::advance_device_execution() {
    // Simulator clocking is driven synchronously from the calling thread to keep the simulation
    // deterministic. A background clock thread would race with reads/writes and produce
    // non-reproducible runs, so we advance the clock here instead.
    // Ideally we would not auto-clock on reads at all, but some clocking is required to avoid
    // hangs in the absence of an API reliably called from all spin loops polling the device.
    if (communicator_) {
        communicator_->advance_clock(1);
    }
}

void TTSimTTDevice::configure_iatu_region(size_t region, uint64_t target, size_t region_size) {
    constexpr uint64_t CHANNEL_STRIDE = 1ULL << 30;
    configure_iatu_region_at(region, uint64_t(region) * CHANNEL_STRIDE, target, region_size);
}

void TTSimTTDevice::configure_iatu_region_at(size_t region, uint64_t base, uint64_t target, size_t region_size) {
    // CRAQ models 16 outbound regions, interleaved with 16 inbound regions in BAR2.
    constexpr size_t OUTBOUND_IATU_REGION_COUNT = 16;
    UMD_ASSERT(region < OUTBOUND_IATU_REGION_COUNT, error::RuntimeError, "Invalid simulator iATU region index.");
    // Configure the outbound iATU the silicon way: iATU register writes via BAR2 (BH writes these
    // directly on real HW at ATU_OFFSET_IN_BH_BAR2=0x1000; WH models its iATU regs at 0x1200). We issue
    // the same register sequence through the simulator's BAR2 MMIO path; the sim decodes it into the
    // modeled outbound iATU and honors it at DMA egress. `target` is this chip's host base for the
    // region (per-chip distinct); `base` is the region's offset within the chip's NOC sysmem window.
    const uint64_t iatu_bar2_off = (get_arch() == tt::ARCH::BLACKHOLE) ? 0x1000 : 0x1200;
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

void TTSimTTDevice::initialize_sysmem_functions() {
    // Register this chip's distinct host window [host_base, host_base+size) so the simulator's host-side
    // DMA router (dma_route) routes each chip's DMA by address range -- the chip emits a host address
    // (via its outbound iATU), and the host finds the owning chip by which window contains it.
    communicator_->set_pcie_dma_mem_callbacks(
        [this](uint64_t a, void* p, uint32_t s) { pci_dma_read_bytes(a, p, s); },
        [this](uint64_t a, const void* p, uint32_t s) { pci_dma_write_bytes(a, p, s); },
        sysmem_manager_->get_host_base(),
        sysmem_manager_->get_host_region_size());
}

void TTSimTTDevice::pci_dma_read_bytes(uint64_t paddr, void* p, uint32_t size) {
    // craq-sim calls translate_pci_dma_addr() before invoking this callback,
    // which subtracts pcie_base from the NOC address.  So paddr here is an
    // OFFSET from pcie_base (not an absolute address).  Two backing stores:
    //
    //  1. Mapped-buffer arena: allocate_sysmem_buffer / map_sysmem_buffer
    //     assign synthetic IOVAs above the hugepage region.  The registry
    //     keys buffers by their absolute device IO address (pcie_base + offset),
    //     so convert paddr before the lookup.
    //
    //  2. Hugepage arena: traditional channel-stride layout.  paddr is already
    //     the within-hugepage-space offset, so decompose directly into
    //     (channel, within-channel offset) for read_from_sysmem.
    const uint64_t pcie_base = sysmem_manager_->get_pcie_base();
    if (sysmem_manager_->read_mapped_buffer(pcie_base + paddr, p, size)) {
        return;
    }
    const uint16_t channel = static_cast<uint16_t>(paddr / (1ULL << 30));
    sysmem_manager_->read_from_sysmem(channel, p, paddr % (1ULL << 30), size);
}

void TTSimTTDevice::pci_dma_write_bytes(uint64_t paddr, const void* p, uint32_t size) {
    // See pci_dma_read_bytes for the offset-vs-absolute explanation.
    const uint64_t pcie_base = sysmem_manager_->get_pcie_base();
    if (sysmem_manager_->write_mapped_buffer(pcie_base + paddr, p, size)) {
        return;
    }
    const uint16_t channel = static_cast<uint16_t>(paddr / (1ULL << 30));
    sysmem_manager_->write_to_sysmem(channel, p, paddr % (1ULL << 30), size);
}

}  // namespace tt::umd
