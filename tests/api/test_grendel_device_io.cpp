// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

// Device I/O against a real Grendel device, over the kernel driver's scalar accesses.
//
// These need a Grendel device bound to the driver and skip when there is none, so they run on the
// emulator and on silicon and are inert everywhere else.
//
// SAFETY. On the emulator every access is real seconds over the transactor and a touch of an
// unmodelled or special-semantics region can hang the machine for everyone on it. The addresses
// below are only the ones tt-kmd's tools/keraunos_read32.c has confirmed respond cleanly, and the
// writes go only where that tool permits writes:
//
//   - SMC cold scratch registers 1, 2 and 5-7 are writable; each is restored afterwards.
//   - SMC cold scratch registers 3 and 4 are READ ONLY here. The SMC firmware publishes its
//     message-queue pointer in 3 and its telemetry table pointer in 4, once at init, so a host that
//     reads either while a test pattern is there follows a wrong pointer, and a restore that never
//     runs leaves it wrong until the next boot.
//   - The SMC cpu_ctrl scratch bank is READ ONLY here. chippy's ker_load_fw test polls it and
//     exits its run loop on the sentinels 0xACAFACA1 / 0xDEADBEEF, and when that process exits the
//     AXI/PCIe proxy goes with it. Writing cpu_ctrl SCRATCH_1 has already wedged the emulator once.
//   - SEP SRAM (0x1201800000) and the SMC mailbox (0x1202018000) are never touched: the first
//     wedged the emulator, the second answers all-ones.
//
// Anything added here needs the same provenance. An address that merely looks safe is not.

#include <gtest/gtest.h>

#include <cstdint>
#include <memory>
#include <set>
#include <sstream>
#include <stdexcept>
#include <vector>

#include "tt-umd/arch/configs/keraunos_address_map.hpp"
#include "tt-umd/io_window/io_window.hpp"
#include "tt-umd/pcie/pci_device.hpp"
#include "tt-umd/tt_device/tt_device.hpp"
#include "tt-umd/tt_device/tt_device_factory.hpp"
#include "tt-umd/types/arch.hpp"
#include "tt-umd/types/cluster_types.hpp"
#include "tt-umd/types/core_coordinates.hpp"
#include "tt-umd/types/noc_id.hpp"
#include "tt-umd/types/xy_pair.hpp"

using namespace tt::umd;

namespace {

// The SMC block seen two ways. The kernel reaches it as a system physical address
// (keraunos::SMC_SPA_BASE) through the default aperture, and as a chiplet-local address through the
// system NOC; the remapper puts the same block at both, so an access through either must land on the
// same register.
constexpr uint64_t SMC_LOCAL_BASE = 0x08000000ULL;

// Every address these tests may touch, and in which direction.
//
// find_region() says only that an address falls in a region the package maps, which is just as
// true of the SEP SRAM and the SMC mailbox named above -- the two that wedged the emulator and
// answered all-ones. A typo that lands on one of those passes a region check, so the addresses
// are named here one at a time and the region check stays on as a second opinion.
//
// They are written out rather than derived from the helpers below, because an allowlist computed
// from the same expression as the access it guards would accept whatever that expression
// produced, typo and all.
const std::set<uint64_t> READABLE_ADDRESSES = {
    0x1202002800,  // SMC cold scratch 0
    0x1202002804,  // SMC cold scratch 1
    0x1202002808,  // SMC cold scratch 2
    0x120200280c,  // SMC cold scratch 3, the firmware's message-queue pointer
    0x1202002810,  // SMC cold scratch 4, the firmware's telemetry table pointer
    0x1202002814,  // SMC cold scratch 5
    0x1202002818,  // SMC cold scratch 6
    0x120200281c,  // SMC cold scratch 7
    0x1202010100,  // SMC cpu_ctrl scratch 0, the firmware init sentinel
};

// The cpu_ctrl bank is absent: chippy's ker_load_fw test polls it and takes the whole emulator
// down with it when it sees a sentinel, and cold scratch 0 is absent because the tool that
// established these addresses starts its write list at 1. Cold scratch 3 and 4 are absent because
// they hold the SMC firmware's message-queue and telemetry table pointers.
const std::set<uint64_t> WRITABLE_ADDRESSES = {
    0x1202002804,  // SMC cold scratch 1
    0x1202002808,  // SMC cold scratch 2
    0x1202002814,  // SMC cold scratch 5
    0x1202002818,  // SMC cold scratch 6
    0x120200281c,  // SMC cold scratch 7
};

// Throws rather than asserting, because a gtest ASSERT here would return from this function and
// leave the caller free to go on and issue the access -- the one thing the check exists to
// prevent. A throw leaves the caller's statement unreached and still fails the test.
void require_allowed(const std::set<uint64_t>& allowed, uint64_t spa, const char* direction) {
    if (allowed.count(spa) != 0 && keraunos::find_region(spa) != nullptr) {
        return;
    }

    std::ostringstream message;
    message << "0x" << std::hex << spa << " is not on the " << direction << " allowlist.";
    throw std::runtime_error(message.str());
}

void require_readable(uint64_t spa) { require_allowed(READABLE_ADDRESSES, spa, "read"); }

void require_writable(uint64_t spa) { require_allowed(WRITABLE_ADDRESSES, spa, "write"); }

/** Every word a multi-word transfer will touch, before any of it is issued. */
void require_range_writable(uint64_t spa, size_t size) {
    for (size_t offset = 0; offset < size; offset += sizeof(uint32_t)) {
        require_writable(spa + offset);
    }
}

// 8 registers 4 bytes apart, of which only those in WRITABLE_REGISTERS may be written.
constexpr uint64_t COLD_SCRATCH_BASE = 0x1202002800ULL;
constexpr uint64_t COLD_SCRATCH_STRIDE = 0x4;
const std::vector<uint32_t> WRITABLE_REGISTERS = {1, 2, 5, 6, 7};

// The longest contiguous run of writable registers, for the accesses that span several words.
const std::vector<uint32_t> SPAN_REGISTERS = {5, 6, 7};
constexpr uint64_t SPAN_BASE = 0x1202002814ULL;
constexpr size_t SPAN_BYTES = 12;

// Read only. Register 0 carries the firmware's "init complete" sentinel.
constexpr uint64_t CPUCTRL_SCRATCH_BASE = 0x1202010100ULL;

constexpr uint64_t cold_scratch(uint32_t index) { return COLD_SCRATCH_BASE + index * COLD_SCRATCH_STRIDE; }

/** The same register named as a chiplet-local address instead of a system physical one. */
constexpr uint64_t as_local_address(uint64_t spa) { return spa - keraunos::SMC_SPA_BASE + SMC_LOCAL_BASE; }

// An address is flat on Grendel and carries its own target, so every access names the origin.
// LITERAL is what keeps TTDevice::resolve_coordinate from translating it through the descriptor:
// there is nothing to translate, and the coordinate is only along for the ride.
constexpr CoreCoord ORIGIN{0, 0, tt::CoreType::UNSPECIFIED, tt::CoordSystem::LITERAL};

class GrendelDeviceIOTest : public ::testing::Test {
protected:
    void SetUp() override {
        for (int device_id : PCIDevice::enumerate_devices()) {
            if (PCIDevice(device_id).get_arch() == tt::ARCH::QUASAR) {
                device_ = create_tt_device(device_id, IODeviceType::PCIe);
                return;
            }
        }
        GTEST_SKIP() << "No Grendel device is bound to the driver.";
    }

    uint32_t read32(uint64_t addr, NocId noc = NocId::NOC0) {
        // A local address has already been rebased out of the system physical range, so it is the
        // system physical form the allowlist and the region table can speak about.
        require_readable(noc == NocId::SYSTEM_NOC ? addr - SMC_LOCAL_BASE + keraunos::SMC_SPA_BASE : addr);

        uint32_t value = 0;
        device_->read_data(&value, ORIGIN, addr, sizeof(value), noc);
        return value;
    }

    void write32(uint64_t addr, uint32_t value, NocId noc = NocId::NOC0) {
        require_writable(noc == NocId::SYSTEM_NOC ? addr - SMC_LOCAL_BASE + keraunos::SMC_SPA_BASE : addr);

        device_->write_data(&value, ORIGIN, addr, sizeof(value), noc);
    }

    /** Reads the given cold scratch registers, one word per call. */
    std::vector<uint32_t> read_registers(const std::vector<uint32_t>& registers) {
        std::vector<uint32_t> values;
        values.reserve(registers.size());
        for (uint32_t index : registers) {
            values.push_back(read32(cold_scratch(index)));
        }
        return values;
    }

    /** Writes values[i] to the i-th of the given cold scratch registers, one word per call. */
    void write_registers(const std::vector<uint32_t>& registers, const std::vector<uint32_t>& values) {
        for (size_t i = 0; i < registers.size(); i++) {
            write32(cold_scratch(registers[i]), values.at(i));
        }
    }

    /** Round-trips a pattern through a scratch register and puts back what was there. */
    void expect_round_trip(uint64_t addr, uint32_t pattern) {
        SCOPED_TRACE(::testing::Message() << "scratch register " << std::hex << addr);

        const uint32_t original = read32(addr);

        write32(addr, pattern);
        EXPECT_EQ(read32(addr), pattern);

        write32(addr, original);
        EXPECT_EQ(read32(addr), original);
    }

    std::unique_ptr<TTDevice> device_;
};

// The cheapest proof that the whole path works: driver open, ioctl, and a register that answers
// with something other than all-ones or zero.
TEST_F(GrendelDeviceIOTest, ReadsTheFirmwareInitSentinel) {
    const uint32_t sentinel = read32(CPUCTRL_SCRATCH_BASE);

    EXPECT_NE(sentinel, 0xffffffffu) << "All-ones is what a refused or unmodelled access returns.";
    EXPECT_NE(sentinel, 0u) << "Zero is what a wrong address or an inactive path returns.";
}

TEST_F(GrendelDeviceIOTest, RoundTripsAScratchRegister) { expect_round_trip(cold_scratch(1), 0xa5a5a5a5); }

// A stride that is wrong by a power of two still round-trips at one register and only shows up at
// the ends of the bank, so both ends are touched rather than one address.
TEST_F(GrendelDeviceIOTest, RoundTripsBothEndsOfTheScratchBank) {
    expect_round_trip(cold_scratch(1), 0x11111111);
    expect_round_trip(cold_scratch(7), 0x77777777);
}

// Writing distinct values everywhere before reading any of them back means a device that ignored
// the address and drove one register returns the last value written at every offset.
TEST_F(GrendelDeviceIOTest, ScratchRegistersAreDistinctStorage) {
    const std::vector<uint32_t> patterns = {0xc0de0001, 0xc0de0002, 0xc0de0005, 0xc0de0006, 0xc0de0007};
    const std::vector<uint32_t> originals = read_registers(WRITABLE_REGISTERS);

    write_registers(WRITABLE_REGISTERS, patterns);
    EXPECT_EQ(read_registers(WRITABLE_REGISTERS), patterns);

    write_registers(WRITABLE_REGISTERS, originals);
}

// The two apertures are the only thing that differs between these reads. Reaching the same
// register through both is what shows the system-NOC path is wired to the driver's local-address
// flag rather than quietly falling back to the default one.
TEST_F(GrendelDeviceIOTest, BothAperturesReachTheSameRegister) {
    const uint64_t addr = cold_scratch(1);
    const uint32_t original = read32(addr);

    write32(addr, 0x5eeded);
    EXPECT_EQ(read32(addr, NocId::NOC0), 0x5eededu);
    EXPECT_EQ(read32(as_local_address(addr), NocId::SYSTEM_NOC), 0x5eededu);

    write32(addr, original);
}

// A write through the local-address aperture must reach the same storage the default one reads,
// or the two are addressing different things and only one of them is right.
TEST_F(GrendelDeviceIOTest, AWriteThroughTheLocalApertureIsSeenByTheDefaultOne) {
    const uint64_t addr = cold_scratch(7);
    const uint32_t original = read32(addr);

    write32(as_local_address(addr), 0x10ca1, NocId::SYSTEM_NOC);
    EXPECT_EQ(read32(addr, NocId::NOC0), 0x10ca1u);

    write32(addr, original);
}

// Grendel addresses carry their own target, so a caller still passing a coordinate is asking for
// something this path cannot do and must be told rather than silently served at the origin.
TEST_F(GrendelDeviceIOTest, RejectsACoordinateOtherThanTheOrigin) {
    constexpr CoreCoord elsewhere{1, 1, tt::CoreType::UNSPECIFIED, tt::CoordSystem::LITERAL};
    uint32_t value = 0;

    EXPECT_THROW(device_->read_data(&value, elsewhere, cold_scratch(1), sizeof(value), NocId::NOC0), std::exception);
}

// Everything above moves one word per call, which leaves the protocol's decomposition of a larger
// transfer unexercised: the loop that walks the address never goes round twice. These two do it in
// one call each, over cold scratch registers 5-7.
//
// Each direction is checked against the other done a word at a time, because that is the path the
// tests above have already established. A stride or offset wrong in the loop then shows up as
// values landing at the wrong words rather than as a transfer that fails.

TEST_F(GrendelDeviceIOTest, ReadsTheScratchBankInOneTransfer) {
    require_range_writable(SPAN_BASE, SPAN_BYTES);
    const std::vector<uint32_t> patterns = {0xb10c0005, 0xb10c0006, 0xb10c0007};
    const std::vector<uint32_t> originals = read_registers(SPAN_REGISTERS);
    write_registers(SPAN_REGISTERS, patterns);

    std::vector<uint32_t> seen(SPAN_REGISTERS.size(), 0);
    device_->read_data(seen.data(), ORIGIN, SPAN_BASE, SPAN_BYTES, NocId::NOC0);
    EXPECT_EQ(seen, patterns);

    write_registers(SPAN_REGISTERS, originals);
}

TEST_F(GrendelDeviceIOTest, WritesTheScratchBankInOneTransfer) {
    require_range_writable(SPAN_BASE, SPAN_BYTES);
    const std::vector<uint32_t> patterns = {0xb70c0005, 0xb70c0006, 0xb70c0007};
    const std::vector<uint32_t> originals = read_registers(SPAN_REGISTERS);

    device_->write_data(patterns.data(), ORIGIN, SPAN_BASE, SPAN_BYTES, NocId::NOC0);
    EXPECT_EQ(read_registers(SPAN_REGISTERS), patterns);

    write_registers(SPAN_REGISTERS, originals);
}

// The window path, which is what a caller wanting a handle rather than a call gets. The Base API
// makes create_io_window a required component of a model, and the path TTDevice takes otherwise
// allocates a hardware mapping this architecture does not expose -- so the model serves the window
// from the same scalar accesses as everything above, and these check it arrives and addresses
// correctly rather than that it is fast.
TEST_F(GrendelDeviceIOTest, ServesAWindowOverTheScratchBank) {
    require_range_writable(SPAN_BASE, SPAN_BYTES);

    TargetIoWindowConfig target{};
    target.core_start = tt_xy_pair(0, 0);
    target.addr = SPAN_BASE;

    HostIoWindowConfig host{};
    host.size = SPAN_BYTES;

    std::unique_ptr<IoWindow> window = device_->create_io_window(target, host);
    ASSERT_NE(window, nullptr) << "The model served no window.";

    // Nothing is allocated behind it, so the size it reports is the span it was asked for. A
    // caller that sized its own loop from this would otherwise walk off the end of the bank.
    EXPECT_EQ(window->get_size(), 12u);

    const uint32_t first = read32(cold_scratch(5));
    const uint32_t last = read32(cold_scratch(7));

    // Both ends, because a window that ignored the offset and drove its base would pass at one.
    window->write32(0, 0xc0ffee05);
    window->write32(8, 0xc0ffee07);

    EXPECT_EQ(window->read32(0), 0xc0ffee05u);
    EXPECT_EQ(window->read32(8), 0xc0ffee07u);

    // The scalar path reads the same registers, so the window is addressing the storage the rest
    // of these tests address rather than something that merely round-trips.
    EXPECT_EQ(read32(cold_scratch(5)), 0xc0ffee05u);
    EXPECT_EQ(read32(cold_scratch(7)), 0xc0ffee07u);

    write32(cold_scratch(5), first);
    write32(cold_scratch(7), last);
}

// A sized window refuses an offset past its end rather than issuing the access, which is the only
// thing bounding it: there is no mapping whose extent would catch the overrun.
TEST_F(GrendelDeviceIOTest, ASizedWindowRefusesAnOffsetPastItsEnd) {
    require_range_writable(SPAN_BASE, SPAN_BYTES);

    TargetIoWindowConfig target{};
    target.core_start = tt_xy_pair(0, 0);
    target.addr = SPAN_BASE;

    HostIoWindowConfig host{};
    host.size = SPAN_BYTES;

    std::unique_ptr<IoWindow> window = device_->create_io_window(target, host);
    ASSERT_NE(window, nullptr) << "The model served no window.";

    EXPECT_THROW(window->read32(12), std::exception);
}

}  // namespace
