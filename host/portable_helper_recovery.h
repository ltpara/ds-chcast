#pragma once

#include "portable_helper_lifecycle.h"

#include <functional>
#include <map>
#include <set>
#include <vector>

namespace chast::host {

// A versioned, non-secret record in the protected instance directory. Its
// directory/file DACLs are the authorization boundary; the codec is strict so
// truncated or mismatched state cannot name another service or image.
bool encode_portable_helper_recovery_record(
    const PortableHelperServiceSpec& spec, std::vector<uint8_t>* encoded,
    std::string* error);
bool decode_portable_helper_recovery_record(
    const std::vector<uint8_t>& encoded, PortableHelperServiceSpec* spec,
    std::string* error);

bool portable_helper_recovery_record_path(
    const PortableHelperServiceSpec& spec, std::wstring* path,
    std::string* error);
bool portable_helper_recovery_intent_path(
    const PortableHelperInstanceId& instance_id, std::wstring* path,
    std::string* error);
bool write_portable_helper_recovery_record(
    const PortableHelperServiceSpec& spec, std::string* error);
// The intent lives in the protected helper root for the full staged-image
// lifetime. It closes the crash window before recovery.dat exists and remains
// available if final teardown removes recovery.dat but cannot remove the
// instance directory.
bool write_portable_helper_recovery_intent(
    const PortableHelperServiceSpec& spec, std::string* error);
bool read_portable_helper_recovery_record(
    const PortableHelperServiceSpec& expected,
    PortableHelperServiceSpec* actual, std::string* error);
bool read_portable_helper_recovery_record_for_instance(
    const PortableHelperInstanceId& instance_id,
    PortableHelperServiceSpec* actual, std::string* error);
bool read_portable_helper_recovery_intent_for_instance(
    const PortableHelperInstanceId& instance_id,
    PortableHelperServiceSpec* actual, std::string* error);
bool remove_portable_helper_recovery_record(
    const PortableHelperServiceSpec& expected, std::string* error);
bool remove_portable_helper_recovery_intent(
    const PortableHelperServiceSpec& expected, std::string* error);
bool remove_portable_helper_recovery_temporary(
    const PortableHelperServiceSpec& expected, std::string* error);

namespace detail {

using PortableHelperCleanupAction =
    std::function<bool(std::string* error)>;
using PortableHelperRecoveryFileAction = std::function<bool(
    const std::wstring& path, std::string* error)>;
using PortableHelperRecoveryFileHardenAction = std::function<bool(
    const std::wstring& path, void* open_file_handle, std::string* error)>;

// Shared durable file primitives used by production and isolated filesystem
// tests. Production supplies machine-state ACL hardening/trust checks; tests
// may inject those policy actions while exercising the actual file/rename and
// codec path in a temporary directory.
bool persist_portable_helper_recovery_file(
    const PortableHelperServiceSpec& spec, const std::wstring& final_path,
    const std::wstring& temporary_path,
    const PortableHelperRecoveryFileHardenAction& harden_temporary,
    const PortableHelperRecoveryFileAction& verify_final,
    std::string* error);
bool load_portable_helper_recovery_file(
    const std::wstring& path, PortableHelperServiceSpec* actual,
    const PortableHelperRecoveryFileAction& verify_file,
    std::string* error);

using PortableHelperDirectoryAbsentCheck = std::function<bool(
    const std::wstring& directory, bool* absent, std::string* error)>;

// Removes the durable recovery record only for the final directory removal.
// If directory removal fails, the record is restored so a later lifecycle
// retry can still identify and clean this instance.
bool remove_recovery_record_then_directory(
    const std::wstring& directory,
    const PortableHelperCleanupAction& remove_record,
    const PortableHelperCleanupAction& remove_directory,
    const PortableHelperDirectoryAbsentCheck& directory_is_absent,
    const PortableHelperCleanupAction& restore_record,
    std::string* error);

// A concurrent cleanup may remove the instance directory after its image was
// deleted. Remove the root intent only after the directory is confirmed absent.
bool remove_recovery_intent_after_directory_absent(
    const std::wstring& directory, bool intent_present,
    const PortableHelperDirectoryAbsentCheck& directory_is_absent,
    const PortableHelperCleanupAction& remove_intent, std::string* error);

// An interrupted atomic write may leave its temporary file before its DACL is
// hardened. In the already trusted parent directory, harden the file first,
// revalidate it, then remove it. A live writer's exclusive sharing prevents
// this sequence and leaves the candidate pending for a later scan.
bool harden_and_remove_interrupted_recovery_file(
    const std::wstring& path,
    const PortableHelperRecoveryFileAction& harden_file,
    const PortableHelperRecoveryFileAction& verify_file,
    const PortableHelperRecoveryFileAction& remove_file,
    std::string* error);

}  // namespace detail

struct PortableHelperRecoveryReport {
  size_t inspected = 0;
  size_t active = 0;
  size_t cleaned = 0;
  size_t pending = 0;
  size_t invalid = 0;
  bool interrupted = false;
  std::vector<std::string> details;
};

using PortableHelperRecoveryContinueCheck = std::function<bool()>;

namespace detail {

enum class PortableHelperRecoveryRecordState {
  Missing,
  Valid,
  Invalid,
  Unavailable,
};

using PortableHelperRecoveryRecordCheck = std::function<
    PortableHelperRecoveryRecordState(
        const PortableHelperInstanceId& instance_id,
        const PortableHelperServiceSpec* expected,
        PortableHelperServiceSpec* actual, std::string* detail)>;

struct PortableHelperRecoveryIntentTemporary {
  std::wstring key;
  std::wstring path;
};

struct PortableHelperRecoveryRootEntries {
  std::map<std::wstring, PortableHelperInstanceId> directories;
  std::map<std::wstring, PortableHelperServiceSpec> intents;
  std::set<std::wstring> invalid_intents;
  std::vector<PortableHelperRecoveryIntentTemporary> intent_temporaries;
  PortableHelperRecoveryReport report;
};

using PortableHelperRecoveryIntentReader = std::function<bool(
    const PortableHelperInstanceId& instance_id,
    PortableHelperServiceSpec* intent, std::string* error)>;

// Enumerates one already-validated recovery root. Production validates the
// ProgramData ACL before calling this; the root parameter allows isolated
// filesystem fixtures to exercise real Win32 directory enumeration.
bool enumerate_portable_helper_recovery_root(
    const std::wstring& helper_root,
    const PortableHelperRecoveryIntentReader& read_intent,
    const PortableHelperRecoveryContinueCheck& should_continue,
    PortableHelperRecoveryRootEntries* entries, std::string* error);

using PortableHelperRecoveryTemporaryCleanup =
    std::function<bool(const std::wstring& path, std::string* error)>;

// Reconciles the names found in the protected root without performing file or
// SCM operations. Kept separate so recovery selection can be fault-injected
// without touching the machine-wide ProgramData tree.
bool select_portable_helper_recovery_records(
    const std::map<std::wstring, PortableHelperInstanceId>& directories,
    const std::map<std::wstring, PortableHelperServiceSpec>& intents,
    const std::set<std::wstring>& invalid_intents,
    const PortableHelperRecoveryRecordCheck& check_record,
    std::vector<PortableHelperServiceSpec>* records,
    PortableHelperRecoveryReport* report, std::string* error,
    const PortableHelperRecoveryContinueCheck& should_continue = {});

// Only stale intent temporaries with neither their final intent nor instance
// directory are eligible for removal. The operation is injected for isolated
// tests and production still validates the protected file before deleting it.
bool cleanup_stale_portable_helper_intent_temporaries(
    const std::vector<PortableHelperRecoveryIntentTemporary>& temporaries,
    const std::set<std::wstring>& directory_keys,
    const std::set<std::wstring>& intent_keys,
    const PortableHelperRecoveryTemporaryCleanup& cleanup,
    PortableHelperRecoveryReport* report, size_t* removed,
    std::string* error,
    const PortableHelperRecoveryContinueCheck& should_continue = {});

}  // namespace detail

using PortableHelperParentLivenessCheck = std::function<bool(
    const PortableHelperProcessIdentity& expected, bool* alive,
    std::string* error)>;
// Processes already validated records. An exact, live parent keeps its
// service; an exited/replaced parent triggers verified stop/delete/image
// cleanup. Individual failures are recorded and do not abort later instances.
bool recover_portable_helper_records(
    const std::vector<PortableHelperServiceSpec>& records,
    const PortableHelperParentLivenessCheck& parent_is_alive,
    PortableHelperServiceBackend& backend,
    PortableHelperRecoveryReport* report, std::string* error,
    const PortableHelperRecoveryContinueCheck& should_continue = {});

// Requires an elevated administrator or SYSTEM token. Scans only the
// protected ProgramData\Chast\PortableHelper instance root.
bool scan_and_recover_portable_helper_instances(
    PortableHelperServiceBackend& backend,
    PortableHelperRecoveryReport* report, std::string* error,
    const PortableHelperRecoveryContinueCheck& should_continue = {});

}  // namespace chast::host
