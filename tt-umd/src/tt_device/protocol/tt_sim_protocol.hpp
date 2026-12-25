// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>

#include "tt-umd/tt_device/protocol/pcie_interface.hpp"
#include "tt-umd/types/cluster_descriptor_types.hpp"
#include "tt-umd/types/power_state.hpp"
#include "tt-umd/types/xy_pair.hpp"
#include "tt_device/protocol/simulation_protocol.hpp"

namespace tt::umd {

class SimulationSysmemManager;
class SimulationTTDeviceModel;
class SocDescriptor;
class TTSimCommunicator;

/**
 * @brief Transport for a chip modelled by a TTSim simulator image.
 *
 * A simulator is reached in-process rather than over a host bus, but it models the same PCIe surface
 * silicon exposes, so serving it as a DeviceProtocol lets the silicon firmware stack read a
 * simulated device without knowing it is simulated. PcieInterface comes with it because the
 * architecture firmwares reach some registers by BAR rather than over the NOC, which in turn obliges
 * the model to supply a HangDetector.
 *
 * Owns the simulator for its chip: it brings the image up in start() and shuts it down when destroyed.
 */
class TTSimProtocol : public SimulationProtocol, public PcieInterface {
public:
    // Host mode: chip_id's endpoint of the image at simulator_directory. For a multi-chip cluster (num_chips > 1) the
    // communicator uses shared-dlopen BDF mode: one libttsim image addressed per-chip by PCI device. pci_bdf is the
    // chip's endpoint as TTSimCommunicator::enumerate_mmio_device_bdfs() reported it; unset, the communicator finds it.
    TTSimProtocol(
        const std::filesystem::path& simulator_directory,
        tt::ARCH arch,
        ChipId chip_id,
        size_t num_chips = 1,
        std::optional<uint32_t> pci_bdf = std::nullopt);

    // Client mode: this process does not own a simulator (.so); every access goes to a remote host through client.
    // simulator_directory is the simulator the host reports it runs.
    TTSimProtocol(
        tt::ARCH arch, const std::filesystem::path& simulator_directory, std::unique_ptr<SimulationClient> client);

    ~TTSimProtocol() override;

    // Brings the backend up, for the model that owns this protocol: it reaches host memory through the model's
    // allocator, and once the transport works the model replaces its firmware with the architecture's own. Called
    // once the model exists, which a constructor argument could not be.
    void start(SimulationTTDeviceModel& model);

    TTSimCommunicator* get_communicator() const { return communicator_.get(); }

    // Bus/device/function of the simulated PCI endpoint this chip answers at (see TTSimCommunicator::get_pci_bdf). A
    // simulated device has no PCIDevice, so this is where its BDF lives.
    std::optional<uint32_t> get_pci_bdf() const;

    // The SoC descriptor of the device this protocol serves, once the device has built it. Multicast is clipped to
    // its Tensix grid, so it falls back to unicast until this is set. Must outlive this protocol's use.
    void set_soc_descriptor(const SocDescriptor* soc_descriptor);

    // Grows this chip's host-memory channels to num_host_mem_channels and re-programs the outbound
    // iATU to match. The channel count a simulated MMIO chip needs is one per chip it gateways for,
    // which is only known after topology discovery -- and discovery needs the device alive to walk
    // the ethernet links that reveal those chips. So the device is built with a provisional count
    // and the cluster corrects it here. A no-op when the device already has enough channels.
    void grow_host_mem_channels(uint32_t num_host_mem_channels);

    // Stops the simulator; every access after this is a no-op. Safe to call more than once, and a no-op in client
    // mode, which has no local simulator.
    void close_device();

    // --- SimulationProtocol ---
    SimulationBackendType backend_type() const override { return SimulationBackendType::TTSIM; }

    void advance_device_execution() override;

    // TTSim's TLB window implements the NOC multicast bit, so multicast goes through it in one write.
    [[nodiscard]] bool write_to_core_range(
        const void* src, tt_xy_pair core_start, tt_xy_pair core_end, uint64_t addr, size_t size, NocId noc_id) override;

    int get_mmio_id() override;

    // The id a simulated chip in this process is addressed and locked by. Exposed for the test that
    // pins the composition; start() resolves it for the chip.
    static int process_local_mmio_id(int chip_id);

    // --- PcieInterface ---
    void bar_write32(uint32_t addr, uint32_t data) override;
    uint32_t bar_read32(uint32_t addr) override;
    int get_numa_node() const override;
    std::optional<uint32_t> get_lane_count() const override;
    std::optional<int> get_physical_slot() const override;
    PcieDeviceInfo get_device_info() const override;
    void set_power_state(PowerState state) override;
    bool supports_power_state_requests() const override;
    void set_power_state(uint16_t flags, uint16_t valid_flags) override;

protected:
    std::unique_ptr<IoWindow> create_tlb_window(int tlb_index, size_t size, TlbMapping mapping) override;
    void tile_read_bytes(tt_xy_pair core, uint64_t addr, void* mem_ptr, size_t size) override;
    void tile_write_bytes(tt_xy_pair core, uint64_t addr, const void* mem_ptr, size_t size) override;
    bool is_device_closed() override;
    bool should_use_cached_tlb_window() override;
    void after_read() override;

private:
    // BAR0's physical base, read from the simulator's config space on first use. The simulator
    // decodes the whole window, so a BAR offset is added to this base directly.
    uint64_t bar0_base();

    // TTSim's simulated-iATU programming, used by its own sysmem setup: iATU register writes via BAR2, the silicon
    // way. The simulator decodes these into its iATU model and honors them at DMA egress, so the chip's DMA resolves to
    // this chip's distinct host base (configured as the region target) purely by address.
    void configure_iatu_region(size_t region, uint64_t target, size_t region_size);
    void configure_iatu_region_at(size_t region, uint64_t base, uint64_t target, size_t region_size);

    void initialize_sysmem_functions();
    void pci_dma_read_bytes(uint64_t paddr, void* p, uint32_t size);
    void pci_dma_write_bytes(uint64_t paddr, const void* p, uint32_t size);

    // Host-mode backend bring-up (.so init, PCI read, TLB setup).
    void initialize_backend();

    // Programs one outbound-iATU region per host-mem channel the sysmem manager holds, plus
    // the mapped-buffer arena region that sits after them.
    void program_iatu_for_host_mem_channels();

    // setup_ runs at start(), teardown_ at destruction -- the one real host-vs-client difference:
    // host mode drives the in-process .so backend (communicator_), client mode drives the remote host
    // (attach_client()/detach_client()).
    std::function<void()> setup_;
    std::function<void()> teardown_;
    // Whether setup_ completed. teardown_ runs only then: after a failed start, destroying communicator_ or the
    // client releases whatever did come up.
    bool started_ = false;

    // Null in client mode.
    std::unique_ptr<TTSimCommunicator> communicator_;
    ChipId chip_id_ = 0;
    uint32_t libttsim_pci_device_id = 0;
    uint32_t tlb_region_size_ = 0;

    // Set by start(). The sysmem manager is null in client mode: its host memory lives in the remote host's process.
    SimulationTTDeviceModel* model_ = nullptr;
    SimulationSysmemManager* sysmem_manager_ = nullptr;

    const SocDescriptor* soc_descriptor_ = nullptr;

    // What get_mmio_id() answers: the endpoint's PCI device number qualified by this process -- the
    // pid, with the chip id in the low 5 bits. A simulated endpoint exists only inside the process
    // that brought its image up, so the device number alone means nothing outside it, and UMD names
    // the cross-process locks keyed on this id after it: every simulator run on a machine contended
    // with every other, and with silicon's PCI device of the same number.
    //
    // Chip ids are below 32 in BDF mode, which TTSimCommunicator asserts, and Linux caps pids at
    // 2^22, so the composed value stays well inside an int. Resolved once the backend is up rather
    // than read live, so a process which forks after its devices are up keeps the names it registered.
    // -1 until then, and in client mode: a device with no MMIO endpoint is what
    // TTDevice::get_communication_device_id() reports as -1.
    int mmio_id_ = -1;
    uint64_t bar0_base_ = 0;
    bool bar0_base_read_ = false;
};

}  // namespace tt::umd
