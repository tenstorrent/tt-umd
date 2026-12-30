// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <chrono>
#include <cstdint>
#include <cstring>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "tests/test_utils/protocol_mocks.hpp"
#include "tt-umd/arch/architecture_implementation.hpp"
#include "tt-umd/arch/architecture_implementation_factory.hpp"
#include "tt-umd/arch/wormhole_implementation.hpp"
#include "tt-umd/tt_device/hang_detection/hang_detector.hpp"
#include "tt-umd/tt_device/remote_communication.hpp"
#include "tt-umd/tt_device/tt_device.hpp"
#include "tt-umd/tt_device/tt_device_error.hpp"
#include "tt-umd/tt_device_model/tt_device_model.hpp"
#include "tt-umd/types/arch.hpp"
#include "tt-umd/types/cluster_descriptor_types.hpp"
#include "tt-umd/types/core_coordinates.hpp"
#include "tt-umd/types/noc_id.hpp"
#include "tt-umd/types/wormhole_eth.hpp"
#include "tt-umd/types/wormhole_telemetry.hpp"
#include "tt-umd/utils/error.hpp"
#include "tt_device/firmware/wormhole_device_firmware.hpp"

using namespace tt::umd;
using namespace tt::umd::test_utils;
using ::testing::_;
using ::testing::AnyNumber;
using ::testing::NiceMock;
using ::testing::Return;

namespace {

// The firmware names its locks after the device id, so the mock reports one that no real device has,
// keeping its locks apart from a real device's.
constexpr int UNUSED_DEVICE_ID = 4244;

// The local device a remote firmware is reached through, only asked for its id and transport to name
// the locks claimed for it. It has no transport, so those are process-local mutexes: a PCIe transport
// would claim KMD locks, which need a real device node.
class LocalDeviceModel : public TTDeviceModel {
public:
    explicit LocalDeviceModel(DeviceProtocol *protocol) : protocol_(protocol) {}

    DeviceProtocol *get_device_protocol() override { return protocol_; }

    DeviceFirmware *get_device_firmware() override { return nullptr; }

    ArchitectureImplementation *get_architecture_impl() override { return nullptr; }

    SocArchDescriptor *get_soc_arch_descriptor() override { return nullptr; }

    SystemMemoryAllocator *get_system_memory_allocator() override { return nullptr; }

    RiscReset *get_risc_reset() override { return nullptr; }

    std::unique_ptr<IoWindow> create_io_window(TargetIoWindowConfig, HostIoWindowConfig, IoOrdering) override {
        return nullptr;
    }

    std::shared_ptr<SocArchDescriptor> get_shared_soc_arch_descriptor() override { return nullptr; }

private:
    DeviceProtocol *protocol_;
};

// Ethernet transfers are never reached: the remote firmware's ARC reads go through the device protocol.
class StubRemoteCommunication : public RemoteCommunication {
public:
    using RemoteCommunication::RemoteCommunication;

    void read_non_mmio(tt_xy_pair, void *, uint64_t, uint32_t, NocId, NocId, std::chrono::milliseconds) override {}

    void write_to_non_mmio(
        tt_xy_pair, const void *, uint64_t, uint32_t, NocId, NocId, std::chrono::milliseconds) override {}

    void broadcast_to_non_mmio(
        const void *, uint64_t, uint32_t, std::vector<int>, NocId, NocId, std::chrono::milliseconds) override {}

    void wait_for_non_mmio_flush(NocId noc, std::chrono::milliseconds) override { flushed_on = noc; }

    std::optional<tt::EthCoord> get_target_eth_coord() override { return std::nullopt; }

    std::optional<NocId> flushed_on;
};

// Where the fake ARC reports its legacy telemetry block, as an offset into its CSM.
constexpr uint32_t TELEMETRY_CSM_OFFSET = 0x1000;
constexpr uint64_t TELEMETRY_NOC_ADDR = wormhole::ARC_CSM_OFFSET_NOC + TELEMETRY_CSM_OFFSET;
constexpr uint64_t MESSAGE_STATUS_NOC_ADDR =
    wormhole::ARC_APB_NOC_BASE_ADDRESS + wormhole::ARC_RESET_SCRATCH_STATUS_OFFSET;
constexpr uint64_t MESSAGE_RESULT_NOC_ADDR =
    wormhole::ARC_APB_NOC_BASE_ADDRESS + wormhole::ARC_RESET_SCRATCH_RES0_OFFSET;
constexpr uint64_t MISC_CNTL_NOC_ADDR = wormhole::ARC_APB_NOC_BASE_ADDRESS + wormhole::ARC_RESET_ARC_MISC_CNTL_OFFSET;
constexpr uint32_t MESSAGE_TRIGGER = 1 << 16;
constexpr uint32_t AICLK_MHZ = 1000;

// A booted Wormhole ARC on firmware 18.3.0, which publishes only the legacy telemetry block, holding
// its clock at the maximum and with every DRAM channel and Ethernet link trained. Every firmware
// message succeeds the moment it is triggered. Contents are keyed by NOC address alone, which keeps the
// ARC and Ethernet registers apart because their addresses do not overlap.
class FakeArc {
public:
    FakeArc() {
        memory_[MESSAGE_STATUS_NOC_ADDR] = 1;  // Initialisation done.
        set_telemetry(wormhole::LegacyTelemetryTag::FW_BUNDLE_VERSION, 0x12030000);
        // Current clock in the low half, maximum in the high half.
        set_telemetry(wormhole::LegacyTelemetryTag::AICLK, (AICLK_MHZ << 16) | AICLK_MHZ);
        // Four bits per channel, each 2 (TrainingPass).
        set_telemetry(wormhole::LegacyTelemetryTag::DDR_STATUS, 0x222222);
        memory_[wormhole::ETH_TRAIN_STATUS_ADDR] = static_cast<uint32_t>(EthTrainingStatus::SUCCESS);
    }

    void read(void *dst, uint64_t addr, size_t size) {
        ++accesses;
        auto *bytes = static_cast<uint8_t *>(dst);
        for (size_t offset = 0; offset < size; offset += sizeof(uint32_t)) {
            const uint32_t word = memory_[addr + offset];
            std::memcpy(bytes + offset, &word, sizeof(word));
        }
    }

    void write(const void *src, uint64_t addr, size_t size) {
        ++accesses;
        const auto *bytes = static_cast<const uint8_t *>(src);
        for (size_t offset = 0; offset < size; offset += sizeof(uint32_t)) {
            uint32_t word = 0;
            std::memcpy(&word, bytes + offset, sizeof(word));
            memory_[addr + offset] = word;
            if (addr + offset == MISC_CNTL_NOC_ADDR && (word & MESSAGE_TRIGGER) != 0) {
                answer_message();
            }
        }
    }

    int accesses = 0;

private:
    void set_telemetry(uint8_t tag, uint32_t value) { memory_[TELEMETRY_NOC_ADDR + tag * sizeof(uint32_t)] = value; }

    // Completion clears the trigger and echoes the message id in the status register, with exit code 0
    // above it.
    void answer_message() {
        memory_[MISC_CNTL_NOC_ADDR] &= ~MESSAGE_TRIGGER;
        const uint32_t message_id = memory_[MESSAGE_STATUS_NOC_ADDR] & 0xFF;
        memory_[MESSAGE_STATUS_NOC_ADDR] = message_id;
        memory_[MESSAGE_RESULT_NOC_ADDR] =
            message_id == static_cast<uint32_t>(wormhole::arc_message_type::GET_SMBUS_TELEMETRY_ADDR)
                ? TELEMETRY_CSM_OFFSET
                : 0;
    }

    std::map<uint64_t, uint32_t> memory_;
};

// Supplies only the firmware component and the remote transport, which is all the firmware-backed
// TTDevice calls reach. The firmware is opened as remote, the only Wormhole route whose ARC register
// reads go over the NOC rather than the PCIe BAR. Its ARC answers on NOC1 alone.
class FirmwareOnlyModel : public TTDeviceModel {
public:
    FirmwareOnlyModel() :
        local_device_(std::make_unique<LocalDeviceModel>(&protocol_)),
        architecture_impl_(create_architecture_implementation(tt::ARCH::WORMHOLE_B0)) {
        ON_CALL(protocol_, read_data(_, _, _, _, NocId::NOC1, _))
            .WillByDefault([this](void *dst, tt_xy_pair, uint64_t addr, size_t size, NocId, IoOrdering) {
                arc_.read(dst, addr, size);
            });
        ON_CALL(protocol_, read_ctrl(_, _, _, _, NocId::NOC1, _))
            .WillByDefault([this](void *dst, tt_xy_pair, uint64_t addr, size_t size, NocId, RegisterAccessWidth) {
                arc_.read(dst, addr, size);
            });
        ON_CALL(protocol_, write_data(_, _, _, _, NocId::NOC1, _))
            .WillByDefault([this](const void *src, tt_xy_pair, uint64_t addr, size_t size, NocId, IoOrdering) {
                arc_.write(src, addr, size);
            });
        ON_CALL(protocol_, write_ctrl(_, _, _, _, NocId::NOC1, _))
            .WillByDefault([this](const void *src, tt_xy_pair, uint64_t addr, size_t size, NocId, RegisterAccessWidth) {
                arc_.write(src, addr, size);
            });

        // Set up before anything below reads them: the remote communication and the firmware both
        // claim locks named after the device id when constructed.
        ON_CALL(protocol_, get_mmio_id()).WillByDefault(Return(UNUSED_DEVICE_ID));
        remote_communication_ = std::make_unique<StubRemoteCommunication>(&local_device_);
        ON_CALL(remote_, get_remote_communication()).WillByDefault(Return(remote_communication_.get()));
        firmware_ = std::make_unique<WormholeDeviceFirmware>(
            &protocol_, nullptr, &remote_, architecture_impl_.get(), /*kmd_lock_available=*/false);
    }

    DeviceProtocol *get_device_protocol() override { return &protocol_; }

    DeviceFirmware *get_device_firmware() override { return firmware_.get(); }

    FirmwareTelemetryReader *get_firmware_telemetry_reader() override {
        return firmware_->get_firmware_telemetry_reader();
    }

    FirmwareInfoProvider *get_firmware_info_provider() override { return firmware_->get_firmware_info_provider(); }

    RemoteInterface *get_remote_interface() override { return &remote_; }

    ArchitectureImplementation *get_architecture_impl() override { return architecture_impl_.get(); }

    SocArchDescriptor *get_soc_arch_descriptor() override { return nullptr; }

    SystemMemoryAllocator *get_system_memory_allocator() override { return nullptr; }

    RiscReset *get_risc_reset() override { return nullptr; }

    std::unique_ptr<IoWindow> create_io_window(TargetIoWindowConfig, HostIoWindowConfig, IoOrdering) override {
        return nullptr;
    }

    std::shared_ptr<SocArchDescriptor> get_shared_soc_arch_descriptor() override { return nullptr; }

    // Fails the test on any access to the device over NOC0, through any protocol entry point. Other
    // accesses stay allowed, served by the fake ARC: once a method has an expectation, gmock fails any
    // call to it that matches none.
    void expect_no_noc0_access() {
        EXPECT_CALL(protocol_, read_data(_, _, _, _, _, _)).Times(AnyNumber());
        EXPECT_CALL(protocol_, write_data(_, _, _, _, _, _)).Times(AnyNumber());
        EXPECT_CALL(protocol_, read_ctrl(_, _, _, _, _, _)).Times(AnyNumber());
        EXPECT_CALL(protocol_, write_ctrl(_, _, _, _, _, _)).Times(AnyNumber());
        EXPECT_CALL(protocol_, write_to_core_range(_, _, _, _, _, _)).Times(AnyNumber());
        EXPECT_CALL(protocol_, read_data(_, _, _, _, NocId::NOC0, _)).Times(0);
        EXPECT_CALL(protocol_, write_data(_, _, _, _, NocId::NOC0, _)).Times(0);
        EXPECT_CALL(protocol_, read_ctrl(_, _, _, _, NocId::NOC0, _)).Times(0);
        EXPECT_CALL(protocol_, write_ctrl(_, _, _, _, NocId::NOC0, _)).Times(0);
        EXPECT_CALL(protocol_, write_to_core_range(_, _, _, _, _, NocId::NOC0)).Times(0);
    }

    int arc_accesses() const { return arc_.accesses; }

    std::optional<NocId> flushed_on() const { return remote_communication_->flushed_on; }

private:
    NiceMock<MockDeviceProtocol> protocol_;
    FakeArc arc_;
    NiceMock<MockRemoteInterface> remote_;
    TTDevice local_device_;
    std::unique_ptr<StubRemoteCommunication> remote_communication_;
    std::unique_ptr<ArchitectureImplementation> architecture_impl_;
    std::unique_ptr<WormholeDeviceFirmware> firmware_;
};

// Reports NOC1 as hung and NOC0 as healthy, so a hang error names the NOC that was probed.
class Noc1HungDetector : public HangDetector {
protected:
    uint32_t read_hang_check_reg_via_bus() override { return 0; }

    uint32_t read_hang_check_reg_via_noc(NocId noc) override { return noc == NocId::NOC1 ? HANG_READ_VALUE : 0; }

    bool is_bus_available() const override { return true; }

    bool is_noc_available() const override { return true; }
};

class Noc1HungModel : public FirmwareOnlyModel {
public:
    HangDetector *get_hang_detector() override { return &hang_detector_; }

private:
    Noc1HungDetector hang_detector_;
};

// Generous enough that a call which should finish at once never times out, since the fake ARC answers
// immediately.
constexpr std::chrono::milliseconds TIMEOUT{1000};

// A firmware-backed TTDevice call, named so a failure reports which call ignored its NOC.
struct FirmwareCall {
    const char *name;
    std::function<void(TTDevice &, NocId)> invoke;
};

// Runs each call on a device whose firmware was initialised on NOC1, so the telemetry reader and info
// provider exist, while the calling thread stays on NOC0.
class TTDeviceFirmwareCallNoc : public ::testing::TestWithParam<FirmwareCall> {
protected:
    TTDeviceFirmwareCallNoc() : TTDeviceFirmwareCallNoc(std::make_unique<FirmwareOnlyModel>()) {}

    explicit TTDeviceFirmwareCallNoc(std::unique_ptr<FirmwareOnlyModel> model) :
        model_(model.get()), tt_device_(std::move(model)) {
        model_->expect_no_noc0_access();
        tt_device_.init_firmware(TIMEOUT, NocId::NOC1);
    }

    NocIdSwitcher thread_noc_{NocId::NOC0};
    FirmwareOnlyModel *model_;
    TTDevice tt_device_;
};

// The NOC passed to a TTDevice call is the one its firmware traffic goes out on, whichever NOC the
// calling thread has selected.
TEST_P(TTDeviceFirmwareCallNoc, RoutesOnThePassedNoc) {
    const int accesses_before_call = model_->arc_accesses();

    GetParam().invoke(tt_device_, NocId::NOC1);

    EXPECT_GT(model_->arc_accesses(), accesses_before_call);
}

INSTANTIATE_TEST_SUITE_P(
    FirmwareCalls,
    TTDeviceFirmwareCallNoc,
    ::testing::Values(
        FirmwareCall{"GetRefclkCounter", [](TTDevice &device, NocId noc) { device.get_refclk_counter(noc); }},
        FirmwareCall{
            "GetNocTranslationEnabled", [](TTDevice &device, NocId noc) { device.get_noc_translation_enabled(noc); }},
        FirmwareCall{"GetChipInfo", [](TTDevice &device, NocId noc) { device.get_chip_info(noc); }},
        FirmwareCall{
            "SetClockStateBusy", [](TTDevice &device, NocId noc) { device.set_clock_state(ClockState::BUSY, noc); }},
        FirmwareCall{"GetClockFreq", [](TTDevice &device, NocId noc) { device.get_clock_freq(noc); }},
        FirmwareCall{"GetMaxClockFreq", [](TTDevice &device, NocId noc) { device.get_max_clock_freq(noc); }},
        FirmwareCall{"GetAsicTemperature", [](TTDevice &device, NocId noc) { device.get_asic_temperature(noc); }},
        FirmwareCall{
            "WaitEthCoreTraining",
            [](TTDevice &device, NocId noc) {
                const CoreCoord eth_core(1, 0, tt::CoreType::ETH, tt::CoordSystem::LITERAL);
                device.wait_eth_core_training(eth_core, TIMEOUT, noc);
            }},
        FirmwareCall{
            "WaitDramChannelTraining",
            [](TTDevice &device, NocId noc) { device.wait_dram_channel_training(0, TIMEOUT, noc); }}),
    [](const ::testing::TestParamInfo<FirmwareCall> &info) { return std::string(info.param.name); });

// init_firmware() waits for the firmware and builds what reads it on the NOC it is given.
TEST(TTDeviceNoc, InitFirmwareRoutesOnThePassedNoc) {
    auto model = std::make_unique<FirmwareOnlyModel>();
    model->expect_no_noc0_access();
    TTDevice tt_device(std::move(model));
    NocIdSwitcher thread_noc(NocId::NOC0);

    tt_device.init_firmware(TIMEOUT, NocId::NOC1);

    EXPECT_NE(tt_device.get_firmware_info_provider(), nullptr);
}

// A remote device's flush is waited for on the NOC it is given.
TEST(TTDeviceNoc, WaitForNonMmioFlushUsesThePassedNoc) {
    auto model = std::make_unique<FirmwareOnlyModel>();
    FirmwareOnlyModel &device_model = *model;
    TTDevice tt_device(std::move(model));
    NocIdSwitcher thread_noc(NocId::NOC0);

    tt_device.wait_for_non_mmio_flush(NocId::NOC1);

    EXPECT_EQ(device_model.flushed_on(), NocId::NOC1);
}

// init_device() probes the NOC it is given for a hang, not the one the calling thread has selected.
TEST(TTDeviceNoc, InitDeviceChecksThePassedNocForHang) {
    TTDevice tt_device(std::make_unique<Noc1HungModel>());
    NocIdSwitcher thread_noc(NocId::NOC0);

    EXPECT_THROW(
        tt_device.init_device(std::chrono::milliseconds(0), NocId::NOC1), error::UmdException<error::NocHangError>);
}

}  // namespace
