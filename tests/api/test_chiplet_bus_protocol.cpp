// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

// The protocol and device model of a Grendel chiplet package at a register endpoint, over mock bus
// transports. No device, no endpoint and no chippy.
//
// ChipletBusProtocol: the one protocol of the emulator AXI and JTAG transports.
// GrendelEndpointModel: the components GrendelTTDeviceModel wires for an AXI or JTAG endpoint, and
// what its bus transport factory receives.
// GrendelJtagEndpointModel: the model at a JTAG endpoint; the chain positions its factory receives,
// one per chiplet bus in bus order, and the bus each chiplet's accesses take.

#include <gtest/gtest.h>
#include <unistd.h>

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <memory>
#include <sstream>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "coordinates/att/grendel_packages.hpp"
#include "tests/test_utils/bus_transport_mocks.hpp"
#include "tests/test_utils/fetch_local_files.hpp"
#include "tt-umd/coordinates/att/att_resolver.hpp"
#include "tt-umd/soc_arch_descriptor.hpp"
#include "tt-umd/topology/topology_discovery_options.hpp"
#include "tt-umd/tt_device/tt_device.hpp"
#include "tt-umd/tt_device/tt_device_factory.hpp"
#include "tt-umd/types/arch.hpp"
#include "tt-umd/types/communication_protocol.hpp"
#include "tt-umd/types/core_coordinates.hpp"
#include "tt-umd/types/io_window_config.hpp"
#include "tt-umd/types/noc_id.hpp"
#include "tt-umd/types/register_access_width.hpp"
#include "tt-umd/types/risc_type.hpp"
#include "tt-umd/types/xy_pair.hpp"
#include "tt-umd/utils/error.hpp"
#include "tt_device/protocol/chiplet_bus_protocol.hpp"
#include "tt_device/protocol/chiplet_router.hpp"
#include "tt_device/protocol/emu_axi_reply.hpp"
#include "tt_device_model/grendel_tt_device_model.hpp"

using namespace tt::umd;
using namespace tt::umd::test_utils;
using tt::CoordSystem;
using tt::CoreType;

// What UMD_THROW and UMD_ASSERT throw for error::RuntimeError.
using UmdRuntimeError = error::UmdException<error::RuntimeError>;

// Named, not anonymous: a unity build merges the anonymous namespaces of a batch.
namespace chiplet_bus_protocol_test {

constexpr tt_xy_pair ORIGIN{0, 0};

// Flat addresses of the chiplet-local encoding and the bus address each decodes to: the SRAM of
// CCE 0 on DRAM chiplet 0 and on DRAM chiplet 1, and the SRAM of HSIO tile 0 CCE 0 on the ethernet chiplet.
constexpr uint64_t DRAM_CHIPLET0_SRAM_FLAT = 0x4000'0100;
constexpr uint64_t DRAM_CHIPLET1_SRAM_FLAT = 0x4080'0100;
constexpr uint64_t DRAM_CHIPLET_SRAM_LOCAL = 0x4000'0100;
constexpr uint64_t ETHERNET_CHIPLET_SRAM = 0x2280'0100;

// ChipletBusProtocol over the memory buses of one package.
struct BusProtocol {
    explicit BusProtocol(const std::string& package_name) :
        package(att::find_package_maps(package_name)),
        chiplet_bus_protocol(ChipletRouter(make_memory_buses(package.buses.size(), buses), package)) {}

    bool untouched() const {
        for (const MemoryBusTransport* bus : buses) {
            if (!bus->transfers.empty()) {
                return false;
            }
        }
        return true;
    }

    const att::PackageMaps& package;
    std::vector<MemoryBusTransport*> buses;
    ChipletBusProtocol chiplet_bus_protocol;
    // Through the interface, as a device calls it.
    DeviceProtocol& protocol = chiplet_bus_protocol;
};

void expect_message_contains(const std::string& message, const std::string& part) {
    EXPECT_NE(message.find(part), std::string::npos) << "expected '" << part << "' in: " << message;
}

TEST(ChipletBusProtocol, RoundTripsBytesPerBus) {
    BusProtocol mmk("mmk");
    const std::vector<std::pair<uint64_t, uint64_t>> targets = {
        {DRAM_CHIPLET0_SRAM_FLAT, DRAM_CHIPLET_SRAM_LOCAL},
        {DRAM_CHIPLET1_SRAM_FLAT, DRAM_CHIPLET_SRAM_LOCAL},
        {ETHERNET_CHIPLET_SRAM, ETHERNET_CHIPLET_SRAM}};

    for (size_t bus = 0; bus < targets.size(); ++bus) {
        const uint32_t written = 0xDEAD0000 + static_cast<uint32_t>(bus);
        mmk.protocol.write_data(&written, ORIGIN, targets[bus].first, sizeof(written), NocId::NOC0);
    }
    for (size_t bus = 0; bus < targets.size(); ++bus) {
        const uint32_t expected = 0xDEAD0000 + static_cast<uint32_t>(bus);
        uint32_t read_back = 0;
        mmk.protocol.read_data(&read_back, ORIGIN, targets[bus].first, sizeof(read_back), NocId::NOC0);
        EXPECT_EQ(read_back, expected) << bus;
        EXPECT_EQ(mmk.buses[bus]->word(targets[bus].second), expected) << bus;
        EXPECT_EQ(
            mmk.buses[bus]->transfers,
            (std::vector<BusTransfer>{{true, targets[bus].second, 4}, {false, targets[bus].second, 4}}))
            << bus;
    }
}

TEST(ChipletBusProtocol, WholeWordTransferReachesTheBusAsOneTransfer) {
    BusProtocol mmk("mmk");
    std::vector<uint8_t> written(4096);
    for (size_t i = 0; i < written.size(); ++i) {
        written[i] = static_cast<uint8_t>(i * 7);
    }
    mmk.protocol.write_data(written.data(), ORIGIN, ETHERNET_CHIPLET_SRAM, written.size(), NocId::NOC0);
    std::vector<uint8_t> read_back(written.size());
    mmk.protocol.read_data(read_back.data(), ORIGIN, ETHERNET_CHIPLET_SRAM, read_back.size(), NocId::NOC0);

    EXPECT_EQ(read_back, written);
    EXPECT_EQ(
        mmk.buses[2]->transfers,
        (std::vector<BusTransfer>{{true, ETHERNET_CHIPLET_SRAM, 4096}, {false, ETHERNET_CHIPLET_SRAM, 4096}}));
}

TEST(ChipletBusProtocol, RejectsNonNoc0) {
    BusProtocol mmk("mmk");
    uint32_t value = 0;
    uint64_t wide = 0;
    for (const NocId noc : {NocId::NOC1, NocId::SYSTEM_NOC}) {
        EXPECT_THROW(
            mmk.protocol.read_data(&value, ORIGIN, DRAM_CHIPLET0_SRAM_FLAT, sizeof(value), noc), UmdRuntimeError);
        EXPECT_THROW(
            mmk.protocol.write_data(&value, ORIGIN, DRAM_CHIPLET0_SRAM_FLAT, sizeof(value), noc), UmdRuntimeError);
        EXPECT_THROW(
            mmk.protocol.read_ctrl(
                &wide, ORIGIN, DRAM_CHIPLET0_SRAM_FLAT, sizeof(wide), noc, RegisterAccessWidth::BITS64),
            UmdRuntimeError);
        EXPECT_THROW(
            mmk.protocol.write_ctrl(
                &wide, ORIGIN, DRAM_CHIPLET0_SRAM_FLAT, sizeof(wide), noc, RegisterAccessWidth::BITS64),
            UmdRuntimeError);
    }
    EXPECT_TRUE(mmk.untouched());
}

TEST(ChipletBusProtocol, RejectsACoordinateOtherThanTheOrigin) {
    BusProtocol mmk("mmk");
    uint32_t value = 0;
    for (const tt_xy_pair core : {tt_xy_pair{2, 0}, tt_xy_pair{0, 1}, tt_xy_pair{4, 0}}) {
        EXPECT_THROW(
            mmk.protocol.read_data(&value, core, DRAM_CHIPLET0_SRAM_FLAT, sizeof(value), NocId::NOC0), UmdRuntimeError);
        EXPECT_THROW(
            mmk.protocol.write_data(&value, core, DRAM_CHIPLET0_SRAM_FLAT, sizeof(value), NocId::NOC0),
            UmdRuntimeError);
        EXPECT_THROW(
            mmk.protocol.read_ctrl(
                &value, core, DRAM_CHIPLET0_SRAM_FLAT, sizeof(value), NocId::NOC0, RegisterAccessWidth::BITS32),
            UmdRuntimeError);
        EXPECT_THROW(
            mmk.protocol.write_ctrl(
                &value, core, DRAM_CHIPLET0_SRAM_FLAT, sizeof(value), NocId::NOC0, RegisterAccessWidth::BITS32),
            UmdRuntimeError);
    }
    EXPECT_TRUE(mmk.untouched());
}

TEST(ChipletBusProtocol, TranslatesTransportErrors) {
    BusProtocol mmk("mmk");
    mmk.buses[1]->failure = "boom";

    uint32_t value = 0x12345678;
    std::string message;
    try {
        mmk.protocol.read_data(&value, ORIGIN, DRAM_CHIPLET1_SRAM_FLAT, sizeof(value), NocId::NOC0);
    } catch (const UmdRuntimeError& error) {
        message = error.what();
    }
    expect_message_contains(message, "Bus transport read");
    expect_message_contains(message, "bus m1 (DRAM chiplet 1)");
    expect_message_contains(message, "0x40000100");
    expect_message_contains(message, "0x40800100");
    expect_message_contains(message, "boom");
    // A failed read hands back nothing.
    EXPECT_EQ(value, 0x12345678);

    message.clear();
    try {
        mmk.protocol.write_data(&value, ORIGIN, DRAM_CHIPLET1_SRAM_FLAT, sizeof(value), NocId::NOC0);
    } catch (const UmdRuntimeError& error) {
        message = error.what();
    }
    expect_message_contains(message, "Bus transport write");
    expect_message_contains(message, "bus m1 (DRAM chiplet 1)");
    expect_message_contains(message, "boom");

    uint64_t wide = 0;
    EXPECT_THROW(
        mmk.protocol.read_ctrl(
            &wide, ORIGIN, DRAM_CHIPLET1_SRAM_FLAT, sizeof(wide), NocId::NOC0, RegisterAccessWidth::BITS64),
        UmdRuntimeError);
    EXPECT_THROW(
        mmk.protocol.write_ctrl(
            &wide, ORIGIN, DRAM_CHIPLET1_SRAM_FLAT, sizeof(wide), NocId::NOC0, RegisterAccessWidth::BITS64),
        UmdRuntimeError);

    // The other buses still serve.
    EXPECT_NO_THROW(mmk.protocol.write_data(&value, ORIGIN, DRAM_CHIPLET0_SRAM_FLAT, sizeof(value), NocId::NOC0));
}

TEST(ChipletBusProtocol, UnroutableAddressIsRefused) {
    BusProtocol mimir_2x("mimir_2x");
    uint32_t value = 0;
    std::string message;
    try {
        mimir_2x.protocol.read_data(&value, ORIGIN, 0x1000'0000, sizeof(value), NocId::NOC0);
    } catch (const UmdRuntimeError& error) {
        message = error.what();
    }
    expect_message_contains(message, "0x10000000");

    message.clear();
    try {
        mimir_2x.protocol.write_data(&value, ORIGIN, ETHERNET_CHIPLET_SRAM, sizeof(value), NocId::NOC0);
    } catch (const UmdRuntimeError& error) {
        message = error.what();
    }
    expect_message_contains(message, "0x22800100");
    EXPECT_TRUE(mimir_2x.untouched());
}

TEST(ChipletBusProtocol, CtrlAccessesValidateWidthAndAlignmentThenShareTheDataPath) {
    BusProtocol mmk("mmk");
    MemoryBusTransport& dram_chiplet0 = *mmk.buses[0];
    // PF_CTRL_RESET of DRAM chiplet 0 CCE 0: flat and chiplet-local alike.
    constexpr uint64_t REGISTER = 0x0220'0000;

    const uint32_t narrow = 0x5A5A5A5A;
    uint32_t narrow_back = 0;
    mmk.protocol.write_ctrl(&narrow, ORIGIN, REGISTER, sizeof(narrow), NocId::NOC0, RegisterAccessWidth::BITS32);
    mmk.protocol.read_ctrl(&narrow_back, ORIGIN, REGISTER, sizeof(narrow), NocId::NOC0, RegisterAccessWidth::BITS32);
    EXPECT_EQ(narrow_back, narrow);
    // A 32-bit register at an address that is 4-byte but not 8-byte aligned.
    mmk.protocol.write_ctrl(&narrow, ORIGIN, REGISTER + 4, sizeof(narrow), NocId::NOC0, RegisterAccessWidth::BITS32);
    EXPECT_EQ(dram_chiplet0.word(REGISTER + 4), narrow);
    EXPECT_EQ(
        dram_chiplet0.transfers,
        (std::vector<BusTransfer>{{true, REGISTER, 4}, {false, REGISTER, 4}, {true, REGISTER + 4, 4}}));
    dram_chiplet0.transfers.clear();

    // An 8-byte access is one 8-byte transfer, whichever register width the caller names.
    const uint64_t wide = 0x1122'3344'5566'7788;
    uint64_t wide_back = 0;
    mmk.protocol.write_ctrl(&wide, ORIGIN, REGISTER, sizeof(wide), NocId::NOC0, RegisterAccessWidth::BITS64);
    mmk.protocol.read_ctrl(&wide_back, ORIGIN, REGISTER, sizeof(wide), NocId::NOC0, RegisterAccessWidth::BITS64);
    EXPECT_EQ(wide_back, wide);
    wide_back = 0;
    mmk.protocol.write_ctrl(&wide, ORIGIN, REGISTER + 8, sizeof(wide), NocId::NOC0, RegisterAccessWidth::BITS32);
    mmk.protocol.read_ctrl(&wide_back, ORIGIN, REGISTER + 8, sizeof(wide), NocId::NOC0, RegisterAccessWidth::BITS32);
    EXPECT_EQ(wide_back, wide);
    EXPECT_EQ(
        dram_chiplet0.transfers,
        (std::vector<BusTransfer>{
            {true, REGISTER, 8}, {false, REGISTER, 8}, {true, REGISTER + 8, 8}, {false, REGISTER + 8, 8}}));
    // The data path sees the same bytes.
    wide_back = 0;
    mmk.protocol.read_data(&wide_back, ORIGIN, REGISTER, sizeof(wide_back), NocId::NOC0);
    EXPECT_EQ(wide_back, wide);
    dram_chiplet0.transfers.clear();

    // Several registers in one transfer, and two 32-bit registers at an address that is not 8-byte aligned.
    uint8_t buffer[16] = {};
    for (size_t i = 0; i < sizeof(buffer); ++i) {
        buffer[i] = static_cast<uint8_t>(0xB0 + i);
    }
    uint8_t buffer_back[16] = {};
    mmk.protocol.write_ctrl(buffer, ORIGIN, REGISTER + 0x40, 12, NocId::NOC0, RegisterAccessWidth::BITS32);
    mmk.protocol.write_ctrl(buffer, ORIGIN, REGISTER + 0x60, 16, NocId::NOC0, RegisterAccessWidth::BITS32);
    mmk.protocol.write_ctrl(buffer, ORIGIN, REGISTER + 0x80, 16, NocId::NOC0, RegisterAccessWidth::BITS64);
    mmk.protocol.write_ctrl(buffer, ORIGIN, REGISTER + 0xA4, 8, NocId::NOC0, RegisterAccessWidth::BITS32);
    mmk.protocol.read_ctrl(buffer_back, ORIGIN, REGISTER + 0x60, 16, NocId::NOC0, RegisterAccessWidth::BITS32);
    EXPECT_EQ(std::vector<uint8_t>(buffer_back, buffer_back + 16), std::vector<uint8_t>(buffer, buffer + 16));
    mmk.protocol.read_ctrl(buffer_back, ORIGIN, REGISTER + 0xA4, 8, NocId::NOC0, RegisterAccessWidth::BITS32);
    EXPECT_EQ(std::vector<uint8_t>(buffer_back, buffer_back + 8), std::vector<uint8_t>(buffer, buffer + 8));
    EXPECT_EQ(
        dram_chiplet0.transfers,
        (std::vector<BusTransfer>{
            {true, REGISTER + 0x40, 12},
            {true, REGISTER + 0x60, 16},
            {true, REGISTER + 0x80, 16},
            {true, REGISTER + 0xA4, 8},
            {false, REGISTER + 0x60, 16},
            {false, REGISTER + 0xA4, 8}}));
    dram_chiplet0.transfers.clear();

    // A size that is zero or not a whole number of registers.
    for (const size_t size : {size_t{0}, size_t{1}, size_t{2}, size_t{3}, size_t{6}, size_t{10}}) {
        EXPECT_THROW(
            mmk.protocol.read_ctrl(buffer, ORIGIN, REGISTER, size, NocId::NOC0, RegisterAccessWidth::BITS32),
            UmdRuntimeError)
            << size;
        EXPECT_THROW(
            mmk.protocol.write_ctrl(buffer, ORIGIN, REGISTER, size, NocId::NOC0, RegisterAccessWidth::BITS32),
            UmdRuntimeError)
            << size;
    }
    for (const size_t size : {size_t{0}, size_t{4}, size_t{12}}) {
        EXPECT_THROW(
            mmk.protocol.read_ctrl(buffer, ORIGIN, REGISTER, size, NocId::NOC0, RegisterAccessWidth::BITS64),
            UmdRuntimeError)
            << size;
        EXPECT_THROW(
            mmk.protocol.write_ctrl(buffer, ORIGIN, REGISTER, size, NocId::NOC0, RegisterAccessWidth::BITS64),
            UmdRuntimeError)
            << size;
    }
    // An address that is not aligned to the register width.
    for (const uint64_t offset : {uint64_t{1}, uint64_t{2}, uint64_t{3}}) {
        EXPECT_THROW(
            mmk.protocol.read_ctrl(buffer, ORIGIN, REGISTER + offset, 4, NocId::NOC0, RegisterAccessWidth::BITS32),
            UmdRuntimeError)
            << offset;
        EXPECT_THROW(
            mmk.protocol.write_ctrl(buffer, ORIGIN, REGISTER + offset, 4, NocId::NOC0, RegisterAccessWidth::BITS32),
            UmdRuntimeError)
            << offset;
    }
    EXPECT_THROW(
        mmk.protocol.read_ctrl(buffer, ORIGIN, REGISTER + 4, 8, NocId::NOC0, RegisterAccessWidth::BITS64),
        UmdRuntimeError);
    EXPECT_THROW(
        mmk.protocol.write_ctrl(buffer, ORIGIN, REGISTER + 4, 8, NocId::NOC0, RegisterAccessWidth::BITS64),
        UmdRuntimeError);
    EXPECT_TRUE(dram_chiplet0.transfers.empty());
}

TEST(ChipletBusProtocol, SubWordWriteIsAReadModifyWriteOfItsLastWord) {
    BusProtocol mmk("mmk");
    MemoryBusTransport& dram_chiplet1 = *mmk.buses[1];

    const uint64_t before = 0x8877'6655'4433'2211;
    mmk.protocol.write_data(&before, ORIGIN, DRAM_CHIPLET1_SRAM_FLAT, sizeof(before), NocId::NOC0);
    dram_chiplet1.transfers.clear();

    // Six bytes: the first word whole, then two bytes of the second, whose other two stay.
    const uint8_t written[6] = {0xA0, 0xA1, 0xA2, 0xA3, 0xA4, 0xA5};
    mmk.protocol.write_data(written, ORIGIN, DRAM_CHIPLET1_SRAM_FLAT, sizeof(written), NocId::NOC0);
    EXPECT_EQ(
        dram_chiplet1.transfers,
        (std::vector<BusTransfer>{
            {true, DRAM_CHIPLET_SRAM_LOCAL, 4},
            {false, DRAM_CHIPLET_SRAM_LOCAL + 4, 4},
            {true, DRAM_CHIPLET_SRAM_LOCAL + 4, 4}}));
    EXPECT_EQ(dram_chiplet1.dword(DRAM_CHIPLET_SRAM_LOCAL), 0x8877'A5A4'A3A2'A1A0);
    dram_chiplet1.transfers.clear();

    // A read of six bytes reads the second word whole and hands back two bytes of it.
    uint8_t read_back[8] = {0, 0, 0, 0, 0, 0, 0xEE, 0xEE};
    mmk.protocol.read_data(read_back, ORIGIN, DRAM_CHIPLET1_SRAM_FLAT, 6, NocId::NOC0);
    EXPECT_EQ(
        dram_chiplet1.transfers,
        (std::vector<BusTransfer>{{false, DRAM_CHIPLET_SRAM_LOCAL, 4}, {false, DRAM_CHIPLET_SRAM_LOCAL + 4, 4}}));
    const std::vector<uint8_t> expected = {0xA0, 0xA1, 0xA2, 0xA3, 0xA4, 0xA5, 0xEE, 0xEE};
    EXPECT_EQ(std::vector<uint8_t>(read_back, read_back + 8), expected);
    dram_chiplet1.transfers.clear();

    // Fewer bytes than a word: no whole-word transfer at all.
    const uint8_t one = 0x5C;
    mmk.protocol.write_data(&one, ORIGIN, DRAM_CHIPLET1_SRAM_FLAT, 1, NocId::NOC0);
    EXPECT_EQ(
        dram_chiplet1.transfers,
        (std::vector<BusTransfer>{{false, DRAM_CHIPLET_SRAM_LOCAL, 4}, {true, DRAM_CHIPLET_SRAM_LOCAL, 4}}));
    EXPECT_EQ(dram_chiplet1.word(DRAM_CHIPLET_SRAM_LOCAL), 0xA3A2'A15C);
    dram_chiplet1.transfers.clear();

    // A data address is 4-byte aligned.
    uint32_t value = 0;
    for (const uint64_t offset : {uint64_t{1}, uint64_t{2}, uint64_t{3}}) {
        EXPECT_THROW(
            mmk.protocol.read_data(&value, ORIGIN, DRAM_CHIPLET1_SRAM_FLAT + offset, sizeof(value), NocId::NOC0),
            UmdRuntimeError)
            << offset;
        EXPECT_THROW(
            mmk.protocol.write_data(&value, ORIGIN, DRAM_CHIPLET1_SRAM_FLAT + offset, sizeof(value), NocId::NOC0),
            UmdRuntimeError)
            << offset;
    }
    EXPECT_TRUE(dram_chiplet1.transfers.empty());
}

TEST(ChipletBusProtocol, WriteToCoreRangeReturnsFalse) {
    BusProtocol mmk("mmk");
    const uint32_t value = 0;
    EXPECT_FALSE(mmk.protocol.write_to_core_range(
        &value, tt_xy_pair{0, 0}, tt_xy_pair{1, 0}, DRAM_CHIPLET0_SRAM_FLAT, sizeof(value), NocId::NOC0));
    EXPECT_TRUE(mmk.untouched());
    EXPECT_EQ(mmk.protocol.get_mmio_id(), 0);
}

TEST(EmuAxiReply, ChipletIdsAreRecognized) {
    for (const char* reply : {"k0", "m0", "m1", "q0", "K0", "M12", " k0", "m1 ", " \tq0\r\n"}) {
        EXPECT_TRUE(emu_axi_is_chiplet_id(reply)) << "'" << reply << "'";
    }
}

TEST(EmuAxiReply, RepliesThatAreNotAChipletIdAreRefused) {
    for (const char* reply :
         {"",
          " ",
          "GET_CHIPLET called in single-chiplet model.",
          " GET_CHIPLET called in single-chiplet model.",
          "ERR, Unknown command 'GET_CHIPLET'",
          "k",
          "0",
          "m",
          "mm",
          "x0",
          "m0x",
          "m123",
          "m 0",
          "k0,m0",
          "0m"}) {
        EXPECT_FALSE(emu_axi_is_chiplet_id(reply)) << "'" << reply << "'";
    }
}

TEST(EmuAxiReply, ServerRepliesAreToldFromFailedConnections) {
    EXPECT_TRUE(emu_axi_is_reply_error("Error response from server: ERR, Unknown command 'GET_CHIPLET'"));
    EXPECT_TRUE(emu_axi_is_reply_error("Invalid response format: garbage"));
    for (const char* error :
         {"",
          "Socket not connected",
          "Failed to send message: Broken pipe",
          "Partial send, expected 12 bytes, sent 4 bytes",
          "Failed to receive response: Connection reset by peer",
          "Got empty response from server",
          "the server said: Error response from server: ERR"}) {
        EXPECT_FALSE(emu_axi_is_reply_error(error)) << "'" << error << "'";
    }
}

// What a bus transport factory was called with, and the memory buses it built.
struct RecordingFactory {
    BusTransportFactory factory() {
        return [this](
                   IODeviceType transport,
                   const EndpointDiscoveryOptions& options,
                   const att::PackageMaps& package,
                   const std::vector<uint32_t>& chain_positions) {
            ++calls;
            this->transport = transport;
            this->options = options;
            this->package = &package;
            this->chain_positions = chain_positions;
            return make_memory_buses(package.buses.size() - missing_buses, buses);
        };
    }

    int calls = 0;
    // Builds this many buses fewer than the package has.
    size_t missing_buses = 0;
    IODeviceType transport = IODeviceType::UNDEFINED;
    EndpointDiscoveryOptions options;
    const att::PackageMaps* package = nullptr;
    std::vector<uint32_t> chain_positions;
    std::vector<MemoryBusTransport*> buses;
};

EndpointDiscoveryOptions emu_endpoint() {
    EndpointDiscoveryOptions options;
    options.host = "emu-host";
    options.port = 5555;
    return options;
}

EndpointDiscoveryOptions jtag_endpoint(std::vector<uint32_t> chain_positions = {}) {
    EndpointDiscoveryOptions options;
    options.host = "openocd-host";
    options.port = 6666;
    options.chain_positions = std::move(chain_positions);
    return options;
}

std::shared_ptr<SocArchDescriptor> package_descriptor(const std::string& file) {
    return std::make_shared<SocArchDescriptor>(test_utils::get_soc_desc_path(file));
}

// The message of the error building an endpoint model raises, or an empty string when it raises none.
std::string model_error(
    IODeviceType transport,
    const EndpointDiscoveryOptions& options,
    const std::shared_ptr<SocArchDescriptor>& descriptor,
    RecordingFactory& recorder) {
    try {
        GrendelTTDeviceModel model(transport, options, descriptor, recorder.factory());
    } catch (const UmdRuntimeError& error) {
        return error.what();
    }
    return "";
}

TEST(ChipletBusProtocol, BuildsOneBusTransportPerBusOnce) {
    for (const auto& [file, bus_count] : std::vector<std::pair<std::string, size_t>>{
             {"mimir_1x1.yaml", 1}, {"mimir_2x_package.yaml", 2}, {"mmk.yaml", 3}}) {
        RecordingFactory recorder;
        GrendelTTDeviceModel model(IODeviceType::AXI, emu_endpoint(), package_descriptor(file), recorder.factory());
        EXPECT_EQ(recorder.calls, 1) << file;
        EXPECT_EQ(recorder.buses.size(), bus_count) << file;

        // Accesses reuse the buses the model was built with.
        DeviceProtocol* protocol = model.get_device_protocol();
        uint32_t value = 0xC0FFEE00;
        for (int i = 0; i < 3; ++i) {
            protocol->write_data(&value, ORIGIN, DRAM_CHIPLET0_SRAM_FLAT, sizeof(value), NocId::NOC0);
            protocol->read_data(&value, ORIGIN, DRAM_CHIPLET0_SRAM_FLAT, sizeof(value), NocId::NOC0);
        }
        EXPECT_EQ(recorder.calls, 1) << file;
        EXPECT_EQ(recorder.buses[0]->transfers.size(), 6u) << file;
    }
}

TEST(GrendelEndpointModel, AxiFactoryReceivesThePackageAndNoChainPositions) {
    for (const auto& [file, package_name] : std::vector<std::pair<std::string, std::string>>{
             {"mimir_1x1.yaml", "mimir_1x1"}, {"mimir_2x_package.yaml", "mimir_2x"}, {"mmk.yaml", "mmk"}}) {
        RecordingFactory recorder;
        EndpointDiscoveryOptions options = emu_endpoint();
        options.skip_init = false;
        GrendelTTDeviceModel model(IODeviceType::AXI, options, package_descriptor(file), recorder.factory());

        EXPECT_EQ(recorder.calls, 1) << file;
        EXPECT_EQ(recorder.transport, IODeviceType::AXI) << file;
        EXPECT_EQ(recorder.package, &att::find_package_maps(package_name)) << file;
        EXPECT_TRUE(recorder.chain_positions.empty()) << file;
        EXPECT_EQ(recorder.options.host, "emu-host") << file;
        EXPECT_EQ(recorder.options.port, 5555) << file;
        EXPECT_FALSE(recorder.options.skip_init) << file;
    }
}

TEST(GrendelEndpointModel, AxiModelWiresTheChipletComponents) {
    RecordingFactory recorder;
    const std::shared_ptr<SocArchDescriptor> descriptor = package_descriptor("mmk.yaml");
    GrendelTTDeviceModel model(IODeviceType::AXI, emu_endpoint(), descriptor, recorder.factory());

    EXPECT_NE(dynamic_cast<ChipletBusProtocol*>(model.get_device_protocol()), nullptr);
    EXPECT_NE(model.get_risc_reset(), nullptr);
    EXPECT_NE(model.get_device_firmware(), nullptr);
    EXPECT_NE(model.get_architecture_impl(), nullptr);
    EXPECT_EQ(model.get_soc_arch_descriptor(), descriptor.get());
    EXPECT_EQ(model.get_shared_soc_arch_descriptor(), descriptor);
    EXPECT_EQ(model.get_system_memory_allocator(), nullptr);
    EXPECT_EQ(model.get_pcie_interface(), nullptr);
    EXPECT_EQ(model.get_jtag_interface(), nullptr);

    // The chiplet-local table: DRAM chiplet 1's config aperture is 128 MiB above DRAM chiplet 0's at flat 0.
    const att::EndpointResolver* resolver = model.get_endpoint_resolver();
    ASSERT_NE(resolver, nullptr);
    EXPECT_EQ(resolver->resolve({0, 1}, CoreType::ARC, 0, 4), 0x0);
    EXPECT_EQ(resolver->resolve({1, 1}, CoreType::ARC, 0, 4), 0x800'0000);
}

TEST(GrendelEndpointModel, AxiModelServesNoIoWindow) {
    RecordingFactory recorder;
    auto model = std::make_unique<GrendelTTDeviceModel>(
        IODeviceType::AXI, emu_endpoint(), package_descriptor("mmk.yaml"), recorder.factory());

    TargetIoWindowConfig target;
    target.core_start = tt_xy_pair{0, 0};
    target.addr = DRAM_CHIPLET0_SRAM_FLAT;
    EXPECT_EQ(model->create_io_window(target, HostIoWindowConfig{}, IoOrdering::STRICT), nullptr);

    TTDevice device(std::move(model));
    EXPECT_THROW(device.create_io_window(target, HostIoWindowConfig{}, IoOrdering::STRICT), UmdRuntimeError);
    EXPECT_TRUE(recorder.buses[0]->transfers.empty());
}

TEST(GrendelEndpointModel, AxiDeviceReachesEveryChipletThroughItsBus) {
    RecordingFactory recorder;
    TTDevice device(std::make_unique<GrendelTTDeviceModel>(
        IODeviceType::AXI, emu_endpoint(), package_descriptor("mmk.yaml"), recorder.factory()));
    device.init_device();
    MemoryBusTransport& dram_chiplet0 = *recorder.buses[0];
    MemoryBusTransport& dram_chiplet1 = *recorder.buses[1];
    MemoryBusTransport& ethernet_chiplet = *recorder.buses[2];

    // SRAM of DRAM chiplet 1 CCE 0, through its DRAM core.
    const uint32_t sram_value = 0xA1B2C3D4;
    device.write_data(&sram_value, CoreCoord(2, 0, CoreType::DRAM, CoordSystem::NOC0), 0x20'0000'0800, 4);
    EXPECT_EQ(dram_chiplet1.word(0x4000'0800), sram_value);

    // A reset vector of HSIO tile 2 CCE 1: one 8-byte register write in its control view.
    const uint64_t vector = 0x40'0000;
    device.write_ctrl(
        &vector,
        CoreCoord(5, 2, CoreType::ETH, CoordSystem::NOC0),
        0x21'0000'0008,
        sizeof(vector),
        NocId::NOC0,
        RegisterAccessWidth::BITS64);
    EXPECT_EQ(ethernet_chiplet.dword(0x2900'0008), vector);
    EXPECT_EQ(ethernet_chiplet.transfers, (std::vector<BusTransfer>{{true, 0x2900'0008, 8}}));

    // The same register at its flat address, which a LITERAL coordinate leaves as it is.
    uint64_t vector_back = 0;
    device.read_data(&vector_back, CoreCoord(0, 0), 0x2900'0008, sizeof(vector_back));
    EXPECT_EQ(vector_back, vector);

    // Reset goes to the package's CCE reset: PF_CTRL_RESET of the CCE, on its chiplet's bus.
    const uint64_t released = 0x1FF;
    ethernet_chiplet.write(0x2020'0000, &released, sizeof(released));
    device.assert_risc_reset(CoreCoord(4, 0, CoreType::ETH, CoordSystem::NOC0), RiscType::ALL_NEO_DMS);
    EXPECT_EQ(ethernet_chiplet.dword(0x2020'0000), 0x001u);

    const uint64_t held = 0x000;
    dram_chiplet0.write(0x0320'0000, &held, sizeof(held));
    dram_chiplet0.transfers.clear();
    device.deassert_risc_reset(CoreCoord(1, 0, CoreType::DRAM, CoordSystem::NOC0), RiscType::NEO_DM_UNCORE, false);
    EXPECT_EQ(dram_chiplet0.dword(0x0320'0000), 0x001u);
    // One read-modify-write of PF_CTRL_RESET and no other access.
    EXPECT_EQ(dram_chiplet0.transfers, (std::vector<BusTransfer>{{false, 0x0320'0000, 8}, {true, 0x0320'0000, 8}}));

    // A core that is not a CCE has no reset in these packages.
    EXPECT_THROW(
        device.assert_risc_reset(CoreCoord(0, 1, CoreType::ARC, CoordSystem::NOC0), RiscType::ALL), UmdRuntimeError);
}

// The mmk descriptor with one more SMC handle, (2, 1), which is bound to no DRAM chiplet and keeps the SMC
// grid full. Null when the shipped descriptor no longer has the SMC list this edits.
std::shared_ptr<SocArchDescriptor> mmk_descriptor_with_an_extra_smc() {
    std::ifstream in(test_utils::get_soc_desc_path("mmk.yaml"));
    std::stringstream yaml;
    yaml << in.rdbuf();
    std::string text = yaml.str();
    const std::string smc_list = "[0-1,\n   1-1]";
    const size_t position = text.find(smc_list);
    if (position == std::string::npos) {
        return nullptr;
    }
    text.replace(position, smc_list.size(), "[0-1, 1-1, 2-1]");
    const std::filesystem::path path = std::filesystem::temp_directory_path() /
                                       ("grendel_endpoint_model_extra_smc_" + std::to_string(::getpid()) + ".yaml");
    std::ofstream(path) << text;
    auto descriptor = std::make_shared<SocArchDescriptor>(path.string());
    std::filesystem::remove(path);
    return descriptor;
}

TEST(GrendelEndpointModel, AxiModelAcceptsAnExtraSmcHandleBoundToNoDramChiplet) {
    const auto descriptor = mmk_descriptor_with_an_extra_smc();
    ASSERT_NE(descriptor, nullptr);

    RecordingFactory recorder;
    TTDevice device(
        std::make_unique<GrendelTTDeviceModel>(IODeviceType::AXI, emu_endpoint(), descriptor, recorder.factory()));
    device.init_device();
    EXPECT_EQ(recorder.calls, 1);
    EXPECT_EQ(device.get_soc_descriptor().get_cores(CoreType::SMC).size(), 3u);

    // The DRAM chiplet SMCs are addressable; the extra handle has no row in the table.
    uint32_t value = 0;
    EXPECT_NO_THROW(device.read_data(&value, CoreCoord(1, 1, CoreType::ARC, CoordSystem::NOC0), 0x6'0000, 4));
    EXPECT_EQ(recorder.buses[1]->transfers, (std::vector<BusTransfer>{{false, 0x6'0000, 4}}));
    EXPECT_THROW(
        device.read_data(&value, CoreCoord(2, 1, CoreType::ARC, CoordSystem::NOC0), 0x6'0000, 4), UmdRuntimeError);
}

TEST(GrendelEndpointModel, RefusedDescriptorOrOptionsNeverReachTheFactory) {
    const std::shared_ptr<SocArchDescriptor> mmk = package_descriptor("mmk.yaml");
    RecordingFactory recorder;

    // No descriptor: there is no bus to probe an architecture from.
    EXPECT_NE(model_error(IODeviceType::AXI, emu_endpoint(), nullptr, recorder), "");
    // Not an endpoint transport.
    EXPECT_NE(model_error(IODeviceType::PCIe, emu_endpoint(), mmk, recorder), "");
    EXPECT_NE(model_error(IODeviceType::UNDEFINED, emu_endpoint(), mmk, recorder), "");
    // Another architecture.
    EXPECT_NE(
        model_error(
            IODeviceType::AXI, emu_endpoint(), std::make_shared<SocArchDescriptor>(tt::ARCH::BLACKHOLE), recorder),
        "");
    // Plain Quasar on an endpoint.
    expect_message_contains(
        model_error(IODeviceType::AXI, emu_endpoint(), package_descriptor("quasar_simulation_1x1.yaml"), recorder),
        "not supported yet");

    EndpointDiscoveryOptions options = emu_endpoint();
    options.host.clear();
    expect_message_contains(model_error(IODeviceType::AXI, options, mmk, recorder), "host: ");
    options = emu_endpoint();
    options.port = 0;
    expect_message_contains(model_error(IODeviceType::AXI, options, mmk, recorder), "port: ");
    options = emu_endpoint();
    options.chain_positions = {1, 2, 0};
    expect_message_contains(model_error(IODeviceType::AXI, options, mmk, recorder), "chain_positions: ");

    EXPECT_EQ(recorder.calls, 0);
}

TEST(GrendelEndpointModel, FactoryThatBuildsTooFewBusesIsRefused) {
    RecordingFactory recorder;
    recorder.missing_buses = 1;
    expect_message_contains(
        model_error(IODeviceType::AXI, emu_endpoint(), package_descriptor("mmk.yaml"), recorder), "3 chiplet buses");
    EXPECT_EQ(recorder.calls, 1);
    EXPECT_THROW(
        GrendelTTDeviceModel(IODeviceType::AXI, emu_endpoint(), package_descriptor("mmk.yaml"), BusTransportFactory{}),
        UmdRuntimeError);
}

TEST(GrendelEndpointModel, JtagFactoryReceivesThePackageAndTheResolvedChainPositions) {
    struct Case {
        std::string file;
        std::string package_name;
        std::vector<uint32_t> configured;
        std::vector<uint32_t> resolved;
    };

    for (const Case& c : std::vector<Case>{
             {"mimir_1x1.yaml", "mimir_1x1", {}, {0}},
             {"mimir_2x_package.yaml", "mimir_2x", {1, 2}, {1, 2}},
             {"mmk.yaml", "mmk", {1, 2, 0}, {1, 2, 0}}}) {
        RecordingFactory recorder;
        EndpointDiscoveryOptions options = jtag_endpoint(c.configured);
        options.jtag2axi_version = Jtag2AxiVersion::V1;
        GrendelTTDeviceModel model(IODeviceType::JTAG, options, package_descriptor(c.file), recorder.factory());

        EXPECT_EQ(recorder.calls, 1) << c.file;
        EXPECT_EQ(recorder.transport, IODeviceType::JTAG) << c.file;
        EXPECT_EQ(recorder.package, &att::find_package_maps(c.package_name)) << c.file;
        EXPECT_EQ(recorder.chain_positions, c.resolved) << c.file;
        EXPECT_EQ(recorder.options.host, "openocd-host") << c.file;
        EXPECT_EQ(recorder.options.port, 6666) << c.file;
        EXPECT_EQ(recorder.options.jtag2axi_version, Jtag2AxiVersion::V1) << c.file;
        EXPECT_EQ(recorder.options.chain_positions, c.configured) << c.file;
    }
}

TEST(GrendelEndpointModel, JtagModelWiresTheChipletComponents) {
    RecordingFactory recorder;
    const std::shared_ptr<SocArchDescriptor> descriptor = package_descriptor("mmk.yaml");
    GrendelTTDeviceModel model(IODeviceType::JTAG, jtag_endpoint({1, 2, 0}), descriptor, recorder.factory());

    EXPECT_NE(dynamic_cast<ChipletBusProtocol*>(model.get_device_protocol()), nullptr);
    EXPECT_NE(model.get_risc_reset(), nullptr);
    EXPECT_NE(model.get_device_firmware(), nullptr);
    EXPECT_NE(model.get_architecture_impl(), nullptr);
    EXPECT_EQ(model.get_soc_arch_descriptor(), descriptor.get());
    EXPECT_EQ(model.get_shared_soc_arch_descriptor(), descriptor);
    EXPECT_EQ(model.get_system_memory_allocator(), nullptr);
    EXPECT_EQ(model.get_pcie_interface(), nullptr);
    // JtagInterface is the 32-bit MMIO window of the ARC paths, which a chiplet package does not have.
    EXPECT_EQ(model.get_jtag_interface(), nullptr);

    // The chiplet-local table, as for an AXI endpoint.
    const att::EndpointResolver* resolver = model.get_endpoint_resolver();
    ASSERT_NE(resolver, nullptr);
    EXPECT_EQ(resolver->resolve({0, 1}, CoreType::ARC, 0, 4), 0x0);
    EXPECT_EQ(resolver->resolve({1, 1}, CoreType::ARC, 0, 4), 0x800'0000);
}

TEST(GrendelEndpointModel, JtagModelServesNoIoWindow) {
    RecordingFactory recorder;
    auto model = std::make_unique<GrendelTTDeviceModel>(
        IODeviceType::JTAG, jtag_endpoint({1, 2, 0}), package_descriptor("mmk.yaml"), recorder.factory());

    TargetIoWindowConfig target;
    target.core_start = tt_xy_pair{0, 0};
    target.addr = DRAM_CHIPLET0_SRAM_FLAT;
    EXPECT_EQ(model->create_io_window(target, HostIoWindowConfig{}, IoOrdering::STRICT), nullptr);

    TTDevice device(std::move(model));
    EXPECT_THROW(device.create_io_window(target, HostIoWindowConfig{}, IoOrdering::STRICT), UmdRuntimeError);
    EXPECT_TRUE(recorder.buses[0]->transfers.empty());
}

TEST(GrendelEndpointModel, JtagModelAcceptsAnExtraSmcHandleBoundToNoDramChiplet) {
    const auto descriptor = mmk_descriptor_with_an_extra_smc();
    ASSERT_NE(descriptor, nullptr);

    RecordingFactory recorder;
    TTDevice device(std::make_unique<GrendelTTDeviceModel>(
        IODeviceType::JTAG, jtag_endpoint({1, 2, 0}), descriptor, recorder.factory()));
    device.init_device();
    EXPECT_EQ(recorder.calls, 1);
    EXPECT_EQ(recorder.chain_positions, (std::vector<uint32_t>{1, 2, 0}));
    EXPECT_EQ(device.get_soc_descriptor().get_cores(CoreType::SMC).size(), 3u);

    uint32_t value = 0;
    EXPECT_NO_THROW(device.read_data(&value, CoreCoord(1, 1, CoreType::ARC, CoordSystem::NOC0), 0x6'0000, 4));
    EXPECT_EQ(recorder.buses[1]->transfers, (std::vector<BusTransfer>{{false, 0x6'0000, 4}}));
    EXPECT_THROW(
        device.read_data(&value, CoreCoord(2, 1, CoreType::ARC, CoordSystem::NOC0), 0x6'0000, 4), UmdRuntimeError);
}

// The factory builds bus i on chain position i of the list it receives, so the positions it is
// handed, in bus order, are where each chiplet is opened.
TEST(GrendelJtagEndpointModel, ChainPositionsOpenEachChipletBusInBusOrder) {
    // A chained session scans k0, m0, m1; the bus order is m0, m1, k0.
    RecordingFactory recorder;
    TTDevice device(std::make_unique<GrendelTTDeviceModel>(
        IODeviceType::JTAG, jtag_endpoint({1, 2, 0}), package_descriptor("mmk.yaml"), recorder.factory()));
    device.init_device();
    EXPECT_EQ(recorder.calls, 1);
    EXPECT_EQ(recorder.transport, IODeviceType::JTAG);
    EXPECT_EQ(recorder.package, &att::find_package_maps("mmk"));
    EXPECT_EQ(recorder.chain_positions, (std::vector<uint32_t>{1, 2, 0}));
    ASSERT_EQ(recorder.buses.size(), 3u);

    // Each chiplet's cores reach the bus built for that chiplet, and no other.
    const uint32_t value = 0xC0FFEE00;
    const std::vector<std::pair<CoreCoord, size_t>> core_and_bus = {
        {CoreCoord(0, 0, CoreType::DRAM, CoordSystem::NOC0), 0},
        {CoreCoord(2, 0, CoreType::DRAM, CoordSystem::NOC0), 1},
        {CoreCoord(4, 0, CoreType::ETH, CoordSystem::NOC0), 2},
    };
    for (const auto& [core, bus] : core_and_bus) {
        for (MemoryBusTransport* memory_bus : recorder.buses) {
            memory_bus->transfers.clear();
        }
        device.write_data(&value, core, 0x100, sizeof(value));
        for (size_t i = 0; i < recorder.buses.size(); ++i) {
            EXPECT_EQ(recorder.buses[i]->transfers.size(), i == bus ? 1u : 0u) << core.str() << " bus " << i;
        }
    }

    RecordingFactory two_dram_chiplets;
    GrendelTTDeviceModel model(
        IODeviceType::JTAG,
        jtag_endpoint({1, 2}),
        package_descriptor("mimir_2x_package.yaml"),
        two_dram_chiplets.factory());
    EXPECT_EQ(two_dram_chiplets.calls, 1);
    EXPECT_EQ(two_dram_chiplets.package, &att::find_package_maps("mimir_2x"));
    EXPECT_EQ(two_dram_chiplets.chain_positions, (std::vector<uint32_t>{1, 2}));
}

TEST(GrendelJtagEndpointModel, OneBusPackageTakesTheListedPositionOrZeroWhenEmpty) {
    // No list on a one-bus package is position 0.
    RecordingFactory unset;
    GrendelTTDeviceModel first(
        IODeviceType::JTAG, jtag_endpoint(), package_descriptor("mimir_1x1.yaml"), unset.factory());
    EXPECT_EQ(unset.calls, 1);
    EXPECT_EQ(unset.chain_positions, std::vector<uint32_t>{0});
    EXPECT_TRUE(unset.options.chain_positions.empty());

    // A position the caller names is used as it is.
    RecordingFactory named;
    GrendelTTDeviceModel second(
        IODeviceType::JTAG, jtag_endpoint({3}), package_descriptor("mimir_1x1.yaml"), named.factory());
    EXPECT_EQ(named.calls, 1);
    EXPECT_EQ(named.chain_positions, std::vector<uint32_t>{3});
}

TEST(GrendelJtagEndpointModel, WrongLengthOrRepeatedChainPositionsAreRefused) {
    RecordingFactory recorder;
    const std::shared_ptr<SocArchDescriptor> two_dram_chiplets = package_descriptor("mimir_2x_package.yaml");
    const std::shared_ptr<SocArchDescriptor> mmk = package_descriptor("mmk.yaml");

    // An empty list stands for position 0 only on a one-bus package.
    std::string message = model_error(IODeviceType::JTAG, jtag_endpoint(), two_dram_chiplets, recorder);
    expect_message_contains(message, "chain_positions: ");
    expect_message_contains(message, "m0, m1");
    expect_message_contains(model_error(IODeviceType::JTAG, jtag_endpoint(), mmk, recorder), "chain_positions: ");

    // A short list is not padded.
    expect_message_contains(
        model_error(IODeviceType::JTAG, jtag_endpoint({1}), two_dram_chiplets, recorder), "chain_positions: ");
    message = model_error(IODeviceType::JTAG, jtag_endpoint({1, 2}), mmk, recorder);
    expect_message_contains(message, "chain_positions: ");
    expect_message_contains(message, "m0, m1, k0");

    // Nor is a long one truncated, or a repeated position accepted.
    expect_message_contains(
        model_error(IODeviceType::JTAG, jtag_endpoint({1, 2, 0}), two_dram_chiplets, recorder), "chain_positions: ");
    expect_message_contains(
        model_error(IODeviceType::JTAG, jtag_endpoint({1, 1}), two_dram_chiplets, recorder), "chain_positions: ");

    EXPECT_EQ(recorder.calls, 0);
}

#ifndef TT_UMD_BUILD_GRENDEL_JTAG
// The option's absence is reported before anything about the request is examined, so a request that
// is wrong in other ways gets the same answer.
TEST(GrendelEndpointModel, CreateTTDeviceWithoutTheBuildOptionNamesTheOption) {
    for (const IODeviceType transport : {IODeviceType::AXI, IODeviceType::JTAG, IODeviceType::PCIe}) {
        for (const std::shared_ptr<SocArchDescriptor>& descriptor :
             {package_descriptor("mmk.yaml"),
              package_descriptor("quasar_simulation_1x1.yaml"),
              std::shared_ptr<SocArchDescriptor>()}) {
            for (const EndpointDiscoveryOptions& options : {emu_endpoint(), EndpointDiscoveryOptions{}}) {
                std::string message;
                try {
                    create_tt_device(transport, options, descriptor);
                } catch (const UmdRuntimeError& error) {
                    message = error.what();
                }
                expect_message_contains(message, "TT_UMD_BUILD_GRENDEL_JTAG");
                expect_message_contains(message, DeviceTypeToString.at(transport));
            }
        }
    }
}
#endif

}  // namespace chiplet_bus_protocol_test
