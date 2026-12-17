// SPDX-FileCopyrightText: © 2025 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#include "tt-umd/pcie/silicon_tlb_window.hpp"

#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <csetjmp>
#include <csignal>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <functional>
#include <memory>
#include <utility>

#include "device_memcpy.hpp"
#include "pcie/tlb_window_common.hpp"
#include "tt-umd/arch/architecture_tlbs.hpp"
#include "tt-umd/pcie/pci_device.hpp"
#include "tt-umd/pcie/tlb_handle.hpp"
#include "tt-umd/types/arch.hpp"
#include "tt-umd/utils/error.hpp"

namespace tt::umd {

static thread_local sigjmp_buf point __attribute__((tls_model("initial-exec")));
static thread_local volatile sig_atomic_t jump_set __attribute__((tls_model("initial-exec"))) = 0;

void sigbus_handler(int sig) {
    if (jump_set) {
        siglongjmp(point, 1);
    } else {
        _exit(sig);
    }
}

struct ScopedJumpGuard {
    ScopedJumpGuard() {
        jump_set = 1;
        std::atomic_signal_fence(std::memory_order_seq_cst);
    }

    ~ScopedJumpGuard() {
        std::atomic_signal_fence(std::memory_order_seq_cst);
        jump_set = 0;
    }
};

/* static */ void SiliconTlbWindow::set_sigbus_safe_handler(bool set_safe_handler) {
    if (set_safe_handler) {
        struct sigaction sa;
        sa.sa_handler = sigbus_handler;
        sigemptyset(&sa.sa_mask);
        // SA_NODEFER: Don't block SIGBUS after we longjmp out.
        sa.sa_flags = SA_NODEFER;

        if (sigaction(SIGBUS, &sa, nullptr) == -1) {
            perror("sigaction");
            _exit(1);
        }
        return;
    }
    signal(SIGBUS, SIG_DFL);
}

SiliconTlbWindow::SiliconTlbWindow(std::unique_ptr<TlbHandle> handle, const tlb_data config, IoSafety io_safety) :
    tlb_handle_(std::move(handle)), io_safety_(io_safety) {
    offset_from_aligned_addr_ = configure_tlb_aligned(*tlb_handle_, config);
    update_io_timeout_callback();
}

void SiliconTlbWindow::set_io_timeout_hang_check(const std::function<bool(NocId)> &hang_check) {
    hang_check_ = hang_check;
    update_io_timeout_callback();
}

void SiliconTlbWindow::update_io_timeout_callback() {
    if (!hang_check_) {
        // No hang check wired: default to treating every overrun as a false alarm so a bare per-op
        // timeout never aborts on time alone. Without a detector there is nothing to distinguish a slow
        // op from a hung one, and aborting on time alone produces false-positive NOC hangs (see #2981).
        // The probe window relies on this: it reads the value out and lets is_noc_hung() judge it against
        // HANG_READ_VALUE, rather than inferring a hang from a probe-read timeout.
        io_timeout_callback_ = []() -> bool { return true; };
        return;
    }
    // The live TLB config's noc_sel is whatever the last (re)configure selected, so it identifies the
    // in-flight op's NOC. is_false_alarm semantics (OpTimeoutGuard): healthy NOC => true (ignore the
    // overrun), hung NOC => false (confirm it and abort with DeviceTimeoutError).
    const NocId noc = static_cast<NocId>(handle_ref().get_config().noc_sel);
    auto hang_check = hang_check_;
    io_timeout_callback_ = [hang_check, noc]() -> bool { return !hang_check(noc); };
}

template <typename Access>
void SiliconTlbWindow::access_mapped(uint64_t offset, size_t size, size_t unit_size, const Access &access) {
    validate(offset, size);
    access_tlb_mapping(
        *tlb_handle_, tlb_handle_->get_config().local_offset, get_total_offset(offset), size, unit_size, access);
}

void SiliconTlbWindow::write16_impl(uint64_t offset, uint16_t value) {
    access_mapped(offset, sizeof(value), sizeof(value), [&](uint64_t mapping_offset, size_t, size_t) {
        write16_to_device(tlb_handle_->get_base() + mapping_offset, value, io_timeout_callback_);
    });
}

uint16_t SiliconTlbWindow::read16_impl(uint64_t offset) {
    uint16_t value = 0;
    access_mapped(offset, sizeof(value), sizeof(value), [&](uint64_t mapping_offset, size_t, size_t) {
        value = read16_from_device(tlb_handle_->get_base() + mapping_offset, io_timeout_callback_);
    });
    return value;
}

void SiliconTlbWindow::write32_impl(uint64_t offset, uint32_t value) {
    access_mapped(offset, sizeof(value), sizeof(value), [&](uint64_t mapping_offset, size_t, size_t) {
        write32_to_device(tlb_handle_->get_base() + mapping_offset, value, io_timeout_callback_);
    });
}

uint32_t SiliconTlbWindow::read32_impl(uint64_t offset) {
    uint32_t value = 0;
    access_mapped(offset, sizeof(value), sizeof(value), [&](uint64_t mapping_offset, size_t, size_t) {
        value = read32_from_device(tlb_handle_->get_base() + mapping_offset, io_timeout_callback_);
    });
    return value;
}

void SiliconTlbWindow::write64_impl(uint64_t offset, uint64_t value) {
    access_mapped(offset, sizeof(value), sizeof(value), [&](uint64_t mapping_offset, size_t, size_t) {
        write64_to_device(tlb_handle_->get_base() + mapping_offset, value, io_timeout_callback_);
    });
}

uint64_t SiliconTlbWindow::read64_impl(uint64_t offset) {
    uint64_t value = 0;
    access_mapped(offset, sizeof(value), sizeof(value), [&](uint64_t mapping_offset, size_t, size_t) {
        value = read64_from_device(tlb_handle_->get_base() + mapping_offset, io_timeout_callback_);
    });
    return value;
}

void SiliconTlbWindow::write_register_impl(uint64_t offset, const void *data, size_t size) {
    access_mapped(offset, size, sizeof(uint32_t), [&](uint64_t mapping_offset, size_t piece_start, size_t piece_size) {
        auto *dst = reinterpret_cast<volatile uint32_t *>(tlb_handle_->get_base() + mapping_offset);
        auto *src = reinterpret_cast<const uint32_t *>(static_cast<const uint8_t *>(data) + piece_start);
        write_regs(dst, src, piece_size / sizeof(uint32_t), io_timeout_callback_);
    });
}

void SiliconTlbWindow::read_register_impl(uint64_t offset, void *data, size_t size) {
    access_mapped(offset, size, sizeof(uint32_t), [&](uint64_t mapping_offset, size_t piece_start, size_t piece_size) {
        auto *src = tlb_handle_->get_base() + mapping_offset;
        auto *dst = static_cast<uint8_t *>(data) + piece_start;
        read_regs(src, piece_size / sizeof(uint32_t), dst, io_timeout_callback_);
    });
}

void SiliconTlbWindow::write_block_impl(uint64_t offset, const void *data, size_t size) {
    access_mapped(offset, size, 1, [&](uint64_t mapping_offset, size_t piece_start, size_t piece_size) {
        auto *dst = reinterpret_cast<volatile uint32_t *>(tlb_handle_->get_base() + mapping_offset);
        const auto *src = static_cast<const uint8_t *>(data) + piece_start;
        if (tlb_handle_->get_arch() == tt::ARCH::WORMHOLE_B0) {
            memcpy_to_device((void *)dst, src, piece_size, io_timeout_callback_);
        } else {
            umd::memcpy_to_device(dst, src, piece_size, io_timeout_callback_);
        }
    });
}

void SiliconTlbWindow::read_block_impl(uint64_t offset, void *data, size_t size) {
    access_mapped(offset, size, 1, [&](uint64_t mapping_offset, size_t piece_start, size_t piece_size) {
        const volatile void *src = tlb_handle_->get_base() + mapping_offset;
        auto *dst = static_cast<uint8_t *>(data) + piece_start;
        if (tlb_handle_->get_arch() == tt::ARCH::WORMHOLE_B0) {
            memcpy_from_device(dst, src, piece_size, io_timeout_callback_);
        } else {
            umd::memcpy_from_device(dst, src, piece_size, io_timeout_callback_);
        }
    });
}

// A fault here updates nothing (the handle assigns tlb_config_ only after the write lands), and every
// transfer reconfigures first, so a half-written window is always fully rewritten before it is used.
void SiliconTlbWindow::configure_impl(const tlb_data &new_config) {
    offset_from_aligned_addr_ = configure_tlb_aligned(*tlb_handle_, new_config);
    update_io_timeout_callback();
}

void SiliconTlbWindow::memcpy_from_device(
    void *dest, const volatile void *src, std::size_t num_bytes, const std::function<bool()> &on_timeout) {
    using copy_t = std::uint32_t;

    // Start by aligning the source (device) pointer.
    const volatile copy_t *sp;

    std::uintptr_t src_addr = reinterpret_cast<std::uintptr_t>(src);
    unsigned int src_misalignment = src_addr % sizeof(copy_t);

    if (src_misalignment != 0) {
        sp = reinterpret_cast<copy_t *>(src_addr - src_misalignment);

        copy_t tmp;
        umd::memcpy_from_device(&tmp, sp, sizeof(tmp), on_timeout);
        sp++;

        auto leading_len = std::min(sizeof(tmp) - src_misalignment, num_bytes);
        memcpy(dest, reinterpret_cast<char *>(&tmp) + src_misalignment, leading_len);
        num_bytes -= leading_len;
        dest = static_cast<char *>(dest) + leading_len;

    } else {
        sp = static_cast<const volatile copy_t *>(src);
    }

    // Copy the source-aligned middle using non-overlapping wide loads.
    std::size_t num_words = num_bytes / sizeof(copy_t);
    std::size_t middle_bytes = num_words * sizeof(copy_t);
    umd::memcpy_from_device(dest, sp, middle_bytes, on_timeout);

    auto *dp = static_cast<char *>(dest) + middle_bytes;
    sp += num_words;

    // Finally copy any sub-word trailer.
    auto trailing_len = num_bytes % sizeof(copy_t);
    if (trailing_len != 0) {
        copy_t tmp;
        umd::memcpy_from_device(&tmp, sp, sizeof(tmp), on_timeout);
        memcpy(dp, &tmp, trailing_len);
    }
}

void SiliconTlbWindow::memcpy_to_device(
    void *dest, const void *src, std::size_t num_bytes, const std::function<bool()> &on_timeout) {
    using copy_t = std::uint32_t;

    // Start by aligning the destination (device) pointer. If needed, do RMW to fix up the
    // first partial word.
    volatile copy_t *dp;

    std::uintptr_t dest_addr = reinterpret_cast<std::uintptr_t>(dest);
    unsigned int dest_misalignment = dest_addr % sizeof(copy_t);

    if (dest_misalignment != 0) {
        // Read-modify-write for the first dest element.
        dp = reinterpret_cast<copy_t *>(dest_addr - dest_misalignment);

        copy_t tmp;
        umd::memcpy_from_device(&tmp, dp, sizeof(tmp), on_timeout);

        auto leading_len = std::min(sizeof(tmp) - dest_misalignment, num_bytes);

        memcpy(reinterpret_cast<char *>(&tmp) + dest_misalignment, src, leading_len);
        num_bytes -= leading_len;
        src = static_cast<const char *>(src) + leading_len;

        umd::memcpy_to_device(dp, &tmp, sizeof(tmp), on_timeout);
        dp++;

    } else {
        dp = static_cast<copy_t *>(dest);
    }

    // Copy the destination-aligned middle using non-overlapping wide stores.
    std::size_t num_words = num_bytes / sizeof(copy_t);
    std::size_t middle_bytes = num_words * sizeof(copy_t);
    umd::memcpy_to_device(dp, src, middle_bytes, on_timeout);

    dp += num_words;
    auto *sp = static_cast<const char *>(src) + middle_bytes;

    // Finally copy any sub-word trailer, again RMW on the destination.
    auto trailing_len = num_bytes % sizeof(copy_t);
    if (trailing_len != 0) {
        copy_t tmp;
        umd::memcpy_from_device(&tmp, dp, sizeof(tmp), on_timeout);

        memcpy(&tmp, sp, trailing_len);

        umd::memcpy_to_device(dp, &tmp, sizeof(tmp), on_timeout);
    }
}

void SiliconTlbWindow::write_regs(
    volatile uint32_t *dest, const uint32_t *src, size_t word_len, const std::function<bool()> &on_timeout) {
    while (word_len-- != 0) {
        write32_to_device(dest++, *src++, on_timeout);
    }
}

void SiliconTlbWindow::read_regs(void *src_reg, size_t word_len, void *data, const std::function<bool()> &on_timeout) {
    auto *src = static_cast<const volatile uint32_t *>(src_reg);
    auto *dest = reinterpret_cast<uint32_t *>(data);

    while (word_len-- != 0) {
        uint32_t temp = read32_from_device(src++, on_timeout);
        memcpy(dest++, &temp, sizeof(temp));
    }
}

template <typename Func, typename... Args>
decltype(auto) SiliconTlbWindow::execute_safe(Func &&func, Args &&...args) {
    if (sigsetjmp(point, 1) == 0) {
        ScopedJumpGuard guard;
        return std::invoke(std::forward<Func>(func), this, std::forward<Args>(args)...);
    } else {
        std::atomic_signal_fence(std::memory_order_seq_cst);
        jump_set = 0;
        throw error::SigbusError("SIGBUS signal detected: Device access failed.");
    }
}

void SiliconTlbWindow::write16(uint64_t offset, uint16_t value) {
    if (io_safety_ == IoSafety::Enabled) {
        execute_safe(&SiliconTlbWindow::write16_impl, offset, value);
        return;
    }
    write16_impl(offset, value);
}

uint16_t SiliconTlbWindow::read16(uint64_t offset) {
    if (io_safety_ == IoSafety::Enabled) {
        return execute_safe(&SiliconTlbWindow::read16_impl, offset);
    }
    return read16_impl(offset);
}

void SiliconTlbWindow::write32(uint64_t offset, uint32_t value) {
    if (io_safety_ == IoSafety::Enabled) {
        execute_safe(&SiliconTlbWindow::write32_impl, offset, value);
        return;
    }
    write32_impl(offset, value);
}

uint32_t SiliconTlbWindow::read32(uint64_t offset) {
    if (io_safety_ == IoSafety::Enabled) {
        return execute_safe(&SiliconTlbWindow::read32_impl, offset);
    }
    return read32_impl(offset);
}

void SiliconTlbWindow::write64(uint64_t offset, uint64_t value) {
    if (io_safety_ == IoSafety::Enabled) {
        execute_safe(&SiliconTlbWindow::write64_impl, offset, value);
        return;
    }
    write64_impl(offset, value);
}

uint64_t SiliconTlbWindow::read64(uint64_t offset) {
    if (io_safety_ == IoSafety::Enabled) {
        return execute_safe(&SiliconTlbWindow::read64_impl, offset);
    }
    return read64_impl(offset);
}

void SiliconTlbWindow::write_register(uint64_t offset, const void *data, size_t size) {
    if (io_safety_ == IoSafety::Enabled) {
        execute_safe(&SiliconTlbWindow::write_register_impl, offset, data, size);
        return;
    }
    write_register_impl(offset, data, size);
}

void SiliconTlbWindow::read_register(uint64_t offset, void *data, size_t size) {
    if (io_safety_ == IoSafety::Enabled) {
        execute_safe(&SiliconTlbWindow::read_register_impl, offset, data, size);
        return;
    }
    read_register_impl(offset, data, size);
}

void SiliconTlbWindow::write_block(uint64_t offset, const void *data, size_t size) {
    if (io_safety_ == IoSafety::Enabled) {
        execute_safe(&SiliconTlbWindow::write_block_impl, offset, data, size);
        return;
    }
    write_block_impl(offset, data, size);
}

void SiliconTlbWindow::read_block(uint64_t offset, void *data, size_t size) {
    if (io_safety_ == IoSafety::Enabled) {
        execute_safe(&SiliconTlbWindow::read_block_impl, offset, data, size);
        return;
    }
    read_block_impl(offset, data, size);
}

void SiliconTlbWindow::configure(const tlb_data &new_config) {
    if (io_safety_ == IoSafety::Enabled) {
        execute_safe(&SiliconTlbWindow::configure_impl, new_config);
        return;
    }
    configure_impl(new_config);
}

void SiliconTlbWindow::write_aligned(uint64_t offset, const void *data, size_t size) {
    validate_tlb_window_aligned(offset, size, "write_aligned");
    write_register(offset, data, size);
}

void SiliconTlbWindow::read_aligned(uint64_t offset, void *data, size_t size) {
    validate_tlb_window_aligned(offset, size, "read_aligned");
    read_register(offset, data, size);
}

void SiliconTlbWindow::configure(const TargetIoWindowConfig &config) {
    configure(config, default_tlb_ordering(carries_ordering()));
}

void SiliconTlbWindow::configure(const TargetIoWindowConfig &config, IoOrdering ordering) {
    const tlb_data tlb_config =
        make_tlb_config(tlb_handle_->get_arch(), config, ordering, supported_window_flags(), carries_ordering());
    window_flags_ = config.flags & ~WindowFlags::DirectionMask;
    // Through the tlb_data overload, so the safe-I/O guard and the timeout hang check's NOC apply here too.
    configure(tlb_config);
}

TargetIoWindowConfig SiliconTlbWindow::get_target_config() const {
    return make_target_config(tlb_handle_->get_config(), get_base_address(), window_flags_);
}

IoOrdering SiliconTlbWindow::get_io_ordering() const { return get_tlb_ordering(tlb_handle_->get_config()); }

size_t SiliconTlbWindow::get_size() const { return tlb_handle_->get_size(); }

HostMemoryCaching SiliconTlbWindow::get_memory_caching_type() const {
    return get_tlb_memory_caching(tlb_handle_->get_tlb_mapping());
}

TlbHandle &SiliconTlbWindow::handle_ref() const { return *tlb_handle_; }

uint64_t SiliconTlbWindow::get_base_address() const {
    return tlb_handle_->get_config().local_offset + offset_from_aligned_addr_;
}

void SiliconTlbWindow::validate(uint64_t offset, size_t size) const {
    validate_tlb_window_range(offset, size, get_size());
}

uint64_t SiliconTlbWindow::get_total_offset(uint64_t offset) const { return offset + offset_from_aligned_addr_; }

WindowFlags SiliconTlbWindow::supported_window_flags() const {
    // Snoop is not among the AXI transaction attributes the entries carry, so it is never advertised.
    return get_architecture_tlbs(handle_ref().get_arch()).carries_axi_attributes ? WindowFlags::NonCacheable
                                                                                 : WindowFlags::None;
}

bool SiliconTlbWindow::carries_ordering() const {
    return get_architecture_tlbs(handle_ref().get_arch()).carries_ordering;
}

}  // namespace tt::umd
