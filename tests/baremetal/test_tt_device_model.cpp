// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#include <gtest/gtest.h>

#include <cstdint>
#include <memory>
#include <optional>
#include <stdexcept>
#include <vector>

#include "tt-umd/arch/wormhole_implementation.hpp"
#include "tt-umd/topology/ip_block_layout.hpp"
#include "tt-umd/tt_device/device_locks.hpp"
#include "tt-umd/tt_device/tt_device.hpp"
#include "tt-umd/tt_device/tt_device_error.hpp"
#include "tt-umd/tt_device_model/tt_device_model.hpp"
#include "tt-umd/types/core_coordinates.hpp"
#include "tt-umd/types/io_window_config.hpp"

using namespace tt::umd;

namespace {

// Serves no lock: the queries below take none, but every model has to have DeviceLocks.
class NoLocks : public DeviceLocks {
public:
    MutexInterface &get_mutex(MutexType) override { throw std::runtime_error("No lock is served."); }
};

// A model with no components: enough for the queries TTDevice answers from the model alone.
class EmptyModel : public TTDeviceModel {
public:
    DeviceProtocol *get_device_protocol() override { return nullptr; }

    DeviceFirmware *get_device_firmware() override { return nullptr; }

    ArchitectureImplementation *get_architecture_impl() override { return nullptr; }

    SocArchDescriptor *get_soc_arch_descriptor() override { return nullptr; }

    SystemMemoryAllocator *get_system_memory_allocator() override { return nullptr; }

    RiscReset *get_risc_reset() override { return nullptr; }

    DeviceLocks *get_device_locks() override { return &device_locks_; }

    std::unique_ptr<IoWindow> create_io_window(TargetIoWindowConfig, HostIoWindowConfig, IoOrdering) override {
        return nullptr;
    }

    std::shared_ptr<SocArchDescriptor> get_shared_soc_arch_descriptor() override { return nullptr; }

private:
    NoLocks device_locks_;
};

struct FlatAddressQuery {
    AccessPointId access_point;
    tt_xy_pair core;
    WindowFlags flags;
    IoOrdering ordering;
    uint64_t offset;
};

// Two access points, and a flat address for any query, remembering the last one it was asked.
class TwoAccessPointModel : public EmptyModel {
public:
    std::vector<AccessPointId> get_access_points() const override { return {AccessPointId{2}, AccessPointId{3}}; }

    std::optional<uint64_t> get_flat_address(
        AccessPointId access_point,
        tt_xy_pair core,
        WindowFlags flags,
        IoOrdering ordering,
        uint64_t offset) const override {
        last_query = FlatAddressQuery{access_point, core, flags, ordering, offset};
        return 0x4000'0000;
    }

    // TTDevice errors name the device's architecture, so a query that fails must find one.
    ArchitectureImplementation *get_architecture_impl() override { return &architecture_impl_; }

    mutable std::optional<FlatAddressQuery> last_query;

private:
    WormholeImplementation architecture_impl_;
};

}  // namespace

TEST(TTDeviceModelAccessPoints, ModelWithoutAccessPointsReportsNoAccessPoints) {
    const TTDevice device(std::make_unique<EmptyModel>());

    EXPECT_TRUE(device.get_access_points().empty());
}

TEST(TTDeviceModelAccessPoints, ModelWithoutAccessPointsReportsNoFlatAddress) {
    const TTDevice device(std::make_unique<EmptyModel>());

    EXPECT_EQ(
        device.get_flat_address(AccessPointId{0}, CoreCoord(1, 2), WindowFlags::UnicastWrite, IoOrdering::POSTED),
        std::nullopt);
}

TEST(TTDeviceModelAccessPoints, DeviceReportsTheModelsAccessPoints) {
    const TTDevice device(std::make_unique<TwoAccessPointModel>());

    EXPECT_EQ(device.get_access_points(), (std::vector<AccessPointId>{AccessPointId{2}, AccessPointId{3}}));
}

TEST(TTDeviceModelAccessPoints, DeviceAnswersFlatAddressFromTheModel) {
    auto model = std::make_unique<TwoAccessPointModel>();
    const TwoAccessPointModel &model_ref = *model;
    const TTDevice device(std::move(model));

    EXPECT_EQ(
        device.get_flat_address(AccessPointId{3}, CoreCoord(1, 2), WindowFlags::UnicastRead, IoOrdering::STRICT, 0x100),
        0x4000'0000);

    ASSERT_TRUE(model_ref.last_query.has_value());
    EXPECT_EQ(model_ref.last_query->access_point, AccessPointId{3});
    EXPECT_EQ(model_ref.last_query->core, tt_xy_pair(1, 2));
    EXPECT_EQ(model_ref.last_query->flags, WindowFlags::UnicastRead);
    EXPECT_EQ(model_ref.last_query->ordering, IoOrdering::STRICT);
    EXPECT_EQ(model_ref.last_query->offset, 0x100);
}

TEST(TTDeviceModelAccessPoints, DeviceResolvesTheCoreBeforeAskingTheModel) {
    auto model = std::make_unique<TwoAccessPointModel>();
    const TwoAccessPointModel &model_ref = *model;
    const TTDevice device(std::move(model));

    // A logical core needs the device's SocDescriptor to resolve. This device has none yet, so the query fails
    // instead of reaching the model with the untranslated coordinate.
    EXPECT_THROW(
        device.get_flat_address(
            AccessPointId{3},
            CoreCoord(1, 2, tt::CoreType::TENSIX, tt::CoordSystem::LOGICAL),
            WindowFlags::UnicastRead,
            IoOrdering::STRICT),
        error::UmdException<error::UnresolvableCoordinateError>);
    EXPECT_FALSE(model_ref.last_query.has_value());
}
