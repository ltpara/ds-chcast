#pragma once

#include "win/display_topology.h"
#include <cstdint>
#include <string>
#include <vector>

namespace chast {
struct DisplayPrivacyTopologySemantics {
    display_topology::Snapshot layout;
    // CVD6 stores the CCD monitor device-interface path, not a PnP instance ID.
    std::vector<std::wstring> monitor_interfaces;
};
struct DisplayPrivacyRecoveryVersionSemantics {
    DisplayPrivacyTopologySemantics expected;
    DisplayPrivacyTopologySemantics pending;
    bool has_pending = false;
    int32_t output_delta = 0;
    bool changed = false;
    bool allow_changes = false;
};
struct DisplayPrivacyRecoverySemantics {
    uint32_t format_version = 0;
    bool attachment = false;
    DisplayPrivacyTopologySemantics original;
    DisplayPrivacyRecoveryVersionSemantics selected;
    uint32_t selected_version = 0;
    int32_t outcome = 0;
    bool retained = false;
};
enum class DisplayPrivacyRecoveryPayloadClass { Invalid, LegacyCvd5, Cvd6 };

// Pure decoder for a complete CVD6 RecoveryData payload. It does not read or
// write a journal, query Windows, authenticate CRI1/CRR1/CDB1, or authorize
// recovery. CVD5 and other legacy payloads deliberately remain insufficient.
bool decode_display_privacy_recovery_semantics(const std::vector<uint8_t>& payload,
    DisplayPrivacyRecoverySemantics& semantics, std::string* error);
// Identifies only exact known-size RecoveryData frames. CVD5 is classified as
// legacy evidence without decoding it into a recovery target.
DisplayPrivacyRecoveryPayloadClass classify_display_privacy_recovery_payload(
    const std::vector<uint8_t>& payload);
} // namespace chast
