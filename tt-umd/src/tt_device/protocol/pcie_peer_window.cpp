/*
 * SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "tt_device/protocol/pcie_peer_window.hpp"

#include <fcntl.h>
#include <fmt/format.h>
#include <unistd.h>

#include <array>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <string>
#include <tt-logger/tt-logger.hpp>

#include "tt-kmd-lib/tt_kmd_lib.h"
#include "tt-umd-utils/internal/polling.hpp"
#include "tt-umd/arch/architecture_tlbs.hpp"
#include "tt-umd/arch/blackhole_implementation.hpp"
#include "tt-umd/pcie/pci_device.hpp"
#include "tt-umd/utils/error.hpp"
#include "tt-umd/utils/timeouts.hpp"

namespace tt::umd {

namespace {

constexpr uint64_t WINDOW_SIZE = blackhole::TLB_2M_SIZE;

// IoOrdering carries the TLB hardware encoding, which the driver takes as is.
static_assert(static_cast<int>(IoOrdering::RELAXED) == TT_NOC_ORDERING_RELAXED);
static_assert(static_cast<int>(IoOrdering::STRICT) == TT_NOC_ORDERING_STRICT);
static_assert(static_cast<int>(IoOrdering::POSTED) == TT_NOC_ORDERING_POSTED);

void check(int ret, const std::string &what) {
    UMD_ASSERT(ret == 0, error::RuntimeError, fmt::format("{}: {}", what, strerror(-ret)));
}

// Power aware (O_APPEND) and never voting, so the window leaves each device's power state to its users.
tt_device_t *open_device(int device_id) {
    const std::string path = fmt::format("/dev/tenstorrent/{}", device_id);
    tt_device_t *dev = nullptr;
    check(tt_device_open(path.c_str(), &dev, O_APPEND), fmt::format("Failed to open {}", path));
    return dev;
}

// The driver sets the static VC as one bit, with buddy and class 0: the channel get_static_vc gives unicast writes.
// A read channel needs buddy 1, which the driver cannot set.
void check_target(const TargetIoWindowConfig &target) {
    UMD_ASSERT(
        !target.core_end.has_value() && target.noc.has_value() &&
            (target.flags == WindowFlags::Bidirectional || target.flags == WindowFlags::UnicastWrite),
        error::RuntimeError,
        "A peer window reaches one core over a given NOC, with WindowFlags::Bidirectional or "
        "WindowFlags::UnicastWrite as its only flag.");
}

}  // namespace

PciePeerWindow::PciePeerWindow(
    int target_id, int initiator_id, const TargetIoWindowConfig &target, IoOrdering ordering, size_t size) :
    target_id_(target_id), window_offset_(target.addr % WINDOW_SIZE) {
    check_target(target);
    const uint64_t page_size = static_cast<uint64_t>(getpagesize());
    UMD_ASSERT(
        size != 0 && target.addr % page_size == 0 && size % page_size == 0,
        error::RuntimeError,
        fmt::format(
            "A peer window maps a non-zero number of whole host pages ({} bytes), not {} bytes at {:#x}.",
            page_size,
            size,
            target.addr));
    UMD_ASSERT(
        size <= WINDOW_SIZE - window_offset_,
        error::RuntimeError,
        fmt::format("{} bytes at {:#x} do not fit in one 2 MiB-aligned 2 MiB block.", size, target.addr));

    try {
        target_dev_ = open_device(target_id);
        initiator_dev_ = open_device(initiator_id);
        check(
            tt_tlb_alloc(target_dev_, WINDOW_SIZE, TT_MMIO_CACHE_MODE_UC, &window_),
            fmt::format("Failed to allocate a 2 MiB TLB window on device {}", target_id));
        check(
            tt_device_map_bar(
                target_dev_,
                TT_BAR_MAPPING_RESOURCE0_UC,
                get_architecture_tlbs(tt::ARCH::BLACKHOLE).static_cfg_addr,
                PCIDevice::tlb_config_space_size,
                &tlb_config_),
            fmt::format("Failed to map the TLB configuration registers of device {}", target_id));
        configure(target, ordering);

        uint32_t window_id = 0;
        tt_tlb_get_id(window_, &window_id);
        // Only the requested range is mapped, so the initiator cannot reach the rest of the window.
        const auto bar_offset =
            static_cast<uint32_t>(blackhole::TLB_BASE_2M + window_id * WINDOW_SIZE + window_offset_);
        check(
            tt_device_map_peer_bar(initiator_dev_, target_dev_, 0, bar_offset, static_cast<uint32_t>(size), &address_),
            fmt::format(
                "Failed to map {} bytes at {:#x} of BAR0 of device {} for device {}",
                size,
                bar_offset,
                target_id,
                initiator_id));
    } catch (...) {
        release();
        throw;
    }

    log_debug(
        LogUMD,
        "Device {} reaches {} bytes at {:#x} on core {} of device {} at {:#x}.",
        initiator_id,
        size,
        target.addr,
        target.core_start.str(),
        target_id,
        address_);
}

PciePeerWindow::~PciePeerWindow() {
    log_debug(LogUMD, "Releasing the peer window of device {} at {:#x}.", target_id_, address_);
    release();
}

uint64_t PciePeerWindow::get_address() const { return address_; }

void PciePeerWindow::configure(const TargetIoWindowConfig &target, IoOrdering ordering) {
    check_target(target);
    UMD_ASSERT(
        target.addr % WINDOW_SIZE == window_offset_,
        error::RuntimeError,
        fmt::format(
            "Address {:#x} sits at offset {:#x} of its 2 MiB block, but the peer's mapping starts at offset {:#x}.",
            target.addr,
            target.addr % WINDOW_SIZE,
            window_offset_));

    tt_noc_addr_config_t config{};
    config.addr = target.addr - window_offset_;
    config.x_end = static_cast<uint16_t>(target.core_start.x);
    config.y_end = static_cast<uint16_t>(target.core_start.y);
    config.noc = static_cast<uint8_t>(target.noc.value());
    config.ordering = static_cast<uint8_t>(ordering);
    const ArchitectureTlbs &tlbs = get_architecture_tlbs(tt::ARCH::BLACKHOLE);
    const tlb_static_vc static_vc = tlbs.get_static_vc(target.flags);
    UMD_ASSERT(
        static_vc.static_vc_buddy == 0 && static_vc.static_vc_class == 0,
        error::RuntimeError,
        "The driver cannot set a static VC buddy or class.");
    config.static_vc = static_cast<uint8_t>(static_vc.static_vc);
    check(
        tt_tlb_map(target_dev_, window_, &config),
        fmt::format(
            "Failed to aim a TLB window of device {} at {:#x} on core {}",
            target_id_,
            target.addr,
            target.core_start.str()));

    // The driver posts the configuration write, and the initiator's traffic is not ordered behind it. Poll the
    // window's register over the target's BAR, since a UnicastWrite window must not be read, and compare only the
    // fields set here: the driver owns the rest.
    uint32_t window_id = 0;
    tt_tlb_get_id(window_, &window_id);
    const tlb_configuration layout = tlbs.get_configuration(window_id);
    const tlb_offsets &bits = layout.offset;
    const auto ones = [](uint32_t from, uint32_t to) { return (uint64_t{1} << (to - from)) - 1; };
    tlb_data expected;
    expected.local_offset = config.addr / layout.size;
    expected.x_end = config.x_end;
    expected.y_end = config.y_end;
    expected.noc_sel = config.noc;
    expected.ordering = config.ordering;
    expected.set_static_vc(static_vc);
    tlb_data fields;
    fields.local_offset = ones(bits.local_offset, bits.x_end);
    fields.x_end = ones(bits.x_end, bits.y_end);
    fields.y_end = ones(bits.y_end, bits.x_start);
    fields.noc_sel = ones(bits.noc_sel, bits.mcast);
    fields.ordering = ones(bits.ordering, bits.linked);
    fields.set_static_vc(
        {ones(bits.static_vc, bits.static_vc_buddy),
         ones(bits.static_vc_buddy, bits.static_vc_class),
         ones(bits.static_vc_class, bits.static_vc_class_end)});
    const auto to_words = [&](const tlb_data &data) {
        const auto [lower, upper] = data.apply_offset(bits);
        return std::array<uint32_t, 3>{
            static_cast<uint32_t>(lower), static_cast<uint32_t>(lower >> 32), static_cast<uint32_t>(upper)};
    };
    const std::array<uint32_t, 3> want = to_words(expected);
    const std::array<uint32_t, 3> mask = to_words(fields);
    const volatile uint32_t *reg = reinterpret_cast<const volatile uint32_t *>(
        static_cast<const uint8_t *>(tlb_config_) + window_id * tlbs.cfg_reg_size_bytes);
    std::array<uint32_t, 3> read{};
    const bool landed = utils::poll_until(
        [&]() {
            bool match = true;
            for (size_t i = 0; i < read.size(); i++) {
                read[i] = reg[i];
                match = match && (read[i] & mask[i]) == want[i];
            }
            return match;
        },
        timeout::MMIO_OP_TIMEOUT,
        std::chrono::duration_cast<std::chrono::microseconds>(timeout::MMIO_OP_TIMEOUT),
        std::chrono::microseconds(1));
    UMD_ASSERT(
        landed,
        error::RuntimeError,
        fmt::format(
            "TLB window {} of device {} did not read back its configuration (expected {:#x} {:#x} {:#x} under mask "
            "{:#x} {:#x} {:#x}, read {:#x} {:#x} {:#x}).",
            window_id,
            target_id_,
            want[0],
            want[1],
            want[2],
            mask[0],
            mask[1],
            mask[2],
            read[0],
            read[1],
            read[2]));

    log_debug(
        LogUMD, "Peer window of device {} aims at {:#x} on core {}.", target_id_, target.addr, target.core_start.str());
}

void PciePeerWindow::release() noexcept {
    if (initiator_dev_ != nullptr) {
        tt_device_close(initiator_dev_);
    }
    if (tlb_config_ != nullptr) {
        tt_device_unmap_bar(tlb_config_, PCIDevice::tlb_config_space_size);
    }
    if (window_ != nullptr) {
        tt_tlb_free(target_dev_, window_);
    }
    if (target_dev_ != nullptr) {
        tt_device_close(target_dev_);
    }
}

}  // namespace tt::umd
