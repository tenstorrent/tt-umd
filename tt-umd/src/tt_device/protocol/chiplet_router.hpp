// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>

#include "tt_device/protocol/bus_transport.hpp"

namespace tt::umd {

namespace att {
struct PackageMaps;
}

/**
 * Sends an access at a flat address of a package's chiplet-local encoding (what the endpoint
 * resolver returns for the chiplet-local table) to the bus of the chiplet it names, at the
 * chiplet-local address, as att::decode_flat_address decodes it with the package's decode ranges.
 *
 * Not synchronized: the caller serializes accesses.
 */
class ChipletRouter {
public:
    /**
     * @param buses One bus transport per entry of package.buses, in that order.
     * @param package The package's registry entry; must outlive the router.
     * @throws error::RuntimeError if the number of buses differs from the package's, or one is null.
     */
    ChipletRouter(std::vector<std::unique_ptr<BusTransport>> buses, const att::PackageMaps& package);

    /**
     * @param flat 4-byte aligned flat address.
     * @param size Non-zero multiple of 4; the transfer must stay on one chiplet, contiguous in its
     *             chiplet-local addresses.
     * @throws error::RuntimeError printing @p flat when it is in no decode range, when its range names
     *         a chiplet the package has no bus for, when the transfer leaves that chiplet's range, or
     *         when the bus transport fails; the last also names the bus and the chiplet-local address.
     */
    void read(uint64_t flat, void* data, size_t size);
    void write(uint64_t flat, const void* data, size_t size);

private:
    struct Route {
        uint32_t bus;
        uint64_t local_address;
    };

    Route route(uint64_t flat, size_t size) const;

    std::vector<std::unique_ptr<BusTransport>> buses_;
    const att::PackageMaps* package_;
};

}  // namespace tt::umd
