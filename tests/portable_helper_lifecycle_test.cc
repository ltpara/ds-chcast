#include <windows.h>

#include <openssl/evp.h>

#include <algorithm>
#include <array>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include <windows.h>

#include "chast/access_ticket.h"
#include "portable_helper_lifecycle.h"
#include "portable_helper_recovery.h"
#include "portable_helper_service_channel.h"
#include "portable_helper_staging.h"

namespace {

using namespace chast::host;
int failures = 0;

void check(bool condition, const char* message) {
  std::printf("%s %s\n", condition ? "ok  " : "FAIL", message);
  if (!condition) ++failures;
}

PortableHelperServiceSpec test_spec() {
  PortableHelperInstanceId instance{};
  instance[0] = 0x42;
  PortableHelperProcessIdentity parent;
  parent.process_id = 100;
  parent.session_id = 1;
  parent.creation_time = 200;
  parent.image_path = L"C:\\Program Files\\Chast\\chast-host.exe";
  parent.user_sid = L"S-1-5-21-100-200-300-1001";
  parent.logon_sid = L"S-1-5-5-0-12345";
  std::wstring stage_directory, executable_path;
  std::string error;
  const bool got_paths = portable_helper_staging_paths(
      instance, &stage_directory, &executable_path, &error);
  check(got_paths, "resolve this instance's ProgramData staging paths");
  PortableHelperServiceSpec spec;
  check(make_portable_helper_service_spec(
            instance, executable_path,
            parent, &spec, &error),
        "build a service spec from a random instance and interactive parent identity");
  return spec;
}

struct FakeBackend final : PortableHelperServiceBackend {
  bool fail_create = false;
  bool fail_start = false;
  bool fail_connect = false;
  bool service_registered = false;
  bool simulate_name_collision = false;
  int fail_stop_count = 0;
  int fail_delete_count = 0;
  int fail_staged_cleanup_count = 0;
  int create_calls = 0;
  int start_calls = 0;
  int connect_calls = 0;
  int stop_calls = 0;
  int delete_calls = 0;
  int staged_cleanup_calls = 0;
  std::vector<std::string> events;

  bool CreateExclusive(const PortableHelperServiceSpec&, std::string* error) override {
    ++create_calls;
    events.push_back("create");
    if (!fail_create) {
      service_registered = true;
      return true;
    }
    service_registered = simulate_name_collision;
    if (error) *error = "name collision";
    return false;
  }

  bool Start(const PortableHelperServiceSpec&, std::string* error) override {
    ++start_calls;
    events.push_back("start");
    if (!fail_start) return true;
    if (error) *error = "start rejected";
    return false;
  }

  bool Connect(const PortableHelperServiceSpec&, uint32_t,
               std::unique_ptr<PortableHelperServiceConnection>* connection,
               std::string* error) override {
    ++connect_calls;
    events.push_back("connect");
    if (fail_connect) {
      if (error) *error = "control channel rejected";
      return false;
    }
    if (connection == nullptr) {
      if (error) *error = "missing connection output";
      return false;
    }
    *connection = std::make_unique<PortableHelperServiceConnection>();
    return true;
  }

  bool Stop(const PortableHelperServiceSpec&, std::string* error) override {
    ++stop_calls;
    events.push_back("stop");
    if (fail_stop_count-- > 0) {
      if (error) *error = "stop timed out";
      return false;
    }
    return true;
  }

  bool DeleteIfOwned(const PortableHelperServiceSpec&,
                     std::string* error) override {
    ++delete_calls;
    events.push_back("delete");
    if (fail_delete_count-- > 0) {
      if (error) *error = "delete pending";
      return false;
    }
    service_registered = false;
    return true;
  }

  bool RemoveStagedImage(const PortableHelperServiceSpec&,
                         std::string* error) override {
    ++staged_cleanup_calls;
    events.push_back("remove-image");
    if (service_registered) {
      if (error) *error = "colliding service still registered";
      return false;
    }
    if (fail_staged_cleanup_count-- > 0) {
      if (error) *error = "staged image cleanup pending";
      return false;
    }
    return true;
  }
};

void test_instance_names_and_spec_validation() {
  PortableHelperInstanceId zero{};
  check(portable_helper_service_name(zero).empty(),
        "an empty instance id cannot name a service");
  PortableHelperInstanceId generated{};
  std::string error;
  check(generate_portable_helper_instance_id(&generated, &error) &&
            std::any_of(generated.begin(), generated.end(),
                        [](uint8_t byte) { return byte != 0; }),
        "helper service instances use a cryptographically random nonzero ID");
  const auto spec = test_spec();
  check(spec.service_name == L"ChastPortableHelper-42000000000000000000000000000000" &&
            spec.service_name != L"chast-host",
        "temporary service names are stable per instance and separate from chast-host");
  std::wstring expected_directory, expected_executable;
  check(portable_helper_staging_paths(spec.instance_id, &expected_directory,
                                      &expected_executable, &error) &&
            spec.staging_directory == expected_directory &&
            spec.executable_path == expected_executable,
        "service image path is bound to its instance-specific ProgramData directory");

  auto invalid_parent = spec.parent;
  invalid_parent.session_id = 0;
  PortableHelperServiceSpec invalid;
  check(!make_portable_helper_service_spec(
            spec.instance_id, spec.executable_path, invalid_parent, &invalid,
            &error) && !error.empty(),
        "a non-interactive parent cannot create a desktop helper service spec");
  check(!make_portable_helper_service_spec(
            spec.instance_id, L"relative\\chast-helper.exe", spec.parent,
            &invalid, &error),
        "relative service image paths are rejected");
  check(!make_portable_helper_service_spec(
            spec.instance_id,
            L"C:\\ProgramData\\Chast\\chast-host.exe", spec.parent,
            &invalid, &error),
        "service image paths outside the per-instance staging folder are rejected");
}

void test_service_start_arguments_are_exact_and_instance_bound() {
  const auto expected = test_spec();
  const std::vector<std::wstring> valid_arguments = {
      L"--portable-helper-instance", L"42000000000000000000000000000000",
      L"--parent-pid", L"100",
      L"--parent-created", L"200",
      L"--parent-session", L"1",
      L"--parent-image", L"C:\\Program Files\\Chast\\chast-host.exe",
      L"--parent-user-sid", L"S-1-5-21-100-200-300-1001",
      L"--parent-logon-sid", L"S-1-5-5-0-12345",
  };
  PortableHelperServiceSpec parsed;
  std::string error;
  check(parse_portable_helper_service_start_arguments(
            expected.service_name, valid_arguments, expected.executable_path,
            &parsed, &error) &&
            parsed.instance_id == expected.instance_id &&
            parsed.parent.process_id == expected.parent.process_id &&
            parsed.parent.image_path == expected.parent.image_path,
        "SCM start arguments reconstruct the exact helper and parent identity");

  check(!parse_portable_helper_service_start_arguments(
            L"ChastPortableHelper-43000000000000000000000000000000",
            valid_arguments, expected.executable_path, &parsed, &error),
        "a service name for another instance cannot reuse these start arguments");

  auto malformed = valid_arguments;
  malformed[3] = L"-1";
  check(!parse_portable_helper_service_start_arguments(
            expected.service_name, malformed, expected.executable_path,
            &parsed, &error),
        "signed and non-decimal parent IDs are rejected");

  malformed = valid_arguments;
  malformed.push_back(L"--unexpected");
  check(!parse_portable_helper_service_start_arguments(
            expected.service_name, malformed, expected.executable_path,
            &parsed, &error),
        "extra SCM start arguments are rejected");

  malformed = valid_arguments;
  malformed[1] = L"4200000000000000000000000000000g";
  check(!parse_portable_helper_service_start_arguments(
            expected.service_name, malformed, expected.executable_path,
            &parsed, &error),
        "non-hexadecimal instance IDs are rejected");
}

void test_recovery_record_is_versioned_and_instance_bound() {
  const auto expected = test_spec();
  std::vector<uint8_t> encoded;
  std::string error;
  check(encode_portable_helper_recovery_record(expected, &encoded, &error) &&
            encoded.size() > 40,
        "encode a bounded helper recovery record for the staged instance");
  PortableHelperServiceSpec decoded;
  check(decode_portable_helper_recovery_record(encoded, &decoded, &error) &&
            decoded.instance_id == expected.instance_id &&
            decoded.service_name == expected.service_name &&
            decoded.executable_path == expected.executable_path &&
            decoded.parent.process_id == expected.parent.process_id &&
            decoded.parent.creation_time == expected.parent.creation_time &&
            decoded.parent.image_path == expected.parent.image_path &&
            decoded.parent.user_sid == expected.parent.user_sid &&
            decoded.parent.logon_sid == expected.parent.logon_sid,
        "recovery record restores the exact service, image and parent identity");

  auto malformed = encoded;
  malformed[0] ^= 0xff;
  check(!decode_portable_helper_recovery_record(malformed, &decoded, &error),
        "recovery record with a wrong magic is rejected");

  malformed = encoded;
  malformed.pop_back();
  check(!decode_portable_helper_recovery_record(malformed, &decoded, &error),
        "truncated recovery record is rejected");

  malformed = encoded;
  malformed.push_back(0);
  check(!decode_portable_helper_recovery_record(malformed, &decoded, &error),
        "recovery record trailing bytes are rejected");

  auto invalid = expected;
  invalid.parent.process_id = 0;
  check(!encode_portable_helper_recovery_record(invalid, &malformed, &error),
        "non-canonical service identity cannot be persisted");
}

void test_release_policy_rejects_untrusted_or_unconfigured_images() {
  std::string error;
  PortableHelperServiceSpec selected_instance_spec;
  selected_instance_spec.service_name = L"must-be-cleared";
  PortableHelperInstanceId zero_instance_id{};
  check(!stage_portable_helper_service_image_for_instance(
            zero_instance_id, &selected_instance_spec, &error) &&
            selected_instance_spec.service_name.empty() &&
            error.find("instance ID must be nonzero") != std::string::npos,
        "instance-bound staging rejects an empty approval scope before mutation");
  wchar_t image[MAX_PATH * 2]{};
  const DWORD image_length = GetModuleFileNameW(
      nullptr, image, static_cast<DWORD>(std::size(image)));
  check(image_length != 0 && image_length < std::size(image),
        "resolve the lifecycle test executable for release pin checks");
  if (image_length != 0 && image_length < std::size(image)) {
    error.clear();
#if CHAST_PORTABLE_HELPER_RELEASE_PINS_CONFIGURED
    check(!verify_configured_portable_helper_release(
              std::wstring(image, image_length), true, &error) &&
              error.find("OpenFile(release metadata)") != std::string::npos,
          "a configured release pin rejects an image without signed metadata");
#else
    check(!verify_configured_portable_helper_release(
              std::wstring(image, image_length), true, &error) &&
              error.find("staging is disabled") != std::string::npos,
          "an unset Ed25519 release pin rejects configured verification");
#endif

    PortableHelperServiceSpec spec;
    spec.service_name = L"must-be-cleared";
    error.clear();
#if CHAST_PORTABLE_HELPER_RELEASE_PINS_CONFIGURED
    check(!stage_portable_helper_service_image(&spec, &error) &&
              spec.service_name.empty() &&
              (error.find("requires a locally elevated administrator") !=
                   std::string::npos ||
               error.find("requires an interactive elevated parent") !=
                   std::string::npos ||
               error.find("must live under Program Files") !=
                   std::string::npos),
          "configured staging rejects an unapproved caller before filesystem mutation");
#else
    check(!stage_portable_helper_service_image(&spec, &error) &&
              spec.service_name.empty() &&
              error.find("staging is disabled") != std::string::npos,
          "an unset release pin rejects staging before elevation or filesystem access");
#endif

    PortableHelperInstanceId approved_instance_id{};
    approved_instance_id[0] = 0x7b;
    spec.service_name = L"must-be-cleared";
    error.clear();
#if CHAST_PORTABLE_HELPER_RELEASE_PINS_CONFIGURED
    check(!stage_portable_helper_service_image_for_instance(
              approved_instance_id, &spec, &error) &&
              spec.service_name.empty() &&
              (error.find("requires a locally elevated administrator") !=
                   std::string::npos ||
               error.find("requires an interactive elevated parent") !=
                   std::string::npos ||
               error.find("must live under Program Files") !=
                   std::string::npos),
          "instance-bound staging rejects an unapproved caller before filesystem mutation");
#else
    check(!stage_portable_helper_service_image_for_instance(
              approved_instance_id, &spec, &error) &&
              spec.service_name.empty() &&
              error.find("staging is disabled") != std::string::npos,
          "instance-bound staging preserves fail-closed release policy before filesystem access");
#endif
  }
}

void test_staging_persists_recovery_before_copy_and_rolls_back_safely() {
  std::string error;
  std::vector<std::string> events;
  const auto step = [&](const char* name) {
    return [&, name](std::string*) {
      events.emplace_back(name);
      return true;
    };
  };
  bool rollback_called = false;
  bool rollback_had_record = false;
  check(detail::run_portable_helper_staging_transaction(
            step("intent"), step("directory"), step("recovery-record"), step("copy"),
            step("validate"),
            [&](bool record_written, std::string*) {
              rollback_called = true;
              rollback_had_record = record_written;
              events.emplace_back("rollback");
              return true;
            },
            &error) &&
            events == std::vector<std::string>{
                "intent", "directory", "recovery-record", "copy", "validate"} &&
            !rollback_called,
        "staging durably records root intent and instance owner before image copy");

  events.clear();
  rollback_called = false;
  rollback_had_record = false;
  check(!detail::run_portable_helper_staging_transaction(
            step("intent"), step("directory"), step("recovery-record"),
            [&](std::string* step_error) {
              events.emplace_back("copy");
              if (step_error) *step_error = "injected image copy failure";
              return false;
            },
            step("validate"),
            [&](bool record_written, std::string*) {
              rollback_called = true;
              rollback_had_record = record_written;
              events.emplace_back("rollback");
              return true;
            },
            &error) &&
            rollback_called && rollback_had_record &&
            events == std::vector<std::string>{
                "intent", "directory", "recovery-record", "copy", "rollback"} &&
            error == "injected image copy failure",
        "copy failure rolls back only after a durable owner record is available");

  events.clear();
  rollback_called = false;
  rollback_had_record = true;
  check(!detail::run_portable_helper_staging_transaction(
            step("intent"), step("directory"),
            [&](std::string* step_error) {
              events.emplace_back("recovery-record");
              if (step_error) *step_error = "injected record persistence failure";
              return false;
            },
            step("copy"), step("validate"),
            [&](bool record_written, std::string*) {
              rollback_called = true;
              rollback_had_record = record_written;
              events.emplace_back("rollback");
              return false;
            },
            &error) &&
            rollback_called && !rollback_had_record &&
            events == std::vector<std::string>{
                "intent", "directory", "recovery-record", "rollback"} &&
            error.find("injected record persistence failure") != std::string::npos &&
            error.find("rollback remains pending") != std::string::npos,
        "failed instance-record persistence prevents image copy and reports incomplete rollback");

  events.clear();
  rollback_called = false;
  check(!detail::run_portable_helper_staging_transaction(
            step("intent"),
            [&](std::string* step_error) {
              events.emplace_back("directory");
              if (step_error) *step_error = "injected directory collision";
              return false;
            },
            step("recovery-record"), step("copy"), step("validate"),
            [&](bool, std::string*) {
              rollback_called = true;
              events.emplace_back("rollback-intent");
              return true;
            },
            &error) && rollback_called &&
            events == std::vector<std::string>{
                "intent", "directory", "rollback-intent"} &&
            error == "injected directory collision",
        "directory-creation failure rolls back the already durable root intent");
}

struct TempDirectory {
  std::filesystem::path path;

  TempDirectory() {
    wchar_t temp_path[MAX_PATH + 1]{};
    const DWORD length = GetTempPathW(static_cast<DWORD>(std::size(temp_path)),
                                      temp_path);
    if (length == 0 || length >= std::size(temp_path)) return;
    path = std::filesystem::path(temp_path) /
        (L"chast-helper-copy-" + std::to_wstring(GetCurrentProcessId()) + L"-" +
         std::to_wstring(GetTickCount64()));
    std::error_code error;
    if (!std::filesystem::create_directory(path, error) || error) path.clear();
  }

  ~TempDirectory() {
    if (path.empty()) return;
    std::error_code ignored;
    std::filesystem::remove_all(path, ignored);
  }
};

struct TestReleaseKey {
  std::array<uint8_t, 32> seed{};
  std::vector<uint8_t> public_key;
  std::string public_text;
  std::string key_id;
};

bool create_test_release_key(uint8_t fill, TestReleaseKey* key) {
  if (key == nullptr) return false;
  *key = {};
  key->seed.fill(fill);
  EVP_PKEY* private_key = EVP_PKEY_new_raw_private_key(
      EVP_PKEY_ED25519, nullptr, key->seed.data(), key->seed.size());
  if (private_key == nullptr) return false;
  key->public_key.resize(32);
  size_t public_length = key->public_key.size();
  const bool derived = EVP_PKEY_get_raw_public_key(
      private_key, key->public_key.data(), &public_length) == 1 &&
      public_length == key->public_key.size();
  EVP_PKEY_free(private_key);
  if (!derived) return false;
  std::array<uint8_t, 32> digest{};
  unsigned int digest_length = 0;
  if (EVP_Digest(key->public_key.data(), key->public_key.size(),
                 digest.data(), &digest_length, EVP_sha256(), nullptr) != 1 ||
      digest_length != digest.size())
    return false;
  constexpr char digits[] = "0123456789abcdef";
  key->key_id.clear();
  for (size_t index = 0; index < 8; ++index) {
    key->key_id.push_back(digits[digest[index] >> 4]);
    key->key_id.push_back(digits[digest[index] & 0x0f]);
  }
  key->public_text = chast::encode_ticket_base64url(key->public_key);
  return key->public_text.size() == 43;
}

bool sign_test_release_manifest(const TestReleaseKey& key,
                                const std::vector<uint8_t>& manifest,
                                std::string* signature_text) {
  if (signature_text == nullptr) return false;
  EVP_PKEY* private_key = EVP_PKEY_new_raw_private_key(
      EVP_PKEY_ED25519, nullptr, key.seed.data(), key.seed.size());
  if (private_key == nullptr) return false;
  EVP_MD_CTX* context = EVP_MD_CTX_new();
  std::vector<uint8_t> signature(64);
  size_t signature_length = signature.size();
  const bool signed_ok =
      context != nullptr &&
      EVP_DigestSignInit(context, nullptr, nullptr, nullptr, private_key) == 1 &&
      EVP_DigestSign(context, signature.data(), &signature_length,
                     manifest.data(), manifest.size()) == 1 &&
      signature_length == signature.size();
  EVP_MD_CTX_free(context);
  EVP_PKEY_free(private_key);
  if (!signed_ok) return false;
  *signature_text = chast::encode_ticket_base64url(signature);
  return !signature_text->empty();
}

std::string sha256_hex(const std::vector<uint8_t>& bytes) {
  std::array<uint8_t, 32> digest{};
  unsigned int length = 0;
  if (EVP_Digest(bytes.data(), bytes.size(), digest.data(), &length,
                 EVP_sha256(), nullptr) != 1 ||
      length != digest.size())
    return {};
  constexpr char digits[] = "0123456789abcdef";
  std::string text;
  text.reserve(digest.size() * 2);
  for (const uint8_t byte : digest) {
    text.push_back(digits[byte >> 4]);
    text.push_back(digits[byte & 0x0f]);
  }
  return text;
}

bool write_test_file(const std::filesystem::path& path,
                     const std::vector<uint8_t>& bytes) {
  std::ofstream output(path, std::ios::binary | std::ios::trunc);
  output.write(reinterpret_cast<const char*>(bytes.data()),
               static_cast<std::streamsize>(bytes.size()));
  return static_cast<bool>(output);
}

void test_release_manifest_verification() {
  TempDirectory temp;
  check(!temp.path.empty(), "create an isolated release manifest fixture");
  if (temp.path.empty()) return;
  const auto release_dir = temp.path / L"release";
  std::error_code filesystem_error;
  std::filesystem::create_directory(release_dir, filesystem_error);
  check(!filesystem_error, "create an isolated release directory");
  if (filesystem_error) return;

  wchar_t executable[MAX_PATH * 2]{};
  const DWORD executable_length = GetModuleFileNameW(
      nullptr, executable, static_cast<DWORD>(std::size(executable)));
  check(executable_length != 0 && executable_length < std::size(executable),
        "resolve the test executable as a release image");
  if (executable_length == 0 || executable_length >= std::size(executable))
    return;
  std::ifstream input(std::filesystem::path(executable),
                      std::ios::binary | std::ios::in);
  const std::vector<uint8_t> image_bytes(
      (std::istreambuf_iterator<char>(input)),
      std::istreambuf_iterator<char>());
  check(!image_bytes.empty(), "read the test executable release bytes");
  if (image_bytes.empty()) return;

  TestReleaseKey key;
  TestReleaseKey other_key;
  check(create_test_release_key(0x37, &key), "create the test release key");
  check(create_test_release_key(0x91, &other_key),
        "create a second test release key");
  const std::string digest = sha256_hex(image_bytes);
  check(digest.size() == 64, "compute the test release SHA-256");
  if (digest.size() != 64) return;

  const auto image_path = release_dir / L"chast-host.exe";
  const auto manifest_path =
      release_dir / kPortableHelperReleaseManifestName;
  const auto signature_path =
      release_dir / kPortableHelperReleaseSignatureName;
  check(write_test_file(image_path, image_bytes),
        "write the test release image");
  const std::string manifest_text =
      "chast-release-manifest-v1\n"
      "key_id=" + key.key_id + "\n"
      "name=chast-host.exe\n"
      "version=1.2.3\n"
      "size=" + std::to_string(image_bytes.size()) + "\n"
      "sha256=" + digest + "\n"
      "build_id=test-build\n";
  const std::vector<uint8_t> manifest_bytes(manifest_text.begin(),
                                            manifest_text.end());
  std::string signature;
  check(sign_test_release_manifest(key, manifest_bytes, &signature),
        "sign the test release manifest");
  check(write_test_file(manifest_path, manifest_bytes),
        "write the test release manifest");
  check(write_test_file(signature_path,
                        std::vector<uint8_t>(signature.begin(), signature.end())),
        "write the detached release signature");

  const auto verify = [&](const std::wstring& image,
                          const std::wstring& manifest,
                          const std::wstring& signature_file,
                          std::string_view public_key,
                          std::string_view key_id,
                          std::string_view release_name,
                          bool require_image_name) {
    std::string error;
    return verify_portable_helper_release(
        image, manifest, signature_file, public_key, key_id, release_name,
        require_image_name, &error);
  };
  check(verify(image_path.wstring(), manifest_path.wstring(),
               signature_path.wstring(), key.public_text, key.key_id,
               "chast-host.exe", true),
        "a canonical manifest and matching image pass Ed25519 verification");
  check(!verify(image_path.wstring(), manifest_path.wstring(),
                signature_path.wstring(), key.public_text, other_key.key_id,
                "chast-host.exe", true),
        "a manifest key id that does not match the pin is rejected");
  check(!verify(image_path.wstring(), manifest_path.wstring(),
                signature_path.wstring(), other_key.public_text, key.key_id,
                "chast-host.exe", true),
        "a manifest signature from another publisher key is rejected");

  const std::string mismatched_key_manifest_text =
      "chast-release-manifest-v1\n"
      "key_id=" + other_key.key_id + "\n"
      "name=chast-host.exe\n"
      "version=1.2.3\n"
      "size=" + std::to_string(image_bytes.size()) + "\n"
      "sha256=" + digest + "\n"
      "build_id=test-build\n";
  const std::vector<uint8_t> mismatched_key_manifest(
      mismatched_key_manifest_text.begin(), mismatched_key_manifest_text.end());
  std::string mismatched_key_signature;
  check(sign_test_release_manifest(key, mismatched_key_manifest,
                                   &mismatched_key_signature) &&
            write_test_file(manifest_path, mismatched_key_manifest) &&
            write_test_file(
                signature_path,
                std::vector<uint8_t>(mismatched_key_signature.begin(),
                                     mismatched_key_signature.end())) &&
            !verify(image_path.wstring(), manifest_path.wstring(),
                    signature_path.wstring(), key.public_text, other_key.key_id,
                    "chast-host.exe", true),
        "a key id that is not derived from the pinned public key is rejected");
  check(write_test_file(manifest_path, manifest_bytes) &&
            write_test_file(
                signature_path,
                std::vector<uint8_t>(signature.begin(), signature.end())),
        "restore the valid release manifest after the key id test");

  const auto verify_with_pins =
      [&](const std::vector<PortableHelperReleasePin>& pins) {
        std::string error;
        return verify_portable_helper_release(
            image_path.wstring(), manifest_path.wstring(),
            signature_path.wstring(), pins, "chast-host.exe", true, &error);
      };
  check(verify_with_pins({{key.public_text, key.key_id},
                          {other_key.public_text, other_key.key_id}}),
        "a rotation set accepts a manifest signed by either pinned key");
  check(!verify_with_pins({{other_key.public_text, other_key.key_id}}),
        "a rotation set rejects a signer outside the set");
  check(!verify_with_pins({{other_key.public_text, key.key_id}}),
        "a pinned key id that is not derived from its public key fails closed");
  const auto parse_pins = [&](std::string_view set,
                              std::string_view legacy_key,
                              std::string_view legacy_id,
                              std::vector<PortableHelperReleasePin>* pins) {
    std::string error;
    return parse_portable_helper_release_pins(set, legacy_key, legacy_id, pins,
                                              &error);
  };
  std::vector<PortableHelperReleasePin> rotation_pins;
  check(parse_pins(key.key_id + ":" + key.public_text + "," +
                       other_key.key_id + ":" + other_key.public_text,
                   "", "", &rotation_pins) &&
            rotation_pins.size() == 2,
        "a comma-separated rotation set parses into two pins");
  check(parse_pins("", key.public_text, key.key_id, &rotation_pins) &&
            rotation_pins.size() == 1,
        "the legacy single pin remains supported");
  check(!parse_pins(key.key_id + ":" + key.public_text + ",", "", "",
                    &rotation_pins),
        "a trailing comma in the rotation set is rejected");
  check(!parse_pins(other_key.key_id + ":" + key.public_text, "", "",
                    &rotation_pins),
        "a rotation entry whose key id is not derived from its public key is rejected");
  check(!parse_pins(key.key_id + ":" + key.public_text + "," + key.key_id + ":" +
                        other_key.public_text,
                    "", "", &rotation_pins),
        "duplicate key ids in the rotation set are rejected");
  const std::string rotated_manifest_text =
      "chast-release-manifest-v1\n"
      "key_id=" + other_key.key_id + "\n"
      "name=chast-host.exe\n"
      "version=1.2.3\n"
      "size=" + std::to_string(image_bytes.size()) + "\n"
      "sha256=" + digest + "\n"
      "build_id=test-build\n";
  const std::vector<uint8_t> rotated_manifest(
      rotated_manifest_text.begin(), rotated_manifest_text.end());
  std::string rotated_signature;
  check(sign_test_release_manifest(other_key, rotated_manifest,
                                   &rotated_signature) &&
            write_test_file(manifest_path, rotated_manifest) &&
            write_test_file(
                signature_path,
                std::vector<uint8_t>(rotated_signature.begin(),
                                     rotated_signature.end())) &&
            verify_with_pins({{key.public_text, key.key_id},
                              {other_key.public_text, other_key.key_id}}),
        "a rotation set accepts a manifest signed by the new key");
  check(write_test_file(manifest_path, manifest_bytes) &&
            write_test_file(
                signature_path,
                std::vector<uint8_t>(signature.begin(), signature.end())),
        "restore the original signed release after the rotation test");

  check(!verify(image_path.wstring(), manifest_path.wstring(),
                signature_path.wstring(), key.public_text, key.key_id,
                "other-host.exe", true),
        "a manifest naming another release is rejected");

  const auto renamed_image = release_dir / L"renamed-host.exe";
  check(write_test_file(renamed_image, image_bytes),
        "write a renamed copy of the release image");
  check(!verify(renamed_image.wstring(), manifest_path.wstring(),
                signature_path.wstring(), key.public_text, key.key_id,
                "chast-host.exe", true),
        "the release name check rejects a renamed source image");
  check(verify(renamed_image.wstring(), manifest_path.wstring(),
               signature_path.wstring(), key.public_text, key.key_id,
               "chast-host.exe", false),
        "staged images are checked by manifest, size and digest without their target name");

  std::string tampered_manifest = manifest_text;
  const size_t build_position = tampered_manifest.find("build_id=");
  if (build_position != std::string::npos)
    tampered_manifest[build_position + 9] = 'X';
  check(write_test_file(manifest_path,
                        std::vector<uint8_t>(tampered_manifest.begin(),
                                             tampered_manifest.end())) &&
            !verify(image_path.wstring(), manifest_path.wstring(),
                    signature_path.wstring(), key.public_text, key.key_id,
                    "chast-host.exe", true),
        "a manifest changed after signing is rejected");
  check(write_test_file(manifest_path, manifest_bytes),
        "restore the signed release manifest");

  auto tampered_image = image_bytes;
  tampered_image.push_back(0);
  check(write_test_file(image_path, tampered_image) &&
            !verify(image_path.wstring(), manifest_path.wstring(),
                    signature_path.wstring(), key.public_text, key.key_id,
                    "chast-host.exe", true),
        "an image whose size differs from the manifest is rejected");
  check(write_test_file(image_path, image_bytes),
        "restore the verified release image");

  check(std::filesystem::remove(signature_path) &&
            !verify(image_path.wstring(), manifest_path.wstring(),
                    signature_path.wstring(), key.public_text, key.key_id,
                    "chast-host.exe", true),
        "a missing detached signature is rejected");
  check(write_test_file(signature_path,
                        std::vector<uint8_t>(signature.begin(), signature.end())),
        "restore the detached signature");
  check(std::filesystem::remove(manifest_path) &&
            !verify(image_path.wstring(), manifest_path.wstring(),
                    signature_path.wstring(), key.public_text, key.key_id,
                    "chast-host.exe", true),
        "a missing release manifest is rejected");

  const std::string reordered =
      "chast-release-manifest-v1\n"
      "name=chast-host.exe\n"
      "key_id=" + key.key_id + "\n"
      "version=1.2.3\n"
      "size=" + std::to_string(image_bytes.size()) + "\n"
      "sha256=" + digest + "\n"
      "build_id=test-build\n";
  check(write_test_file(manifest_path,
                        std::vector<uint8_t>(reordered.begin(),
                                             reordered.end())) &&
            !verify(image_path.wstring(), manifest_path.wstring(),
                    signature_path.wstring(), key.public_text, key.key_id,
                    "chast-host.exe", true),
        "non-canonical manifest field order is rejected");
}

void test_recovery_root_enumeration_uses_real_isolated_directory_entries() {
  TempDirectory temp;
  check(!temp.path.empty(), "create an isolated helper recovery root fixture");
  if (temp.path.empty()) return;

  const auto base = test_spec();
  auto build_spec = [&](uint8_t id_byte, PortableHelperServiceSpec* result) {
    auto instance = base.instance_id;
    instance[0] = id_byte;
    auto parent = base.parent;
    parent.process_id = 400 + id_byte;
    std::wstring directory, image;
    std::string detail;
    return portable_helper_staging_paths(instance, &directory, &image, &detail) &&
        make_portable_helper_service_spec(instance, image, parent, result, &detail);
  };
  PortableHelperServiceSpec valid, malformed;
  check(build_spec(0x71, &valid) && build_spec(0x72, &malformed),
        "build isolated recovery specs for root enumeration");
  if (valid.service_name.empty() || malformed.service_name.empty()) return;

  const auto id_name = [](const PortableHelperInstanceId& instance) {
    constexpr wchar_t digits[] = L"0123456789abcdef";
    std::wstring name;
    for (uint8_t byte : instance) {
      name.push_back(digits[byte >> 4]);
      name.push_back(digits[byte & 0x0f]);
    }
    return name;
  };
  const std::wstring valid_name = id_name(valid.instance_id);
  const std::wstring malformed_name = id_name(malformed.instance_id);
  auto orphan_temp_id = base.instance_id;
  orphan_temp_id[0] = 0x73;
  const std::wstring orphan_temp_name = id_name(orphan_temp_id);
  std::error_code filesystem_error;
  std::string error;
  std::filesystem::create_directory(temp.path / valid_name, filesystem_error);
  check(!filesystem_error, "create a canonical instance directory entry");
  filesystem_error.clear();
  std::filesystem::create_directory(temp.path / malformed_name,
                                    filesystem_error);
  check(!filesystem_error,
        "create a canonical instance directory with a conflicting intent");
  filesystem_error.clear();
  std::filesystem::create_directory(
      temp.path / (malformed_name + L".intent"), filesystem_error);
  check(!filesystem_error, "create an invalid intent-shaped directory entry");
  const auto intent_path =
      (temp.path / (valid_name + L".intent")).wstring();
  check(detail::persist_portable_helper_recovery_file(
            valid, intent_path, intent_path + L".tmp",
            [](const std::wstring&, void* file_handle, std::string*) {
              return file_handle != nullptr && file_handle != INVALID_HANDLE_VALUE;
            },
            [](const std::wstring&, std::string*) { return true; }, &error),
        "persist a real versioned intent file in the isolated recovery root");
  const auto record_directory = temp.path / valid_name;
  check(detail::persist_portable_helper_recovery_file(
            valid, (record_directory / L"recovery.dat").wstring(),
            (record_directory / L"recovery.tmp").wstring(),
            [](const std::wstring&, void* file_handle, std::string*) {
              return file_handle != nullptr && file_handle != INVALID_HANDLE_VALUE;
            },
            [](const std::wstring&, std::string*) { return true; }, &error),
        "persist a real recovery.dat file under the isolated instance directory");
  const auto malformed_record_directory = temp.path / malformed_name;
  check(detail::persist_portable_helper_recovery_file(
            malformed, (malformed_record_directory / L"recovery.dat").wstring(),
            (malformed_record_directory / L"recovery.tmp").wstring(),
            [](const std::wstring&, void* file_handle, std::string*) {
              return file_handle != nullptr && file_handle != INVALID_HANDLE_VALUE;
            },
            [](const std::wstring&, std::string*) { return true; }, &error),
        "persist a recovery record whose matching root intent is malformed");
  {
    std::ofstream temporary(temp.path / (malformed_name + L".intent.tmp"),
                            std::ios::binary);
    temporary << "interrupted-write";
    check(static_cast<bool>(temporary), "create a stale intent temporary entry");
  }
  const auto orphan_temp_path =
      temp.path / (orphan_temp_name + L".intent.tmp");
  {
    std::ofstream temporary(orphan_temp_path, std::ios::binary);
    temporary << "orphaned-interrupted-write";
    check(static_cast<bool>(temporary),
          "create an unambiguous orphan intent temporary entry");
  }
  {
    std::ofstream unexpected(temp.path / L"unexpected.bin", std::ios::binary);
    unexpected << "unowned";
  }
  filesystem_error.clear();
  std::filesystem::create_directory(temp.path / L"unexpected-directory",
                                    filesystem_error);
  check(!filesystem_error, "create an unexpected directory entry");

  size_t intent_reads = 0;
  detail::PortableHelperRecoveryRootEntries entries;
  check(detail::enumerate_portable_helper_recovery_root(
            temp.path.wstring(),
            [&](const PortableHelperInstanceId& id,
                PortableHelperServiceSpec* intent, std::string* read_error) {
              ++intent_reads;
              if (id != valid.instance_id || intent == nullptr) {
                if (read_error) *read_error = "unexpected fixture intent identity";
                return false;
              }
              const auto path = (temp.path / (id_name(id) + L".intent")).wstring();
              if (!detail::load_portable_helper_recovery_file(
                      path, intent,
                      [](const std::wstring&, std::string*) { return true; },
                      read_error))
                return false;
              if (intent->instance_id != id) {
                if (read_error) *read_error = "fixture intent identity mismatch";
                return false;
              }
              return true;
            }, {}, &entries, &error),
        "enumerate a real isolated root through the production entry classifier");
  check(entries.directories.size() == 2 && entries.intents.size() == 1 &&
            entries.intent_temporaries.size() == 2 &&
            entries.invalid_intents.contains(malformed_name) &&
            entries.report.invalid == 3 && intent_reads == 1 &&
            !entries.report.interrupted,
        "root enumeration classifies canonical dirs/intents/temps and fails closed on malformed entries");
  PortableHelperRecoveryReport malformed_selection_report;
  std::vector<PortableHelperServiceSpec> enumerated_records;
  size_t record_reads = 0;
  check(detail::select_portable_helper_recovery_records(
            entries.directories, entries.intents, entries.invalid_intents,
            [&](const PortableHelperInstanceId& id,
               const PortableHelperServiceSpec* expected,
               PortableHelperServiceSpec* actual, std::string* message) {
               ++record_reads;
              if (id != valid.instance_id || expected == nullptr || actual == nullptr)
                return detail::PortableHelperRecoveryRecordState::Invalid;
              const auto path =
                  (temp.path / valid_name / L"recovery.dat").wstring();
              if (!detail::load_portable_helper_recovery_file(
                      path, actual,
                      [](const std::wstring&, std::string*) { return true; }, message))
                return detail::PortableHelperRecoveryRecordState::Invalid;
              std::vector<uint8_t> expected_bytes, actual_bytes;
              if (!encode_portable_helper_recovery_record(
                      *expected, &expected_bytes, message) ||
                  !encode_portable_helper_recovery_record(
                      *actual, &actual_bytes, message) ||
                  expected_bytes != actual_bytes)
                return detail::PortableHelperRecoveryRecordState::Invalid;
              return detail::PortableHelperRecoveryRecordState::Valid;
            }, &enumerated_records, &malformed_selection_report, &error) &&
            enumerated_records.size() == 1 &&
             enumerated_records.front().instance_id == valid.instance_id &&
             record_reads == 1,
         "a malformed intent invalidates its matching recovery record without reading or selecting it");
  std::set<std::wstring> enumerated_directory_keys;
  for (const auto& [key, ignored] : entries.directories) {
    (void)ignored;
    enumerated_directory_keys.insert(key);
  }
  std::set<std::wstring> enumerated_intent_keys = entries.invalid_intents;
  for (const auto& [key, ignored] : entries.intents) {
    (void)ignored;
    enumerated_intent_keys.insert(key);
  }
  size_t orphan_temp_hardens = 0;
  size_t orphan_temp_verifications = 0;
  size_t orphan_temp_removals = 0;
  size_t removed_temporary_count = 0;
  PortableHelperRecoveryReport temporary_conflict_report;
  check(detail::cleanup_stale_portable_helper_intent_temporaries(
            entries.intent_temporaries, enumerated_directory_keys,
            enumerated_intent_keys,
            [&](const std::wstring& path, std::string* cleanup_error) {
              return detail::harden_and_remove_interrupted_recovery_file(
                  path,
                  [&](const std::wstring& candidate, std::string*) {
                    ++orphan_temp_hardens;
                    return candidate == orphan_temp_path.wstring() &&
                        std::filesystem::is_regular_file(candidate);
                  },
                  [&](const std::wstring& candidate, std::string*) {
                    ++orphan_temp_verifications;
                    return candidate == orphan_temp_path.wstring() &&
                        std::filesystem::is_regular_file(candidate);
                  },
                  [&](const std::wstring& candidate, std::string* detail) {
                    ++orphan_temp_removals;
                    std::error_code remove_error;
                    const bool removed = std::filesystem::remove(
                        candidate, remove_error);
                    if (remove_error && detail)
                      *detail = remove_error.message();
                    return removed && !remove_error;
                  }, cleanup_error);
            }, &temporary_conflict_report, &removed_temporary_count, &error) &&
            orphan_temp_hardens == 1 && orphan_temp_verifications == 1 &&
            orphan_temp_removals == 1 && removed_temporary_count == 1 &&
            !std::filesystem::exists(orphan_temp_path) &&
            std::filesystem::exists(
                temp.path / (malformed_name + L".intent.tmp")) &&
            temporary_conflict_report.invalid == 1,
        "an orphan temp is removed through harden/verify/remove while a temp sharing a malformed intent identity is preserved");

  detail::PortableHelperRecoveryRootEntries cancelled_entries;
  size_t cancelled_intent_reads = 0;
  check(detail::enumerate_portable_helper_recovery_root(
            temp.path.wstring(),
            [&](const PortableHelperInstanceId&, PortableHelperServiceSpec*,
                std::string*) {
              ++cancelled_intent_reads;
              return true;
            }, [] { return false; }, &cancelled_entries, &error) &&
            cancelled_entries.report.interrupted &&
            cancelled_entries.directories.empty() &&
            cancelled_intent_reads == 0,
        "root enumeration stops before processing another entry when service shutdown is requested");
}

void test_recovery_file_transaction_persists_and_loads_in_isolated_directory() {
  TempDirectory temp;
  check(!temp.path.empty(), "create an isolated recovery file transaction directory");
  if (temp.path.empty()) return;

  const auto spec = test_spec();
  const auto final_path = (temp.path / L"helper.intent").wstring();
  const auto temporary_path = (temp.path / L"helper.intent.tmp").wstring();
  std::vector<std::string> events;
  std::string error;
  DWORD competing_write_open_error = ERROR_SUCCESS;
  const auto harden = [&](const std::wstring& path, void* file_handle,
                          std::string*) {
    events.emplace_back("harden-temp");
    HANDLE competing_write = CreateFileW(
        path.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
        FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (competing_write == INVALID_HANDLE_VALUE) {
      competing_write_open_error = GetLastError();
    } else {
      competing_write_open_error = ERROR_SUCCESS;
      CloseHandle(competing_write);
    }
    return path == temporary_path && file_handle != nullptr &&
        file_handle != INVALID_HANDLE_VALUE && std::filesystem::exists(path);
  };
  const auto verify_final = [&](const std::wstring& path, std::string*) {
    events.emplace_back("verify-final");
    return path == final_path && std::filesystem::exists(path);
  };
  check(detail::persist_portable_helper_recovery_file(
            spec, final_path, temporary_path, harden, verify_final, &error) &&
            events == std::vector<std::string>{"harden-temp", "verify-final"} &&
            competing_write_open_error == ERROR_SHARING_VIOLATION &&
            std::filesystem::exists(final_path) &&
            !std::filesystem::exists(temporary_path),
        "durable recovery writer flushes a temp file, validates it and atomically publishes the final path");

  PortableHelperServiceSpec loaded;
  events.clear();
  check(detail::load_portable_helper_recovery_file(
            final_path, &loaded,
            [&](const std::wstring& path, std::string*) {
              events.emplace_back("verify-before-read");
              return path == final_path && std::filesystem::exists(path);
            }, &error) &&
            events == std::vector<std::string>{"verify-before-read"} &&
            loaded.instance_id == spec.instance_id &&
            loaded.service_name == spec.service_name &&
            loaded.staging_directory == spec.staging_directory &&
            loaded.executable_path == spec.executable_path &&
            loaded.parent.process_id == spec.parent.process_id &&
            loaded.parent.creation_time == spec.parent.creation_time &&
            loaded.parent.session_id == spec.parent.session_id &&
            loaded.parent.user_sid == spec.parent.user_sid &&
            loaded.parent.logon_sid == spec.parent.logon_sid,
        "the persisted recovery intent is decoded from disk with the complete owner scope intact");

  const auto failed_final = (temp.path / L"failed.intent").wstring();
  const auto failed_temporary = (temp.path / L"failed.intent.tmp").wstring();
  check(!detail::persist_portable_helper_recovery_file(
            spec, failed_final, failed_temporary,
            [](const std::wstring&, void*, std::string* detail) {
              if (detail) *detail = "injected ACL hardening failure";
              return false;
            },
            [](const std::wstring&, std::string*) { return true; }, &error) &&
            !std::filesystem::exists(failed_final) &&
            !std::filesystem::exists(failed_temporary) &&
            error == "injected ACL hardening failure",
        "a hardening failure never publishes a final recovery intent and removes its transaction temp");

  const auto collision_final = (temp.path / L"collision.intent").wstring();
  const auto collision_temporary = (temp.path / L"collision.intent.tmp").wstring();
  {
    std::ofstream existing(collision_final, std::ios::binary);
    existing << "pre-existing-owner";
  }
  check(!detail::persist_portable_helper_recovery_file(
            spec, collision_final, collision_temporary,
            [](const std::wstring&, void* file_handle, std::string*) {
              return file_handle != nullptr && file_handle != INVALID_HANDLE_VALUE;
            },
            [](const std::wstring&, std::string*) { return true; }, &error) &&
            std::filesystem::exists(collision_final) &&
            !std::filesystem::exists(collision_temporary),
        "the atomic recovery writer never replaces a pre-existing owner record");
  std::ifstream existing(collision_final, std::ios::binary);
  const auto contents = std::string(
      std::istreambuf_iterator<char>{existing}, std::istreambuf_iterator<char>{});
  check(contents == "pre-existing-owner",
        "a recovery intent collision preserves the original file bytes");
}

bool files_are_equal(const std::filesystem::path& left,
                     const std::filesystem::path& right) {
  std::ifstream a(left, std::ios::binary);
  std::ifstream b(right, std::ios::binary);
  if (!a || !b) return false;
  std::array<char, 64 * 1024> left_bytes{}, right_bytes{};
  for (;;) {
    a.read(left_bytes.data(), static_cast<std::streamsize>(left_bytes.size()));
    b.read(right_bytes.data(), static_cast<std::streamsize>(right_bytes.size()));
    const auto left_count = a.gcount();
    const auto right_count = b.gcount();
    if (left_count != right_count ||
        !std::equal(left_bytes.begin(), left_bytes.begin() + left_count,
                    right_bytes.begin()))
      return false;
    if (left_count == 0) return a.eof() && b.eof();
    if (a.bad() || b.bad()) return false;
  }
}

std::wstring current_test_image() {
  std::vector<wchar_t> path(32768);
  const DWORD length = GetModuleFileNameW(nullptr, path.data(),
                                         static_cast<DWORD>(path.size()));
  if (length == 0 || length >= path.size()) return {};
  return std::wstring(path.data(), length);
}

void test_helper_image_copy_is_validated_and_exclusive() {
  TempDirectory temp;
  check(!temp.path.empty(), "create a private temp directory for helper copy tests");
  if (temp.path.empty()) return;

  const std::wstring source = current_test_image();
  const auto copy = temp.path / L"helper-copy.exe";
  std::string error;
  check(!source.empty() && detail::copy_portable_helper_image_file(
            source, copy.wstring(), &error) && files_are_equal(source, copy),
        "copy a validated PE image byte-for-byte into an exclusive target");

  const auto existing = temp.path / L"existing.exe";
  {
    std::ofstream file(existing, std::ios::binary);
    file << "keep-existing-image";
  }
  std::string existing_contents;
  {
    std::ifstream file(existing, std::ios::binary);
    existing_contents.assign(std::istreambuf_iterator<char>(file),
                             std::istreambuf_iterator<char>());
  }
  check(!detail::copy_portable_helper_image_file(
            source, existing.wstring(), &error) &&
            std::filesystem::file_size(existing) == 19 &&
            existing_contents == "keep-existing-image",
        "an existing staging target is never overwritten");

  const auto invalid_source = temp.path / L"not-an-image.bin";
  {
    std::ofstream file(invalid_source, std::ios::binary);
    file << "not a PE image";
  }
  const auto rejected_target = temp.path / L"rejected.exe";
  check(!detail::copy_portable_helper_image_file(
            invalid_source.wstring(), rejected_target.wstring(), &error) &&
            !std::filesystem::exists(rejected_target),
        "a non-PE source is rejected before any target is created");

  if (!source.empty()) {
    const auto hard_link = source + L".helper-copy-test-" +
        std::to_wstring(GetCurrentProcessId()) + L"-" +
        std::to_wstring(GetTickCount64());
    const auto hard_link_target = temp.path / L"hard-link-copy.exe";
    if (CreateHardLinkW(hard_link.c_str(), source.c_str(), nullptr)) {
      const bool rejected = !detail::copy_portable_helper_image_file(
          hard_link, hard_link_target.wstring(), &error) &&
          !std::filesystem::exists(hard_link_target);
      const bool removed = DeleteFileW(hard_link.c_str()) != FALSE;
      check(rejected && removed,
            "a hard-linked helper source is rejected without leaving a copy");
    } else {
      std::printf("skip hard-link helper copy check (Win32 error %lu)\n",
                  GetLastError());
    }
  }

}

void test_successful_lifecycle_is_ordered_and_idempotent() {
  FakeBackend backend;
  PortableHelperServiceLifecycle lifecycle(test_spec(), backend);
  std::string error;
  check(lifecycle.CreateAndStart(&error) &&
            lifecycle.state() == PortableHelperServiceState::Running,
        "a new helper service is started and its control channel authenticated");
  check(lifecycle.CreateAndStart(&error) && backend.create_calls == 1 &&
            backend.start_calls == 1 && backend.connect_calls == 1,
        "repeated start does not create a second service instance");
  check(lifecycle.Stop(&error) &&
            lifecycle.state() == PortableHelperServiceState::Created,
        "stop leaves the owned service created and restartable");
  check(lifecycle.CreateAndStart(&error) && backend.create_calls == 1 &&
            backend.start_calls == 2 && backend.connect_calls == 2,
        "a stopped temporary service can be restarted without recreation");
  check(lifecycle.Cleanup(&error) &&
            lifecycle.state() == PortableHelperServiceState::Removed,
        "cleanup stops and removes the exact temporary service");
  const auto calls = backend.events.size();
  check(lifecycle.Cleanup(&error) && backend.events.size() == calls,
        "repeated cleanup after removal is idempotent");
  check(backend.events == std::vector<std::string>{
            "create", "start", "connect", "stop", "start", "connect",
            "stop", "delete",
            "remove-image"},
        "lifecycle authenticates IPC and stops/deletes the service before removing its image");
}

void test_start_failure_attempts_stop_and_delete() {
  FakeBackend backend;
  backend.fail_start = true;
  PortableHelperServiceLifecycle lifecycle(test_spec(), backend);
  std::string error;
  check(!lifecycle.CreateAndStart(&error) &&
            error.find("start rejected") != std::string::npos,
        "a failed start remains a reported operation failure");
  check(lifecycle.state() == PortableHelperServiceState::Removed &&
            backend.stop_calls == 1 && backend.delete_calls == 1 &&
            backend.staged_cleanup_calls == 1,
        "a failed start is followed by stop, service deletion and image cleanup");
}

void test_control_channel_failure_rolls_back_service_start() {
  FakeBackend backend;
  backend.fail_connect = true;
  PortableHelperServiceLifecycle lifecycle(test_spec(), backend);
  std::string error;
  check(!lifecycle.CreateAndStart(&error) &&
            error.find("control channel rejected") != std::string::npos,
        "an unauthenticated service control channel fails startup");
  check(lifecycle.state() == PortableHelperServiceState::Removed &&
            backend.stop_calls == 1 && backend.delete_calls == 1 &&
            backend.staged_cleanup_calls == 1,
        "control-channel failure stops and removes only the newly owned instance");
}

void test_stop_failure_prevents_delete_and_can_be_retried() {
  FakeBackend backend;
  backend.fail_stop_count = 1;
  PortableHelperServiceLifecycle lifecycle(test_spec(), backend);
  std::string error;
  check(lifecycle.CreateAndStart(&error), "start the helper before stop-failure coverage");
  check(!lifecycle.Cleanup(&error) &&
            lifecycle.state() == PortableHelperServiceState::CleanupPending &&
            backend.delete_calls == 0 && backend.staged_cleanup_calls == 0,
        "a stop failure retains the service and prevents unsafe deletion");
  check(lifecycle.Cleanup(&error) &&
            lifecycle.state() == PortableHelperServiceState::Removed &&
            backend.stop_calls == 2 && backend.delete_calls == 1 &&
            backend.staged_cleanup_calls == 1,
        "cleanup retries the stop before deleting the service");
}

void test_delete_failure_is_visible_and_retryable() {
  FakeBackend backend;
  backend.fail_delete_count = 1;
  PortableHelperServiceLifecycle lifecycle(test_spec(), backend);
  std::string error;
  check(lifecycle.CreateAndStart(&error), "start the helper before delete-failure coverage");
  check(!lifecycle.Cleanup(&error) &&
            lifecycle.state() == PortableHelperServiceState::CleanupPending &&
            error.find("delete pending") != std::string::npos &&
            backend.staged_cleanup_calls == 0,
        "a failed SCM deletion is exposed as cleanup pending");
  check(lifecycle.Cleanup(&error) &&
            lifecycle.state() == PortableHelperServiceState::Removed &&
            backend.stop_calls == 1 && backend.delete_calls == 2 &&
            backend.staged_cleanup_calls == 1,
        "retry removes a pending service before cleaning its image");
}

void test_staged_image_cleanup_failure_is_visible_and_retryable() {
  FakeBackend backend;
  backend.fail_staged_cleanup_count = 1;
  PortableHelperServiceLifecycle lifecycle(test_spec(), backend);
  std::string error;
  check(lifecycle.CreateAndStart(&error),
        "start the helper before image-cleanup failure coverage");
  check(!lifecycle.Cleanup(&error) &&
            lifecycle.state() == PortableHelperServiceState::CleanupPending &&
            error.find("staged image cleanup pending") != std::string::npos &&
            backend.delete_calls == 1 && backend.staged_cleanup_calls == 1,
        "a staged-image cleanup failure remains visible after service deletion");
  check(lifecycle.Cleanup(&error) &&
            lifecycle.state() == PortableHelperServiceState::Removed &&
            backend.stop_calls == 1 && backend.delete_calls == 2 &&
            backend.staged_cleanup_calls == 2,
        "retry confirms service deletion and retries only the pending image cleanup");
}

void test_recovery_record_is_restored_when_directory_removal_fails() {
  bool record_present = true;
  bool directory_present = true;
  int remove_directory_failures = 1;
  std::vector<std::string> events;
  auto remove_record = [&](std::string* error) {
    events.push_back("remove-record");
    if (!record_present) {
      if (error) *error = "recovery record is missing";
      return false;
    }
    record_present = false;
    return true;
  };
  auto remove_directory = [&](std::string* error) {
    events.push_back("remove-directory");
    if (remove_directory_failures-- > 0) {
      if (error) *error = "directory is temporarily in use";
      return false;
    }
    if (record_present) {
      if (error) *error = "recovery record was not restored";
      return false;
    }
    directory_present = false;
    return true;
  };
  auto directory_is_absent = [&](const std::wstring&, bool* absent,
                                 std::string*) {
    if (absent) *absent = !directory_present;
    return absent != nullptr;
  };
  auto restore_record = [&](std::string* error) {
    events.push_back("restore-record");
    if (record_present) {
      if (error) *error = "recovery record unexpectedly exists";
      return false;
    }
    record_present = true;
    return true;
  };

  std::string error;
  check(!detail::remove_recovery_record_then_directory(
            L"C:\\isolated\\helper", remove_record, remove_directory,
            directory_is_absent, restore_record, &error) &&
            record_present && directory_present &&
            error.find("temporarily in use") != std::string::npos,
        "a failed directory removal restores the recovery record and keeps cleanup pending");
  check(events == std::vector<std::string>{
            "remove-record", "remove-directory", "restore-record"},
        "recovery-record restoration follows the failed directory-removal attempt");

  events.clear();
  check(detail::remove_recovery_record_then_directory(
            L"C:\\isolated\\helper", remove_record, remove_directory,
            directory_is_absent, restore_record, &error) &&
            !record_present && !directory_present,
        "a later cleanup retry removes the restored record and staging directory");

  record_present = true;
  directory_present = true;
  remove_directory_failures = 1;
  auto fail_restore = [](std::string* restore_error) {
    if (restore_error) *restore_error = "recovery volume is read-only";
    return false;
  };
  check(!detail::remove_recovery_record_then_directory(
            L"C:\\isolated\\helper", remove_record, remove_directory,
            directory_is_absent, fail_restore, &error) &&
            error.find("temporarily in use") != std::string::npos &&
            error.find("recovery volume is read-only") != std::string::npos,
        "cleanup reports both the original directory error and recovery-record restoration failure");

  record_present = true;
  directory_present = true;
  remove_directory_failures = 1;
  auto directory_removed_during_failure = [&](std::string* remove_error) {
    events.push_back("remove-directory-raced");
    directory_present = false;
    if (remove_error) *remove_error = "directory disappeared during cleanup";
    return false;
  };
  check(detail::remove_recovery_record_then_directory(
            L"C:\\isolated\\helper", remove_record,
            directory_removed_during_failure,
            [&](const std::wstring&, bool* absent, std::string*) {
              if (absent) *absent = !directory_present;
              return absent != nullptr;
            },
            restore_record, &error) && !directory_present && !record_present,
        "an already absent staging directory is treated as completed cleanup");
}

void test_recovery_intent_scan_selection_and_cleanup_are_retryable() {
  const auto base = test_spec();
  auto make_candidate = [&](uint8_t id_byte) {
    auto instance = base.instance_id;
    instance[0] = id_byte;
    auto parent = base.parent;
    parent.process_id = 300 + id_byte;
    std::wstring directory, image;
    std::string error;
    PortableHelperServiceSpec result;
    const bool ok = portable_helper_staging_paths(
            instance, &directory, &image, &error) &&
        make_portable_helper_service_spec(instance, image, parent, &result, &error);
    check(ok, "build a canonical recovery candidate without creating machine state");
    return result;
  };

  const auto intent_only = make_candidate(0x61);
  const auto record_missing = make_candidate(0x62);
  const auto valid_record = make_candidate(0x63);
  const auto orphan_record = make_candidate(0x64);
  const auto conflicting_record = make_candidate(0x65);
  const auto unavailable_record = make_candidate(0x66);
  const auto invalid_intent = make_candidate(0x67);
  std::map<std::wstring, PortableHelperInstanceId> directories{
      {L"record-missing", record_missing.instance_id},
      {L"valid-record", valid_record.instance_id},
      {L"orphan-record", orphan_record.instance_id},
      {L"conflicting-record", conflicting_record.instance_id},
      {L"unavailable-record", unavailable_record.instance_id},
      {L"invalid-intent", invalid_intent.instance_id},
  };
  std::map<std::wstring, PortableHelperServiceSpec> intents{
      {L"intent-only", intent_only},
      {L"record-missing", record_missing},
      {L"conflicting-record", conflicting_record},
      {L"unavailable-record", unavailable_record},
      {L"invalid-intent", invalid_intent},
  };
  std::set<std::wstring> invalid_intents{L"invalid-intent"};
  size_t record_checks = 0;
  const auto record_check = [&](const PortableHelperInstanceId& id,
                                const PortableHelperServiceSpec* expected,
                                PortableHelperServiceSpec* actual,
                                std::string* message) {
    ++record_checks;
    if (id == record_missing.instance_id || id == orphan_record.instance_id)
      return detail::PortableHelperRecoveryRecordState::Missing;
    if (id == conflicting_record.instance_id) {
      if (message) *message = "injected intent/record mismatch";
      return detail::PortableHelperRecoveryRecordState::Invalid;
    }
    if (id == unavailable_record.instance_id) {
      if (message) *message = "injected record access failure";
      return detail::PortableHelperRecoveryRecordState::Unavailable;
    }
    if (actual == nullptr)
      return detail::PortableHelperRecoveryRecordState::Invalid;
    if (expected != nullptr) {
      *actual = *expected;
    } else if (id == valid_record.instance_id) {
      *actual = valid_record;
    } else {
      return detail::PortableHelperRecoveryRecordState::Invalid;
    }
    return detail::PortableHelperRecoveryRecordState::Valid;
  };
  std::vector<PortableHelperServiceSpec> records;
  PortableHelperRecoveryReport report;
  std::string error;
  check(detail::select_portable_helper_recovery_records(
            directories, intents, invalid_intents, record_check,
            &records, &report, &error),
        "select recovery work from isolated root-entry metadata");
  check(records.size() == 3 && record_checks == 5 && report.invalid == 2 &&
            report.pending == 1,
        "intent-only and missing-record instances recover, while conflicts and uncertainty are retained");
  check(std::any_of(records.begin(), records.end(), [&](const auto& value) {
          return value.instance_id == intent_only.instance_id;
        }) &&
            std::any_of(records.begin(), records.end(), [&](const auto& value) {
              return value.instance_id == record_missing.instance_id;
            }) &&
            std::any_of(records.begin(), records.end(), [&](const auto& value) {
              return value.instance_id == valid_record.instance_id;
            }),
        "selected recovery specs are exactly the durable intent and validated legacy record owners");

  size_t selection_continue_checks = 0;
  size_t cancelled_selection_reads = 0;
  PortableHelperRecoveryReport cancelled_selection_report;
  std::vector<PortableHelperServiceSpec> cancelled_records;
  check(detail::select_portable_helper_recovery_records(
            directories, intents, {},
            [&](const PortableHelperInstanceId&,
                const PortableHelperServiceSpec* expected,
                PortableHelperServiceSpec* actual, std::string*) {
              ++cancelled_selection_reads;
              if (expected && actual) *actual = *expected;
              return detail::PortableHelperRecoveryRecordState::Valid;
            }, &cancelled_records, &cancelled_selection_report, &error,
            [&] { return ++selection_continue_checks < 2; }) &&
            cancelled_selection_report.interrupted &&
            cancelled_selection_reads == 1 && cancelled_records.size() == 1,
        "recovery candidate selection honors stop after its current record read");

  PortableHelperRecoveryReport temporary_report;
  size_t removed = 0;
  size_t cleanup_calls = 0;
  bool fail_temporary_once = true;
  std::set<std::wstring> temporary_files{
      L"stale.intent.tmp", L"retry.intent.tmp"};
  check(detail::cleanup_stale_portable_helper_intent_temporaries(
            {{L"stale", L"stale.intent.tmp"},
             {L"has-directory", L"has-directory.intent.tmp"},
             {L"has-intent", L"has-intent.intent.tmp"},
             {L"retry", L"retry.intent.tmp"}},
            {L"has-directory"}, {L"has-intent"},
            [&](const std::wstring& path, std::string* cleanup_error) {
              ++cleanup_calls;
              if (path == L"retry.intent.tmp" && fail_temporary_once) {
                fail_temporary_once = false;
                if (cleanup_error) *cleanup_error = "sharing violation";
                return false;
              }
              return temporary_files.erase(path) == 1;
            }, &temporary_report, &removed, &error),
        "clean only non-conflicting interrupted intent writes");
  check(removed == 1 && cleanup_calls == 2 && temporary_report.invalid == 2 &&
            temporary_report.pending == 1,
        "stale intent temp is removed, conflicts are preserved, and transient removal failure is retryable");
  size_t cleanup_continue_checks = 0;
  size_t cancelled_temp_cleanup_calls = 0;
  PortableHelperRecoveryReport cancelled_temp_report;
  check(detail::cleanup_stale_portable_helper_intent_temporaries(
            {{L"first", L"first.intent.tmp"},
             {L"second", L"second.intent.tmp"}}, {}, {},
            [&](const std::wstring&, std::string*) {
              ++cancelled_temp_cleanup_calls;
              return true;
            }, &cancelled_temp_report, &removed, &error,
            [&] { return ++cleanup_continue_checks < 2; }) &&
            cancelled_temp_report.interrupted && removed == 1 &&
            cancelled_temp_cleanup_calls == 1,
        "recovery temp cleanup honors stop after the current file operation");
  PortableHelperRecoveryReport temporary_retry_report;
  check(detail::cleanup_stale_portable_helper_intent_temporaries(
            {{L"retry", L"retry.intent.tmp"}}, {}, {},
            [&](const std::wstring& path, std::string*) {
              return temporary_files.erase(path) == 1;
            }, &temporary_retry_report, &removed, &error) &&
            removed == 1 && temporary_retry_report.pending == 0 &&
            temporary_files.empty(),
        "a later recovery pass removes an intent temp after its transient sharing failure clears");

  bool directory_absent = false;
  bool intent_present = true;
  bool fail_intent_remove_once = true;
  size_t intent_removals = 0;
  const auto absence_check = [&](const std::wstring&, bool* absent,
                                 std::string*) {
    if (absent) *absent = directory_absent;
    return absent != nullptr;
  };
  const auto remove_intent = [&](std::string* remove_error) {
    ++intent_removals;
    if (fail_intent_remove_once) {
      fail_intent_remove_once = false;
      if (remove_error) *remove_error = "transient intent delete failure";
      return false;
    }
    if (!directory_absent) {
      if (remove_error) *remove_error = "directory is still present";
      return false;
    }
    intent_present = false;
    return true;
  };
  check(!detail::remove_recovery_intent_after_directory_absent(
            L"isolated-helper", true, absence_check, remove_intent, &error) &&
            intent_present && intent_removals == 0,
        "a failed or incomplete directory deletion keeps the durable intent for retry");
  directory_absent = true;
  check(!detail::remove_recovery_intent_after_directory_absent(
            L"isolated-helper", true, absence_check, remove_intent, &error) &&
            intent_present && intent_removals == 1 &&
            error.find("transient intent delete failure") != std::string::npos,
        "intent deletion failure remains visible and retains the owner record");
  check(detail::remove_recovery_intent_after_directory_absent(
            L"isolated-helper", true, absence_check, remove_intent, &error) &&
            !intent_present && intent_removals == 2,
        "a later retry removes the root intent after directory absence is confirmed");
}

void test_interrupted_recovery_temporary_is_hardened_before_removal() {
  std::vector<std::string> events;
  std::string error;
  const auto action = [&](const char* name) {
    return [&, name](const std::wstring&, std::string*) {
      events.emplace_back(name);
      return true;
    };
  };
  check(detail::harden_and_remove_interrupted_recovery_file(
            L"isolated.intent.tmp", action("harden"), action("verify"),
            action("remove"), &error) &&
            events == std::vector<std::string>{"harden", "verify", "remove"},
        "an interrupted recovery temp is hardened and revalidated before deletion");

  events.clear();
  check(!detail::harden_and_remove_interrupted_recovery_file(
            L"isolated.intent.tmp",
            [&](const std::wstring&, std::string* message) {
              events.emplace_back("harden");
              if (message) *message = "active writer sharing violation";
              return false;
            }, action("verify"), action("remove"), &error) &&
            events == std::vector<std::string>{"harden"} &&
            error == "active writer sharing violation",
        "an in-flight writer prevents temp hardening and deletion until a later scan");

  events.clear();
  check(!detail::harden_and_remove_interrupted_recovery_file(
            L"isolated.intent.tmp", action("harden"),
            [&](const std::wstring&, std::string* message) {
              events.emplace_back("verify");
              if (message) *message = "file identity changed";
              return false;
            }, action("remove"), &error) &&
            events == std::vector<std::string>{"harden", "verify"} &&
            error == "file identity changed",
        "an unverifiable interrupted temp is retained without deletion");
}

void test_recovery_scan_keeps_live_parent_and_cleans_only_stale_records() {
  const auto active = test_spec();
  auto build_spec = [&](uint8_t id_byte, uint32_t process_id,
                        PortableHelperServiceSpec* result) {
    auto instance = active.instance_id;
    instance[0] = id_byte;
    auto parent = active.parent;
    parent.process_id = process_id;
    std::wstring directory, image;
    std::string ignored;
    if (!portable_helper_staging_paths(instance, &directory, &image, &ignored))
      return false;
    return make_portable_helper_service_spec(instance, image, parent,
                                             result, &ignored);
  };
  PortableHelperServiceSpec stale, unresolved;
  check(build_spec(0x43, 101, &stale) &&
            build_spec(0x44, 102, &unresolved),
        "build distinct recovery candidates with valid instance identities");
  if (stale.service_name.empty() || unresolved.service_name.empty()) return;

  FakeBackend backend;
  PortableHelperRecoveryReport report;
  std::string error;
  const bool recovered = recover_portable_helper_records(
      {active, stale, unresolved},
      [](const PortableHelperProcessIdentity& parent, bool* alive,
         std::string* detail) {
        if (parent.process_id == 102) {
          if (detail) *detail = "parent identity query unavailable";
          return false;
        }
        if (alive) *alive = parent.process_id == 100;
        return true;
      },
      backend, &report, &error);
  check(recovered && report.inspected == 3 && report.active == 1 &&
            report.cleaned == 1 && report.pending == 1 && report.invalid == 0,
        "recovery retains an exact live parent, cleans an exited parent and reports uncertainty");
  check(backend.events == std::vector<std::string>{
            "stop", "delete", "remove-image"},
        "recovery cleanup stops and deletes only the stale record's exact service before its image");
}

void test_recovery_stops_after_current_backend_operation_when_cancelled() {
  FakeBackend backend;
  const auto base = test_spec();
  PortableHelperServiceSpec first, second, third;
  auto build_spec = [&](uint8_t id_byte, uint32_t process_id,
                        PortableHelperServiceSpec* result) {
    auto instance = base.instance_id;
    instance[0] = id_byte;
    auto parent = base.parent;
    parent.process_id = process_id;
    std::wstring directory, image;
    std::string ignored;
    return portable_helper_staging_paths(instance, &directory, &image, &ignored) &&
        make_portable_helper_service_spec(instance, image, parent, result, &ignored);
  };
  check(build_spec(0x51, 201, &first) && build_spec(0x52, 202, &second) &&
            build_spec(0x53, 203, &third),
        "build valid recovery candidates for cancellation coverage");
  PortableHelperRecoveryReport report;
  std::string error;
  check(recover_portable_helper_records(
            {first, second, third},
            [](const PortableHelperProcessIdentity&, bool* alive,
               std::string*) {
              *alive = false;
              return true;
            },
            backend, &report, &error,
            [] { return false; }),
        "cancel helper recovery without failing the enclosing host service");
  check(report.interrupted && report.inspected == 0 && report.cleaned == 0 &&
            backend.stop_calls == 0 && backend.delete_calls == 0 &&
            backend.staged_cleanup_calls == 0,
        "recovery observes cancellation before the first backend mutation");

  backend = FakeBackend{};
  size_t continue_checks = 0;
  check(recover_portable_helper_records(
            {first, second, third},
            [](const PortableHelperProcessIdentity&, bool* alive,
               std::string*) {
              *alive = false;
              return true;
            },
            backend, &report, &error,
            [&continue_checks] { return ++continue_checks < 2; }),
        "cancel a recovery pass after its first backend operation");
  check(report.interrupted && report.inspected == 1 && report.cleaned == 0 &&
            backend.stop_calls == 1 && backend.delete_calls == 0 &&
            backend.staged_cleanup_calls == 0,
        "recovery stops at a completed SCM operation and defers the remaining cleanup safely");
}

void test_create_failure_never_starts_or_deletes_a_collision() {
  FakeBackend backend;
  backend.fail_create = true;
  backend.simulate_name_collision = true;
  PortableHelperServiceLifecycle lifecycle(test_spec(), backend);
  std::string error;
  check(!lifecycle.CreateAndStart(&error) &&
            lifecycle.state() == PortableHelperServiceState::CleanupPending,
        "a service-name collision fails without claiming ownership");
  check(backend.start_calls == 0 && backend.stop_calls == 0 &&
            backend.delete_calls == 0 && backend.staged_cleanup_calls == 1,
        "a colliding service is never started, stopped, deleted or deprived of its image");
  backend.fail_create = false;
  backend.service_registered = false;
  check(lifecycle.Cleanup(&error) &&
            lifecycle.state() == PortableHelperServiceState::Removed &&
            backend.delete_calls == 0 && backend.staged_cleanup_calls == 2,
        "once the collision is gone, cleanup removes only the staged image");
}

void test_invalid_spec_never_reaches_the_service_backend() {
  auto spec = test_spec();
  spec.service_name = L"chast-host";
  FakeBackend backend;
  PortableHelperServiceLifecycle lifecycle(std::move(spec), backend);
  std::string error;
  check(!lifecycle.CreateAndStart(&error) &&
            lifecycle.state() == PortableHelperServiceState::NotCreated &&
            !error.empty(),
        "the installed service name is rejected as a helper instance name");
  check(backend.create_calls == 0 && backend.start_calls == 0 &&
            backend.stop_calls == 0 && backend.delete_calls == 0,
        "an invalid service spec cannot reach any backend operation");
}

}  // namespace

int main() {
  test_instance_names_and_spec_validation();
  test_service_start_arguments_are_exact_and_instance_bound();
  test_recovery_record_is_versioned_and_instance_bound();
  test_staging_persists_recovery_before_copy_and_rolls_back_safely();
  test_release_manifest_verification();
  test_recovery_root_enumeration_uses_real_isolated_directory_entries();
  test_recovery_file_transaction_persists_and_loads_in_isolated_directory();
  test_release_policy_rejects_untrusted_or_unconfigured_images();
  test_helper_image_copy_is_validated_and_exclusive();
  test_successful_lifecycle_is_ordered_and_idempotent();
  test_start_failure_attempts_stop_and_delete();
  test_control_channel_failure_rolls_back_service_start();
  test_stop_failure_prevents_delete_and_can_be_retried();
  test_delete_failure_is_visible_and_retryable();
  test_staged_image_cleanup_failure_is_visible_and_retryable();
  test_recovery_record_is_restored_when_directory_removal_fails();
  test_recovery_intent_scan_selection_and_cleanup_are_retryable();
  test_interrupted_recovery_temporary_is_hardened_before_removal();
  test_recovery_scan_keeps_live_parent_and_cleans_only_stale_records();
  test_recovery_stops_after_current_backend_operation_when_cancelled();
  test_create_failure_never_starts_or_deletes_a_collision();
  test_invalid_spec_never_reaches_the_service_backend();
  return failures == 0 ? 0 : 1;
}
