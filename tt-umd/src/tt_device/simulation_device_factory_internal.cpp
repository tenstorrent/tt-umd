// SPDX-FileCopyrightText: © 2025 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#include "tt_device/simulation_device_factory_internal.hpp"

#include <map>
#include <string>
#include <tt-logger/tt-logger.hpp>
#include <vector>

#include "simulation/rtl_sim_att_program.hpp"
#include "simulation/rtl_sim_ip_block_layout.hpp"
#include "simulation/rtl_sim_ip_layout_devices.hpp"
#include "simulation/rtl_sim_session.hpp"
#include "simulation/simulation_client.hpp"
#include "simulation/simulation_device_identity.hpp"
#include "system_memory/simulation_sysmem_manager.hpp"
#include "tt-umd/simulation/simulator_info.hpp"
#include "tt-umd/simulation/simulator_paths.hpp"
#include "tt-umd/simulation/tt_sim_communicator.hpp"
#include "tt-umd/soc_arch_descriptor.hpp"
#include "tt-umd/soc_arch_descriptor_factory.hpp"
#include "tt-umd/soc_descriptor.hpp"
#include "tt-umd/tt_device/tt_device.hpp"
#include "tt-umd/utils/error.hpp"
#include "tt_device/protocol/rtl_sim_protocol.hpp"
#include "tt_device/protocol/tt_sim_protocol.hpp"
#include "tt_device/tt_device_factory_internal.hpp"
#include "tt_device_model/simulation_tt_device_model.hpp"

namespace tt::umd {

namespace {

// Each chip gets a distinct host base derived from chip_id, so its outbound-iATU DMA routes to its
// own host window by address (see TTSimProtocol / SimulationSysmemManager).
std::unique_ptr<SimulationSysmemManager> make_sysmem_manager(int num_host_mem_channels, tt::ARCH arch, ChipId chip_id) {
    return std::make_unique<SimulationSysmemManager>(num_host_mem_channels, arch, static_cast<uint32_t>(chip_id));
}

// The TTSim protocol serves multicast clipped to the device's Tensix grid, which only the device's SoC descriptor
// knows, so it is handed over once the device has one.
std::unique_ptr<TTDevice> with_soc_descriptor_on_protocol(std::unique_ptr<TTDevice> device) {
    get_tt_sim_protocol(*device)->set_soc_descriptor(&device->get_soc_descriptor());
    return device;
}

std::unique_ptr<TTDevice> create_rtl_sim_tt_device(
    std::unique_ptr<RtlSimProtocol> protocol,
    const SocDescriptor &soc_descriptor,
    std::unique_ptr<SimulationSysmemManager> sysmem_manager) {
    return create_tt_device_with_soc_descriptor(
        std::make_unique<SimulationTTDeviceModel>(std::move(protocol), soc_descriptor, std::move(sysmem_manager)),
        soc_descriptor);
}

}  // namespace

std::unique_ptr<TTDevice> create_tt_sim_tt_device(
    const std::filesystem::path &simulator_path,
    ChipId chip_id,
    int num_host_mem_channels,
    size_t num_chips,
    std::optional<uint32_t> pci_bdf,
    std::shared_ptr<SocArchDescriptor> soc_arch_descriptor) {
    const tt::ARCH arch = get_simulator_arch(simulator_path);
    if (soc_arch_descriptor == nullptr) {
        const std::string soc_desc_path = find_simulator_soc_descriptor_path(simulator_path);
        soc_arch_descriptor = soc_desc_path.empty() ? create_soc_arch_descriptor(arch)
                                                    : std::make_shared<SocArchDescriptor>(soc_desc_path);
    }
    // Harvesting is the device's to report, and the SoC descriptor cannot be built without it. So
    // bring the backend up first and build the descriptor from what the device reports, the way
    // silicon does.
    auto device = std::make_unique<TTDevice>(std::make_unique<SimulationTTDeviceModel>(
        std::make_unique<TTSimProtocol>(simulator_path, arch, chip_id, num_chips, pci_bdf),
        arch,
        make_sysmem_manager(num_host_mem_channels, arch, chip_id),
        soc_arch_descriptor));
    device->init_device();
    return with_soc_descriptor_on_protocol(std::move(device));
}

std::unique_ptr<TTDevice> create_tt_sim_client_tt_device(
    ChipId chip_id, std::unique_ptr<SimulationClient> client, const SimulationServerDeviceInfo &device_info) {
    UMD_ASSERT(
        client != nullptr, error::RuntimeError, "Client-mode TTSim device requires a non-null SimulationClient.");
    UMD_ASSERT(
        device_info.status == 0,
        error::RuntimeError,
        fmt::format("Cannot build a client device from failed device info (status {}).", device_info.status));
    // The connector already fetched the device identity over the socket (it needed the backend type
    // to pick this device); build the SoC descriptor from it -- a client does not read a local build.
    const SocDescriptor soc_descriptor = build_soc_descriptor(device_info);
    return with_soc_descriptor_on_protocol(create_tt_device_with_soc_descriptor(
        std::make_unique<SimulationTTDeviceModel>(
            std::make_unique<TTSimProtocol>(soc_descriptor.get_arch(), device_info.simulator_path, std::move(client)),
            soc_descriptor,
            /*sysmem_manager=*/nullptr),
        soc_descriptor));
}

TTSimProtocol *get_tt_sim_protocol(TTDevice &device) {
    return dynamic_cast<TTSimProtocol *>(device.get_device_protocol());
}

std::unique_ptr<TTDevice> create_rtl_sim_tt_device(
    const std::filesystem::path &simulator_directory,
    const SocDescriptor &soc_descriptor,
    ChipId chip_id,
    int num_host_mem_channels) {
    log_info(tt::LogEmulationDriver, "Instantiating RTL simulation TTDevice");
    return create_rtl_sim_tt_device(
        std::make_unique<RtlSimProtocol>(simulator_directory, soc_descriptor, chip_id),
        soc_descriptor,
        make_sysmem_manager(num_host_mem_channels, soc_descriptor.get_arch(), chip_id));
}

std::unique_ptr<TTDevice> create_rtl_sim_tt_device(
    const std::shared_ptr<RtlSimSession> &session,
    const RtlSimDeviceAccess &layout_device,
    const std::filesystem::path &simulator_directory,
    const SocDescriptor &soc_descriptor,
    ChipId chip_id,
    int num_host_mem_channels) {
    log_info(tt::LogEmulationDriver, "Instantiating RTL simulation TTDevice");
    return create_rtl_sim_tt_device(
        std::make_unique<RtlSimProtocol>(session, layout_device, simulator_directory, soc_descriptor, chip_id),
        soc_descriptor,
        make_sysmem_manager(num_host_mem_channels, soc_descriptor.get_arch(), chip_id));
}

std::unique_ptr<TTDevice> create_rtl_sim_client_tt_device(
    ChipId chip_id, std::unique_ptr<SimulationClient> client, const SimulationServerDeviceInfo &device_info) {
    UMD_ASSERT(
        client != nullptr,
        error::RuntimeError,
        "Client-mode RTL simulation device requires a non-null SimulationClient.");
    UMD_ASSERT(
        device_info.status == 0,
        error::RuntimeError,
        fmt::format("Cannot build a client device from failed device info (status {}).", device_info.status));
    // The connector already fetched the device identity over the socket (it needed the backend type
    // to pick this device); build the SoC descriptor from it -- a client does not read a local build.
    const SocDescriptor soc_descriptor = build_soc_descriptor(device_info);
    return create_rtl_sim_tt_device(
        std::make_unique<RtlSimProtocol>(soc_descriptor, device_info.simulator_path, std::move(client)),
        soc_descriptor,
        /*sysmem_manager=*/nullptr);
}

RtlSimProtocol *get_rtl_sim_protocol(TTDevice &device) {
    return dynamic_cast<RtlSimProtocol *>(device.get_device_protocol());
}

std::unique_ptr<TTDevice> open_simulation_tt_device(
    const std::filesystem::path &simulator_path, int num_host_mem_channels) {
    if (simulator_path.extension() == ".so") {
        return create_tt_sim_tt_device(simulator_path, /*chip_id=*/0, num_host_mem_channels);
    }
    const SocDescriptor soc_descriptor(
        std::make_shared<SocArchDescriptor>(get_simulator_soc_descriptor_path(simulator_path)));
    return create_rtl_sim_tt_device(simulator_path, soc_descriptor, /*chip_id=*/0, num_host_mem_channels);
}

std::unique_ptr<TTDevice> open_simulation_tt_device(
    const std::filesystem::path &simulator_directory,
    const SocDescriptor &soc_descriptor,
    ChipId chip_id,
    size_t num_chips,
    int num_host_mem_channels) {
    if (simulator_directory.extension() == ".so") {
        return with_soc_descriptor_on_protocol(create_tt_device_with_soc_descriptor(
            std::make_unique<SimulationTTDeviceModel>(
                std::make_unique<TTSimProtocol>(simulator_directory, soc_descriptor.get_arch(), chip_id, num_chips),
                soc_descriptor,
                make_sysmem_manager(num_host_mem_channels, soc_descriptor.get_arch(), chip_id)),
            soc_descriptor));
    }
    return create_rtl_sim_tt_device(simulator_directory, soc_descriptor, chip_id, num_host_mem_channels);
}

std::map<ChipId, std::unique_ptr<TTDevice>> open_local_simulation_tt_devices(
    const std::filesystem::path &simulator_path,
    int num_host_mem_channels,
    const std::shared_ptr<SocArchDescriptor> &soc_arch_descriptor) {
    UMD_ASSERT(
        simulator_path.extension() == ".so",
        error::RuntimeError,
        fmt::format(
            "Enumerating a simulator's endpoints needs a libttsim .so; {} is not one. An RTL "
            "simulator exposes no PCI config space to enumerate.",
            simulator_path.string()));

    // Ask the image which endpoints it has, before anything is brought up -- config space only
    // answers while the image runs, and starting an already-running image is fatal.
    const std::vector<uint32_t> bdfs = TTSimCommunicator::enumerate_mmio_device_bdfs(simulator_path);
    UMD_ASSERT(
        !bdfs.empty(),
        error::RuntimeError,
        fmt::format("Simulator {} exposes no host-visible PCI endpoints.", simulator_path.string()));

    std::map<ChipId, std::unique_ptr<TTDevice>> devices;
    for (size_t index = 0; index < bdfs.size(); ++index) {
        // Chips are numbered densely in BDF order, as silicon numbers them in enumeration order; for
        // a linear image (chip N at bus 0, device N) that is the device number. The BDF travels with
        // the chip, so its communicator reaches its own endpoint however sparse the layout is.
        const auto chip_id = static_cast<ChipId>(index);
        devices.emplace(
            chip_id,
            create_tt_sim_tt_device(
                simulator_path, chip_id, num_host_mem_channels, bdfs.size(), bdfs[index], soc_arch_descriptor));
    }
    log_debug(tt::LogEmulationDriver, "Simulator {} exposes {} endpoint(s)", simulator_path.string(), bdfs.size());
    return devices;
}

std::map<ChipId, std::unique_ptr<TTDevice>> create_rtl_sim_ip_layout_tt_devices(
    const std::filesystem::path &simulator_directory,
    const RtlSimIpBlockLayout &layout,
    const std::map<ChipId, IpDeviceId> &ip_devices,
    int num_host_mem_channels,
    bool launch_simulator) {
    // Each device adds the socket it talks over to the session, which serves them once every device
    // exists.
    auto session = std::make_shared<RtlSimSession>(simulator_directory, std::vector<std::string>{}, launch_simulator);
    const std::map<IpDeviceId, std::vector<AccessPointId>> layout_devices = layout.get_devices();
    std::map<ChipId, std::unique_ptr<TTDevice>> devices;
    for (const auto &[chip_id, ip_device_id] : ip_devices) {
        RtlSimDeviceAccess layout_device{ip_device_id, {}};
        for (const AccessPointId access_point : layout_devices.at(ip_device_id)) {
            layout_device.access_points.push_back(
                {access_point, layout.get_host_access(access_point), layout.get_location(access_point).flat_address});
        }
        const SocDescriptor soc_descriptor(
            std::make_shared<SocArchDescriptor>(layout.get_soc_descriptor(ip_device_id).string()));
        devices[chip_id] = create_rtl_sim_tt_device(
            session, layout_device, simulator_directory, soc_descriptor, chip_id, num_host_mem_channels);
    }
    session->start();

    // The build's ATT programming, if it ships one, goes in before any core runs.
    const std::optional<RtlSimAttProgram> att_program = RtlSimAttProgram::load(simulator_directory);

    for (const auto &[chip_id, ip_device_id] : ip_devices) {
        RtlSimProtocol *protocol = get_rtl_sim_protocol(*devices.at(chip_id));
        if (att_program.has_value()) {
            att_program->apply(ip_device_id, *protocol->get_communicator());
        }
        protocol->check_att_matches_map();
    }
    return devices;
}

}  // namespace tt::umd
