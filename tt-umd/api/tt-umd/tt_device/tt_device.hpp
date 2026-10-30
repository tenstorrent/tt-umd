// SPDX-FileCopyrightText: © 2025 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "tt-umd/arch/architecture_implementation.hpp"
#include "tt-umd/arch/architecture_registers.hpp"
#include "tt-umd/device_events/device_event_reader.hpp"
#include "tt-umd/firmware/firmware_info_provider.hpp"
#include "tt-umd/firmware_telemetry/arc_telemetry_reader.hpp"
#include "tt-umd/firmware_telemetry/firmware_telemetry_reader.hpp"
#include "tt-umd/io_window/io_window.hpp"
#include "tt-umd/pcie/pci_device.hpp"
#include "tt-umd/soc_arch_descriptor.hpp"
#include "tt-umd/soc_descriptor.hpp"
#include "tt-umd/topology/ip_block_layout.hpp"
#include "tt-umd/tt_device/firmware/device_firmware.hpp"
#include "tt-umd/tt_device/hang_detection/hang_detector.hpp"
#include "tt-umd/tt_device/protocol/device_protocol.hpp"
#include "tt-umd/tt_device/protocol/jtag_interface.hpp"
#include "tt-umd/tt_device/protocol/pcie_interface.hpp"
#include "tt-umd/tt_device/protocol/peer_dma_interface.hpp"
#include "tt-umd/tt_device/protocol/remote_interface.hpp"
#include "tt-umd/tt_device_model/tt_device_model.hpp"
#include "tt-umd/types/arch.hpp"
#include "tt-umd/types/cluster_descriptor_types.hpp"
#include "tt-umd/types/communication_protocol.hpp"
#include "tt-umd/types/core_coordinates.hpp"
#include "tt-umd/types/dma.hpp"
#include "tt-umd/types/eth_training_status.hpp"
#include "tt-umd/types/io_window_config.hpp"
#include "tt-umd/types/noc_id.hpp"
#include "tt-umd/types/power_state.hpp"
#include "tt-umd/types/register_access_width.hpp"
#include "tt-umd/types/risc_type.hpp"
#include "tt-umd/types/xy_pair.hpp"
#include "tt-umd/utils/semver.hpp"
#include "tt-umd/utils/timeouts.hpp"
#include "tt_device_error.hpp"

namespace tt::umd {

class ArcTelemetryReader;
class DeviceFirmware;
class RemoteCommunication;
class SystemMemoryAllocator;
class DmaInterface;
class JtagInterface;
class PcieInterface;
class PcieProtocol;
class RemoteInterface;
enum class NocId : uint8_t;
enum class RiscType : std::uint64_t;
struct CoreCoord;

class TTDevice {
public:
    /**
     * @brief Deprecated aliases of the creation functions in tt_device_factory.hpp, kept until
     * out-of-tree callers move over. Call those directly instead.
     */
    static std::unique_ptr<TTDevice> create(
        int device_number,
        IODeviceType device_type = IODeviceType::PCIe,
        bool use_safe_api = false,
        const std::shared_ptr<SocArchDescriptor> &soc_arch_descriptor = nullptr);

    static std::unique_ptr<TTDevice> create(
        std::unique_ptr<RemoteCommunication> remote_communication,
        const std::shared_ptr<SocArchDescriptor> &soc_arch_descriptor = nullptr);

#ifdef TT_UMD_BUILD_SIMULATION
    static std::unique_ptr<TTDevice> create_simulation_remote(
        std::unique_ptr<RemoteCommunication> remote_communication, const SocDescriptor &soc_descriptor);

    // Builds a remote device that is never initialized over ARC, so it assigns the SoC descriptor itself.
    friend std::unique_ptr<TTDevice> create_simulation_remote_tt_device(
        std::unique_ptr<RemoteCommunication> remote_communication, const SocDescriptor &soc_descriptor);
#endif  // TT_UMD_BUILD_SIMULATION

    // Assigns the SoC descriptor at creation, for devices that never initialize over ARC.
    // TODO: not in Base API spec 1.1.0; remove once simulated and emulated devices build theirs in init_device().
    friend std::unique_ptr<TTDevice> create_tt_device_with_soc_descriptor(
        std::unique_ptr<TTDeviceModel> model, const SocDescriptor &soc_descriptor);

    // Every TTDevice is built around a model, which supplies its identity and the components it
    // runs on: the protocol it talks to hardware over, its architecture implementation and its SoC
    // architecture descriptor. Assembly - probing the architecture, picking the transport and the
    // concrete model - lives in tt_device_factory.hpp, not here.
    explicit TTDevice(std::unique_ptr<TTDeviceModel> model);

    virtual ~TTDevice() = default;

    ArchitectureImplementation *get_architecture_implementation();
    RemoteCommunication *get_remote_communication();

    SystemMemoryAllocator *get_system_memory_allocator();

    DeviceProtocol *get_device_protocol();
    // Null when the device is not reached over PCIe.
    PcieInterface *get_pcie_interface();
    JtagInterface *get_jtag_interface();
    RemoteInterface *get_remote_interface();

    tt::ARCH get_arch() const;

    /**
     * @brief Controls what happens when a hang is confirmed.
     */
    enum class HangAction {
        THROW,   ///< Throw an exception (depending on type of hang) (default).
        RETURN,  ///< Return instead of throwing.
    };

    /**
     * Check if the bus communication is hung.
     *
     * Reads a known register over BAR and compares the result against the hang
     * signature. If the device is not locally accessible (e.g. JTAG or remote),
     * the check is skipped and false is returned.
     *
     * @param data_read  Value to compare against the hang signature. Defaults to
     *                   HANG_READ_VALUE so callers can simply invoke is_bus_hung()
     *                   after any BAR read that returned a suspicious value.
     * @param action     What to do when a hang is confirmed. Defaults to Throw.
     * @return true if the bus communication appears hung (only reachable with ReturnValue).
     * @throws BusHangError if a confirmed hang is detected and action is Throw.
     */
    bool is_bus_hung(uint32_t data_read = HANG_READ_VALUE, HangAction action = HangAction::THROW);

    /**
     * Check if NOC traffic to the device is hung.
     *
     * Sends a read over the specified NOC and compares the result against the
     * hang signature. Only meaningful for locally accessible devices; on remote
     * devices the check is skipped and false is returned.
     *
     * @param noc     NOC to check (NOC0 or NOC1).
     * @param action  What to do when a hang is confirmed. Defaults to Throw.
     * @return true if the NOC appears hung (only reachable with ReturnValue).
     * @throws NocHangError if a confirmed hang is detected and action is Throw.
     */
    bool is_noc_hung(NocId noc, HangAction action = HangAction::THROW);

    // Device memory reads/writes. The host may merge and reorder the accesses (PCIe maps them
    // write-combined), so registers must go through read_ctrl/write_ctrl instead.
    // A transport that cannot honour the requested ordering serves it as IoOrdering::STRICT.
    virtual void read_data(
        void *mem_ptr,
        CoreCoord core,
        uint64_t addr,
        size_t size,
        NocId noc = NocId::DEFAULT_NOC,
        IoOrdering ordering = IoOrdering::STRICT);
    virtual void write_data(
        const void *mem_ptr,
        CoreCoord core,
        uint64_t addr,
        size_t size,
        NocId noc = NocId::DEFAULT_NOC,
        IoOrdering ordering = IoOrdering::STRICT);

    // Register reads/writes reach the device as one access of the given width per register; addr and size must
    // be multiples of that width. 64-bit accesses are supported only on Quasar.
    virtual void read_ctrl(
        void *mem_ptr,
        CoreCoord core,
        uint64_t addr,
        size_t size,
        NocId noc = NocId::DEFAULT_NOC,
        RegisterAccessWidth width = RegisterAccessWidth::BITS32);
    virtual void write_ctrl(
        const void *mem_ptr,
        CoreCoord core,
        uint64_t addr,
        size_t size,
        NocId noc = NocId::DEFAULT_NOC,
        RegisterAccessWidth width = RegisterAccessWidth::BITS32);

    /**
     * @brief Executes a Host-to-Device (H2D) DMA transfer using an internal bounce buffer.
     *
     * Copies from the user-provided buffer into an internal pinned staging buffer
     * before issuing the hardware DMA to the device.
     *
     * @param src Pointer to the user-provided buffer containing the data to send.
     * @param dst_addr Destination address on the target device core.
     * @param size Number of bytes to transfer.
     * @param core Target core coordinate on the device.
     * @param noc Physical network to route the transaction over. Defaults to NocId::DEFAULT_NOC.
     */
    virtual void dma_write(
        const void *src, uint64_t dst_addr, size_t size, CoreCoord core, NocId noc = NocId::DEFAULT_NOC);

    /**
     * @brief Executes a Device-to-Host (D2H) DMA transfer using an internal bounce buffer.
     *
     * DMAs data into an internal pinned staging buffer and then copies it into the
     * user-provided buffer.
     *
     * @param dst Pointer to the user-provided buffer where data will be received.
     * @param src_addr Source address on the target device core.
     * @param size Number of bytes to transfer.
     * @param core Source core coordinate on the device.
     * @param noc Physical network to route the transaction over. Defaults to NocId::DEFAULT_NOC.
     */
    virtual void dma_read(void *dst, uint64_t src_addr, size_t size, CoreCoord core, NocId noc = NocId::DEFAULT_NOC);

    /**
     * @brief Executes a multicast Host-to-Device DMA transfer using an internal bounce buffer.
     *
     * Broadcasts data to a rectangular grid of cores via the internal staging buffer. Cores must be
     * specified in the translated coordinate system so that the write lands on the intended cores.
     *
     * @param src Pointer to the user-provided buffer containing the data to send.
     * @param dst_addr Destination address on the target device cores.
     * @param size Number of bytes to transfer.
     * @param core_start Top-left core coordinate of the multicast grid.
     * @param core_end Bottom-right core coordinate of the multicast grid.
     * @param noc Physical network to route the transaction over. Defaults to NocId::DEFAULT_NOC.
     */
    virtual void dma_write_to_core_range(
        const void *src,
        uint64_t dst_addr,
        size_t size,
        CoreCoord core_start,
        CoreCoord core_end,
        NocId noc = NocId::DEFAULT_NOC);

    /**
     * @brief Executes a zero-copy Device-to-Host (D2H) DMA transfer.
     *
     * Operates directly on caller-managed pinned host memory identified by its IOVA, bypassing the
     * internal staging buffer. Unlike dma_read, there is no non-DMA fallback: this throws if DMA is
     * unavailable.
     *
     * @param dst_iova IOVA of the destination pinned host memory buffer.
     * @param src_addr Source address on the target device core.
     * @param size Number of bytes to transfer.
     * @param core Source core coordinate on the device.
     * @param noc Physical network to route the transaction over. Defaults to NocId::DEFAULT_NOC.
     */
    virtual void dma_read_zero_copy(
        uint64_t dst_iova, uint64_t src_addr, size_t size, CoreCoord core, NocId noc = NocId::DEFAULT_NOC);

    /**
     * @brief Executes a zero-copy Host-to-Device (H2D) DMA transfer.
     *
     * Operates directly on caller-managed pinned host memory identified by its IOVA, bypassing the
     * internal staging buffer. Unlike dma_write, there is no non-DMA fallback: this throws if DMA is
     * unavailable.
     *
     * @param src_iova IOVA of the source pinned host memory buffer.
     * @param dst_addr Destination address on the target device core.
     * @param size Number of bytes to transfer.
     * @param core Target core coordinate on the device.
     * @param noc Physical network to route the transaction over. Defaults to NocId::DEFAULT_NOC.
     */
    virtual void dma_write_zero_copy(
        uint64_t src_iova, uint64_t dst_addr, size_t size, CoreCoord core, NocId noc = NocId::DEFAULT_NOC);

    /**
     * @brief Executes a zero-copy multicast Host-to-Device DMA transfer.
     *
     * Broadcasts data to a rectangular grid of cores directly from caller-managed pinned host memory, bypassing the
     * internal staging buffer. Unlike dma_write_to_core_range, there is no non-DMA fallback: this throws if DMA is
     * unavailable.
     *
     * @param src_iova IOVA of the source pinned host memory buffer.
     * @param dst_addr Destination address on the target device cores.
     * @param size Number of bytes to transfer.
     * @param core_start Top-left core coordinate of the multicast grid.
     * @param core_end Bottom-right core coordinate of the multicast grid.
     * @param noc Physical network to route the transaction over. Defaults to NocId::DEFAULT_NOC.
     * @throws error::RuntimeError if the device has no DmaInterface or its DMA is unavailable.
     */
    void dma_write_to_core_range_zero_copy(
        uint64_t src_iova,
        uint64_t dst_addr,
        size_t size,
        CoreCoord core_start,
        CoreCoord core_end,
        NocId noc = NocId::DEFAULT_NOC);

    /**
     * @brief Starts a zero-copy Host-to-Device DMA transfer without waiting for it.
     *
     * Only the calling thread sees the transfer finish, so it must poll dma_write_zero_copy_check() until
     * FINISHED or ERROR, keeping the source memory pinned and unchanged until then. Blocking DMA calls from
     * that thread throw meanwhile.
     *
     * @param src_iova IOVA of the source pinned host memory buffer.
     * @param dst_addr Destination address on the target device core. Must be a multiple of 4.
     * @param size Number of bytes to transfer. Non-zero multiple of 4, at most dma_zero_copy_max_size(dst_addr).
     * @param core Target core coordinate on the device.
     * @param noc Physical network to route the transaction over.
     * @return false if the device is busy and nothing was started.
     */
    [[nodiscard]] bool dma_write_zero_copy_start(
        uint64_t src_iova, uint64_t dst_addr, size_t size, CoreCoord core, NocId noc = NocId::DEFAULT_NOC);

    /**
     * @brief Device-to-Host counterpart of dma_write_zero_copy_start(). Destination memory must not be
     * read until the transfer finishes. Not supported on Blackhole.
     */
    [[nodiscard]] bool dma_read_zero_copy_start(
        uint64_t dst_iova, uint64_t src_addr, size_t size, CoreCoord core, NocId noc = NocId::DEFAULT_NOC);

    /**
     * @brief Reports on the Host-to-Device transfer in flight on this device, without waiting.
     *
     * The thread that started the transfer gets FINISHED or ERROR exactly once, after which the device is free
     * and later checks return IDLE. Any other thread of this process gets IN_PROGRESS while a Host-to-Device
     * transfer, or a blocking transfer in either direction, is in flight and IDLE otherwise. Transfers started by other
     * processes are not reported; whether the device is free is told by the return value of
     * dma_write_zero_copy_start().
     */
    [[nodiscard]] DmaTransferState dma_write_zero_copy_check();

    /**
     * @brief Device-to-Host counterpart of dma_write_zero_copy_check().
     */
    [[nodiscard]] DmaTransferState dma_read_zero_copy_check();

    /**
     * @brief Most bytes a single asynchronous zero-copy transfer starting at device_addr can move, in either
     * direction.
     *
     * @param device_addr Address on the device core the transfer starts at.
     */
    [[nodiscard]] size_t dma_zero_copy_max_size(uint64_t device_addr) const;

    /**
     * NOC multicast write function that will write data to multiple cores on NOC grid. Multicast writes data to a grid
     * of cores. Ideally cores should be in translated coordinate system. Putting cores in translated coordinate systems
     * will ensure that the write will land on the correct cores.
     *
     * @param src pointer to memory from which the data is sent
     * @param size number of bytes
     * @param core_start starting core coordinates (x,y) of the multicast write
     * @param core_end ending core coordinates (x,y) of the multicast write
     * @param addr address on the device where data will be written
     */
    virtual void write_to_core_range(
        const void *src,
        size_t size,
        CoreCoord core_start,
        CoreCoord core_end,
        uint64_t addr,
        NocId noc = NocId::DEFAULT_NOC);

    /**
     * NOC multicast write function that will write data to all TENSIX cores in the grid.
     *
     * @param src pointer to memory from which the data is sent
     * @param size number of bytes
     * @param addr address on the device where data will be written
     */
    virtual void write_to_core_range(const void *src, size_t size, uint64_t addr, NocId noc = NocId::DEFAULT_NOC);

    ChipInfo get_chip_info([[maybe_unused]] NocId noc = NocId::DEFAULT_NOC);

    FirmwareBundleVersion get_firmware_version([[maybe_unused]] NocId noc = NocId::DEFAULT_NOC);

    /**
     * Interface to the device's management firmware. Owned by the model, so never null; created
     * with the device, initialized by init_device() through DeviceFirmware::init_firmware().
     */
    DeviceFirmware *get_device_firmware() const;

    /**
     * @brief Waits for the device's management firmware to signal that it is fully initialized and operational.
     *
     * Part of init_device(), which also builds the SocDescriptor; call this alone only when the firmware
     * has to be up before the rest of the initialization.
     *
     * @param timeout_ms Maximum duration to wait for the firmware startup sequence.
     * Defaults to @ref timeout::FIRMWARE_STARTUP_TIMEOUT.
     * @param noc Physical network to route the transaction over. Defaults to NocId::DEFAULT_NOC.
     */
    void init_firmware(
        const std::chrono::milliseconds timeout_ms = timeout::FIRMWARE_STARTUP_TIMEOUT, NocId noc = NocId::DEFAULT_NOC);

    /**
     * @brief Sends a command to the device's management firmware and waits for the result.
     *
     * @param msg_code Command identifier understood by the firmware.
     * @param args Arguments for the command (device-specific limits apply).
     * @param timeout Timeout for the command to complete.
     * @param noc Physical network to route the transaction over. Defaults to NocId::DEFAULT_NOC.
     * @return DeviceCommandResult The exit code and any return values from the firmware.
     */
    DeviceCommandResult send_device_command(
        uint32_t msg_code,
        const std::vector<uint32_t> &args = {},
        std::chrono::milliseconds timeout = timeout::FIRMWARE_MESSAGE_TIMEOUT,
        NocId noc = NocId::DEFAULT_NOC);

    /**
     * @brief Waits for the specified Ethernet core to complete its link training sequence.
     * @param eth_core Target Ethernet core coordinates.
     * @param timeout_ms Maximum duration to wait for training completion.
     * Defaults to @ref timeout::ETH_TRAINING_TIMEOUT.
     * @param noc Physical network to route the transaction over. Defaults to NocId::DEFAULT_NOC.
     * @return true if training completed successfully within the timeout.
     */
    bool wait_eth_core_training(
        const CoreCoord eth_core,
        const std::chrono::milliseconds timeout_ms = timeout::ETH_TRAINING_TIMEOUT,
        NocId noc = NocId::DEFAULT_NOC);

    /**
     * @brief Waits for the specified DRAM channel to complete its hardware training and calibration.
     * @param dram_channel The index of the DRAM channel to poll.
     * @param timeout_ms Maximum duration to wait for training completion.
     * Defaults to @ref timeout::DRAM_TRAINING_TIMEOUT.
     * @param noc Physical network to route the transaction over. Defaults to NocId::DEFAULT_NOC.
     * @return true if training completed successfully within the timeout.
     */
    bool wait_dram_channel_training(
        const uint32_t dram_channel,
        const std::chrono::milliseconds timeout_ms = timeout::DRAM_TRAINING_TIMEOUT,
        NocId noc = NocId::DEFAULT_NOC);

    FirmwareTelemetryReader *get_firmware_telemetry_reader() const;

    FirmwareInfoProvider *get_firmware_info_provider() const;

    /**
     * @brief Creates a reader for this device's event records.
     *
     * @return A new reader, or nullptr if the device or its driver does not deliver events.
     */
    std::unique_ptr<DeviceEventReader> create_event_reader();

    /**
     * @brief Requests a hardware power domain state change.
     *
     * Claims or releases full power domains. No-op for remote devices. Leaves the clock request made by
     * set_clock_state() untouched, so the two can be called in any order.
     *
     * @param state The requested power state (HIGH or LOW).
     * @param noc NOC to route through (if the feature is routed through NOC).
     */
    virtual void set_power_state(PowerState state, NocId noc = NocId::DEFAULT_NOC);

    /**
     * @brief Sets the device clock frequency.
     *
     * Controls the AICLK frequency the device runs at. Distinct from set_power_state(), which
     * manages hardware power domains and can be combined with it in any order.
     *
     * Waits for AICLK to reach the requested value, and only warns if it does not settle: the firmware keeps
     * AICLK at maximum while any other client requests it, so an IDLE request may never reach the minimum.
     *
     * @param state The target clock state (BUSY = max frequency, IDLE = min frequency).
     * @param noc NOC to route through (if the feature is routed through NOC).
     */
    void set_clock_state(ClockState state, NocId noc = NocId::DEFAULT_NOC);

    /**
     * @brief Retrieves the current AICLK frequency, read from the telemetry the firmware publishes.
     *
     * @return uint32_t Current AICLK frequency in MHz.
     * @throws error::UninitializedDeviceError before init_device() has run.
     * @throws error::RuntimeError if the firmware publishes no AICLK telemetry.
     */
    uint32_t get_clock_freq([[maybe_unused]] NocId noc = NocId::DEFAULT_NOC) const;

    uint32_t get_max_clock_freq([[maybe_unused]] NocId noc = NocId::DEFAULT_NOC) const;

    /**
     * @brief Retrieves the minimum supported clock frequency of the device.
     *
     * A static architecture constant (the idle AICLK), not firmware state, so it is served by the
     * architecture implementation.
     *
     * @return uint32_t Minimum clock frequency in MHz.
     */
    uint32_t get_min_clock_freq([[maybe_unused]] NocId noc = NocId::DEFAULT_NOC) const;

    // Advance the device by one clock cycle. Only a device whose model has a controllable clock
    // (e.g. simulation) moves; a no-op otherwise. Simulator clocking must be deterministic, so the
    // clock is advanced synchronously from the calling thread rather than driven by a
    // background thread.
    virtual void advance_device_execution();

    uint64_t get_board_id() const;

    uint8_t get_asic_location() const;

    BoardType get_board_type() const;

    bool get_noc_translation_enabled([[maybe_unused]] NocId noc = NocId::DEFAULT_NOC) const;

    double get_asic_temperature([[maybe_unused]] NocId noc = NocId::DEFAULT_NOC) const;

    /**
     * @brief Blocks until all in-flight, non-MMIO data writes have reached their destination.
     * @param noc Physical network to route the transaction over. Defaults to NocId::DEFAULT_NOC.
     *
     * Guarantees that all transactions sent via remote communication have completed
     * before proceeding. No-op when the device is not remote.
     */
    void wait_for_non_mmio_flush(NocId noc = NocId::DEFAULT_NOC);

    bool is_remote() const;

    void init_device(
        std::chrono::milliseconds timeout_ms = timeout::FIRMWARE_STARTUP_TIMEOUT,
        [[maybe_unused]] NocId noc = NocId::DEFAULT_NOC);

    uint64_t get_refclk_counter([[maybe_unused]] NocId noc = NocId::DEFAULT_NOC) const;

    int get_communication_device_id() const;

    IODeviceType get_communication_device_type() const;

    /**
     * @brief Returns the NUMA node associated with this device.
     * @return int NUMA node ID, or -1 if the device is not PCIe-connected or the system is non-NUMA.
     */
    int get_numa_node() const;

    /**
     * @brief Returns which baby RISCs are currently held in soft reset.
     * @param core Target core coordinates.
     * @param noc NOC to route through (if the feature is routed through NOC).
     * @return Bitmask of RISCs currently in reset.
     * @throws std::runtime_error if the device cannot report the reset state.
     */
    RiscType get_risc_reset_state(CoreCoord core, NocId noc = NocId::DEFAULT_NOC);

    /**
     * Assert risc reset for a specific core.
     *
     * @param core Core to assert reset for, in translated coordinates
     * @param selected_riscs Bitmask of riscs to assert reset for
     * @param noc NOC to route through (if the feature is routed through NOC)
     * Marked for deletion. Do not use.
     */
    void assert_risc_reset(CoreCoord core, const RiscType selected_riscs, NocId noc = NocId::DEFAULT_NOC);

    /**
     * Deassert risc reset for a specific core.
     *
     * @param core Core to deassert reset for, in translated coordinates
     * @param selected_riscs Bitmask of riscs to deassert reset for
     * @param staggered_start Whether to use staggered start
     * @param noc NOC to route through (if the feature is routed through NOC)
     */
    void deassert_risc_reset(
        CoreCoord core, const RiscType selected_riscs, bool staggered_start = false, NocId noc = NocId::DEFAULT_NOC);

    // Mimir firmware-load window. Cold reset is already released by bring-up. This releases the
    // uncore while the harts stay held, then programs the DMRISC remap. The block does not answer
    // while the uncore is in reset, so a full reset (which asserts the uncore) drops the entries
    // bring-up wrote. Call this after that assert and before loading firmware or writing reset
    // vectors; deassert of RiscType::ALL programs the entries again before it releases the harts.
    void release_mimir_uncore_for_firmware_load(CoreCoord core);

    /**
     * @brief Creates an I/O window mapping a region of host virtual address space to device address space.
     *
     * The returned window supports direct pointer-style reads and writes to device memory.
     * It can be reconfigured at runtime to point to different device addresses.
     *
     * The window is created large enough to cover the requested size, rounded up to a size the
     * architecture provides; @ref IoWindow::get_size reports what was actually created. A requested
     * size of 0 leaves the choice to the implementation. Cores are named in the translated coordinate
     * system, and a target without a NOC is routed over the NOC selected for this thread. Naming a
     * second corner makes the window a multicast grid, which requires NOC translation.
     *
     * @param target Device-side target describing the core(s), address, optional NOC and flags.
     * See @ref TargetIoWindowConfig.
     * @param host Host-side properties (caching strategy and requested size).
     * See @ref HostIoWindowConfig.
     * @param ordering Transaction ordering mode to apply to the mapping.
     * @return An exclusively owned handle to the newly created @ref IoWindow.
     * @throws error::RuntimeError if this device cannot map I/O windows, e.g. a chip reached over a remote link.
     */
    std::unique_ptr<IoWindow> create_io_window(
        TargetIoWindowConfig target, HostIoWindowConfig host, IoOrdering ordering = IoOrdering::STRICT);

    /**
     * The access points this device owns: their ordinals in its IP's layout (docs/IP_LAYOUT.md).
     * Empty for a device that is not part of one, or whose model does not identify them. The device's
     * own IO goes over one of them.
     */
    // TODO: temporary - this and get_flat_address() stay virtual only until the RTL simulation backend answers them
    // from its model.
    virtual std::vector<AccessPointId> get_access_points() const;

    /**
     * The flat address of @p offset in @p core's memory through access point @p access_point, for an
     * IoWindow with @p flags and @p ordering: the global address another device's kernels use to
     * reach it, as fabric needs. Read-only; this device's own IO is unaffected.
     *
     * @param access_point One of get_access_points().
     * @param core Target core, in this device's soc descriptor frame.
     * @return nullopt when the device has no flat addresses, or its map has no window for @p flags
     *         and @p ordering.
     * @throws error::UnresolvableCoordinateError if @p core is not LITERAL and the device has no SocDescriptor yet.
     */
    virtual std::optional<uint64_t> get_flat_address(
        AccessPointId access_point, CoreCoord core, WindowFlags flags, IoOrdering ordering, uint64_t offset = 0) const;

    /**
     * Export a NOC-addressable region as a dma-buf file descriptor a peer device can DMA to and from. See
     * PeerDmaInterface::export_window for the full contract; the caller owns the returned fd and
     * must close() it.
     *
     * @param core Core to target.
     * @param addr Address within the core to aim the exported region at; must be page-aligned.
     * @param size Number of bytes to export; must be page-aligned and non-zero.
     * @param ordering Ordering mode for the TLB window backing the export.
     * @param noc NOC to route the exported traffic over.
     * @throws if this device has no PeerDmaInterface.
     */
    virtual int export_dmabuf(
        CoreCoord core,
        uint64_t addr,
        size_t size,
        IoOrdering ordering = IoOrdering::RELAXED,
        NocId noc = NocId::DEFAULT_NOC);

    /**
     * Make a NOC-addressable region of this device reachable by device @p device_id over peer-to-peer PCIe. See
     * PeerDmaInterface::export_window_to_device for the contract.
     *
     * @throws error::RuntimeError if this device has no PeerDmaInterface.
     */
    std::unique_ptr<PeerWindow> export_window_to_device(
        int device_id,
        CoreCoord core,
        uint64_t addr,
        size_t size,
        IoOrdering ordering = IoOrdering::RELAXED,
        NocId noc = NocId::DEFAULT_NOC,
        WindowFlags flags = WindowFlags::None);

    static void set_sigbus_safe_handler(bool set_safe_handler);

    const SocDescriptor &get_soc_descriptor() const;

    // Pre-spec names, kept until external users migrate. The overridable ones stay virtual, so a subclass that still
    // overrides an old name receives the calls made through it.
    [[deprecated("Use init_device()")]] void init_tt_device(
        std::chrono::milliseconds timeout_ms = timeout::FIRMWARE_STARTUP_TIMEOUT, NocId noc = NocId::DEFAULT_NOC) {
        init_device(timeout_ms, noc);
    }

    [[deprecated("Use read_data()")]] virtual void read_from_device(
        void *mem_ptr,
        CoreCoord core,
        uint64_t addr,
        size_t size,
        NocId noc = NocId::DEFAULT_NOC,
        IoOrdering ordering = IoOrdering::STRICT) {
        read_data(mem_ptr, core, addr, size, noc, ordering);
    }

    [[deprecated("Use write_data()")]] virtual void write_to_device(
        const void *mem_ptr,
        CoreCoord core,
        uint64_t addr,
        size_t size,
        NocId noc = NocId::DEFAULT_NOC,
        IoOrdering ordering = IoOrdering::STRICT) {
        write_data(mem_ptr, core, addr, size, noc, ordering);
    }

    [[deprecated("Use read_ctrl()")]] virtual void read_from_device_reg(
        void *mem_ptr,
        CoreCoord core,
        uint64_t addr,
        size_t size,
        NocId noc = NocId::DEFAULT_NOC,
        RegisterAccessWidth width = RegisterAccessWidth::BITS32) {
        read_ctrl(mem_ptr, core, addr, size, noc, width);
    }

    [[deprecated("Use write_ctrl()")]] virtual void write_to_device_reg(
        const void *mem_ptr,
        CoreCoord core,
        uint64_t addr,
        size_t size,
        NocId noc = NocId::DEFAULT_NOC,
        RegisterAccessWidth width = RegisterAccessWidth::BITS32) {
        write_ctrl(mem_ptr, core, addr, size, noc, width);
    }

    [[deprecated("Use write_to_core_range()")]] virtual void noc_multicast_write(
        const void *src,
        size_t size,
        CoreCoord core_start,
        CoreCoord core_end,
        uint64_t addr,
        NocId noc = NocId::DEFAULT_NOC) {
        write_to_core_range(src, size, core_start, core_end, addr, noc);
    }

    [[deprecated("Use write_to_core_range()")]] virtual void noc_multicast_write(
        const void *src, size_t size, uint64_t addr, NocId noc = NocId::DEFAULT_NOC) {
        write_to_core_range(src, size, addr, noc);
    }

protected:
    // A write aimed at a Quasar/Grendel CCE (DRAM) core inside the CCE_RESET_VECTOR_BASE range
    // programs the CCE's own tt_cluster_ctrl reset-vector register plane.
    // Returns true when the write was handled. Any subclass that overrides write_data has to
    // call this itself, or its CCEs boot from whatever vector bring-up left behind.
    bool apply_cce_reset_vector_write(const void *mem_ptr, CoreCoord core, uint64_t addr, size_t size);

    // Per-Mimir register write. core selects the CCE, and the resolver adds that CCE's place in the
    // Mimir config window.
    void write_mimir_reset_vector_register(CoreCoord core, uint32_t hart, uint64_t reset_vector);

    // PF_CTRL_RESET assert/release. hart_bits is the PF_CTRL bit mask (bits 1-8 are harts 0-7).
    // reset_uncore also drives bit 0, with the same polarity as the harts: 1 = released. A full
    // reset (RiscType::ALL) passes reset_uncore, matching Quasar worker DM uncore; a partial hart
    // selection leaves the uncore bit unchanged.
    void apply_mimir_pf_ctrl_reset(CoreCoord core, uint64_t hart_bits, bool release, bool reset_uncore);

    // One DMRISC remap entry. Addresses are bytes; the register stores them >> 6.
    void write_mimir_dmrisc_remap_entry(
        CoreCoord core, uint32_t entry, uint64_t region_start, uint64_t region_end, uint64_t local_base);

    // Entries 0 (config), 1 (both CCE SRAMs) and 2 (this Mimir's 8 GiB GDDR window). channel is
    // the CCE's DRAM channel, which selects the Mimir's SPA instance.
    void program_mimir_dmrisc_remap(CoreCoord core, uint32_t channel);

    // Mimir-local CCE control uses this resolver. Null on devices that are not a Mimir package.
    void set_grendel_address_resolver(class GrendelNocAddressResolver *resolver);

    // Flat-address read/write used after the resolver. Mimir-local devices implement it with the
    // chippy memory map. The default rejects the access.
    virtual void read_flat_address(uint64_t addr, void *dst, size_t size);
    virtual void write_flat_address(uint64_t addr, const void *src, size_t size);

    // Emulates a NOC multicast write by issuing a unicast write_data to every core in the
    // [core_start, core_end] grid. Simulation backends have no hardware multicast, so they delegate
    // their write_to_core_range override here instead of duplicating the fallback loop.
    void multicast_write_via_unicast(
        const void *src,
        size_t size,
        CoreCoord core_start,
        CoreCoord core_end,
        uint64_t addr,
        NocId noc = NocId::DEFAULT_NOC);

    void construct_soc_descriptor(const std::shared_ptr<SocArchDescriptor> &soc_arch_descriptor, NocId noc);
    void set_soc_descriptor(const SocDescriptor &soc_descriptor);

private:
    xy_pair resolve_coordinate(CoreCoord core, NocId noc) const;

    /** The (coordinate, address) pair to put on the wire for @p core at @p addr. */
    std::pair<xy_pair, uint64_t> resolve_target(CoreCoord core, uint64_t addr, size_t size, NocId noc) const;

    DmaInterface *get_dma_interface() const;

    RiscReset *get_risc_reset();
    void read_mimir_local(CoreCoord core, uint64_t mimir_local_offset, void *dst, size_t size);
    void write_mimir_local(CoreCoord core, uint64_t mimir_local_offset, const void *src, size_t size);

    // Hart bits only. The uncore stays as bring-up left it: holding that bit stalls the AXI master.
    void apply_keraunos_hart_reset(CoreCoord core, uint64_t hart_bits, bool release);

    // A register-width write at local 0 on a Keraunos ethernet core programs tt_cluster_ctrl.
    // A larger write at the same address is SRAM. Offset 0 is broadcast to every hart.
    bool apply_keraunos_reset_vector_write(const void *mem_ptr, CoreCoord core, uint64_t addr, size_t size);

    std::unique_ptr<TTDeviceModel> model_;
    std::optional<SocDescriptor> soc_descriptor_ = std::nullopt;
    class GrendelNocAddressResolver *grendel_address_resolver_ = nullptr;
};

}  // namespace tt::umd
