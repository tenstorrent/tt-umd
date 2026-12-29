// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <functional>
#include <future>
#include <map>
#include <mutex>
#include <optional>
#include <ostream>
#include <thread>
#include <utility>
#include <vector>

#include "tests/test_utils/protocol_mocks.hpp"
#include "tt-umd/arch/grendel_implementation.hpp"
#include "tt-umd/coordinates/att/att_resolver.hpp"
#include "tt-umd/coordinates/att/configs/grendel_qsr1_att_map.hpp"
#include "tt-umd/utils/error.hpp"
#include "tt_device/reset/grendel_risc_reset.hpp"

using namespace tt::umd;
using namespace tt::umd::test_utils;
using ::testing::_;
using ::testing::ElementsAre;
using ::testing::Invoke;
using ::testing::IsEmpty;
using ::testing::NiceMock;

// Named, not anonymous: a unity build merges every anonymous namespace of its batch, and the other
// RISC reset tests have constants of the same names.
namespace grendel_risc_reset_test {

constexpr tt_xy_pair TENSIX_CORE = {2, 2};

constexpr uint64_t TILE_RESET = 0x0301'79B0;
constexpr uint64_t NEO0_SOFT_RESET = 0x0180'00B8;
constexpr uint64_t NEO1_SOFT_RESET = 0x0181'00B8;
constexpr uint64_t NEO2_SOFT_RESET = 0x0182'00B8;
constexpr uint64_t NEO3_SOFT_RESET = 0x0183'00B8;

// The NOC, debug, PLL, Tensix and D2D reset bits are set in every value below, so that a write that
// loses one of them is seen.
constexpr uint64_t TILE_ALL_RELEASED = 0x0000'00FF'FF0F'FFFF;
constexpr uint64_t TILE_ALL_HELD = 0x0000'00FF'FF0E'00FF;
constexpr uint64_t NEO_ALL_RELEASED = 0xFFFF'87FF;
constexpr uint64_t NEO_ALL_HELD = 0xFFFF'FFFF;

struct RegisterWrite {
    uint64_t address;
    uint64_t value;

    bool operator==(const RegisterWrite& other) const { return address == other.address && value == other.value; }
};

std::ostream& operator<<(std::ostream& os, const RegisterWrite& write) {
    return os << std::hex << "0x" << write.value << " to 0x" << write.address << std::dec;
}

// A tile whose reset registers keep what is written to them, and which records every access.
class GrendelRiscResetTest : public ::testing::Test {
protected:
    GrendelRiscResetTest() {
        ON_CALL(protocol_, read_ctrl(_, _, _, _, _, _))
            .WillByDefault(Invoke([this](
                                      void* dst,
                                      tt_xy_pair core,
                                      uint64_t address,
                                      size_t size,
                                      NocId noc_id,
                                      RegisterAccessWidth width) {
                expect_register_access(core, address, size, noc_id, width);
                {
                    const std::lock_guard<std::mutex> lock(registers_mutex_);
                    reads_.push_back(address);
                    std::memcpy(dst, &registers_[address], size);
                }
                if (after_read_) {
                    after_read_();
                }
            }));
        ON_CALL(protocol_, write_ctrl(_, _, _, _, _, _))
            .WillByDefault(Invoke([this](
                                      const void* src,
                                      tt_xy_pair core,
                                      uint64_t address,
                                      size_t size,
                                      NocId noc_id,
                                      RegisterAccessWidth width) {
                expect_register_access(core, address, size, noc_id, width);
                uint64_t value = 0;
                std::memcpy(&value, src, size);
                const std::lock_guard<std::mutex> lock(registers_mutex_);
                registers_[address] = value;
                writes_.push_back({address, value});
            }));
        set_registers(TILE_ALL_RELEASED, NEO_ALL_RELEASED);
    }

    void set_registers(uint64_t tile_reset, uint64_t neo_soft_reset) {
        registers_ = {
            {TILE_RESET, tile_reset},
            {NEO0_SOFT_RESET, neo_soft_reset},
            {NEO1_SOFT_RESET, neo_soft_reset},
            {NEO2_SOFT_RESET, neo_soft_reset},
            {NEO3_SOFT_RESET, neo_soft_reset}};
    }

    // TILE_RESET is a 64-bit register and the Neo ones are 32-bit.
    static void expect_register_access(
        tt_xy_pair core, uint64_t address, size_t size, NocId noc_id, RegisterAccessWidth width) {
        const bool is_tile_reset = address == TILE_RESET;
        ASSERT_EQ(size, is_tile_reset ? 8u : 4u);
        EXPECT_EQ(width, is_tile_reset ? RegisterAccessWidth::BITS64 : RegisterAccessWidth::BITS32);
        EXPECT_EQ(core, TENSIX_CORE);
        EXPECT_EQ(noc_id, NocId::NOC1);
    }

    /** Runs between sampling a register and returning its value to the reader. */
    std::function<void()> after_read_;
    std::mutex registers_mutex_;
    std::map<uint64_t, uint64_t> registers_;
    std::vector<uint64_t> reads_;
    std::vector<RegisterWrite> writes_;
    NiceMock<MockDeviceProtocol> protocol_;
    GrendelRiscReset risc_reset_{&protocol_, nullptr, DmUncoreReset::DRIVEN, /*device_lock=*/nullptr};
};

// A selection held by one register, and what is written there when it is asserted with everything
// released and deasserted with everything held.
struct OneRegisterCase {
    RiscType riscs;
    uint64_t address;
    uint64_t asserted;
    uint64_t deasserted;
};

class GrendelRiscResetOneRegister : public GrendelRiscResetTest,
                                    public ::testing::WithParamInterface<OneRegisterCase> {};

TEST_P(GrendelRiscResetOneRegister, AssertChangesOnlyTheSelectedBits) {
    risc_reset_.assert_risc_reset(TENSIX_CORE, GetParam().riscs, NocId::NOC1);

    EXPECT_THAT(reads_, ElementsAre(GetParam().address));
    EXPECT_THAT(writes_, ElementsAre(RegisterWrite{GetParam().address, GetParam().asserted}));
}

TEST_P(GrendelRiscResetOneRegister, DeassertChangesOnlyTheSelectedBits) {
    set_registers(TILE_ALL_HELD, NEO_ALL_HELD);

    risc_reset_.deassert_risc_reset(TENSIX_CORE, GetParam().riscs, /*staggered_start=*/false, NocId::NOC1);

    EXPECT_THAT(reads_, ElementsAre(GetParam().address));
    EXPECT_THAT(writes_, ElementsAre(RegisterWrite{GetParam().address, GetParam().deasserted}));
}

INSTANTIATE_TEST_SUITE_P(
    DmCores,
    GrendelRiscResetOneRegister,
    ::testing::Values(
        OneRegisterCase{RiscType::DM0, TILE_RESET, 0x0000'00FF'FF0F'FEFF, 0x0000'00FF'FF0E'01FF},
        OneRegisterCase{RiscType::DM7, TILE_RESET, 0x0000'00FF'FF0F'7FFF, 0x0000'00FF'FF0E'80FF},
        OneRegisterCase{RiscType::ALL_NEO_DMS, TILE_RESET, 0x0000'00FF'FF0F'00FF, 0x0000'00FF'FF0E'FFFF},
        OneRegisterCase{RiscType::ALL_DATA_MOVEMENT, TILE_RESET, 0x0000'00FF'FF0F'00FF, 0x0000'00FF'FF0E'FFFF}));

INSTANTIATE_TEST_SUITE_P(
    DmUncore,
    GrendelRiscResetOneRegister,
    ::testing::Values(
        OneRegisterCase{RiscType::NEO_DM_UNCORE, TILE_RESET, 0x0000'00FF'FF0E'FFFF, 0x0000'00FF'FF0F'00FF},
        OneRegisterCase{RiscType::ALL_NEO_DMS_UNCORE, TILE_RESET, 0x0000'00FF'FF0E'FFFF, 0x0000'00FF'FF0F'00FF}));

// The Neo and TRISC indices differ in most cases, so that swapping them is seen.
INSTANTIATE_TEST_SUITE_P(
    Triscs,
    GrendelRiscResetOneRegister,
    ::testing::Values(
        OneRegisterCase{RiscType::NEO0_TRISC0, NEO0_SOFT_RESET, 0xFFFF'8FFF, 0xFFFF'F7FF},
        OneRegisterCase{RiscType::NEO1_TRISC3, NEO1_SOFT_RESET, 0xFFFF'C7FF, 0xFFFF'BFFF},
        OneRegisterCase{RiscType::NEO2_TRISC1, NEO2_SOFT_RESET, 0xFFFF'97FF, 0xFFFF'EFFF},
        OneRegisterCase{RiscType::NEO3_TRISC2, NEO3_SOFT_RESET, 0xFFFF'A7FF, 0xFFFF'DFFF},
        OneRegisterCase{RiscType::ALL_NEO1_TRISCS, NEO1_SOFT_RESET, 0xFFFF'FFFF, 0xFFFF'87FF}));

TEST_F(GrendelRiscResetTest, AssertAllHoldsTheUncoreLast) {
    risc_reset_.assert_risc_reset(TENSIX_CORE, RiscType::ALL, NocId::NOC1);

    EXPECT_THAT(
        writes_,
        ElementsAre(
            RegisterWrite{NEO0_SOFT_RESET, 0xFFFF'FFFF},
            RegisterWrite{NEO1_SOFT_RESET, 0xFFFF'FFFF},
            RegisterWrite{NEO2_SOFT_RESET, 0xFFFF'FFFF},
            RegisterWrite{NEO3_SOFT_RESET, 0xFFFF'FFFF},
            RegisterWrite{TILE_RESET, 0x0000'00FF'FF0F'00FF},
            RegisterWrite{TILE_RESET, 0x0000'00FF'FF0E'00FF}));
}

TEST_F(GrendelRiscResetTest, DeassertAllReleasesTheUncoreFirst) {
    set_registers(TILE_ALL_HELD, NEO_ALL_HELD);

    risc_reset_.deassert_risc_reset(TENSIX_CORE, RiscType::ALL, /*staggered_start=*/false, NocId::NOC1);

    EXPECT_THAT(
        writes_,
        ElementsAre(
            RegisterWrite{TILE_RESET, 0x0000'00FF'FF0F'00FF},
            RegisterWrite{TILE_RESET, 0x0000'00FF'FF0F'FFFF},
            RegisterWrite{NEO0_SOFT_RESET, 0xFFFF'87FF},
            RegisterWrite{NEO1_SOFT_RESET, 0xFFFF'87FF},
            RegisterWrite{NEO2_SOFT_RESET, 0xFFFF'87FF},
            RegisterWrite{NEO3_SOFT_RESET, 0xFFFF'87FF}));
}

TEST_F(GrendelRiscResetTest, AllTriscsDoesNotTouchTheTileRegister) {
    risc_reset_.assert_risc_reset(TENSIX_CORE, RiscType::ALL_TRISCS, NocId::NOC1);

    EXPECT_THAT(reads_, ElementsAre(NEO0_SOFT_RESET, NEO1_SOFT_RESET, NEO2_SOFT_RESET, NEO3_SOFT_RESET));
    EXPECT_THAT(
        writes_,
        ElementsAre(
            RegisterWrite{NEO0_SOFT_RESET, 0xFFFF'FFFF},
            RegisterWrite{NEO1_SOFT_RESET, 0xFFFF'FFFF},
            RegisterWrite{NEO2_SOFT_RESET, 0xFFFF'FFFF},
            RegisterWrite{NEO3_SOFT_RESET, 0xFFFF'FFFF}));
}

TEST_F(GrendelRiscResetTest, StaggeredStartHasNoEffect) {
    set_registers(TILE_ALL_HELD, NEO_ALL_HELD);

    risc_reset_.deassert_risc_reset(TENSIX_CORE, RiscType::ALL_NEO_DMS, /*staggered_start=*/true, NocId::NOC1);

    EXPECT_THAT(writes_, ElementsAre(RegisterWrite{TILE_RESET, 0x0000'00FF'FF0E'FFFF}));
}

TEST_F(GrendelRiscResetTest, ConcurrentCallsKeepEachOthersChange) {
    // The first reader keeps its sampled value until the other thread has read too, so two updates that
    // are not serialized always overlap. When they are serialized that read cannot come, hence the timeout.
    std::mutex mutex;
    std::condition_variable read_started;
    int reads_started = 0;
    after_read_ = [&] {
        std::unique_lock<std::mutex> lock(mutex);
        reads_started++;
        read_started.notify_all();
        read_started.wait_for(lock, std::chrono::milliseconds(100), [&] { return reads_started >= 2; });
    };

    std::thread hold_dm0([&] { risc_reset_.assert_risc_reset(TENSIX_CORE, RiscType::DM0, NocId::NOC1); });
    std::thread hold_dm1([&] { risc_reset_.assert_risc_reset(TENSIX_CORE, RiscType::DM1, NocId::NOC1); });
    hold_dm0.join();
    hold_dm1.join();

    EXPECT_EQ(registers_[TILE_RESET], 0x0000'00FF'FF0F'FCFF);
}

// A reset that shares its lock with the device's other users.
class GrendelRiscResetDeviceLock : public GrendelRiscResetTest {
protected:
    /**
     * Makes a second thread run @p access under the device's lock once the first register was read. If the lock is
     * free at that point, the reader gets its value only after @p access; if it is held, @p access waits for it.
     */
    void access_after_first_read(std::function<void()> access) {
        after_read_ = [this, access = std::move(access)] {
            if (!is_first_read_.exchange(false)) {
                return;
            }
            other_user_ = std::async(std::launch::async, [this, access] {
                std::unique_lock<std::recursive_mutex> lock(device_lock_, std::try_to_lock);
                if (!lock.owns_lock()) {
                    reader_may_continue_.set_value();
                    lock.lock();
                    access();
                    return;
                }
                access();
                reader_may_continue_.set_value();
            });
            // Bounded only so that an access that can never finish does not hang the test.
            EXPECT_EQ(reader_may_continue_.get_future().wait_for(std::chrono::seconds(10)), std::future_status::ready);
        };
    }

    std::recursive_mutex device_lock_;
    GrendelRiscReset locked_risc_reset_{&protocol_, nullptr, DmUncoreReset::DRIVEN, &device_lock_};
    std::atomic<bool> is_first_read_ = true;
    std::promise<void> reader_may_continue_;
    // Declared last: its destructor joins the thread, which uses the members above.
    std::future<void> other_user_;
};

TEST_F(GrendelRiscResetDeviceLock, AssertKeepsAChangeMadeUnderTheDeviceLock) {
    access_after_first_read([this] {
        const std::lock_guard<std::mutex> lock(registers_mutex_);
        registers_[TILE_RESET] &= ~uint64_t{0x0200};  // Holds DM1.
    });

    locked_risc_reset_.assert_risc_reset(TENSIX_CORE, RiscType::DM0, NocId::NOC1);
    other_user_.get();

    EXPECT_EQ(registers_[TILE_RESET], 0x0000'00FF'FF0F'FCFF);
}

TEST_F(GrendelRiscResetDeviceLock, DeassertKeepsAChangeMadeUnderTheDeviceLock) {
    set_registers(TILE_ALL_HELD, NEO_ALL_HELD);
    access_after_first_read([this] {
        const std::lock_guard<std::mutex> lock(registers_mutex_);
        registers_[TILE_RESET] |= uint64_t{0x0200};  // Releases DM1.
    });

    locked_risc_reset_.deassert_risc_reset(TENSIX_CORE, RiscType::DM0, /*staggered_start=*/false, NocId::NOC1);
    other_user_.get();

    EXPECT_EQ(registers_[TILE_RESET], 0x0000'00FF'FF0E'03FF);
}

TEST_F(GrendelRiscResetDeviceLock, StateReadDoesNotSeeAHalfDoneDeassert) {
    set_registers(TILE_ALL_HELD, NEO_ALL_HELD);
    access_after_first_read([this] {
        locked_risc_reset_.deassert_risc_reset(TENSIX_CORE, RiscType::ALL, /*staggered_start=*/false, NocId::NOC1);
    });

    const std::optional<RiscType> held = locked_risc_reset_.get_risc_reset_state(TENSIX_CORE, NocId::NOC1);
    other_user_.get();

    EXPECT_EQ(
        held,
        std::optional<RiscType>(
            RiscType::ALL_NEO | RiscType::NEO_DM_UNCORE | RiscType::ALL_DATA_MOVEMENT | RiscType::ALL_TRISCS |
            RiscType::ALL));
}

TEST_F(GrendelRiscResetTest, RejectsANullProtocol) {
    EXPECT_THROW(
        GrendelRiscReset(nullptr, nullptr, DmUncoreReset::DRIVEN, /*device_lock=*/nullptr),
        error::UmdException<error::RuntimeError>);
}

// A device that cannot reset its uncore.
class GrendelRiscResetUncoreLeftAlone : public GrendelRiscResetTest {
protected:
    GrendelRiscReset uncore_left_alone_{&protocol_, nullptr, DmUncoreReset::LEFT_ALONE, /*device_lock=*/nullptr};
};

TEST_F(GrendelRiscResetUncoreLeftAlone, AssertAllKeepsTheUncoreReleased) {
    uncore_left_alone_.assert_risc_reset(TENSIX_CORE, RiscType::ALL, NocId::NOC1);

    EXPECT_THAT(
        writes_,
        ElementsAre(
            RegisterWrite{NEO0_SOFT_RESET, 0xFFFF'FFFF},
            RegisterWrite{NEO1_SOFT_RESET, 0xFFFF'FFFF},
            RegisterWrite{NEO2_SOFT_RESET, 0xFFFF'FFFF},
            RegisterWrite{NEO3_SOFT_RESET, 0xFFFF'FFFF},
            RegisterWrite{TILE_RESET, 0x0000'00FF'FF0F'00FF}));
}

TEST_F(GrendelRiscResetUncoreLeftAlone, AssertingOnlyTheUncoreAccessesNothing) {
    uncore_left_alone_.assert_risc_reset(TENSIX_CORE, RiscType::ALL_NEO_DMS_UNCORE, NocId::NOC1);

    EXPECT_THAT(reads_, IsEmpty());
    EXPECT_THAT(writes_, IsEmpty());
}

TEST_F(GrendelRiscResetUncoreLeftAlone, DeassertingOnlyTheUncoreAccessesNothing) {
    uncore_left_alone_.deassert_risc_reset(
        TENSIX_CORE, RiscType::NEO_DM_UNCORE, /*staggered_start=*/false, NocId::NOC1);

    EXPECT_THAT(reads_, IsEmpty());
    EXPECT_THAT(writes_, IsEmpty());
}

TEST_F(GrendelRiscResetUncoreLeftAlone, StillReportsAHeldUncore) {
    registers_[TILE_RESET] = 0x0000'00FF'FF0E'FFFF;

    EXPECT_EQ(
        uncore_left_alone_.get_risc_reset_state(TENSIX_CORE, NocId::NOC1),
        std::optional<RiscType>(RiscType::NEO_DM_UNCORE));
}

// The RISCs of other architectures' tiles, alone and next to a valid selection.
class GrendelRiscResetRefusal : public GrendelRiscResetTest, public ::testing::WithParamInterface<RiscType> {};

TEST_P(GrendelRiscResetRefusal, AssertThrowsBeforeAnyAccess) {
    EXPECT_THROW(
        risc_reset_.assert_risc_reset(TENSIX_CORE, GetParam(), NocId::NOC1), error::UmdException<error::RuntimeError>);

    EXPECT_THAT(reads_, IsEmpty());
    EXPECT_THAT(writes_, IsEmpty());
}

TEST_P(GrendelRiscResetRefusal, DeassertThrowsBeforeAnyAccess) {
    EXPECT_THROW(
        risc_reset_.deassert_risc_reset(TENSIX_CORE, GetParam(), /*staggered_start=*/false, NocId::NOC1),
        error::UmdException<error::RuntimeError>);

    EXPECT_THAT(reads_, IsEmpty());
    EXPECT_THAT(writes_, IsEmpty());
}

INSTANTIATE_TEST_SUITE_P(
    OtherArchitectures,
    GrendelRiscResetRefusal,
    ::testing::Values(
        RiscType::BRISC,
        RiscType::TRISC0,
        RiscType::TRISC1,
        RiscType::TRISC2,
        RiscType::NCRISC,
        RiscType::BRISC | RiscType::ALL_NEO));

struct StateCase {
    uint64_t tile_reset;
    uint64_t neo2_soft_reset;
    RiscType held;
};

class GrendelRiscResetState : public GrendelRiscResetTest, public ::testing::WithParamInterface<StateCase> {};

TEST_P(GrendelRiscResetState, ReportsTheHeldRiscs) {
    registers_[TILE_RESET] = GetParam().tile_reset;
    registers_[NEO2_SOFT_RESET] = GetParam().neo2_soft_reset;

    EXPECT_EQ(risc_reset_.get_risc_reset_state(TENSIX_CORE, NocId::NOC1), std::optional<RiscType>(GetParam().held));
    EXPECT_THAT(writes_, IsEmpty());
}

INSTANTIATE_TEST_SUITE_P(
    Registers,
    GrendelRiscResetState,
    ::testing::Values(
        StateCase{TILE_ALL_RELEASED, NEO_ALL_RELEASED, RiscType::NONE},
        StateCase{0x0000'00FF'FF0E'FFFF, NEO_ALL_RELEASED, RiscType::NEO_DM_UNCORE},
        StateCase{0x0000'00FF'FF0F'F7FF, NEO_ALL_RELEASED, RiscType::DM3 | RiscType::ALL_DATA_MOVEMENT | RiscType::ALL},
        StateCase{TILE_ALL_RELEASED, 0xFFFF'97FF, RiscType::NEO2_TRISC1 | RiscType::ALL_TRISCS | RiscType::ALL}));

TEST_F(GrendelRiscResetTest, ReportsEveryRiscHeld) {
    set_registers(TILE_ALL_HELD, NEO_ALL_HELD);

    EXPECT_EQ(
        risc_reset_.get_risc_reset_state(TENSIX_CORE, NocId::NOC1),
        std::optional<RiscType>(
            RiscType::ALL_NEO | RiscType::NEO_DM_UNCORE | RiscType::ALL_DATA_MOVEMENT | RiscType::ALL_TRISCS |
            RiscType::ALL));
}

// With a resolver the protocol gets one flat address and no coordinate.
class GrendelRiscResetFolded : public ::testing::Test {
protected:
    // The second tile of the config window, so that an address folded to the first one is seen.
    static constexpr tt_xy_pair FOLDED_CORE = {3, 2};

    att::EndpointResolver resolver_{att::GRENDEL_QSR1_MAP};
    NiceMock<MockDeviceProtocol> protocol_;
    GrendelRiscReset risc_reset_{&protocol_, &resolver_, DmUncoreReset::DRIVEN, /*device_lock=*/nullptr};
};

TEST_F(GrendelRiscResetFolded, ReachesTheTileRegisterAtItsFlatAddress) {
    constexpr tt_xy_pair ORIGIN = {0, 0};
    constexpr uint64_t FLAT_TILE_RESET = 0x18'0B01'79B0;
    EXPECT_CALL(protocol_, read_ctrl(_, ORIGIN, FLAT_TILE_RESET, 8, NocId::NOC0, RegisterAccessWidth::BITS64))
        .WillOnce(serves_register(TILE_ALL_RELEASED));
    EXPECT_CALL(protocol_, write_ctrl(_, ORIGIN, FLAT_TILE_RESET, 8, NocId::NOC0, RegisterAccessWidth::BITS64));

    risc_reset_.assert_risc_reset(FOLDED_CORE, RiscType::DM0, NocId::NOC0);
}

TEST_F(GrendelRiscResetFolded, ReachesANeoRegisterAtItsFlatAddress) {
    constexpr tt_xy_pair ORIGIN = {0, 0};
    constexpr uint64_t FLAT_NEO2_SOFT_RESET = 0x18'0982'00B8;
    EXPECT_CALL(protocol_, read_ctrl(_, ORIGIN, FLAT_NEO2_SOFT_RESET, 4, NocId::NOC0, RegisterAccessWidth::BITS32))
        .WillOnce(serves_register(NEO_ALL_RELEASED));
    EXPECT_CALL(protocol_, write_ctrl(_, ORIGIN, FLAT_NEO2_SOFT_RESET, 4, NocId::NOC0, RegisterAccessWidth::BITS32));

    risc_reset_.assert_risc_reset(FOLDED_CORE, RiscType::NEO2_TRISC1, NocId::NOC0);
}

struct UnreachableTarget {
    tt_xy_pair core;
    NocId noc_id;
};

class GrendelRiscResetUnreachable : public GrendelRiscResetFolded,
                                    public ::testing::WithParamInterface<UnreachableTarget> {
protected:
    void SetUp() override {
        EXPECT_CALL(protocol_, read_ctrl(_, _, _, _, _, _)).Times(0);
        EXPECT_CALL(protocol_, write_ctrl(_, _, _, _, _, _)).Times(0);
    }
};

TEST_P(GrendelRiscResetUnreachable, AssertThrowsBeforeAnyAccess) {
    EXPECT_THROW(
        risc_reset_.assert_risc_reset(GetParam().core, RiscType::ALL, GetParam().noc_id),
        error::UmdException<error::RuntimeError>);
}

TEST_P(GrendelRiscResetUnreachable, DeassertThrowsBeforeAnyAccess) {
    EXPECT_THROW(
        risc_reset_.deassert_risc_reset(GetParam().core, RiscType::ALL, /*staggered_start=*/false, GetParam().noc_id),
        error::UmdException<error::RuntimeError>);
}

TEST_P(GrendelRiscResetUnreachable, StateReadThrowsBeforeAnyAccess) {
    EXPECT_THROW(
        risc_reset_.get_risc_reset_state(GetParam().core, GetParam().noc_id), error::UmdException<error::RuntimeError>);
}

INSTANTIATE_TEST_SUITE_P(
    Targets,
    GrendelRiscResetUnreachable,
    ::testing::Values(UnreachableTarget{TENSIX_CORE, NocId::SYSTEM_NOC}, UnreachableTarget{{40, 40}, NocId::NOC0}));

// The architecture's description of the register at get_tensix_soft_reset_addr().
struct SoftResetBits {
    RiscType riscs;
    uint32_t bits;
};

class GrendelSoftResetRegValue : public ::testing::TestWithParam<SoftResetBits> {};

TEST_P(GrendelSoftResetRegValue, CoversOnlyTheDmCoresAndTheUncore) {
    EXPECT_EQ(GrendelImplementation().get_soft_reset_reg_value(GetParam().riscs), GetParam().bits);
}

INSTANTIATE_TEST_SUITE_P(
    RiscTypes,
    GrendelSoftResetRegValue,
    ::testing::Values(
        SoftResetBits{RiscType::DM0, 0x0'0100},
        SoftResetBits{RiscType::DM7, 0x0'8000},
        SoftResetBits{RiscType::ALL_NEO_DMS, 0x0'FF00},
        SoftResetBits{RiscType::NEO_DM_UNCORE, 0x1'0000},
        SoftResetBits{RiscType::ALL_NEO_DMS_UNCORE, 0x1'0000},
        SoftResetBits{RiscType::ALL, 0x1'FF00},
        SoftResetBits{RiscType::ALL_TRISCS, 0},
        SoftResetBits{RiscType::ALL_NEO_TRISCS, 0},
        SoftResetBits{RiscType::NEO1_TRISC2, 0}));

TEST(GrendelSoftResetRiscType, DecodesDmCores) {
    EXPECT_EQ(
        GrendelImplementation().get_soft_reset_risc_type(0x7800),
        RiscType::DM3 | RiscType::DM4 | RiscType::DM5 | RiscType::DM6 | RiscType::ALL_DATA_MOVEMENT | RiscType::ALL);
}

TEST(GrendelSoftResetRiscType, DecodesTheUncore) {
    EXPECT_EQ(GrendelImplementation().get_soft_reset_risc_type(0x1'0000), RiscType::NEO_DM_UNCORE);
}

}  // namespace grendel_risc_reset_test
