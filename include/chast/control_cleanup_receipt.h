#pragma once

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
