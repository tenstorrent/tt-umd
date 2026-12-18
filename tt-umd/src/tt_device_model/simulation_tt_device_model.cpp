// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#include "tt_device_model/simulation_tt_device_model.hpp"

#include <algorithm>
#include <filesystem>
#include <iterator>
#include <tt-logger/tt-logger.hpp>

#include "soc_arch_descriptor_resolver.hpp"
#include "tt-umd/arch/architecture_implementation.hpp"
#include "tt-umd/arch/architecture_implementation_factory.hpp"
#include "tt-umd/firmware/firmware_info_provider.hpp"
#include "tt-umd/soc_arch_descriptor.hpp"
#include "tt-umd/soc_descriptor.hpp"
#include "tt-umd/tt_device/hang_detection/hang_detector.hpp"
#include "tt-umd/tt_device/reset/risc_reset.hpp"
#include "tt_device/firmware/blackhole_device_firmware.hpp"
#include "tt_device/firmware/simulation_device_firmware.hpp"
#include "tt_device/firmware/wormhole_device_firmware.hpp"
#include "tt_device/protocol/rtl_sim_protocol.hpp"
#include "tt_device/protocol/simulation_protocol.hpp"
#include "tt_device/protocol/tt_sim_protocol.hpp"
#include "tt_device/reset/rtl_sim_risc_reset.hpp"
#include "tt_device/reset/tsc_risc_reset.hpp"
#include "tt_device/reset/tt_sim_risc_reset.hpp"

namespace tt::umd {

namespace {

// A simulated device's SoC descriptor comes from the simulator's own YAML, which need not agree with
// the architecture's constants, so prefer that YAML when none is supplied -- but only while the file
// exists. A socket client rebuilds its descriptor through a temp YAML that is deleted at once, so on
// that path the recorded path is stale and the constants are the right fallback.
std::shared_ptr<SocArchDescriptor> resolve(
    const SocDescriptor &soc_descriptor, const std::shared_ptr<SocArchDescriptor> &soc_arch_descriptor) {
    if (soc_arch_descriptor != nullptr) {
        log_debug(tt::LogEmulationDriver, "Simulated device uses the SocArchDescriptor supplied by the caller.");
        return resolve_soc_arch_descriptor(soc_descriptor.get_arch(), soc_arch_descriptor);
    }
    if (!soc_descriptor.get_device_descriptor_file_path().empty() &&
        std::filesystem::exists(soc_descriptor.get_device_descriptor_file_path())) {
        log_debug(
            tt::LogEmulationDriver,
            "Simulated device uses the SocArchDescriptor from the simulator's own {}.",
            soc_descriptor.get_device_descriptor_file_path());
        return std::make_shared<SocArchDescriptor>(soc_descriptor.get_device_descriptor_file_path());
    }
    log_debug(
        tt::LogEmulationDriver,
        "Simulated device uses the {} architecture constants: no simulator descriptor at '{}'.",
        arch_to_str(soc_descriptor.get_arch()),
        soc_descriptor.get_device_descriptor_file_path());
    return resolve_soc_arch_descriptor(soc_descriptor.get_arch(), soc_arch_descriptor);
}

// A simulator cannot hang the way a bus can: an access either reaches it in-process or throws. So
// reporting healthy is accurate rather than a stub, and a detector must exist because a device
// serving a PcieInterface is asked for one during startup.
class SimulationHangDetector final : public HangDetector {
protected:
    uint32_t read_hang_check_reg_via_bus() override { return 0; }

    uint32_t read_hang_check_reg_via_noc(NocId /*noc*/) override { return 0; }

    bool is_bus_available() const override { return true; }

    bool is_noc_available() const override { return true; }
};

// The IP variants (the SoC descriptor's ip_variant) whose cores UMD resets itself, through each tile's TSC.
struct VariantTileReset {
    tt::IpVariant variant;
    const TscResetLayout *layout;
};

constexpr VariantTileReset TILE_RESETS[] = {
    {tt::IpVariant::HORIZON, &HORIZON_TSC_RESET},
};

// The RiscReset of an RTL simulation chip: the tile reset of the IP variant the SoC descriptor names, when this
// build knows one, and otherwise the testbench's reset commands. A client-mode chip drives no backend of its own, so
// it has no communicator to reset through.
std::unique_ptr<RiscReset> make_rtl_sim_risc_reset(RtlSimProtocol &protocol, const SocDescriptor &soc_descriptor) {
    const std::optional<tt::IpVariant> variant = soc_descriptor.get_arch_descriptor().get_ip_variant();
    const auto *const known =
        std::find_if(std::begin(TILE_RESETS), std::end(TILE_RESETS), [&](const VariantTileReset &reset) {
            return variant == reset.variant;
        });
    if (protocol.get_communicator() == nullptr || known == std::end(TILE_RESETS)) {
        return std::make_unique<RtlSimRiscReset>(
            protocol.get_communicator(), soc_descriptor.get_arch(), protocol.get_device_lock());
    }
    return std::make_unique<TscRiscReset>(&protocol, *known->layout);
}

// What a simulated device whose simulator models no management firmware reports: every value is
// unavailable, which the interface spells std::nullopt (or an empty list). The firmware bundle version
// has no "unavailable" form, so it is the default 0.0.0. Getters the interface already defaults to
// "unavailable" are left to it.
class UnreportedFirmwareInfoProvider final : public FirmwareInfoProvider {
public:
    FirmwareBundleVersion get_firmware_version(NocId /*noc_id*/) const override { return FirmwareBundleVersion{}; }

    std::optional<uint32_t> get_eth_fw_version(NocId /*noc_id*/) const override { return std::nullopt; }

    std::optional<SemVer> get_eth_fw_version_semver(NocId /*noc_id*/) const override { return std::nullopt; }

    std::optional<SemVer> get_gddr_fw_version(NocId /*noc_id*/) const override { return std::nullopt; }

    std::optional<SemVer> get_cm_fw_version(NocId /*noc_id*/) const override { return std::nullopt; }

    std::optional<SemVer> get_dm_app_fw_version(NocId /*noc_id*/) const override { return std::nullopt; }

    std::optional<SemVer> get_dm_bl_fw_version(NocId /*noc_id*/) const override { return std::nullopt; }

    std::optional<SemVer> get_tt_flash_version(NocId /*noc_id*/) const override { return std::nullopt; }

    std::optional<uint64_t> get_board_id(NocId /*noc_id*/) const override { return std::nullopt; }

    std::optional<uint8_t> get_asic_location(NocId /*noc_id*/) const override { return std::nullopt; }

    std::optional<double> get_asic_temperature(NocId /*noc_id*/) const override { return std::nullopt; }

    std::optional<double> get_board_temperature(NocId /*noc_id*/) const override { return std::nullopt; }

    std::optional<double> get_thm_limit_shutdown(NocId /*noc_id*/) const override { return std::nullopt; }

    std::optional<double> get_thm_limit_throttle(NocId /*noc_id*/) const override { return std::nullopt; }

    std::optional<uint32_t> get_therm_trip_count(NocId /*noc_id*/) const override { return std::nullopt; }

    std::optional<uint32_t> get_aiclk(NocId /*noc_id*/) const override { return std::nullopt; }

    std::optional<uint32_t> get_clock_freq(NocId /*noc_id*/) const override { return std::nullopt; }

    std::optional<uint32_t> get_axiclk(NocId /*noc_id*/) const override { return std::nullopt; }

    std::optional<uint32_t> get_arcclk(NocId /*noc_id*/) const override { return std::nullopt; }

    std::optional<uint32_t> get_max_clock_freq(NocId /*noc_id*/) const override { return std::nullopt; }

    std::optional<uint32_t> get_min_clock_freq(NocId /*noc_id*/) const override { return std::nullopt; }

    std::optional<uint32_t> get_tdp(NocId /*noc_id*/) const override { return std::nullopt; }

    std::optional<uint32_t> get_tdc(NocId /*noc_id*/) const override { return std::nullopt; }

    std::optional<uint32_t> get_vcore(NocId /*noc_id*/) const override { return std::nullopt; }

    std::optional<uint32_t> get_board_power_limit(NocId /*noc_id*/) const override { return std::nullopt; }

    std::optional<uint32_t> get_fan_speed(NocId /*noc_id*/) const override { return std::nullopt; }

    std::optional<uint32_t> get_fan_rpm(NocId /*noc_id*/) const override { return std::nullopt; }

    std::optional<std::vector<bool>> get_eth_heartbeat_status(NocId /*noc_id*/) const override { return std::nullopt; }

    std::optional<std::vector<bool>> get_eth_retrain_status(NocId /*noc_id*/) const override { return std::nullopt; }

    std::optional<GddrTelemetry> get_aggregated_dram_telemetry(NocId /*noc_id*/) const override { return std::nullopt; }

    std::optional<uint16_t> get_dram_speed(NocId /*noc_id*/) const override { return std::nullopt; }

    std::optional<double> get_current_max_dram_temperature(NocId /*noc_id*/) const override { return std::nullopt; }

    std::optional<uint32_t> get_heartbeat(NocId /*noc_id*/) const override { return std::nullopt; }

    std::vector<DramTrainingStatus> get_dram_training_status(
        uint32_t /*num_dram_channels*/, NocId /*noc_id*/) const override {
        return {};
    }

    std::optional<GddrModuleTelemetry> get_dram_telemetry(GddrModule /*gddr_module*/, NocId /*noc_id*/) const override {
        return std::nullopt;
    }
};

}  // namespace

SimulationTTDeviceModel::SimulationTTDeviceModel(
    std::unique_ptr<TTSimProtocol> protocol,
    const SocDescriptor &soc_descriptor,
    std::unique_ptr<SimulationSysmemManager> sysmem_manager) :
    SimulationTTDeviceModel(
        std::move(protocol),
        soc_descriptor.get_arch(),
        std::move(sysmem_manager),
        resolve(soc_descriptor, /*soc_arch_descriptor=*/nullptr)) {}

SimulationTTDeviceModel::SimulationTTDeviceModel(
    std::unique_ptr<TTSimProtocol> protocol,
    tt::ARCH arch,
    std::unique_ptr<SimulationSysmemManager> sysmem_manager,
    const std::shared_ptr<SocArchDescriptor> &soc_arch_descriptor) :
    SimulationTTDeviceModel(arch, std::move(sysmem_manager), soc_arch_descriptor) {
    // Quasar holds its DM cores in reset with the bit cleared, which is all the register write
    // differs by between architectures.
    const bool inverted_reset_polarity = arch == tt::ARCH::QUASAR;
    risc_reset_ =
        std::make_unique<TTSimRiscReset>(protocol.get(), arch, inverted_reset_polarity, protocol->get_device_lock());
    TTSimProtocol &tt_sim_protocol = *protocol;
    protocol_ = std::move(protocol);
    tt_sim_protocol.start(*this);
}

SimulationTTDeviceModel::SimulationTTDeviceModel(
    std::unique_ptr<RtlSimProtocol> protocol,
    const SocDescriptor &soc_descriptor,
    std::unique_ptr<SimulationSysmemManager> sysmem_manager) :
    SimulationTTDeviceModel(
        soc_descriptor.get_arch(),
        std::move(sysmem_manager),
        resolve(soc_descriptor, /*soc_arch_descriptor=*/nullptr)) {
    risc_reset_ = make_rtl_sim_risc_reset(*protocol, soc_descriptor);
    rtl_sim_protocol_ = protocol.get();
    protocol_ = std::move(protocol);
    rtl_sim_protocol_->start(sysmem_manager_.get());
}

SimulationTTDeviceModel::SimulationTTDeviceModel(
    tt::ARCH arch,
    std::unique_ptr<SimulationSysmemManager> sysmem_manager,
    const std::shared_ptr<SocArchDescriptor> &soc_arch_descriptor) :
    arch_(arch),
    soc_arch_descriptor_(resolve_soc_arch_descriptor(arch, soc_arch_descriptor)),
    architecture_impl_(create_architecture_implementation(arch)),
    sysmem_manager_(std::move(sysmem_manager)),
    hang_detector_(std::make_unique<SimulationHangDetector>()),
    device_firmware_(std::make_unique<SimulationDeviceFirmware>(arch)),
    unreported_firmware_info_(std::make_unique<UnreportedFirmwareInfoProvider>()) {}

// Out-of-line: the unique_ptr members hold forward-declared types, whose deleters need a
// complete type where the destructor is instantiated.
SimulationTTDeviceModel::~SimulationTTDeviceModel() = default;

std::unique_ptr<IoWindow> SimulationTTDeviceModel::create_io_window(
    TargetIoWindowConfig target, HostIoWindowConfig host, IoOrdering ordering) {
    return protocol_->create_io_window(target, host, ordering);
}

void SimulationTTDeviceModel::advance_device_execution() { protocol_->advance_device_execution(); }

// Serving a protocol is what lets the architecture's firmware, telemetry reader and firmware-info
// provider read a simulated device without knowing it is simulated.
DeviceProtocol *SimulationTTDeviceModel::get_device_protocol() { return protocol_.get(); }

HangDetector *SimulationTTDeviceModel::get_hang_detector() { return hang_detector_.get(); }

void SimulationTTDeviceModel::use_arch_device_firmware(TTSimProtocol &protocol) {
    // What every architecture firmware needs doing once built: keep it, and serve the telemetry
    // reader and info provider it owns. Taking it already constructed leaves the constructor
    // arguments at the call site, which is the only part that differs between architectures.
    auto install = [this](auto firmware) {
        auto *raw = firmware.get();
        telemetry_reader_lookup_ = [raw]() { return raw->get_firmware_telemetry_reader(); };
        info_provider_lookup_ = [raw]() { return raw->get_firmware_info_provider(); };
        device_firmware_ = std::move(firmware);
    };

    switch (arch_) {
        case tt::ARCH::WORMHOLE_B0:
            install(std::make_unique<WormholeDeviceFirmware>(
                &protocol,
                &protocol,
                /*remote_interface=*/nullptr,
                architecture_impl_.get(),
                /*kmd_lock_available=*/false));
            break;
        case tt::ARCH::BLACKHOLE:
            install(std::make_unique<BlackholeDeviceFirmware>(
                &protocol,
                &protocol,
                architecture_impl_.get(),
                /*kmd_lock_available=*/false));
            break;
        default:
            // Quasar models no ARC, no ethernet and no host BAR path, so there is nothing to read
            // and the firmware that reports nothing stays.
            break;
    }
}

DeviceFirmware *SimulationTTDeviceModel::get_device_firmware() { return device_firmware_.get(); }

RiscReset *SimulationTTDeviceModel::get_risc_reset() { return risc_reset_.get(); }

FirmwareTelemetryReader *SimulationTTDeviceModel::get_firmware_telemetry_reader() {
    return telemetry_reader_lookup_ ? telemetry_reader_lookup_() : nullptr;
}

// An architecture firmware's provider exists only once that firmware is initialized, so until then the
// device reports itself uninitialized, as silicon does.
FirmwareInfoProvider *SimulationTTDeviceModel::get_firmware_info_provider() {
    return info_provider_lookup_ ? info_provider_lookup_() : unreported_firmware_info_.get();
}

ArchitectureImplementation *SimulationTTDeviceModel::get_architecture_impl() { return architecture_impl_.get(); }

// A simulation backend supplies a full SocDescriptor of its own rather than an architecture
// descriptor for TTDevice to build one from.
SocArchDescriptor *SimulationTTDeviceModel::get_soc_arch_descriptor() { return soc_arch_descriptor_.get(); }

std::shared_ptr<SocArchDescriptor> SimulationTTDeviceModel::get_shared_soc_arch_descriptor() {
    return soc_arch_descriptor_;
}

SimulationSysmemManager *SimulationTTDeviceModel::get_system_memory_allocator() { return sysmem_manager_.get(); }

std::vector<AccessPointId> SimulationTTDeviceModel::get_access_points() const {
    return rtl_sim_protocol_ ? rtl_sim_protocol_->get_access_points() : std::vector<AccessPointId>{};
}

std::optional<uint64_t> SimulationTTDeviceModel::get_flat_address(
    AccessPointId access_point, tt_xy_pair core, WindowFlags flags, IoOrdering ordering, uint64_t offset) const {
    if (!rtl_sim_protocol_) {
        return std::nullopt;
    }
    return rtl_sim_protocol_->get_flat_address(access_point, core, flags, ordering, offset);
}

}  // namespace tt::umd
