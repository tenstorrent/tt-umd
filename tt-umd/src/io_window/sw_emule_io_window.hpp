// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <cstddef>
#include <cstdint>

#include "tt-umd/io_window/io_window.hpp"
#include "tt-umd/types/io_window_config.hpp"
#include "tt-umd/types/noc_id.hpp"
#include "tt-umd/types/xy_pair.hpp"

namespace tt::umd {

class SWEmuleDeviceMemory;

// A window onto one core of an emulated chip. Nothing is mapped behind it: each access is a store into the chip's
// memory, so a 32-bit store lands whole and the core sees it as a host write. Like a TLB window, an access past the
// window's end throws instead of reaching the memory beyond it.
class SWEmuleIoWindow final : public IoWindow {
public:
    SWEmuleIoWindow(
        SWEmuleDeviceMemory& memory,
        const TargetIoWindowConfig& target,
        const HostIoWindowConfig& host,
        IoOrdering ordering);

    void write_block(uint64_t offset, const void* data, size_t size) override { write(offset, data, size); }

    void read_block(uint64_t offset, void* data, size_t size) override { read(offset, data, size); }

    void write16(uint64_t offset, uint16_t value) override { write(offset, &value, sizeof(value)); }

    uint16_t read16(uint64_t offset) override { return load<uint16_t>(offset); }

    void write32(uint64_t offset, uint32_t value) override { write(offset, &value, sizeof(value)); }

    uint32_t read32(uint64_t offset) override { return load<uint32_t>(offset); }

    void write64(uint64_t offset, uint64_t value) override { write(offset, &value, sizeof(value)); }

    uint64_t read64(uint64_t offset) override { return load<uint64_t>(offset); }

    void write_aligned(uint64_t offset, const void* data, size_t size) override { write(offset, data, size); }

    void read_aligned(uint64_t offset, void* data, size_t size) override { read(offset, data, size); }

    void configure(const TargetIoWindowConfig& config) override { configure(config, IoOrdering::STRICT); }

    // Every emulated store is ordered, so a relaxed window is served as a strict one; it still reports the ordering
    // it was asked for.
    void configure(const TargetIoWindowConfig& config, IoOrdering ordering) override;

    TargetIoWindowConfig get_target_config() const override { return target_; }

    IoOrdering get_io_ordering() const override { return ordering_; }

    size_t get_size() const override { return host_.size; }

    HostMemoryCaching get_memory_caching_type() const override { return host_.mapping; }

private:
    void validate(uint64_t offset, size_t size) const;
    void write(uint64_t offset, const void* data, size_t size);
    void read(uint64_t offset, void* data, size_t size);

    template <typename T>
    T load(uint64_t offset) {
        T value{};
        read(offset, &value, sizeof(value));
        return value;
    }

    SWEmuleDeviceMemory& memory_;
    HostIoWindowConfig host_;
    TargetIoWindowConfig target_{};
    IoOrdering ordering_ = IoOrdering::STRICT;
    NocId noc_ = NocId::DEFAULT_NOC;
};

}  // namespace tt::umd
