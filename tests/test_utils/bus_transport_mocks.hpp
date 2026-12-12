// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <map>
#include <memory>
#include <stdexcept>
#include <string>
#include <tuple>
#include <vector>

#include "tt_device/protocol/bus_transport.hpp"

namespace tt::umd::test_utils {

// One call a bus transport received.
struct BusTransfer {
    bool write;
    uint64_t local_address;
    size_t size;

    bool operator==(const BusTransfer& other) const {
        return std::tie(write, local_address, size) == std::tie(other.write, other.local_address, other.size);
    }
};

// A chiplet bus backed by a byte map that reads as zero where nothing was written, recording every
// transfer it receives. With `failure` set, every transfer throws it as a std::runtime_error instead.
class MemoryBusTransport : public BusTransport {
public:
    void read(uint64_t local_address, void* data, size_t size) override {
        transfers.push_back({false, local_address, size});
        fail_if_asked();
        auto* out = static_cast<uint8_t*>(data);
        for (size_t i = 0; i < size; ++i) {
            const auto byte = bytes.find(local_address + i);
            out[i] = byte == bytes.end() ? uint8_t{0} : byte->second;
        }
    }

    void write(uint64_t local_address, const void* data, size_t size) override {
        transfers.push_back({true, local_address, size});
        fail_if_asked();
        const auto* in = static_cast<const uint8_t*>(data);
        for (size_t i = 0; i < size; ++i) {
            bytes[local_address + i] = in[i];
        }
    }

    uint32_t word(uint64_t local_address) const { return static_cast<uint32_t>(value(local_address, 4)); }

    uint64_t dword(uint64_t local_address) const { return value(local_address, 8); }

    bool holds(uint64_t local_address) const { return bytes.count(local_address) != 0; }

    std::map<uint64_t, uint8_t> bytes;
    std::vector<BusTransfer> transfers;
    std::string failure;

private:
    void fail_if_asked() const {
        if (!failure.empty()) {
            throw std::runtime_error(failure);
        }
    }

    uint64_t value(uint64_t local_address, size_t size) const {
        uint64_t result = 0;
        for (size_t i = 0; i < size; ++i) {
            const auto byte = bytes.find(local_address + i);
            if (byte != bytes.end()) {
                result |= uint64_t{byte->second} << (8 * i);
            }
        }
        return result;
    }
};

// `count` memory buses to hand to a router or a factory result, with `observers` left pointing at
// them in the same order.
inline std::vector<std::unique_ptr<BusTransport>> make_memory_buses(
    size_t count, std::vector<MemoryBusTransport*>& observers) {
    std::vector<std::unique_ptr<BusTransport>> buses;
    observers.clear();
    for (size_t i = 0; i < count; ++i) {
        auto bus = std::make_unique<MemoryBusTransport>();
        observers.push_back(bus.get());
        buses.push_back(std::move(bus));
    }
    return buses;
}

}  // namespace tt::umd::test_utils
