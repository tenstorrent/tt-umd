/*
 * SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#pragma once

#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>
#include <utility>

#include "tt-umd-utils/mutex_interface.hpp"
#include "tt-umd/tt_device/protocol/device_protocol.hpp"
#include "tt-umd/tt_device/protocol/dma_interface.hpp"
#include "tt-umd/tt_device/protocol/pcie_interface.hpp"
#include "tt-umd/tt_device/protocol/peer_dma_interface.hpp"
#include "tt-umd/types/arch.hpp"
#include "tt-umd/types/dma.hpp"
#include "tt-umd/types/io_window_config.hpp"
#include "tt-umd/types/xy_pair.hpp"
#include "tt_device/protocol/io_window_factory.hpp"
#include "tt_device/protocol/pcie_dma/dma_transfer.hpp"

namespace tt {
enum class ARCH;
}  // namespace tt

namespace tt::umd {

class DeviceLocks;
class IoWindow;
class PCIDevice;
class SiliconTlbWindow;
struct tlb_data;
enum TlbMapping : uint8_t;

/**
 * PcieProtocol implements DeviceProtocol, PcieInterface, DmaInterface, IoWindowFactory and PeerDmaInterface for
 * PCIe-connected devices.
 *
 * Provides PCIe-based device I/O including DMA transfers, register access,
 * and multicast writes.
 */
class PcieProtocol : public DeviceProtocol,
                     public PcieInterface,
                     public DmaInterface,
                     public IoWindowFactory,
                     public PeerDmaInterface {
public:
    // device_locks are the device's own, which keep other processes off its DMA engine. They are borrowed and must
    // outlive the protocol.
    // io_timeout_hang_check is consulted with the in-flight op's NOC when an MMIO op overruns its timeout:
    // true confirms a hung NOC and aborts the op, false lets it continue.
    PcieProtocol(
        std::unique_ptr<PCIDevice> pci_device,
        DeviceLocks* device_locks,
        bool use_safe_api,
        std::function<bool(NocId)> io_timeout_hang_check);

    ~PcieProtocol() override;

    // DeviceProtocol interface.
    void write_data(
        const void* mem_ptr, tt_xy_pair core, uint64_t addr, size_t size, NocId noc_id, IoOrdering ordering) override;
    void read_data(
        void* mem_ptr, tt_xy_pair core, uint64_t addr, size_t size, NocId noc_id, IoOrdering ordering) override;
    void write_ctrl(
        const void* mem_ptr, tt_xy_pair core, uint64_t addr, size_t size, NocId noc_id, RegisterAccessWidth width)
        override;
    void read_ctrl(
        void* mem_ptr, tt_xy_pair core, uint64_t addr, size_t size, NocId noc_id, RegisterAccessWidth width) override;
    bool write_to_core_range(
        const void* mem_ptr, tt_xy_pair core_start, tt_xy_pair core_end, uint64_t addr, size_t size, NocId noc_id)
        override;
    int get_mmio_id() override;

    // PcieInterface.
    void set_power_state(PowerState state) override;
    bool supports_power_state_requests() const override;
    void set_power_state(uint16_t flags, uint16_t valid_flags) override;
    void bar_write32(uint32_t addr, uint32_t data) override;
    uint32_t bar_read32(uint32_t addr) override;
    int get_numa_node() const override;
    std::optional<uint32_t> get_lane_count() const override;
    std::optional<int> get_physical_slot() const override;
    PcieDeviceInfo get_device_info() const override;

    // IoWindowFactory. The window sits over one of this device's TLBs and carries io_timeout_hang_check like the
    // protocol's own windows, so an overrun aborts only on a confirmed NOC hang.
    std::unique_ptr<IoWindow> create_io_window(
        TargetIoWindowConfig target, HostIoWindowConfig host, IoOrdering ordering) override;

    // Builds a 32-bit NOC register reader for a hang detector to probe NOC liveness with. It is safe to call
    // from io_timeout_hang_check, inside a timed-out op: it reads through its own window and lock, and a hung
    // NOC shows up in the value read rather than as an error.
    std::function<uint32_t(tt_xy_pair core, uint64_t addr, NocId noc)> make_noc_probe_reader();

    // DmaInterface.
    [[nodiscard]] bool dma_read(void* dst, uint64_t src_addr, size_t size, tt_xy_pair core, NocId noc_id) override;
    [[nodiscard]] bool dma_write(
        const void* src, uint64_t dst_addr, size_t size, tt_xy_pair core, NocId noc_id) override;
    [[nodiscard]] bool dma_multicast_write(
        const void* src, uint64_t dst_addr, size_t size, tt_xy_pair core_start, tt_xy_pair core_end, NocId noc_id)
        override;
    bool dma_read_zero_copy(uint64_t dst_iova, uint64_t src_addr, size_t size, tt_xy_pair core, NocId noc_id) override;
    bool dma_write_zero_copy(uint64_t src_iova, uint64_t dst_addr, size_t size, tt_xy_pair core, NocId noc_id) override;
    bool dma_multicast_write_zero_copy(
        uint64_t src_iova, uint64_t dst_addr, size_t size, tt_xy_pair core_start, tt_xy_pair core_end, NocId noc_id)
        override;
    [[nodiscard]] bool dma_write_zero_copy_start(
        uint64_t src_iova, uint64_t dst_addr, size_t size, tt_xy_pair core, NocId noc_id) override;
    [[nodiscard]] bool dma_read_zero_copy_start(
        uint64_t dst_iova, uint64_t src_addr, size_t size, tt_xy_pair core, NocId noc_id) override;
    [[nodiscard]] DmaTransferState dma_write_zero_copy_check() override;
    [[nodiscard]] DmaTransferState dma_read_zero_copy_check() override;
    [[nodiscard]] size_t dma_zero_copy_max_size(uint64_t device_addr) const override;

    // PeerDmaInterface.
    int export_window(tt_xy_pair core, uint64_t addr, size_t size, IoOrdering ordering, NocId noc_id) override;
    std::unique_ptr<PeerWindow> export_window_to_device(
        int device_id,
        tt_xy_pair core,
        uint64_t addr,
        size_t size,
        IoOrdering ordering,
        NocId noc_id,
        WindowFlags flags) override;

private:
    // A size of 0 takes the smallest window still free.
    std::unique_ptr<SiliconTlbWindow> allocate_tlb_window(size_t size, TlbMapping mapping);

    // Data IO goes through a write-combining window, register IO and multicast through an uncached one, each
    // created on first use and reconfigured for every transfer.
    SiliconTlbWindow* get_cached_wc_window();
    SiliconTlbWindow* get_cached_uc_window();
    SiliconTlbWindow* get_cached_window(std::unique_ptr<SiliconTlbWindow>& window, TlbMapping mapping);
    SiliconTlbWindow* get_cached_dma_tlb_window(const tlb_data& config);

    static DmaTransferStrategy create_dma_strategy(tt::ARCH arch);
    static size_t get_dma_tlb_size(tt::ARCH arch);

    enum class DmaDirection { H2D, D2H };

    // Program a transfer into the engine, or report whether it finished. Callers keep the engine to themselves.
    // iova_addr is a real IOVA with the IOMMU enabled, otherwise a physical address. Direction picks the source.
    void program_dma_engine(DmaDirection direction, uint64_t iova_addr, uint32_t tlb_window_addr, size_t size);
    bool dma_is_complete(DmaDirection direction);

    // Program a transfer and wait for it to finish.
    void run_dma_transfer(DmaDirection direction, uint64_t iova_addr, uint32_t tlb_window_addr, size_t size);

    void noc_multicast_write(
        const void* src, size_t size, tt_xy_pair core_start, tt_xy_pair core_end, uint64_t addr, NocId noc_id);

    // The asynchronous zero-copy transfer on the engine. Only the owner thread is told it finished.
    struct InFlightDma {
        std::thread::id owner;
        DmaDirection direction;
        std::chrono::steady_clock::time_point deadline;
        // Keeps other processes off the engine, from the start until the owner's check sees the transfer end.
        std::unique_lock<MutexInterface> pcie_dma_lock;
    };

    tlb_data create_dma_tlb_config(
        uint64_t addr,
        tt_xy_pair core_end,
        NocId noc_id,
        WindowFlags flags,
        std::optional<tt_xy_pair> core_start = std::nullopt);
    bool dma_transfer(void* buffer, size_t size, uint64_t addr, tlb_data config, DmaDirection direction);
    bool dma_transfer_zero_copy(uint64_t iova, size_t size, uint64_t addr, tlb_data config, DmaDirection direction);
    bool dma_zero_copy_start(uint64_t iova, size_t size, uint64_t addr, tlb_data config, DmaDirection direction);
    DmaTransferState dma_zero_copy_check(DmaDirection direction);

    // Keeps other processes off this device's DMA engine. Taken while holding dma_mutex_, never before it.
    std::unique_lock<MutexInterface> lock_dma_engine();
    // Takes the engine for a blocking transfer: waits out an asynchronous one in flight, then holds dma_mutex_ and
    // the PCIE_DMA lock. Throws if the calling thread owns that transfer, since only it could finish it, or if that
    // transfer outlives its deadline, since its owner may have stopped checking it.
    std::pair<std::unique_lock<std::mutex>, std::unique_lock<MutexInterface>> lock_dma_for_blocking_transfer();

    // Offset used to access NOC2AXI config + ARC specific memory (ICCM + CSM + APB).
    static constexpr uint32_t BAR0_OFFSET = 0x1FD00000;

    std::unique_ptr<PCIDevice> pci_device_;
    DeviceLocks* device_locks_;
    DmaTransferStrategy dma_strategy_;
    bool use_safe_api_;
    // Each guards its cached window, so data IO and register IO don't wait on each other.
    std::mutex wc_io_lock_;
    std::mutex uc_io_lock_;
    // Keeps threads of this process off the DMA engine and the DMA TLB window.
    std::mutex dma_mutex_;
    std::optional<InFlightDma> in_flight_dma_;
    // Notified when in_flight_dma_ is cleared, to wake blocking transfers waiting for the engine.
    std::condition_variable dma_idle_;
    std::unique_ptr<SiliconTlbWindow> cached_wc_window_;
    std::unique_ptr<SiliconTlbWindow> cached_uc_window_;
    std::unique_ptr<SiliconTlbWindow> cached_dma_tlb_window_;
    std::function<bool(NocId)> io_timeout_hang_check_;
};

}  // namespace tt::umd
