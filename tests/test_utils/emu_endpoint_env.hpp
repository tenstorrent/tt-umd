// SPDX-FileCopyrightText: © 2026 Tenstorrent Inc.
//
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <cstdint>
#include <cstdlib>
#include <optional>
#include <sstream>
#include <string>

#include "tests/test_utils/fetch_local_files.hpp"
#include "tt-umd/topology/topology_discovery_options.hpp"
#include "tt-umd/types/communication_protocol.hpp"

// The environment of the emulator tests (emu_tests), which reach a Grendel chiplet package at a live
// register endpoint. Exactly one of two variables names the endpoint:
// - TT_UMD_EMU_SERVER=host:port, the AXI command server.
// - TT_UMD_EMU_JTAG_SERVER=host:port, the OpenOCD TCL endpoint. TT_UMD_EMU_JTAG_CHAIN is then the
//   chain position of each bus, in bus order and comma separated ("1,2,0" for mmk on a chained
//   session); unset means position 0 on a one-bus package. TT_UMD_EMU_JTAG_V1=1 selects JTAG2AXI V1;
//   unset selects V2.
// TT_UMD_EMU_SOC_DESC is the package descriptor (default: the one-DRAM-chiplet descriptor); it must match
// the model.
// TT_UMD_EMU_INIT=1 sends INIT, a full model reset on the emulator that drops its bring-up. Set it
// only against a register-map mock server, which has no harts.
// TT_UMD_EMU_DRAM=1 enables the GDDR accesses; the tests read it themselves. Set it only on a model
// whose bring-up trains GDDR: an access to untrained GDDR stalls the testbench AXI master for the
// rest of the session.

namespace tt::umd::test_utils {

inline IODeviceType emu_transport_from_env() {
    return std::getenv("TT_UMD_EMU_JTAG_SERVER") != nullptr ? IODeviceType::JTAG : IODeviceType::AXI;
}

// The endpoint TT_UMD_EMU_JTAG_SERVER or TT_UMD_EMU_SERVER names, or nothing, with the reason in
// `why`, when both or neither are set, or a variable in use does not have the form the file header gives.
inline std::optional<EndpointDiscoveryOptions> emu_endpoint_from_env(std::string& why) {
    if (std::getenv("TT_UMD_EMU_JTAG_SERVER") != nullptr && std::getenv("TT_UMD_EMU_SERVER") != nullptr) {
        why = "TT_UMD_EMU_SERVER and TT_UMD_EMU_JTAG_SERVER are both set; set the one for the transport to test.";
        return std::nullopt;
    }
    const bool jtag = emu_transport_from_env() == IODeviceType::JTAG;
    const std::string variable = jtag ? "TT_UMD_EMU_JTAG_SERVER" : "TT_UMD_EMU_SERVER";
    const char* spec = std::getenv(variable.c_str());
    if (spec == nullptr) {
        why = "Set TT_UMD_EMU_SERVER=host:port, or TT_UMD_EMU_JTAG_SERVER=host:port, to run this test.";
        return std::nullopt;
    }
    const std::string text(spec);
    const size_t colon = text.rfind(':');
    const std::string port = colon == std::string::npos ? "" : text.substr(colon + 1);
    const bool digits = !port.empty() && port.size() <= 5 && port.find_first_not_of("0123456789") == std::string::npos;
    const unsigned long number = digits ? std::stoul(port) : 0;
    if (colon == 0 || number == 0 || number > 65535) {
        why = variable + "='" + text + "' is not host:port with a port from 1 to 65535.";
        return std::nullopt;
    }
    EndpointDiscoveryOptions endpoint;
    endpoint.host = text.substr(0, colon);
    endpoint.port = static_cast<uint16_t>(number);
    if (!jtag) {
        endpoint.skip_init = std::getenv("TT_UMD_EMU_INIT") == nullptr;
        return endpoint;
    }
    if (const char* v1 = std::getenv("TT_UMD_EMU_JTAG_V1")) {
        if (std::string(v1) != "1") {
            why = "TT_UMD_EMU_JTAG_V1='" + std::string(v1) + "' is not 1; unset it for JTAG2AXI V2.";
            return std::nullopt;
        }
        endpoint.jtag2axi_version = Jtag2AxiVersion::V1;
    }
    if (const char* chain = std::getenv("TT_UMD_EMU_JTAG_CHAIN")) {
        // std::getline reports no field after a trailing comma, so the end of the list is checked here.
        const std::string list(chain);
        bool well_formed = !list.empty() && list.back() != ',';
        std::stringstream positions(list);
        std::string position;
        while (well_formed && std::getline(positions, position, ',')) {
            well_formed = !position.empty() && position.size() <= 9 &&
                          position.find_first_not_of("0123456789") == std::string::npos;
            if (well_formed) {
                endpoint.chain_positions.push_back(static_cast<uint32_t>(std::stoul(position)));
            }
        }
        if (!well_formed) {
            why = "TT_UMD_EMU_JTAG_CHAIN='" + list + "' is not a comma-separated list of positions.";
            return std::nullopt;
        }
    }
    return endpoint;
}

inline std::string emu_soc_descriptor_path() {
    if (const char* path = std::getenv("TT_UMD_EMU_SOC_DESC")) {
        return path;
    }
    return get_soc_desc_path("mimir_1x1.yaml");
}

}  // namespace tt::umd::test_utils
