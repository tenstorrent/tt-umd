/*
 * SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include "tt-umd/tt_device/protocol/grendel_jtag_protocol.hpp"

#include <fmt/format.h>

#include <exception>

#include "grendel_jtag_protocol_impl.hpp"
#include "jtag2axi_v1_transport.h"  // chippy
#include "jtag2axi_v2_transport.h"  // chippy
#include "tt-umd/utils/error.hpp"
#include "utils.hpp"

namespace tt::umd {

// chippy word-granular ops use 32-bit accesses when given this minimum word size. This does not
// cost bulk throughput: Jtag2AxiV2Transport::read/write choose their batched series path from the
// transfer size and address alignment alone and ignore the minimum word size.
static constexpr size_t kMinWordSizeBytes = 4;

std::shared_ptr<chippy::transport::TransportInterface> make_grendel_jtag_transport(
    const std::string& host,
    uint16_t port,
    uint32_t chiplet_number,
    GrendelJtagTransportVersion version) {
    UMD_ASSERT(!host.empty(), error::RuntimeError, "Grendel JTAG requires a non-empty OpenOCD host.");
    UMD_ASSERT(port != 0, error::RuntimeError, "Grendel JTAG requires a non-zero OpenOCD TCL port.");

    switch (version) {
        case GrendelJtagTransportVersion::V1:
            return std::make_shared<chippy::transport::jtag2axi::v1::Jtag2AxiV1Transport>(
                host, port, chiplet_number);
        case GrendelJtagTransportVersion::V2:
            return std::make_shared<chippy::transport::jtag2axi::v2::Jtag2AxiV2Transport>(
                host, port, chiplet_number);
    }
    UMD_THROW(error::RuntimeError, "Unknown Grendel JTAG transport version.");
}

std::unique_ptr<GrendelJtagProtocol> GrendelJtagProtocol::create(
    const std::string& host,
    uint16_t port,
    uint32_t chiplet_number,
    GrendelJtagTransportVersion version) {
    auto transport = make_grendel_jtag_transport(host, port, chiplet_number, version);
    return make_grendel_jtag_protocol(
        [transport](tt_xy_pair) { return transport; }, static_cast<int>(chiplet_number));
}

// What the catch blocks below can and cannot see.
//
// chippy reports an AXI error response out of band: the JTAG2AXI transport decodes SLVERR/DECERR,
// logs it via LOG_ERROR and returns normally. A failed access therefore arrives here as a
// successful read of zeros, and the catch only covers alignment rejections (std::invalid_argument)
// plus transport and protocol failures such as a dropped OpenOCD connection. Surfacing bus errors
// needs chippy to expose the status it already holds (AxiSingleOpDR::get_status()); until then a
// caller must validate by reading back what it wrote, never by the absence of an exception.
//
// Alignment and sub-word accesses are constrained by the same transport. With a 4-byte minimum word
// size chippy decomposes a transfer into read32/write32, which reject an address that is not 4-byte
// aligned, and it assembles a partial trailing word by zero-filling the bytes the caller did not
// supply. So an unaligned access throws where the PCIe path would succeed, and a write whose size is
// not a multiple of 4 clears the remainder of its final word. Both are open items for the DRAM chiplet
// dispatch work rather than something to paper over at this seam.

GrendelJtagProtocol::GrendelJtagProtocol(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}

GrendelJtagProtocol::~GrendelJtagProtocol() = default;

void GrendelJtagProtocol::write_data(
    const void* src, tt_xy_pair core, uint64_t addr, size_t size, NocId noc_id, [[maybe_unused]] IoOrdering ordering) {
    if (noc_id != NocId::NOC0) {
        UMD_THROW(
            error::RuntimeError, fmt::format("GrendelJtagProtocol supports only NOC0 (got {}).", noc_to_str(noc_id)));
    }
    try {
        // chippy's TransportInterface::write() takes a non-const void* even though it only reads the
        // buffer, so the const has to be cast away at the boundary.
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-const-cast).
        impl_->transport_for(core)->write(size, kMinWordSizeBytes, addr, const_cast<void*>(src));
    } catch (const std::exception& e) {
        UMD_THROW(
            error::RuntimeError,
            fmt::format(
                "GrendelJtagProtocol write to core ({}, {}) addr 0x{:x} failed: {}", core.x, core.y, addr, e.what()));
    }
}

void GrendelJtagProtocol::read_data(
    void* dst, tt_xy_pair core, uint64_t addr, size_t size, NocId noc_id, [[maybe_unused]] IoOrdering ordering) {
    if (noc_id != NocId::NOC0) {
        UMD_THROW(
            error::RuntimeError, fmt::format("GrendelJtagProtocol supports only NOC0 (got {}).", noc_to_str(noc_id)));
    }
    try {
        impl_->transport_for(core)->read(size, kMinWordSizeBytes, addr, dst);
    } catch (const std::exception& e) {
        UMD_THROW(
            error::RuntimeError,
            fmt::format(
                "GrendelJtagProtocol read from core ({}, {}) addr 0x{:x} failed: {}", core.x, core.y, addr, e.what()));
    }
}

void GrendelJtagProtocol::read_ctrl(
    void* dst, tt_xy_pair core, uint64_t addr, size_t size, NocId noc_id, RegisterAccessWidth width) {
    validate_register_access(addr, size, width);
    read_data(dst, core, addr, size, noc_id);
}

void GrendelJtagProtocol::write_ctrl(
    const void* src, tt_xy_pair core, uint64_t addr, size_t size, NocId noc_id, RegisterAccessWidth width) {
    validate_register_access(addr, size, width);
    write_data(src, core, addr, size, noc_id);
}

bool GrendelJtagProtocol::write_to_core_range(
    const void* /*src*/,
    tt_xy_pair /*core_start*/,
    tt_xy_pair /*core_end*/,
    uint64_t /*addr*/,
    size_t /*size*/,
    NocId /*noc_id*/) {
    // Hardware multicast is deferred; the caller falls back to software unicast.
    return false;
}

int GrendelJtagProtocol::get_mmio_id() { return impl_->mmio_id; }

}  // namespace tt::umd
