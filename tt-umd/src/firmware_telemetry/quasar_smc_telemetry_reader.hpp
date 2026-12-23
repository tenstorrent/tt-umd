// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <cstdint>
#include <mutex>
#include <optional>
#include <unordered_map>

#include "tt-umd/firmware_telemetry/firmware_telemetry_reader.hpp"
#include "tt-umd/types/noc_id.hpp"

namespace tt::umd {

class DeviceProtocol;

/**
 * Reads the telemetry table an SMC firmware in a Quasar package publishes for the host.
 *
 * The firmware leaves the table's address in the SMC's cold SCRATCH[4] register once the table is
 * complete. The host reaches the SMC by flat system physical address alone, so every access is a
 * single 32-bit control access over NOC0 with no core coordinate, and past that register the reader
 * reads only the SMC's RAM.
 *
 * Tags are the firmware's TelemetryTag values. The table is looked for on first use rather than at
 * construction, and looked for again on every call until the firmware has published it, so a reader
 * built before the firmware runs, or on a device whose SMC runs no firmware, reports every tag as
 * unavailable instead of failing. Once found, which tags the table holds is fixed for the reader's
 * lifetime; values are read from the device on every read_entry.
 *
 * Safe to call from several threads.
 */
class QuasarSmcTelemetryReader : public FirmwareTelemetryReader {
public:
    /**
     * Accesses nothing on the device.
     *
     * @param device_protocol Issues the accesses. Non-owning; must outlive this reader.
     * @param smc_base System physical address of the target SMC's register block.
     */
    QuasarSmcTelemetryReader(DeviceProtocol* device_protocol, uint64_t smc_base);

    /**
     * @param noc_id Ignored: the SMC is reached over NOC0.
     * @throws error::RuntimeError if @p tag is not available, as is_entry_available() reports it.
     */
    uint32_t read_entry(uint8_t tag, [[maybe_unused]] NocId noc_id = NocId::DEFAULT_NOC) override;

    /**
     * @param noc_id Ignored: the SMC is reached over NOC0.
     * @return false while the firmware has published no table or an empty one, when the published
     *         pointer is not word-aligned or its table claims more than 256 entries or would reach
     *         outside the SMC's RAM, and when the table has no entry for @p tag with a value inside
     *         the table.
     */
    bool is_entry_available(uint8_t tag, [[maybe_unused]] NocId noc_id = NocId::DEFAULT_NOC) override;

private:
    /**
     * System physical address of @p tag's value, looking for the table first if it has not been
     * found yet. nullopt if the table is not published or does not hold the tag.
     */
    std::optional<uint64_t> find_value_address(uint8_t tag);

    /** Fills value_addresses_ if the firmware has published a non-empty table inside the SMC's RAM. */
    void locate_table();

    /** Reports a table pointer that names no valid table, once per pointer. */
    void refuse_pointer(uint32_t pointer);

    uint32_t read_word(uint64_t addr);

    DeviceProtocol* device_protocol_;
    uint64_t smc_base_;

    // Guards the lookup and the state below.
    std::mutex mutex_;
    bool table_found_ = false;
    // System physical address of each published tag's value.
    std::unordered_map<uint8_t, uint64_t> value_addresses_;
    // Last table pointer refused as invalid, so each one is reported once.
    uint32_t refused_pointer_ = 0;
};

}  // namespace tt::umd
