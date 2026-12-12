// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#include "tt_device/protocol/chiplet_router.hpp"

#include <fmt/format.h>

#include <exception>
#include <string>
#include <utility>

#include "coordinates/att/grendel_packages.hpp"
#include "tt-umd/utils/error.hpp"

namespace tt::umd {

// Names are prefixed: a unity build merges this anonymous namespace with those of its batch.
namespace {

[[noreturn]] void router_bus_error(
    const char* operation,
    const att::PackageBus& bus,
    uint64_t flat,
    uint64_t local_address,
    size_t size,
    const char* reason) {
    UMD_THROW(
        error::RuntimeError,
        fmt::format(
            "Bus transport {} of {} bytes on bus {} ({} {}) at chiplet-local address {:#x} (flat address {:#x}) "
            "failed: {}",
            operation,
            size,
            bus.emu_axi_id,
            chiplet_name(bus.chiplet),
            bus.instance,
            local_address,
            flat,
            reason));
}

}  // namespace

ChipletRouter::ChipletRouter(std::vector<std::unique_ptr<BusTransport>> buses, const att::PackageMaps& package) :
    buses_(std::move(buses)), package_(&package) {
    UMD_ASSERT(
        buses_.size() == package.buses.size(),
        error::RuntimeError,
        fmt::format(
            "Package '{}' has {} chiplet buses, and {} bus transports were built.",
            package.name,
            package.buses.size(),
            buses_.size()));
    for (uint32_t i = 0; i < buses_.size(); ++i) {
        UMD_ASSERT(
            buses_[i] != nullptr,
            error::RuntimeError,
            fmt::format("Package '{}' has no bus transport for bus {}.", package.name, package.buses[i].emu_axi_id));
    }
}

ChipletRouter::Route ChipletRouter::route(uint64_t flat, size_t size) const {
    const att::ChipletAddress first = att::decode_flat_address(*package_, flat);
    if (size > 1) {
        bool stays = false;
        try {
            const att::ChipletAddress last = att::decode_flat_address(*package_, flat + size - 1);
            stays = last.chiplet == first.chiplet && last.instance == first.instance &&
                    last.local_address == first.local_address + size - 1;
        } catch (const error::UmdBaseException&) {
            // The end is in no decode range: reported below, with the address the caller gave.
        }
        UMD_ASSERT(
            stays,
            error::RuntimeError,
            fmt::format(
                "A transfer of {} bytes at flat address {:#x} does not stay on {} {} of package '{}'.",
                size,
                flat,
                chiplet_name(first.chiplet),
                first.instance,
                package_->name));
    }
    for (uint32_t i = 0; i < package_->buses.size(); ++i) {
        if (package_->buses[i].chiplet == first.chiplet && package_->buses[i].instance == first.instance) {
            return Route{i, first.local_address};
        }
    }
    UMD_THROW(
        error::RuntimeError,
        fmt::format(
            "Flat address {:#x} is on {} {}, which package '{}' does not contain.",
            flat,
            chiplet_name(first.chiplet),
            first.instance,
            package_->name));
}

void ChipletRouter::read(uint64_t flat, void* data, size_t size) {
    const Route target = route(flat, size);
    try {
        buses_[target.bus]->read(target.local_address, data, size);
    } catch (const error::UmdBaseException&) {
        throw;
    } catch (const std::exception& e) {
        router_bus_error("read", package_->buses[target.bus], flat, target.local_address, size, e.what());
    }
}

void ChipletRouter::write(uint64_t flat, const void* data, size_t size) {
    const Route target = route(flat, size);
    try {
        buses_[target.bus]->write(target.local_address, data, size);
    } catch (const error::UmdBaseException&) {
        throw;
    } catch (const std::exception& e) {
        router_bus_error("write", package_->buses[target.bus], flat, target.local_address, size, e.what());
    }
}

}  // namespace tt::umd
