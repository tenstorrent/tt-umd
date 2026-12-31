// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <chrono>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "tests/test_utils/protocol_mocks.hpp"
#include "tt-umd/arch/architecture_implementation.hpp"
#include "tt-umd/arch/architecture_implementation_factory.hpp"
#include "tt-umd/tt_device/hang_detection/hang_detector.hpp"
#include "tt-umd/tt_device/remote_communication.hpp"
#include "tt-umd/tt_device/tt_device.hpp"
#include "tt-umd/tt_device/tt_device_error.hpp"
#include "tt-umd/tt_device_model/tt_device_model.hpp"
#include "tt-umd/types/arch.hpp"
#include "tt-umd/types/cluster_descriptor_types.hpp"
#include "tt-umd/types/noc_id.hpp"
#include "tt-umd/utils/error.hpp"
#include "tt_device/firmware/wormhole_device_firmware.hpp"

using namespace tt::umd;
using namespace tt::umd::test_utils;
using ::testing::_;
using ::testing::AtLeast;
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

    void wait_for_non_mmio_flush(NocId, std::chrono::milliseconds) override {}

    std::optional<tt::EthCoord> get_target_eth_coord() override { return std::nullopt; }
};

// Supplies only the firmware component, which is all the firmware-backed TTDevice calls reach. The
// firmware is opened as remote, the only Wormhole route whose ARC register reads go over the NOC
// rather than the PCIe BAR.
class FirmwareOnlyModel : public TTDeviceModel {
public:
    FirmwareOnlyModel() :
        local_device_(std::make_unique<LocalDeviceModel>(&protocol_)),
        architecture_impl_(create_architecture_implementation(tt::ARCH::WORMHOLE_B0)) {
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

    ArchitectureImplementation *get_architecture_impl() override { return architecture_impl_.get(); }

    SocArchDescriptor *get_soc_arch_descriptor() override { return nullptr; }

    SystemMemoryAllocator *get_system_memory_allocator() override { return nullptr; }

    RiscReset *get_risc_reset() override { return nullptr; }

    std::unique_ptr<IoWindow> create_io_window(TargetIoWindowConfig, HostIoWindowConfig, IoOrdering) override {
        return nullptr;
    }

    std::shared_ptr<SocArchDescriptor> get_shared_soc_arch_descriptor() override { return nullptr; }

    NiceMock<MockDeviceProtocol> protocol_;

private:
    NiceMock<MockRemoteInterface> remote_;
    TTDevice local_device_;
    std::unique_ptr<RemoteCommunication> remote_communication_;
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

// A firmware-backed TTDevice call, named so a failure reports which call ignored its NOC.
struct FirmwareCall {
    const char *name;
    std::function<void(TTDevice &, NocId)> invoke;
};

class TTDeviceFirmwareCallNoc : public ::testing::TestWithParam<FirmwareCall> {};

// The NOC passed to a TTDevice call is the one its firmware traffic goes out on, whichever NOC the
// calling thread has selected.
TEST_P(TTDeviceFirmwareCallNoc, RoutesOnThePassedNoc) {
    auto model = std::make_unique<FirmwareOnlyModel>();
    NiceMock<MockDeviceProtocol> &protocol = model->protocol_;
    TTDevice tt_device(std::move(model));
    NocIdSwitcher thread_noc(NocId::NOC0);

    EXPECT_CALL(protocol, read_ctrl(_, _, _, _, NocId::NOC0, _)).Times(0);
    EXPECT_CALL(protocol, read_ctrl(_, _, _, _, NocId::NOC1, _)).Times(AtLeast(1));

    GetParam().invoke(tt_device, NocId::NOC1);
}

INSTANTIATE_TEST_SUITE_P(
    FirmwareCalls,
    TTDeviceFirmwareCallNoc,
    ::testing::Values(
        FirmwareCall{"GetRefclkCounter", [](TTDevice &device, NocId noc) { device.get_refclk_counter(noc); }},
        FirmwareCall{
            "GetNocTranslationEnabled", [](TTDevice &device, NocId noc) { device.get_noc_translation_enabled(noc); }}),
    [](const ::testing::TestParamInfo<FirmwareCall> &info) { return std::string(info.param.name); });

// init_device() probes the NOC it is given for a hang, not the one the calling thread has selected.
TEST(TTDeviceNoc, InitDeviceChecksThePassedNocForHang) {
    TTDevice tt_device(std::make_unique<Noc1HungModel>());
    NocIdSwitcher thread_noc(NocId::NOC0);

    EXPECT_THROW(
        tt_device.init_device(std::chrono::milliseconds(0), NocId::NOC1), error::UmdException<error::NocHangError>);
}

}  // namespace
