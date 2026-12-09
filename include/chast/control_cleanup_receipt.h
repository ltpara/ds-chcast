#pragma once

#include <array>
#include <cstdint>
#include <string>
#include <vector>

namespace chast {

// Sanitized, immutable view of one native cleanup journal snapshot. It carries
// no paths, API payloads, process handles or other native capabilities.
struct ControlRoleReceiptResourceSnapshot {
    std::string session;
    std::string revision;
    uint64_t policy_serial = 0;
    uint64_t id = 0;
    uint32_t kind = 0;
    std::string state;
    std::string evidence_digest;
};

struct ControlRoleReceiptSnapshot {
    uint32_t version = 1;
    std::string subject;
    std::string revision;
    uint64_t policy_serial = 0;
    std::string runtime_id;
    uint64_t sequence = 0;
    std::string source_head;
    std::string state;
    std::vector<ControlRoleReceiptResourceSnapshot> resources;
};

// CRA1 is the signed device-to-native handoff produced only after the tunnel
// agent validates the matching server response over its authenticated API.
struct ControlRoleReceiptAcknowledgement {
    std::string device_id;
    std::array<uint8_t, 32> public_key{};
    std::string subject;
    std::string revision;
    uint64_t policy_serial = 0;
    std::string runtime_id;
    uint64_t sequence = 0;
    std::string source_head;
    std::string state;
    std::string digest;
    uint64_t reported_at_ms = 0;
    bool current = false;
    std::array<uint8_t, 64> signature{};
    std::vector<uint8_t> signed_payload;
    std::string key_fingerprint;
    std::string file_name;
};

bool decode_control_role_receipt_acknowledgement(
    const std::vector<uint8_t>&, const std::string& expected_device_id,
    const std::string& current_device_secret,
    ControlRoleReceiptAcknowledgement*, std::string* error);
bool read_control_role_receipt_acknowledgement(
    const std::wstring& path, const std::string& expected_device_id,
    const std::string& current_device_secret,
    ControlRoleReceiptAcknowledgement*, std::string* error);
bool control_role_receipt_acknowledgement_bytes(
    const ControlRoleReceiptAcknowledgement&, std::vector<uint8_t>*, std::string* error);

// Encodes the exact JSON representation accepted by the Go CanonicalReceipt
// implementation and returns its SHA-256 content address.
bool encode_control_role_receipt(const ControlRoleReceiptSnapshot&,
                                 std::string* canonical,
                                 std::string* digest,
                                 std::string* error);

// Publishes immutable <digest>.json files in a pre-provisioned trusted
// machine-state directory. Existing matching snapshots are idempotent; a
// conflicting file or exhausted queue is retained as an explicit error.
bool publish_control_role_receipts(const std::wstring& directory,
                                   const std::vector<ControlRoleReceiptSnapshot>&,
                                   std::string* error);

}  // namespace chast
