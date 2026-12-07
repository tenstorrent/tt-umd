// SPDX-FileCopyrightText: © 2025 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#pragma once
#include <fmt/format.h>

#include <cassert>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <initializer_list>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "tt-umd-workload/chip/chip.hpp"
#include "tt-umd-workload/chip/remote_chip.hpp"
#include "tt-umd-workload/cluster_device_event_listener.hpp"
#include "tt-umd/cluster_descriptor.hpp"
#include "tt-umd/soc_descriptor.hpp"
#ifdef TT_UMD_BUILD_SIMULATION
#include "tt-umd/simulation/simulation_connector.hpp"
#endif  // TT_UMD_BUILD_SIMULATION
#include "tt-umd/device_events/device_event_listener.hpp"
#include "tt-umd/topology/topology_discovery.hpp"
#include "tt-umd/topology/topology_discovery_options.hpp"
#include "tt-umd/tt_device/protocol/grendel_jtag_protocol.hpp"
#include "tt-umd/tt_device/remote_communication.hpp"
#include "tt-umd/tt_device/tt_device.hpp"
#include "tt-umd/types/arch.hpp"
#include "tt-umd/types/cluster_descriptor_types.hpp"
#include "tt-umd/types/cluster_types.hpp"
#include "tt-umd/types/communication_protocol.hpp"
#include "tt-umd/types/core_coordinates.hpp"
#include "tt-umd/types/io_window_config.hpp"
#include "tt-umd/types/risc_type.hpp"
#include "tt-umd/types/tlb.hpp"
#include "tt-umd/types/xy_pair.hpp"
#include "tt-umd/utils/semver.hpp"
#include "tt-umd/utils/timeouts.hpp"

namespace tt {
enum class ARCH;
}  // namespace tt

namespace tt::umd {

class ClusterDescriptor;
class EthernetBroadcast;
class IoWindow;
class LocalChip;
class RemoteChip;

/**
 * Chip type to create under the Cluster class.
 * - Silicon means that the chips under cluster will be connected to actual physical devices connected to the system.
 * - Simulation is used for simulation runs.
 * - Mock is used for testing purposes, implementation of all functions is empty.
 * - SWEmule uses software emulation via tt-emule with memory-backed I/O and no physical hardware.
 *   Requires TT_UMD_BUILD_EMULE=ON at build time.
 */
enum ChipType {
    SILICON,
    SIMULATION,
    MOCK,
    SWEMULE,
    EMU_AXI,
    GRENDEL_JTAG,
};

/**
 * Different parameters when creating a Cluster object.
 * Each of the options provides a default value, so in general any combination of overridden options can be used when
 * constructing Cluster objects. Having this struct saves us from having a lot of different constructor overloads.
 */
struct ClusterOptions {
    /**
     * Chip type to create.
     */
    ChipType chip_type = ChipType::SILICON;

    /**
     * Number of host memory channels (hugepages) per MMIO device.
     * If not provided, the value is determined automatically by determining the max
     * amount of chips connected through one PCIe interface in the ClusterDescriptor.
     */
    std::optional<uint32_t> num_host_mem_ch_per_mmio_device = std::nullopt;

    /**
     * Used to constrain Cluster by specifying which chips should be present.
     * For chip_type == ChipType::MOCK, used to specify list of mock chips.
     * Uses logical IDs.
     * This has no effect on SILICON chip type, use TT_VISIBLE_DEVICES instead.
     */
    std::unordered_set<ChipId> target_devices;

    /**
     * Only used for SIMULATION and MOCK chip types. Throws an error if passed for SILICON.
     */
    ClusterDescriptor* cluster_descriptor = nullptr;

    /**
     * This parameter is used only for SIMULATION chip type.
     */
    std::filesystem::path simulator_directory = "";

    /**
     * Chippy emu_axi endpoint. Used only for EMU_AXI chip type.
     */
    std::string emu_host;
    uint32_t emu_port = 0;

    /**
     * EMU_AXI only: attach without sending INIT. The SiVal servers implement INIT as a full reset,
     * so a client that attaches after another client has brought the model up must not send it.
     */
    bool emu_skip_init = false;

    /**
     * OpenOCD TCL RPC endpoint for a pre-initialized Grendel package. Used only for
     * GRENDEL_JTAG. OpenOCD/probe setup and fabric initialization are owned by the caller.
     */
    std::string grendel_jtag_host;
    uint32_t grendel_jtag_port = kDefaultOpenOcdTclPort;
    uint32_t grendel_jtag_chiplet = 0;
    bool grendel_jtag_use_v1 = false;

    /**
     * Host SIMULATION chip type only: expose simulated chips over per-chip sockets so other
     * processes can attach as clients. Disabled by default so ordinary in-process simulator runs
     * remain private and can run independently in parallel.
     */
    bool serve_simulation_devices_over_sockets = false;

    /**
     * Host SIMULATION chip type only: optional callback invoked when a client sends SHUTDOWN over a
     * chip's socket, so a long-running host (e.g. the sim_server tool) can be stopped in-band. It is
     * fixed when the host starts serving and must only signal (be non-blocking) and be safe to call
     * more than once. Empty means SHUTDOWN is acknowledged as a no-op.
     */
    std::function<void()> simulation_shutdown_handler;

    /**
     * Host SIMULATION chip type only: the directory this host serves its per-chip sockets in.
     * Empty means allocate a fresh one, so distinct hosts on the same machine never collide; set it
     * to serve in a specific directory (e.g. one the caller pre-allocated to report to the user).
     */
    std::filesystem::path simulator_server_directory = "";

    /*
     * Options related to topology discovery. Its transport (io_device_type) and SoC descriptor path
     * (soc_descriptor_path) apply to every chip type; the rest only to SILICON.
     */
    TopologyDiscoveryOptions topology_discovery_options = {};
};

/**
 * Cluster class should be used as a main interface to our devices. In addition to constructing individual Chips and
 * initializing them, this class provides topology discovery capabilities, ways to broadcast to more than one Chip, etc.
 */
class Cluster {
public:
    /**
     * The constructor discovers the topology of the system, creates a cluster descriptor object, and initializes
     * Chips based on passed options and the discovered topology. This can include, but is not limited to:
     * - Getting the base address for the Device which is to be used when accessing it through the API, including memory
     * mapping the device address space.
     * - Setting up security access (if any).
     * - Establishing a link to the kernel module driver (if any).
     * - Additional setup needed for read/write operation from the device. DMA setup (if any).
     * - Allocating system memory that the device has access to.
     * - Setup access to DRAM module.
     * - Create SoCDescriptors from passed custom soc descriptor yaml path.
     * - Perform this for each of the chips connected to the system.
     * @param options See documentation of ClusterOptions for explanation of specific arguments.
     */
    Cluster() : Cluster(ClusterOptions{}) {}

    // Explicit to prevent implicit conversion from ClusterOptions at call sites.
    explicit Cluster(ClusterOptions options);

    /**
     * Closing the device. Should undo everything that was done in the constructor. Break created links, free memory,
     * leave the device in a state where it can be re-initialized.
     */
    ~Cluster();

    //---------- Functions related to topology, discovery and device description.

    /**
     * Create a cluster descriptor object. This function will create a cluster descriptor object based on the
     * soc descriptor yaml file passed to the constructor. If no soc descriptor is passed, the function will create a
     * cluster descriptor object based on the devices connected to the system.
     */
    static std::unique_ptr<ClusterDescriptor> create_cluster_descriptor(
        const std::string& sdesc_path = {},
        IODeviceType device_type = IODeviceType::PCIe,
        const TopologyDiscoveryOptions& topology_discovery_options = {});

    /**
     * Get cluster descriptor object being used. This object contains topology information about the cluster.
     * Consult ClusterDescriptor documentation for more information on the cluster descriptor.
     *
     * The returned pointer is valid only until the next call to refresh_cluster_description(), which replaces
     * the underlying object. Do not retain this pointer across a refresh.
     */
    ClusterDescriptor* get_cluster_description();

    /**
     * Refresh the cluster descriptor by re-running topology discovery.
     * This updates the cluster's view of the topology (e.g. firmware versions, ethernet connections)
     * without recreating the chips and devices.
     * Only supported for SILICON chip type.
     *
     * Any pointer previously obtained from get_cluster_description() is invalidated by this call.
     * Callers must re-fetch the descriptor after refreshing.
     */
    void refresh_cluster_description();

    /**
     * Get set of chip ids for all chips in the cluster.
     */
    std::set<ChipId> get_target_device_ids();

    /**
     * Get all logical ids for all local chips targeted by UMD.
     */
    std::set<ChipId> get_target_mmio_device_ids();

    /**
     * Get all logical ids for all Ethernet Mapped chips targeted by UMD.
     * Returns an empty set if no remote chips exist in the cluster.
     */
    std::set<ChipId> get_target_remote_device_ids();

    /**
     * Get soc descriptor for specified chip.
     *
     * @param chip_id Chip to get soc descriptor for.
     */
    const SocDescriptor& get_soc_descriptor(ChipId chip_id) const;

    //---------- Functions used for configuration and initialization.

    /**
     * Set Barrier Address Map parameters used by UMD to communicate with the TT Device.
     * This function should be called right after the device is created. This sets up barrier addresses for tensix L1,
     * eth L1, and DRAM. Barrier addresses are used when calling l1_membar, dram_membar and wait_for_non_mmio_flush.
     * These need to be setup only for the synchronisation purposes between the host and the device.
     *
     * @param barrier_address_params  All the barrier parameters required by UMD
     */
    void set_barrier_address_params(const BarrierAddressParams& barrier_address_params);

    /**
     * Maps a core into host address space, anchored at an address on that core. Reads and writes
     * through the returned window address it as offsets from that anchor. The window is created
     * large enough to cover the requested size, rounded up to a size the architecture provides.
     *
     * The caller owns the window: the mapping is released when it is destroyed, so it must be held
     * for as long as it is used, and it must not outlive this Cluster. Returns nullptr for chips
     * with no device behind them (mock and emulated).
     *
     * Cores may be given in any coordinate system; they are translated against this chip's mapping.
     * Naming a second corner makes the window a multicast grid, which requires NOC translation.
     *
     * @param chip Device to target.
     * @param core_start Core to map, or upper-left corner of a multicast grid.
     * @param addr Address on the core(s) the window is anchored at.
     * @param host Host-side window properties (caching strategy and requested size).
     * @param ordering Transaction ordering mode to apply to the mapping.
     * @param core_end Lower-right corner of a multicast grid, or nullopt for unicast.
     * @param flags Transaction attributes.
     * @param noc Routing selection, or nullopt to route over the NOC selected for this thread.
     */
    std::unique_ptr<IoWindow> create_io_window(
        const ChipId chip,
        CoreCoord core_start,
        uint64_t addr,
        HostIoWindowConfig host = {},
        IoOrdering ordering = IoOrdering::STRICT,
        std::optional<CoreCoord> core_end = std::nullopt,
        WindowFlags flags = WindowFlags::None,
        std::optional<NocId> noc = std::nullopt);

    /**
     * Pass in ethernet cores with active links for a specific MMIO chip. When called, this function will force UMD to
     * use a subset of cores from the active_eth_cores_per_chip set for all host->cluster non-MMIO transfers. If this
     * function is not called, UMD will use a default set of ethernet core indices for these transfers (0 through 5). If
     * default behaviour is not desired, this function must be called for all MMIO devices.
     * This API is going to be deprecated when all UMD clients transition to CoreCoord API.
     *
     * @param mmio_chip Device being targeted.
     * @param active_eth_cores_per_chip The active ethernet cores for this chip.
     */
    void configure_active_ethernet_cores_for_mmio_device(
        ChipId mmio_chip, const std::unordered_set<CoreCoord>& active_eth_cores_per_chip);

#ifdef TT_UMD_BUILD_SIMULATION
    // No-ops: the simulator has no fabric registration. Kept only so existing callers still build,
    // and to be removed once they are gone. Only available when the library is built with
    // TT_UMD_BUILD_SIMULATION=ON.
    void register_sim_fabric_endpoint_direction(ChipId chip_id, uint32_t eth_tile_id, uint32_t direction);
    void register_sim_fabric_node_id(ChipId chip_id, uint32_t mesh_id, uint32_t fabric_chip_id);

    /**
     * What simulation this cluster is connected to: whether this process hosts the simulation or
     * attached to one another process hosts, which simulator sits behind it, and -- for a host that
     * serves -- the directory and sockets it serves on, including one UMD allocated itself.
     *
     * std::nullopt for a cluster that is not a simulation cluster.
     */
    std::optional<SimulationConnector::Connection> get_simulation_connection() const;
#endif  // TT_UMD_BUILD_SIMULATION

    //---------- Start and stop the device and tensix cores.

    /**
     * This function puts the device in a state so that it is ready for loading kernels to the tensix cores.
     * Can include, but is not limited to:
     * - Assert soft Tensix reset
     * - Deassert RiscV reset
     * - Set power state to busy (ramp up AICLK)
     *
     * @param device_params Object specifying initialization configuration.
     * @throws error::RuntimeError if a chip's host memory channels cannot be allocated or are not bound at their
     * expected NOC addresses. The chip that failed is left as if it was never started; chips started before it stay
     * started until close_device().
     */
    void start_device(const DeviceParams& device_params);

    /**
     * To be called at the end of a run.
     * Can include, but not limited to:
     * - Setting power state to idle
     * - Assert tensix reset at all cores.
     */
    void close_device();

    /**
     * Explicitly set the clock state of the device.
     * Note that start/close the device already do this implicitly.
     */
    void set_clock_state(DevicePowerState state);

    /**
     * Broadcast deassert BRISC soft Tensix Reset to the entire device.
     * This function needs to be called after start_device.
     * It writes to TENSIX register SOFT_RESET, the address of
     * which is architecture dependant. Please consult the desired architecture specs to find the exact address
     */
    void deassert_risc_reset();

    /**
     * Broadcast BRISC assert BRISC soft Tensix Reset to the entire device.
     * It writes to TENSIX register SOFT_RESET, the address of
     * which is architecture dependant. Please consult the desired architecture specs to find the exact address
     */
    void assert_risc_reset();

    //---------- New API for starting/stopping the device, with variants for Tensix and Neo.

    /**
     * Get the soft reset state for the given chip and core.
     *
     * @param chip Chip to target.
     * @param core Core to target.
     */
    RiscType get_risc_reset_state(const ChipId chip, const CoreCoord core);

    /**
     * Assert the soft reset signal at designated RISC cores on a single tensix core.
     * The risc_type parameter can be used architecturaly agnostic with limited granularity.
     * For more granular control, please use the architecture specific values.
     * Consult the documentation for RiscType enum to understand the possible values.
     *
     * @param chip Chip to target.
     * @param core Core to target.
     * @param risc_type Specifies which RISCV cores on Tensix to assert.
     */
    void assert_risc_reset(const ChipId chip, const CoreCoord core, const RiscType risc_type);

    /**
     * Deassert the soft reset signal at designated RISC cores on a single tensix core.
     * The risc_type parameter can be used architecturaly agnostic with limited granularity.
     * For more granular control, please use the architecture specific values.
     * Consult the documentation for RiscType enum to understand the possible values.
     *
     * @param chip Chip to target.
     * @param core Core to target.
     * @param risc_type Specifies which RISCV cores on Tensix to deassert.
     * @param staggered_start Specifies whether the stagger signal should be active.
     */
    void deassert_risc_reset(
        const ChipId chip, const CoreCoord core, const RiscType risc_type, bool staggered_start = true);

    /**
     * Set the address every hart of a Quasar/Grendel CCE starts from when released. Throws for a
     * core that is not a CCE.
     *
     * @param chip Chip to target.
     * @param core CCE core to target.
     * @param reset_vector Local CPU address each hart fetches its first instruction from.
     */
    void set_cce_reset_vector(const ChipId chip, const CoreCoord core, uint64_t reset_vector);

    //---------- IO functions for Tensix cores, including DRAM.

    /**
     * Write uint32_t data (as specified by ptr + len pair) to specified device, core and address (defined for Silicon).
     * This API is used for writing to both TENSIX and DRAM cores. The internal SocDescriptor can be used to determine
     * which type of the core is being targeted.
     *
     * The call returns once the writes are issued, not once they are acknowledged by the target —
     * the underlying MMIO stores are posted regardless of the ordering mode.
     *
     * Every call on a chip shares one mapping and serializes on it, so concurrent callers do not
     * overlap. A caller that wants them to overlap can take an @ref IoWindow from @ref
     * create_io_window and drive it directly, using @ref IoWindow::configure to advance across
     * chunks larger than the window.
     *
     * @param mem_ptr Source data address.
     * @param size_in_bytes Source data size.
     * @param chip Chip to target.
     * @param core Core to target.
     * @param addr Address to write to.
     * @param ordering Ordering for the transfers this call issues. Strict, the default, costs write
     * throughput.
     */
    void write_to_device(
        const void* mem_ptr,
        size_t size_in_bytes,
        ChipId chip,
        CoreCoord core,
        uint64_t addr,
        IoOrdering ordering = IoOrdering::STRICT);

    /**
     * Read uint32_t data from a specified device, core and address to host memory (defined for Silicon).
     * This API is used for reading from both TENSIX and DRAM cores. The internal SocDescriptor can be used to determine
     * which type of the core is being targeted.
     *
     * Every call on a chip shares one mapping and serializes on it, so concurrent callers do not
     * overlap. A caller that needs them to overlap can take an @ref IoWindow from @ref
     * create_io_window and drive it directly.
     *
     * @param mem_ptr Data pointer to read the data into.
     * @param chip Chip to target.
     * @param core Core to target.
     * @param addr Address to read from.
     * @param size Number of bytes to read.
     * @param ordering Ordering for the transfers this call issues.
     */
    void read_from_device(
        void* mem_ptr,
        ChipId chip,
        CoreCoord core,
        uint64_t addr,
        size_t size,
        IoOrdering ordering = IoOrdering::STRICT);

    /**
     * Write uint32_t data (as specified by ptr + len pair) to specified device, core and address (defined for Silicon).
     * This API is used for writing to both TENSIX and DRAM cores. The internal SocDescriptor can be used to determine
     * which type of the core is being targeted.
     * This API is used for writing to registers in the device address space, reads are slower but are guaranteed to be
     * done when this function returns.
     *
     * @param mem_ptr Source data address.
     * @param size_in_bytes Source data size.
     * @param chip Chip to target.
     * @param core Core to target.
     * @param addr Address to write to.
     */
    void write_to_device_reg(const void* mem_ptr, uint32_t size_in_bytes, ChipId chip, CoreCoord core, uint64_t addr);

    /**
     * Read uint32_t data from a specified device, core and address to host memory (defined for Silicon).
     * This API is used for reading from both TENSIX and DRAM cores. The internal SocDescriptor can be used to determine
     * which type of the core is being targeted.
     * This API is used for writing to registers in the device address space, reads are slower but are guaranteed to be
     * done when this function returns.
     *
     * @param mem_ptr Data pointer to read the data into.
     * @param chip Chip to target.
     * @param core Core to target.
     * @param addr Address to read from.
     * @param size Number of bytes to read.
     */
    void read_from_device_reg(void* mem_ptr, ChipId chip, CoreCoord core, uint64_t addr, uint32_t size);

    /**
     * Use PCIe DMA to write device memory (L1 or DRAM).
     *
     * @param src Source data address.
     * @param size Size in bytes.
     * @param chip Chip to target; must be local, i.e. attached via PCIe.
     * @param core Core to target.
     * @param addr Address to write to.
     */
    void dma_write_to_device(const void* src, size_t size, ChipId chip, CoreCoord core, uint64_t addr);

    /**
     * Use PCIe DMA to read device memory (L1 or DRAM).
     *
     * @param src Source data address.
     * @param size Size in bytes.
     * @param chip Chip to target; must be local, i.e. attached via PCIe.
     * @param core Core to target.
     * @param addr Address to read from.
     */
    void dma_read_from_device(void* dst, size_t size, ChipId chip, CoreCoord core, uint64_t addr);

    /**
     * Use PCIe DMA to write the same data to multiple device cores simultaneously.
     *
     * @param src Source data address.
     * @param size Size in bytes.
     * @param chip Chip to target; must be local, i.e. attached via PCIe.
     * @param core_start Starting core coordinates (x,y) of the multicast write.
     * @param core_end Ending core coordinates (x,y) of the multicast write.
     * @param addr Address to write to.
     */
    void dma_multicast_write(
        void* src, size_t size, ChipId chip, CoreCoord core_start, CoreCoord core_end, uint64_t addr);

    void noc_multicast_write(
        const void* src, size_t size, ChipId chip, CoreCoord core_start, CoreCoord core_end, uint64_t addr);

    /**
     * This function writes to multiple chips and cores in the cluster. A set of chips, rows and columns can be excluded
     * from the broadcast. The function has to be called either only for Tensix cores or only for DRAM cores.
     *
     *
     * This API is going to be deprecated when all UMD clients transition to CoreCoord API.
     *
     * @param mem_ptr Data to write.
     * @param size_in_bytes Size of data to write.
     * @param address Address to write to.
     * @param chips_to_exclude Chips to exclude from the broadcast.
     * @param rows_to_exclude Rows to exclude from the broadcast, in NOC0 space when
     *                        @p use_translated_coords is false, or in translated-index space when true.
     * @param columns_to_exclude Columns to exclude from the broadcast, in NOC0 space when
     *                           @p use_translated_coords is false, or in translated-index space when true.
     * @param use_translated_coords Selects the coordinate space of @p rows_to_exclude and
     *                              @p columns_to_exclude; callers must supply values in the matching space.
     * @param is_reg_write Write a register: without ethernet broadcast, each core is written through the uncached
     *                     register path (write_to_device_reg) instead of write_to_device. @p size_in_bytes and
     *                     @p address must then be multiples of 4. Ignored with ethernet broadcast.
     */
    void broadcast_write_to_cluster(
        const void* mem_ptr,
        size_t size_in_bytes,
        uint64_t address,
        const std::set<ChipId>& chips_to_exclude,
        std::set<size_t>& rows_to_exclude,
        std::set<size_t>& columns_to_exclude,
        bool use_translated_coords,
        bool is_reg_write = false);

    /**
     * Export the memory at (chip, core, addr) as a dma-buf for peer-to-peer PCIe DMA, and return
     * an fd the caller owns.
     * - The caller must close() the returned fd when done to release the underlying resources.
     * - `addr` and `size` must both be host-page-aligned.
     *
     * @param chip Chip to target.
     * @param core Core to target.
     * @param addr Address within the core to export. Must be page-aligned.
     * @param size Bytes to export. Must be non-zero and page-aligned. The returned dma-buf is
     *             exactly this long, which is the length a peer registers its MR with.
     * @param ordering Ordering mode for the export.
     * @return dma-buf file descriptor; the caller owns it and must close() it when done.
     */
    int export_dmabuf(
        const ChipId chip, const CoreCoord core, uint64_t addr, size_t size, IoOrdering ordering = IoOrdering::RELAXED);

    //---------- Functions for synchronization and memory barriers.

    /**
     * Tensix L1 memory barrier.
     * This should be called when the client wants to ensure that all transactions on the L1 of the specified cores have
     * completed.
     *
     * @param chip Chip to target.
     * @param cores Cores being targeted.
     */
    void l1_membar(const ChipId chip, const std::unordered_set<CoreCoord>& cores = {});

    /**
     * DRAM memory barrier.
     * This should be called when the client wants to ensure that all transactions on the specified dram bank have
     * completed.
     *
     * @param chip Chip to target.
     * @param channels Channels being targeted.
     * @param subchannel DRAM subchannel to target (default 0).
     */
    void dram_membar(const ChipId chip, const std::unordered_set<uint32_t>& channels, uint32_t subchannel = 0);

    /**
     * DRAM memory barrier.
     * This should be called when the client wants to ensure that all transactions on the specified dram bank have
     * completed.
     *
     * @param chip Chip being targeted.
     * @param cores Cores being targeted.
     */
    void dram_membar(const ChipId chip, const std::unordered_set<CoreCoord>& cores = {});

    // Runtime functions.
    /**
     * Non-MMIO (ethernet) barrier.
     * Similar to an mfence for host -> host transfers. Will flush all in-flight ethernet transactions before proceeding
     * with the next one. This will be applied to all chips in the cluster.
     *
     * This function is only used in context of remote (ethernet connected) chips in the cluster.
     */
    void wait_for_non_mmio_flush();

    /**
     * Non-MMIO (ethernet) barrier.
     * This function should be called for a remote chip. If called for local chip, it will be a no-op.
     * This function is only used in context of remote (ethernet connected) chips in the cluster.
     *
     * @param chip_id Chip to target.
     */
    void wait_for_non_mmio_flush(const ChipId chip_id);

    //---------- IO functions for host memory. Write and read functions, and getting host memory info.

    /**
     * Write data to specified address and channel on host (defined for Silicon).
     * This API is used to write to the host memory location that is made available to the device through
     * initialization. During the initialization the user should be able to specify how many "channels" are available to
     * the device, and that is what the channel argument refers to. This API can be directed to memory on the device
     * itself if needed. That would imply some performance considerations.
     *
     * @param mem_ptr Data to write.
     * @param size Number of bytes to write.
     * @param addr Address to write to.
     * @param channel Host channel to target.
     * @param src_device_id Chip to target.
     */
    void write_to_sysmem(
        const void* mem_ptr, std::uint32_t size, uint64_t addr, uint16_t channel, ChipId src_device_id);

    /**
     * Read data from specified address and channel on host (defined for Silicon).
     * Similar as write_to_sysmem, but for reading.
     *
     * @param vec Data to write.
     * @param addr Address to write to.
     * @param channel Host channel to target.
     * @param size Number of bytes to read.
     * @param src_device_id Chip to target.
     */
    void read_from_sysmem(void* mem_ptr, uint64_t addr, uint16_t channel, uint32_t size, ChipId src_device_id);

    void advance_device_execution(ChipId device_id);

    /**
     * Query number of memory channels on Host device allocated for a specific device during initialization.
     *
     * @param device_id Logical device id to target.
     */
    std::size_t get_num_host_channels(std::uint32_t device_id);

    /**
     * Get size for a specific Host channel accessible by the corresponding device.
     *
     * @param device_id Logical device id to target.
     * @param channel Logical host channel to target.
     */
    std::size_t get_host_channel_size(std::uint32_t device_id, std::uint32_t channel);

    /**
     * Get absolute address corresponding to a zero based offset into a specific host memory channel for a specific
     * device.
     *
     * @param offset Offset wrt the start of the channel's address space.
     * @param src_device_id Device to target.
     * @param channel Host memory channel.
     */
    void* host_dma_address(std::uint64_t offset, ChipId src_device_id, uint16_t channel) const;

    /**
     * Get the NOC base address of the chip's sysmem (PCIe) window.
     *
     * @param chip_id Chip to target.
     */
    std::uint64_t get_sysmem_window_noc_base(const ChipId chip_id) const;

    /**
     * Get the NOC base address of the chip's sysmem (PCIe) window.
     *
     * @param chip_id Chip to target.
     *
     * @deprecated Renamed to get_sysmem_window_noc_base(), which describes what the returned address
     * actually is. This overload only forwards to it and will be removed once all clients migrate.
     */
    [[deprecated("Use get_sysmem_window_noc_base() instead.")]] std::uint64_t get_pcie_base_addr_from_device(
        const ChipId chip_id) const;

    //---------- Misc system functions

    /**
     * Issue message to device, meant to be picked up by ARC firmware.
     *
     * @param logical_device_id Chip to target.
     * @param msg_code Specifies type of ARC message.
     * @param wait_for_done Block until ARC responds.
     * @param args Arguments for the message (device-specific limits apply).
     * @param timeout_ms Timeout in milliseconds.
     * @param return3 Return value from ARC.
     * @param return4 Return value from ARC.
     */
    int arc_msg(
        int logical_device_id,
        uint32_t msg_code,
        bool wait_for_done = true,
        const std::vector<uint32_t>& args = {},
        const std::chrono::milliseconds timeout_ms = timeout::FIRMWARE_MESSAGE_TIMEOUT,
        uint32_t* return_3 = nullptr,
        uint32_t* return_4 = nullptr);

    /**
     * Get clock frequencies for all MMIO devices targeted by UMD.
     */
    std::map<int, int> get_clocks();

    /**
     * Get which NUMA node this device is associated with, or -1 if non-NUMA
     *
     * @param device_id Logical device id to query.
     */
    std::uint32_t get_numa_node_for_pcie_device(std::uint32_t device_id);

    /**
     * Get the ethernet firmware version used by the physical cluster.
     */
    std::optional<SemVer> get_ethernet_firmware_version() const;

    /**
     * Get the firmware bundle version.
     */
    std::optional<FirmwareBundleVersion> get_firmware_bundle_version() const;

    //---------- Functions to get various internal cluster objects, mainly device classes and their components.

    /**
     * Get Chip for specified logical device id.
     *
     * @param device_id Device to target.
     */
    Chip* get_chip(ChipId device_id) const;

    /**
     * Get Chip for specified logical device id, verify it is local.
     *
     * @param device_id Device to target.
     */
    LocalChip* get_local_chip(ChipId device_id) const;

    /**
     * Get Chip for specified logical device id, verify it is remote.
     *
     * @param device_id Device to target.
     */
    RemoteChip* get_remote_chip(ChipId device_id) const;

    /**
     * Get TTDevice for specified logical device id.
     *
     * @param device_id Device to target.
     */
    TTDevice* get_tt_device(ChipId device_id) const;

    //---------- Device events.

    /**
     * Create a listener for the event records of all the cluster's chips, reporting each by its ChipId. See
     * ClusterDeviceEventListener. If none of the chips can be read, the listener has nothing to read, and a read()
     * waits only for cancel() or a signal.
     *
     * @param uncovered_chip_ids If not null, receives the listened chips whose events can't be read: chips without a
     *                           device, chips reached over Ethernet, and chips whose device model or KMD doesn't
     *                           support device events. If null, they are logged instead.
     */
    std::unique_ptr<ClusterDeviceEventListener> create_event_listener(std::set<ChipId>* uncovered_chip_ids = nullptr);

    /**
     * Like create_event_listener() for all chips, but for the given chips only.
     *
     * @param chip_ids Throws if the set is empty or a chip ID isn't in this cluster.
     */
    std::unique_ptr<ClusterDeviceEventListener> create_event_listener(
        const std::set<ChipId>& chip_ids, std::set<ChipId>* uncovered_chip_ids = nullptr);

    // As above. A brace list, including a bare {}, picks this overload rather than the all-chips one, so a bare {}
    // is an empty set of chips, which throws.
    std::unique_ptr<ClusterDeviceEventListener> create_event_listener(
        std::initializer_list<ChipId> chip_ids, std::set<ChipId>* uncovered_chip_ids = nullptr);

private:
    // Helper functions
    // Broadcast.
    void broadcast_tensix_risc_reset_to_cluster(uint32_t reg_value);
    void deassert_resets_and_set_clock_state();

    std::unique_ptr<ClusterDeviceEventListener> create_listener_for_chips(
        const std::set<ChipId>& chip_ids, std::set<ChipId>* uncovered_chip_ids);

    // Test functions.
    void log_device_summary();
    void log_pci_device_summary();

    // Helper functions for constructing the chips from the cluster descriptor.
    std::unique_ptr<Chip> construct_chip_from_cluster(
        ChipId chip_id,
        const ChipType& chip_type,
        ClusterDescriptor* cluster_desc,
        SocDescriptor& soc_desc,
        int num_host_mem_channels,
        const std::filesystem::path& simulator_directory,
        std::unique_ptr<TTDevice> tt_device = nullptr);
    // Points a remote chip's RemoteCommunication at the sysmem manager of the gateway it talks through. Topology
    // discovery creates the RemoteCommunication before sysmem managers exist, so it is completed here.
    void connect_remote_communication_to_gateway(RemoteCommunication* remote_communication);
#ifdef TT_UMD_BUILD_SIMULATION
    // Builds the RemoteChip for a non-MMIO chip in a multichip ttsim cluster. remote_tt_device is the device
    // topology discovery created for the chip, if any; its RemoteCommunication is wired to the gateway's sysmem
    // manager here. Without one (a declared topology, with no ARC/topology discovery), the RemoteCommunication and
    // TTDevice (carrying the cluster-derived SocDescriptor and ChipInfo) are constructed here against the MMIO
    // gateway.
    std::unique_ptr<RemoteChip> create_simulation_remote_chip(
        ChipId chip_id,
        ClusterDescriptor* cluster_desc,
        const SocDescriptor& soc_desc,
        std::unique_ptr<TTDevice> remote_tt_device = nullptr);

    // Host simulation Cluster only: describes the simulation this process runs, for
    // get_simulation_connection(). Called once the chips exist, so the arch is known. The serving
    // directory and sockets are filled in afterwards by serve_simulation_devices_over_sockets().
    SimulationConnector::Connection describe_simulation_host(const std::filesystem::path& simulator_directory) const;

    // Host simulation Cluster only: exposes each simulation chip's device on its per-chip socket so a
    // separate client process (a Cluster pointed at the socket directory) can attach and drive it. A
    // no-op for a client Cluster. Called once from the constructor after the chips are built.
    void serve_simulation_devices_over_sockets(
        const std::filesystem::path& simulator_directory,
        const std::filesystem::path& simulator_server_directory,
        const std::function<void()>& shutdown_handler);
#endif  // TT_UMD_BUILD_SIMULATION
    SocDescriptor construct_soc_descriptor(
        const std::string& soc_desc_path, ChipId chip_id, ChipType chip_type, ClusterDescriptor* cluster_desc);

    // True when any chip in the cluster has Tensix cores. A management-only package (a standalone
    // Mimir is DRAM plus the SMC) has none, so there is no soft-reset register to drive.
    bool has_tensix_cores() const;

    void add_chip(const ChipId& chip_id, const ChipType& chip_type, std::unique_ptr<Chip> chip);
    void construct_cluster(const uint32_t& num_host_mem_ch_per_mmio_device, const ChipType& chip_type);

    // Set when start_device() initialized the chips, cleared by close_device()
    bool needs_close_ = false;

    // State variables.
    std::set<ChipId> all_chip_ids_;
    std::set<ChipId> remote_chip_ids_;
    std::set<ChipId> local_chip_ids_;
    std::unordered_map<ChipId, std::unique_ptr<Chip>> chips_;
    std::unordered_map<ChipId, std::unique_ptr<RemoteCommunication>> remote_communications_;
    std::unique_ptr<EthernetBroadcast> ethernet_broadcast_;
    tt::ARCH arch_name;

    std::unique_ptr<ClusterDescriptor> cluster_desc;
#ifdef TT_UMD_BUILD_SIMULATION
    // Filled during construction for a simulation cluster: by discovery on the client path, by
    // describe_simulation_host() plus serve_simulation_devices_over_sockets() on the host path.
    std::optional<SimulationConnector::Connection> simulation_connection_;
#endif  // TT_UMD_BUILD_SIMULATION

    // Options used to construct this cluster, needed to re-run topology discovery on refresh.
    ClusterOptions options_;

    bool use_translated_coords_for_eth_broadcast = false;
    std::optional<SemVer> eth_fw_version;  // Ethernet FW the driver is interfacing with.
    std::optional<FirmwareBundleVersion> fw_bundle_version;
};

}  // namespace tt::umd
