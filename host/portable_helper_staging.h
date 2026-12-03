#pragma once

#include "portable_helper_lifecycle.h"

#include <functional>
#include <string>
#include <string_view>
#include <vector>

namespace chast::host {

// Copies the currently running, elevated host image into this instance's
// protected ProgramData directory and returns the matching service spec.
// This performs filesystem mutations and must only run after local elevation
// approval; it does not create or start an SCM service.
bool stage_portable_helper_service_image(
    PortableHelperServiceSpec* spec, std::string* error);

// Stages the same trusted image under a caller-selected, already-authorized
// instance ID. This binds the installed service name and recovery record to
// the instance scope captured by a local approval gate. The ID is still
// validated and the instance directory is created exclusively.
bool stage_portable_helper_service_image_for_instance(
    const PortableHelperInstanceId& instance_id,
    PortableHelperServiceSpec* spec, std::string* error);

// Release authenticity is a project-owned Ed25519 signature over a canonical
// manifest, not an Authenticode certificate. The manifest must be exactly:
//
//   chast-release-manifest-v1\n
//   key_id=<16 lowercase hex>\n
//   name=<release file name>\n
//   version=<version>\n
//   size=<decimal bytes>\n
//   sha256=<64 lowercase hex>\n
//   build_id=<build identifier>\n
//
// The signature covers the manifest bytes verbatim and is stored as unpadded
// base64url in the adjacent signature file. Production pins one or more
// public key/key id pairs at configure time; a manifest is accepted only when
// its key id matches one pin and that pin verifies the signature. An empty pin
// set keeps staging disabled.
inline constexpr wchar_t kPortableHelperReleaseManifestName[] =
    L"chast-release.manifest";
inline constexpr wchar_t kPortableHelperReleaseSignatureName[] =
    L"chast-release.manifest.sig";

struct PortableHelperReleasePin {
  std::string public_key;
  std::string key_id;
};

// Parses a comma-separated key_id:public_key rotation set and combines it with
// the optional legacy single pair. Exposed for regression tests; production
// callers use the pins compiled in by CMake.
bool parse_portable_helper_release_pins(
    std::string_view key_set, std::string_view legacy_public_key,
    std::string_view legacy_key_id,
    std::vector<PortableHelperReleasePin>* pins, std::string* error);

std::wstring portable_helper_release_manifest_path(
    const std::wstring& image_directory);
std::wstring portable_helper_release_signature_path(
    const std::wstring& image_directory);

// Verifies the manifest signature against the pin named by the manifest key
// id, the manifest name, and the exact size/SHA-256 of the image.
// `require_image_name` also requires the image file name to equal the release
// name; staged copies intentionally use their instance-specific file name and
// pass false. Every pin must be well formed and derived from its own public
// key, so a misconfigured rotation entry fails closed.
bool verify_portable_helper_release(
    const std::wstring& image_path, const std::wstring& manifest_path,
    const std::wstring& signature_path,
    const std::vector<PortableHelperReleasePin>& pins,
    std::string_view expected_release_name, bool require_image_name,
    std::string* error);

// Single-pin compatibility wrapper for callers that already hold one pin.
bool verify_portable_helper_release(
    const std::wstring& image_path, const std::wstring& manifest_path,
    const std::wstring& signature_path, std::string_view expected_public_key,
    std::string_view expected_key_id, std::string_view expected_release_name,
    bool require_image_name, std::string* error);

bool verify_configured_portable_helper_release(
    const std::wstring& image_path, bool require_image_name,
    std::string* error);

// The staging source must additionally live under Program Files. This prevents
// a portable/user-writable copy from claiming to be the installed release.
bool verify_configured_portable_helper_source_release(
    const std::wstring& image_path, std::string* error);

namespace detail {

using PortableHelperStagingStep =
    std::function<bool(std::string* error)>;
using PortableHelperStagingRollback = std::function<bool(
    bool recovery_record_written, std::string* error)>;

// Runs the staging transaction in recovery-safe order: persist a root-level
// owner intent, create the exclusive instance directory, persist its record,
// then copy and validate the image. The intent remains after successful stage
// until final instance cleanup. Failures invoke rollback; durable ownership
// artifacts must remain if cleanup is incomplete.
bool run_portable_helper_staging_transaction(
    const PortableHelperStagingStep& write_recovery_intent,
    const PortableHelperStagingStep& create_directory,
    const PortableHelperStagingStep& write_recovery_record,
    const PortableHelperStagingStep& copy_image,
    const PortableHelperStagingStep& validate_image,
    const PortableHelperStagingRollback& rollback,
    std::string* error);

// Internal copy primitive exposed for isolated temp-directory regression
// tests. Production callers must use stage_portable_helper_service_image.
bool copy_portable_helper_image_file(const std::wstring& source_path,
                                    const std::wstring& target_path,
                                    std::string* error);

}  // namespace detail
}  // namespace chast::host
