#define NOMINMAX
#include "portable_helper_staging.h"

#include <windows.h>
#include <aclapi.h>
#include <shlobj.h>
#include <sddl.h>

#include <openssl/evp.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdio>
#include <exception>
#include <filesystem>
#include <limits>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "chast/access_ticket.h"
#include "chast/machine_state_security.h"
#include "portable_helper_recovery.h"
#include "portable_helper_protocol.h"

namespace chast::host {
namespace {

constexpr uint64_t kMaximumHelperImageBytes = 512ull * 1024 * 1024;
constexpr uint64_t kMaximumReleaseManifestBytes = 16 * 1024;
constexpr uint64_t kMaximumReleaseSignatureBytes = 512;
constexpr DWORD kCopyBufferBytes = 64 * 1024;
#ifndef CHAST_PORTABLE_HELPER_RELEASE_PUBKEY
#define CHAST_PORTABLE_HELPER_RELEASE_PUBKEY ""
#endif
#ifndef CHAST_PORTABLE_HELPER_RELEASE_KEY_ID
#define CHAST_PORTABLE_HELPER_RELEASE_KEY_ID ""
#endif
#ifndef CHAST_PORTABLE_HELPER_RELEASE_KEYS
#define CHAST_PORTABLE_HELPER_RELEASE_KEYS ""
#endif
#ifndef CHAST_PORTABLE_HELPER_RELEASE_NAME
#define CHAST_PORTABLE_HELPER_RELEASE_NAME "chast-host.exe"
#endif
constexpr char kConfiguredReleasePublicKey[] =
    CHAST_PORTABLE_HELPER_RELEASE_PUBKEY;
constexpr char kConfiguredReleaseKeyID[] =
    CHAST_PORTABLE_HELPER_RELEASE_KEY_ID;
// Optional comma-separated rotation set of key_id:public_key entries. It is
// combined with the legacy single pair above.
constexpr char kConfiguredReleaseKeys[] =
    CHAST_PORTABLE_HELPER_RELEASE_KEYS;
constexpr char kConfiguredReleaseName[] =
    CHAST_PORTABLE_HELPER_RELEASE_NAME;
constexpr char kReleaseManifestMagic[] = "chast-release-manifest-v1";
constexpr size_t kEd25519PublicKeyBytes = 32;
constexpr size_t kEd25519SignatureBytes = 64;
constexpr size_t kMaximumReleasePins = 8;

class ScopedHandle {
 public:
  explicit ScopedHandle(HANDLE value = INVALID_HANDLE_VALUE) : value_(value) {}
  ~ScopedHandle() {
    if (valid()) CloseHandle(value_);
  }
  ScopedHandle(const ScopedHandle&) = delete;
  ScopedHandle& operator=(const ScopedHandle&) = delete;
  ScopedHandle(ScopedHandle&& other) noexcept
      : value_(other.release()) {}
  ScopedHandle& operator=(ScopedHandle&& other) noexcept {
    if (this != &other) {
      if (valid()) CloseHandle(value_);
      value_ = other.release();
    }
    return *this;
  }
  HANDLE get() const { return value_; }
  bool valid() const { return value_ != INVALID_HANDLE_VALUE && value_ != nullptr; }
  HANDLE release() { return std::exchange(value_, INVALID_HANDLE_VALUE); }
  void reset() {
    if (valid()) CloseHandle(value_);
    value_ = INVALID_HANDLE_VALUE;
  }

 private:
  HANDLE value_;
};

bool fail(std::string* error, const std::string& message) {
  if (error != nullptr) *error = message;
  return false;
}

std::string win32_error(const char* operation, DWORD code) {
  return std::string(operation) + " failed (Win32 error " +
      std::to_string(code) + ")";
}

void append_cleanup_error(std::string* error, const std::string& cleanup);
bool delete_file_if_present(const std::wstring& path, const char* operation,
                            std::string* error);

bool plain_directory(const std::wstring& path, bool* exists,
                     std::string* error) {
  if (exists == nullptr) return fail(error, "missing directory state output");
  *exists = false;
  const DWORD attributes = GetFileAttributesW(path.c_str());
  if (attributes == INVALID_FILE_ATTRIBUTES) {
    const DWORD code = GetLastError();
    if (code == ERROR_FILE_NOT_FOUND || code == ERROR_PATH_NOT_FOUND) return true;
    return fail(error, win32_error("GetFileAttributes(directory)", code));
  }
  if ((attributes & FILE_ATTRIBUTE_DIRECTORY) == 0 ||
      (attributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0)
    return fail(error, "portable helper staging path is not a plain directory");
  *exists = true;
  return true;
}

bool create_machine_state_directory(const std::wstring& path,
                                    std::string* error) {
  bool exists = false;
  if (!plain_directory(path, &exists, error)) return false;
  if (exists) return chast::machine_state_directory_trusted(path, error);

  PSECURITY_DESCRIPTOR descriptor = nullptr;
  constexpr wchar_t kDirectoryDacl[] =
      L"D:PAI(A;OICI;FA;;;SY)(A;OICI;FA;;;BA)";
  if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(
          kDirectoryDacl, SDDL_REVISION_1, &descriptor, nullptr))
    return fail(error, win32_error("build staging directory DACL", GetLastError()));
  SECURITY_ATTRIBUTES attributes{sizeof(attributes), descriptor, FALSE};
  const BOOL created = CreateDirectoryW(path.c_str(), &attributes);
  const DWORD create_error = created ? ERROR_SUCCESS : GetLastError();
  LocalFree(descriptor);
  if (!created) {
    if (create_error != ERROR_ALREADY_EXISTS)
      return fail(error, win32_error("CreateDirectory(staging root)", create_error));
    // Another authorized creator may have won the race. It must finish
    // hardening before this process accepts the shared root.
    return chast::machine_state_directory_trusted(path, error);
  }

  // The directory was just created empty with a protected DACL, so the
  // recursive migration helper cannot traverse or alter another instance.
  if (!chast::harden_machine_state_directory(path, error)) {
    RemoveDirectoryW(path.c_str());
    return false;
  }
  return chast::machine_state_directory_trusted(path, error);
}

bool create_exclusive_instance_directory(const std::wstring& path,
                                         bool* created_out,
                                         std::string* error) {
  if (created_out == nullptr)
    return fail(error, "missing helper instance directory creation output");
  *created_out = false;
  PSECURITY_DESCRIPTOR descriptor = nullptr;
  constexpr wchar_t kDirectoryDacl[] =
      L"D:PAI(A;OICI;FA;;;SY)(A;OICI;FA;;;BA)";
  if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(
          kDirectoryDacl, SDDL_REVISION_1, &descriptor, nullptr))
    return fail(error, win32_error("build helper instance DACL", GetLastError()));
  SECURITY_ATTRIBUTES attributes{sizeof(attributes), descriptor, FALSE};
  const BOOL created = CreateDirectoryW(path.c_str(), &attributes);
  const DWORD create_error = created ? ERROR_SUCCESS : GetLastError();
  LocalFree(descriptor);
  if (!created) {
    return fail(error, create_error == ERROR_ALREADY_EXISTS
        ? "portable helper instance directory already exists"
        : win32_error("CreateDirectory(helper instance)", create_error));
  }
  *created_out = true;
  if (!chast::harden_machine_state_directory(path, error)) {
    if (!RemoveDirectoryW(path.c_str()))
      append_cleanup_error(error,
          win32_error("RemoveDirectory(helper instance rollback)", GetLastError()));
    else
      *created_out = false;
    return false;
  }
  return chast::machine_state_directory_trusted(path, error);
}

void append_cleanup_error(std::string* error, const std::string& cleanup) {
  if (error == nullptr || cleanup.empty()) return;
  if (!error->empty()) *error += "; ";
  *error += cleanup;
}

bool remove_created_instance(const PortableHelperServiceSpec& spec,
                             bool recovery_record_was_created,
                             bool directory_was_created,
                             std::string* error) {
  if (!directory_was_created) return true;
  if (!delete_file_if_present(spec.executable_path,
                              "DeleteFile(helper image)", error) ||
      !delete_file_if_present(
          portable_helper_release_manifest_path(spec.staging_directory),
          "DeleteFile(helper release manifest)", error) ||
      !delete_file_if_present(
          portable_helper_release_signature_path(spec.staging_directory),
          "DeleteFile(helper release signature)", error))
    return false;

  const auto remove_directory = [&spec](std::string* action_error) {
    const DWORD attributes = GetFileAttributesW(spec.staging_directory.c_str());
    if (attributes == INVALID_FILE_ATTRIBUTES) {
      const DWORD code = GetLastError();
      if (code == ERROR_FILE_NOT_FOUND || code == ERROR_PATH_NOT_FOUND) return true;
      return fail(action_error, win32_error("GetFileAttributes(helper instance)", code));
    }
    if ((attributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) !=
        FILE_ATTRIBUTE_DIRECTORY)
      return fail(action_error, "helper staging directory changed before rollback");
    if (!chast::machine_state_directory_trusted(spec.staging_directory,
                                                 action_error))
      return false;
    if (!RemoveDirectoryW(spec.staging_directory.c_str()))
      return fail(action_error,
                  win32_error("RemoveDirectory(helper instance)", GetLastError()));
    return true;
  };

  if (!recovery_record_was_created) return remove_directory(error);
  return detail::remove_recovery_record_then_directory(
      spec.staging_directory,
      [&spec](std::string* action_error) {
        return remove_portable_helper_recovery_record(spec, action_error);
      },
      remove_directory,
      [](const std::wstring& directory, bool* absent,
         std::string* action_error) {
        if (absent == nullptr)
          return fail(action_error, "missing helper staging absence output");
        *absent = false;
        const DWORD attributes = GetFileAttributesW(directory.c_str());
        if (attributes != INVALID_FILE_ATTRIBUTES) return true;
        const DWORD code = GetLastError();
        if (code == ERROR_FILE_NOT_FOUND || code == ERROR_PATH_NOT_FOUND) {
          *absent = true;
          return true;
        }
        return fail(action_error,
                    win32_error("GetFileAttributes(helper instance)", code));
      },
      [&spec](std::string* action_error) {
        return write_portable_helper_recovery_record(spec, action_error);
      },
      error);
}

bool read_exact_at(HANDLE file, uint64_t offset, void* buffer, DWORD length,
                   std::string* error) {
  if (offset > static_cast<uint64_t>(std::numeric_limits<LONGLONG>::max()))
    return fail(error, "portable helper image header offset is invalid");
  LARGE_INTEGER position{};
  position.QuadPart = static_cast<LONGLONG>(offset);
  if (!SetFilePointerEx(file, position, nullptr, FILE_BEGIN))
    return fail(error, win32_error("SetFilePointerEx(helper image)", GetLastError()));
  auto* bytes = static_cast<uint8_t*>(buffer);
  DWORD total = 0;
  while (total < length) {
    DWORD read = 0;
    if (!ReadFile(file, bytes + total, length - total, &read, nullptr))
      return fail(error, win32_error("ReadFile(helper image header)", GetLastError()));
    if (read == 0) return fail(error, "portable helper image header is truncated");
    total += read;
  }
  return true;
}

bool validate_executable_image(HANDLE source, uint64_t size,
                               std::string* error) {
  if (size < sizeof(IMAGE_DOS_HEADER) || size > kMaximumHelperImageBytes)
    return fail(error, "portable helper image size is outside the accepted range");
  IMAGE_DOS_HEADER dos{};
  if (!read_exact_at(source, 0, &dos, sizeof(dos), error)) return false;
  if (dos.e_magic != IMAGE_DOS_SIGNATURE || dos.e_lfanew < sizeof(dos))
    return fail(error, "portable helper source is not a PE executable");
  const uint64_t nt_offset = static_cast<uint32_t>(dos.e_lfanew);
  const uint64_t minimum_end = nt_offset + sizeof(DWORD) +
      sizeof(IMAGE_FILE_HEADER) + sizeof(WORD);
  if (minimum_end > size)
    return fail(error, "portable helper PE headers are truncated");

  DWORD signature = 0;
  IMAGE_FILE_HEADER header{};
  WORD optional_magic = 0;
  if (!read_exact_at(source, nt_offset, &signature, sizeof(signature), error) ||
      !read_exact_at(source, nt_offset + sizeof(signature), &header,
                     sizeof(header), error) ||
      !read_exact_at(source, nt_offset + sizeof(signature) + sizeof(header),
                     &optional_magic, sizeof(optional_magic), error))
    return false;
  if (signature != IMAGE_NT_SIGNATURE ||
      (header.Characteristics & IMAGE_FILE_EXECUTABLE_IMAGE) == 0 ||
      (optional_magic != IMAGE_NT_OPTIONAL_HDR32_MAGIC &&
       optional_magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC))
    return fail(error, "portable helper source has invalid PE image headers");
  return true;
}

bool valid_release_name(std::string_view value) {
  if (value.empty() || value.size() > 128 ||
      value == "." || value == "..")
    return false;
  const auto alpha_numeric = [](char character) {
    return (character >= 'a' && character <= 'z') ||
           (character >= 'A' && character <= 'Z') ||
           (character >= '0' && character <= '9');
  };
  if (!alpha_numeric(value.front())) return false;
  return std::all_of(value.begin(), value.end(), [&](char character) {
    return alpha_numeric(character) || character == '.' || character == '_' ||
           character == '-';
  });
}

bool valid_lower_hex(std::string_view value, size_t length) {
  if (value.size() != length) return false;
  return std::all_of(value.begin(), value.end(), [](char character) {
    return (character >= '0' && character <= '9') ||
           (character >= 'a' && character <= 'f');
  });
}

bool valid_key_id(std::string_view value) {
  return valid_lower_hex(value, 16);
}

bool valid_version(std::string_view value) {
  if (value.empty() || value.size() > 128) return false;
  return std::all_of(value.begin(), value.end(), [](char character) {
    return (character >= 'a' && character <= 'z') ||
           (character >= 'A' && character <= 'Z') ||
           (character >= '0' && character <= '9') ||
           character == '.' || character == '_' || character == '-' ||
           character == '+';
  });
}

bool valid_build_id(std::string_view value) {
  if (value.empty() || value.size() > 128) return false;
  return std::all_of(value.begin(), value.end(), [](char character) {
    return (character >= 'a' && character <= 'z') ||
           (character >= 'A' && character <= 'Z') ||
           (character >= '0' && character <= '9') ||
           character == '.' || character == '_' || character == '-' ||
           character == '+' || character == ':';
  });
}

bool parse_decimal_size(std::string_view text, uint64_t* value) {
  if (value == nullptr || text.empty() || text.size() > 20) return false;
  if (text.size() > 1 && text.front() == '0') return false;
  uint64_t parsed = 0;
  for (const char character : text) {
    if (character < '0' || character > '9') return false;
    const uint64_t digit = static_cast<uint64_t>(character - '0');
    if (parsed > (std::numeric_limits<uint64_t>::max() - digit) / 10)
      return false;
    parsed = parsed * 10 + digit;
  }
  *value = parsed;
  return true;
}

struct ReleaseManifest {
  std::string key_id;
  std::string name;
  std::string version;
  uint64_t size = 0;
  std::string sha256;
  std::string build_id;
};

bool parse_release_manifest(const std::vector<uint8_t>& bytes,
                            ReleaseManifest* manifest, std::string* error) {
  if (manifest == nullptr) return fail(error, "missing release manifest output");
  *manifest = {};
  if (bytes.empty() || bytes.size() > kMaximumReleaseManifestBytes)
    return fail(error, "portable helper release manifest size is invalid");
  if (std::find(bytes.begin(), bytes.end(), 0) != bytes.end())
    return fail(error, "portable helper release manifest contains NUL");
  const std::string_view text(reinterpret_cast<const char*>(bytes.data()),
                              bytes.size());
  if (text.back() != '\n')
    return fail(error, "portable helper release manifest must end with a newline");
  std::vector<std::string_view> lines;
  size_t begin = 0;
  while (begin < text.size()) {
    const size_t end = text.find('\n', begin);
    if (end == std::string_view::npos)
      return fail(error, "portable helper release manifest is truncated");
    lines.push_back(text.substr(begin, end - begin));
    begin = end + 1;
  }
  if (lines.size() != 7)
    return fail(error, "portable helper release manifest has an unexpected field count");
  if (lines[0] != kReleaseManifestMagic)
    return fail(error, "portable helper release manifest has an unsupported version");

  const auto field = [&](size_t index, std::string_view prefix,
                         std::string_view* value) {
    const std::string_view line = lines[index];
    if (line.size() <= prefix.size() || line.substr(0, prefix.size()) != prefix)
      return false;
    *value = line.substr(prefix.size());
    return true;
  };
  std::string_view key_id, name, version, size, sha256, build_id;
  if (!field(1, "key_id=", &key_id) || !field(2, "name=", &name) ||
      !field(3, "version=", &version) || !field(4, "size=", &size) ||
      !field(5, "sha256=", &sha256) || !field(6, "build_id=", &build_id))
    return fail(error, "portable helper release manifest fields are not canonical");
  if (!valid_key_id(key_id))
    return fail(error, "portable helper release manifest key id is invalid");
  if (!valid_release_name(name))
    return fail(error, "portable helper release manifest name is invalid");
  if (!valid_version(version))
    return fail(error, "portable helper release manifest version is invalid");
  if (!parse_decimal_size(size, &manifest->size) || manifest->size == 0 ||
      manifest->size > kMaximumHelperImageBytes)
    return fail(error, "portable helper release manifest size is invalid");
  if (!valid_lower_hex(sha256, 64))
    return fail(error, "portable helper release manifest sha256 is invalid");
  if (!valid_build_id(build_id))
    return fail(error, "portable helper release manifest build id is invalid");
  manifest->key_id.assign(key_id);
  manifest->name.assign(name);
  manifest->version.assign(version);
  manifest->sha256.assign(sha256);
  manifest->build_id.assign(build_id);
  return true;
}

bool read_bounded_regular_file(const std::wstring& path, uint64_t maximum,
                               std::vector<uint8_t>* contents,
                               std::string* error) {
  if (contents == nullptr) return fail(error, "missing file contents output");
  contents->clear();
  HANDLE raw = CreateFileW(path.c_str(), GENERIC_READ | FILE_READ_ATTRIBUTES,
      FILE_SHARE_READ, nullptr, OPEN_EXISTING,
      FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
  if (raw == INVALID_HANDLE_VALUE)
    return fail(error, win32_error("OpenFile(release metadata)", GetLastError()));
  ScopedHandle file(raw);
  FILE_ATTRIBUTE_TAG_INFO tag{};
  if (!GetFileInformationByHandleEx(file.get(), FileAttributeTagInfo, &tag,
                                    sizeof(tag)))
    return fail(error, win32_error("inspect release metadata", GetLastError()));
  if ((tag.FileAttributes &
       (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) != 0)
    return fail(error, "release metadata is a directory or reparse point");
  BY_HANDLE_FILE_INFORMATION information{};
  if (!GetFileInformationByHandle(file.get(), &information))
    return fail(error, win32_error("GetFileInformation(release metadata)",
                                   GetLastError()));
  if (information.nNumberOfLinks != 1)
    return fail(error, "release metadata must not have additional hard links");
  const uint64_t size =
      (static_cast<uint64_t>(information.nFileSizeHigh) << 32) |
      information.nFileSizeLow;
  if (size == 0 || size > maximum)
    return fail(error, "release metadata size is invalid");
  contents->resize(static_cast<size_t>(size));
  size_t offset = 0;
  while (offset < contents->size()) {
    const DWORD request = static_cast<DWORD>(std::min<uint64_t>(
        contents->size() - offset, kCopyBufferBytes));
    DWORD read = 0;
    if (!ReadFile(file.get(), contents->data() + offset, request, &read, nullptr))
      return fail(error, win32_error("ReadFile(release metadata)", GetLastError()));
    if (read == 0) return fail(error, "release metadata ended unexpectedly");
    offset += read;
  }
  uint8_t extra = 0;
  DWORD extra_read = 0;
  if (!ReadFile(file.get(), &extra, 1, &extra_read, nullptr))
    return fail(error, win32_error("ReadFile(release metadata)", GetLastError()));
  if (extra_read != 0)
    return fail(error, "release metadata changed while it was read");
  return true;
}

bool hash_open_image(HANDLE image, uint64_t size,
                     std::array<uint8_t, 32>* digest, std::string* error) {
  if (digest == nullptr) return fail(error, "missing release digest output");
  LARGE_INTEGER beginning{};
  if (!SetFilePointerEx(image, beginning, nullptr, FILE_BEGIN))
    return fail(error, win32_error("rewind helper image", GetLastError()));
  EVP_MD_CTX* context = EVP_MD_CTX_new();
  if (context == nullptr || EVP_DigestInit_ex(context, EVP_sha256(), nullptr) != 1) {
    EVP_MD_CTX_free(context);
    return fail(error, "cannot initialize the release SHA-256 digest");
  }
  std::array<uint8_t, kCopyBufferBytes> buffer{};
  uint64_t remaining = size;
  while (remaining != 0) {
    const DWORD request = static_cast<DWORD>(std::min<uint64_t>(
        remaining, static_cast<uint64_t>(buffer.size())));
    DWORD read = 0;
    if (!ReadFile(image, buffer.data(), request, &read, nullptr)) {
      EVP_MD_CTX_free(context);
      return fail(error, win32_error("ReadFile(helper image)", GetLastError()));
    }
    if (read == 0) {
      EVP_MD_CTX_free(context);
      return fail(error, "portable helper image ended while hashing");
    }
    if (EVP_DigestUpdate(context, buffer.data(), read) != 1) {
      EVP_MD_CTX_free(context);
      return fail(error, "cannot update the release SHA-256 digest");
    }
    remaining -= read;
  }
  unsigned int length = 0;
  const bool finalized =
      EVP_DigestFinal_ex(context, digest->data(), &length) == 1 &&
      length == digest->size();
  EVP_MD_CTX_free(context);
  return finalized ? true
                   : fail(error, "cannot finalize the release SHA-256 digest");
}

bool ed25519_verify(const std::vector<uint8_t>& message,
                    const std::vector<uint8_t>& signature,
                    const std::vector<uint8_t>& public_key) {
  if (signature.size() != kEd25519SignatureBytes ||
      public_key.size() != kEd25519PublicKeyBytes)
    return false;
  EVP_PKEY* key = EVP_PKEY_new_raw_public_key(
      EVP_PKEY_ED25519, nullptr, public_key.data(), public_key.size());
  if (key == nullptr) return false;
  EVP_MD_CTX* context = EVP_MD_CTX_new();
  const bool accepted = context != nullptr &&
      EVP_DigestVerifyInit(context, nullptr, nullptr, nullptr, key) == 1 &&
      EVP_DigestVerify(context, signature.data(), signature.size(),
                       message.data(), message.size()) == 1;
  EVP_MD_CTX_free(context);
  EVP_PKEY_free(key);
  return accepted;
}

bool public_key_matches_release_key_id(
    std::string_view expected_key_id,
    const std::vector<uint8_t>& public_key) {
  std::array<uint8_t, 32> digest{};
  unsigned int length = 0;
  if (public_key.size() != kEd25519PublicKeyBytes ||
      EVP_Digest(public_key.data(), public_key.size(), digest.data(), &length,
                 EVP_sha256(), nullptr) != 1 ||
      length != digest.size())
    return false;
  constexpr char digits[] = "0123456789abcdef";
  std::string actual;
  actual.reserve(16);
  for (size_t index = 0; index < 8; ++index) {
    actual.push_back(digits[digest[index] >> 4]);
    actual.push_back(digits[digest[index] & 0x0f]);
  }
  return actual == expected_key_id;
}

bool validate_release_pins(const std::vector<PortableHelperReleasePin>& pins,
                           std::string* error) {
  if (pins.empty())
    return fail(error, "portable helper release pins are not configured");
  if (pins.size() > kMaximumReleasePins)
    return fail(error, "at most eight portable helper release pins may be configured");
  std::vector<std::string> seen_ids;
  seen_ids.reserve(pins.size());
  for (const PortableHelperReleasePin& pin : pins) {
    if (!valid_key_id(pin.key_id))
      return fail(error, "portable helper release key id is invalid");
    std::vector<uint8_t> public_key;
    if (!chast::decode_ticket_base64url(pin.public_key, &public_key) ||
        public_key.size() != kEd25519PublicKeyBytes)
      return fail(error, "portable helper release public key is not a 32-byte base64url Ed25519 key");
    if (!public_key_matches_release_key_id(pin.key_id, public_key))
      return fail(error, "portable helper release key id does not match its public key");
    if (std::find(seen_ids.begin(), seen_ids.end(), pin.key_id) !=
        seen_ids.end())
      return fail(error, "portable helper release key ids must be unique");
    seen_ids.push_back(pin.key_id);
  }
  return true;
}

// Builds the compile-time pin set. A malformed entry fails closed instead of
// being ignored, so a typo during key rotation cannot weaken the pin set.
bool configured_release_pins(std::vector<PortableHelperReleasePin>* pins,
                             std::string* error) {
  return parse_portable_helper_release_pins(
      kConfiguredReleaseKeys, kConfiguredReleasePublicKey,
      kConfiguredReleaseKeyID, pins, error);
}

bool open_release_image(const std::wstring& path, ScopedHandle* image,
                        uint64_t* size, std::string* error) {
  if (image == nullptr || size == nullptr)
    return fail(error, "missing release image output");
  HANDLE raw = CreateFileW(path.c_str(), GENERIC_READ | FILE_READ_ATTRIBUTES,
      FILE_SHARE_READ, nullptr, OPEN_EXISTING,
      FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
  if (raw == INVALID_HANDLE_VALUE)
    return fail(error, win32_error("OpenFile(release image)", GetLastError()));
  ScopedHandle opened(raw);
  FILE_ATTRIBUTE_TAG_INFO tag{};
  if (!GetFileInformationByHandleEx(raw, FileAttributeTagInfo, &tag, sizeof(tag)))
    return fail(error, win32_error("inspect release image", GetLastError()));
  if ((tag.FileAttributes &
       (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) != 0)
    return fail(error, "release image is a directory or reparse point");
  BY_HANDLE_FILE_INFORMATION information{};
  if (!GetFileInformationByHandle(raw, &information))
    return fail(error, win32_error("GetFileInformation(release image)",
                                   GetLastError()));
  if (information.nNumberOfLinks != 1)
    return fail(error, "release image must not have additional hard links");
  *size = (static_cast<uint64_t>(information.nFileSizeHigh) << 32) |
          information.nFileSizeLow;
  if (!validate_executable_image(raw, *size, error)) return false;
  *image = std::move(opened);
  return true;
}

bool verify_release_with_open_image(
    HANDLE image, const std::wstring& image_path, uint64_t image_size,
    const std::wstring& manifest_path, const std::wstring& signature_path,
    const std::vector<PortableHelperReleasePin>& pins,
    std::string_view expected_release_name, bool require_image_name,
    std::string* error) {
  if (image == nullptr || image == INVALID_HANDLE_VALUE)
    return fail(error, "missing release image handle");
  if (!validate_release_pins(pins, error)) return false;

  std::vector<uint8_t> manifest_bytes;
  if (!read_bounded_regular_file(manifest_path, kMaximumReleaseManifestBytes,
                                 &manifest_bytes, error))
    return false;
  ReleaseManifest manifest;
  if (!parse_release_manifest(manifest_bytes, &manifest, error)) return false;
  const PortableHelperReleasePin* signer = nullptr;
  for (const PortableHelperReleasePin& pin : pins) {
    if (pin.key_id == manifest.key_id) {
      signer = &pin;
      break;
    }
  }
  if (signer == nullptr)
    return fail(error, "portable helper release manifest key id does not match any pinned publisher");
  std::vector<uint8_t> public_key;
  if (!chast::decode_ticket_base64url(signer->public_key, &public_key) ||
      public_key.size() != kEd25519PublicKeyBytes)
    return fail(error, "portable helper release public key is not a 32-byte base64url Ed25519 key");

  std::vector<uint8_t> signature_text;
  if (!read_bounded_regular_file(signature_path, kMaximumReleaseSignatureBytes,
                                 &signature_text, error))
    return false;
  std::string signature;
  signature.assign(reinterpret_cast<const char*>(signature_text.data()),
                   signature_text.size());
  while (!signature.empty() &&
         (signature.back() == '\r' || signature.back() == '\n'))
    signature.pop_back();
  std::vector<uint8_t> signature_bytes;
  if (!chast::decode_ticket_base64url(signature, &signature_bytes) ||
      signature_bytes.size() != kEd25519SignatureBytes)
    return fail(error, "portable helper release signature is not a 64-byte base64url Ed25519 signature");
  if (!ed25519_verify(manifest_bytes, signature_bytes, public_key))
    return fail(error, "portable helper release manifest signature is invalid");

  if (!expected_release_name.empty() &&
      manifest.name != expected_release_name)
    return fail(error, "portable helper release manifest names a different executable");
  if (require_image_name) {
    const std::wstring manifest_name(manifest.name.begin(), manifest.name.end());
    const std::wstring image_name =
        std::filesystem::path(image_path).filename().wstring();
    if (_wcsicmp(image_name.c_str(), manifest_name.c_str()) != 0)
      return fail(error, "portable helper image name does not match its release manifest");
  }

  if (image_size != manifest.size)
    return fail(error, "portable helper image size does not match its release manifest");
  std::array<uint8_t, 32> digest{};
  if (!hash_open_image(image, image_size, &digest, error)) return false;
  constexpr char digits[] = "0123456789abcdef";
  std::string actual;
  actual.reserve(digest.size() * 2);
  for (const uint8_t byte : digest) {
    actual.push_back(digits[byte >> 4]);
    actual.push_back(digits[byte & 0x0f]);
  }
  if (actual != manifest.sha256)
    return fail(error, "portable helper image SHA-256 does not match its release manifest");
  return true;
}

bool normalize_absolute_path(const std::wstring& path, std::wstring* normalized) {
  if (normalized == nullptr || path.empty()) return false;
  const DWORD required = GetFullPathNameW(path.c_str(), 0, nullptr, nullptr);
  if (required == 0) return false;
  std::wstring value(required, L'\0');
  const DWORD written =
      GetFullPathNameW(path.c_str(), required, value.data(), nullptr);
  if (written == 0 || written >= required) return false;
  value.resize(written);
  while (!value.empty() && (value.back() == L'\\' || value.back() == L'/'))
    value.pop_back();
  if (value.empty()) return false;
  *normalized = std::move(value);
  return true;
}

bool program_files_roots(std::vector<std::wstring>* roots) {
  if (roots == nullptr) return false;
  roots->clear();
  for (const KNOWNFOLDERID* folder :
       {&FOLDERID_ProgramFiles, &FOLDERID_ProgramFilesX86}) {
    PWSTR raw = nullptr;
    if (FAILED(SHGetKnownFolderPath(*folder, KF_FLAG_DEFAULT, nullptr, &raw)) ||
        raw == nullptr) {
      if (raw != nullptr) CoTaskMemFree(raw);
      continue;
    }
    std::wstring normalized;
    const bool valid = normalize_absolute_path(raw, &normalized);
    CoTaskMemFree(raw);
    if (!valid) continue;
    const bool duplicate = std::any_of(
        roots->begin(), roots->end(), [&](const std::wstring& existing) {
          return _wcsicmp(existing.c_str(), normalized.c_str()) == 0;
        });
    if (!duplicate) roots->push_back(std::move(normalized));
  }
  return !roots->empty();
}

bool path_is_within(const std::wstring& path, const std::wstring& root) {
  return path.size() > root.size() + 1 &&
         _wcsnicmp(path.c_str(), root.c_str(), root.size()) == 0 &&
         path[root.size()] == L'\\';
}

bool sid_is_trusted_writer(std::wstring_view sid) {
  return sid == L"S-1-5-18" || sid == L"S-1-5-32-544" ||
         sid == L"S-1-5-80-956008885-3418522649-1831038044-1853292631-2271478464";
}

bool object_has_only_trusted_writers(const std::wstring& path,
                                     std::string* error) {
  const DWORD attributes = GetFileAttributesW(path.c_str());
  if (attributes == INVALID_FILE_ATTRIBUTES)
    return fail(error, win32_error("GetFileAttributes(install path)",
                                   GetLastError()));
  if ((attributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0)
    return fail(error, "portable helper install path is a reparse point");

  PSID owner = nullptr;
  PACL acl = nullptr;
  PSECURITY_DESCRIPTOR descriptor = nullptr;
  const DWORD status = GetNamedSecurityInfoW(
      const_cast<wchar_t*>(path.c_str()), SE_FILE_OBJECT,
      OWNER_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION, &owner, nullptr,
      &acl, nullptr, &descriptor);
  if (status != ERROR_SUCCESS || owner == nullptr || acl == nullptr) {
    if (descriptor != nullptr) LocalFree(descriptor);
    return fail(error, win32_error("read install directory security", status));
  }
  bool trusted = false;
  LPWSTR owner_text = nullptr;
  if (ConvertSidToStringSidW(owner, &owner_text)) {
    trusted = sid_is_trusted_writer(owner_text);
    LocalFree(owner_text);
  }
  if (!trusted) {
    LocalFree(descriptor);
    return fail(error, "portable helper install path is not owned by SYSTEM, Administrators, or TrustedInstaller");
  }
  constexpr DWORD kWriteMask =
      FILE_WRITE_DATA | FILE_APPEND_DATA | FILE_WRITE_EA |
      FILE_WRITE_ATTRIBUTES | FILE_DELETE_CHILD | DELETE | WRITE_DAC |
      WRITE_OWNER | GENERIC_WRITE | GENERIC_ALL;
  ACL_SIZE_INFORMATION size{};
  if (!GetAclInformation(acl, &size, sizeof(size), AclSizeInformation)) {
    LocalFree(descriptor);
    return fail(error, "cannot inspect the portable helper install DACL");
  }
  for (DWORD index = 0; index < size.AceCount; ++index) {
    LPVOID raw = nullptr;
    if (!GetAce(acl, index, &raw) || raw == nullptr) {
      LocalFree(descriptor);
      return fail(error, "portable helper install DACL contains an unreadable ACE");
    }
    const auto* header = static_cast<const ACE_HEADER*>(raw);
    if ((header->AceFlags & INHERIT_ONLY_ACE) != 0) continue;
    if (header->AceType != ACCESS_ALLOWED_ACE_TYPE) {
      if ((header->AceType == ACCESS_ALLOWED_OBJECT_ACE_TYPE ||
           header->AceType == ACCESS_ALLOWED_CALLBACK_ACE_TYPE ||
           header->AceType == ACCESS_ALLOWED_CALLBACK_OBJECT_ACE_TYPE) &&
          (reinterpret_cast<const ACCESS_ALLOWED_ACE*>(raw)->Mask & kWriteMask) != 0) {
        LocalFree(descriptor);
        return fail(error, "portable helper install DACL grants untrusted object write access");
      }
      continue;
    }
    const auto* ace = static_cast<const ACCESS_ALLOWED_ACE*>(raw);
    if ((ace->Mask & kWriteMask) == 0) continue;
    LPWSTR sid_text = nullptr;
    const bool converted = ConvertSidToStringSidW(
        const_cast<PSID>(reinterpret_cast<const void*>(&ace->SidStart)),
        &sid_text);
    const bool trusted_writer = converted && sid_is_trusted_writer(sid_text);
    if (sid_text != nullptr) LocalFree(sid_text);
    if (!trusted_writer) {
      LocalFree(descriptor);
      return fail(error, "portable helper install DACL grants write access to an untrusted principal");
    }
  }
  LocalFree(descriptor);
  return true;
}

bool open_valid_source(const std::wstring& path, ScopedHandle* source,
                       uint64_t* size, std::string* error) {
  if (source == nullptr || size == nullptr)
    return fail(error, "missing helper source file output");
  HANDLE raw = CreateFileW(path.c_str(), GENERIC_READ | FILE_READ_ATTRIBUTES,
      FILE_SHARE_READ, nullptr, OPEN_EXISTING,
      FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
  if (raw == INVALID_HANDLE_VALUE)
    return fail(error, win32_error("OpenFile(helper source)", GetLastError()));
  ScopedHandle opened(raw);
  FILE_ATTRIBUTE_TAG_INFO tag{};
  if (!GetFileInformationByHandleEx(raw, FileAttributeTagInfo, &tag, sizeof(tag)))
    return fail(error, win32_error("inspect helper source", GetLastError()));
  if ((tag.FileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) != 0)
    return fail(error, "portable helper source is a directory or reparse point");
  BY_HANDLE_FILE_INFORMATION information{};
  if (!GetFileInformationByHandle(raw, &information))
    return fail(error, win32_error("GetFileInformation(helper source)", GetLastError()));
  if (information.nNumberOfLinks != 1)
    return fail(error, "portable helper source must not have additional hard links");
  *size = (static_cast<uint64_t>(information.nFileSizeHigh) << 32) |
          information.nFileSizeLow;
  if (!validate_executable_image(raw, *size, error)) return false;
  *source = std::move(opened);
  return true;
}

bool copy_bytes(HANDLE source, HANDLE target, uint64_t size,
                std::string* error) {
  LARGE_INTEGER beginning{};
  if (!SetFilePointerEx(source, beginning, nullptr, FILE_BEGIN))
    return fail(error, win32_error("rewind helper source", GetLastError()));
  std::array<uint8_t, kCopyBufferBytes> buffer{};
  uint64_t remaining = size;
  while (remaining != 0) {
    const DWORD request = static_cast<DWORD>(std::min<uint64_t>(
        remaining, static_cast<uint64_t>(buffer.size())));
    DWORD read = 0;
    if (!ReadFile(source, buffer.data(), request, &read, nullptr))
      return fail(error, win32_error("ReadFile(helper source)", GetLastError()));
    if (read == 0) return fail(error, "portable helper source ended during copy");
    DWORD written_total = 0;
    while (written_total < read) {
      DWORD written = 0;
      if (!WriteFile(target, buffer.data() + written_total,
                     read - written_total, &written, nullptr))
        return fail(error, win32_error("WriteFile(helper staging)", GetLastError()));
      if (written == 0) return fail(error, "portable helper copy made no progress");
      written_total += written;
    }
    remaining -= read;
  }
  if (!FlushFileBuffers(target))
    return fail(error, win32_error("FlushFileBuffers(helper staging)", GetLastError()));
  return true;
}

bool ensure_staging_roots(const std::wstring& instance_directory,
                          std::string* error) {
  const std::filesystem::path instance(instance_directory);
  const auto helper_root = instance.parent_path();
  const auto chast_root = helper_root.parent_path();
  const auto program_data = chast_root.parent_path();
  bool program_data_exists = false;
  if (!plain_directory(program_data.wstring(), &program_data_exists, error) ||
      !program_data_exists)
    return fail(error, "the ProgramData staging root is unavailable");
  return create_machine_state_directory(chast_root.wstring(), error) &&
         create_machine_state_directory(helper_root.wstring(), error);
}

bool delete_file_if_present(const std::wstring& path, const char* operation,
                            std::string* error) {
  if (!DeleteFileW(path.c_str())) {
    const DWORD code = GetLastError();
    if (code == ERROR_FILE_NOT_FOUND || code == ERROR_PATH_NOT_FOUND) return true;
    append_cleanup_error(error, win32_error(operation, code));
    return false;
  }
  return true;
}

bool open_regular_source(const std::wstring& path, uint64_t maximum,
                         ScopedHandle* source, uint64_t* size,
                         std::string* error) {
  if (source == nullptr || size == nullptr)
    return fail(error, "missing regular source output");
  HANDLE raw = CreateFileW(path.c_str(), GENERIC_READ | FILE_READ_ATTRIBUTES,
      FILE_SHARE_READ, nullptr, OPEN_EXISTING,
      FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
  if (raw == INVALID_HANDLE_VALUE)
    return fail(error, win32_error("OpenFile(release metadata)", GetLastError()));
  ScopedHandle opened(raw);
  FILE_ATTRIBUTE_TAG_INFO tag{};
  if (!GetFileInformationByHandleEx(raw, FileAttributeTagInfo, &tag, sizeof(tag)))
    return fail(error, win32_error("inspect release metadata", GetLastError()));
  if ((tag.FileAttributes &
       (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) != 0)
    return fail(error, "release metadata is a directory or reparse point");
  BY_HANDLE_FILE_INFORMATION information{};
  if (!GetFileInformationByHandle(raw, &information))
    return fail(error, win32_error("GetFileInformation(release metadata)",
                                   GetLastError()));
  if (information.nNumberOfLinks != 1)
    return fail(error, "release metadata must not have additional hard links");
  *size = (static_cast<uint64_t>(information.nFileSizeHigh) << 32) |
          information.nFileSizeLow;
  if (*size == 0 || *size > maximum)
    return fail(error, "release metadata size is invalid");
  *source = std::move(opened);
  return true;
}

bool copy_regular_file(const std::wstring& source_path,
                       const std::wstring& target_path, uint64_t maximum,
                       std::string* error) {
  ScopedHandle source;
  uint64_t source_size = 0;
  if (!open_regular_source(source_path, maximum, &source, &source_size, error))
    return false;
  HANDLE raw_target = CreateFileW(target_path.c_str(),
      GENERIC_WRITE | FILE_READ_ATTRIBUTES | READ_CONTROL | WRITE_DAC | DELETE,
      FILE_SHARE_READ, nullptr, CREATE_NEW,
      FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
  if (raw_target == INVALID_HANDLE_VALUE)
    return fail(error, win32_error("CreateFile(release metadata staging)",
                                   GetLastError()));
  ScopedHandle target(raw_target);
  if (!copy_bytes(source.get(), target.get(), source_size, error)) {
    FILE_DISPOSITION_INFO disposition{TRUE};
    if (!SetFileInformationByHandle(target.get(), FileDispositionInfo,
                                    &disposition, sizeof(disposition)))
      append_cleanup_error(error,
          win32_error("delete incomplete release metadata", GetLastError()));
    return false;
  }
  return true;
}

bool copy_helper_image_file(const std::wstring& source_path,
                            const std::wstring& target_path,
                            std::string* error) {
  if (error != nullptr) error->clear();
  if (source_path.empty() || target_path.empty() ||
      _wcsicmp(source_path.c_str(), target_path.c_str()) == 0)
    return fail(error, "portable helper source and staging paths are invalid");
  ScopedHandle source;
  uint64_t source_size = 0;
  if (!open_valid_source(source_path, &source, &source_size, error)) return false;
  HANDLE raw_target = CreateFileW(target_path.c_str(),
      GENERIC_WRITE | FILE_READ_ATTRIBUTES | READ_CONTROL | WRITE_DAC | DELETE,
      FILE_SHARE_READ, nullptr, CREATE_NEW,
      FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
  if (raw_target == INVALID_HANDLE_VALUE)
    return fail(error, win32_error("CreateFile(helper staging)", GetLastError()));
  ScopedHandle target(raw_target);
  if (!copy_bytes(source.get(), target.get(), source_size, error)) {
    FILE_DISPOSITION_INFO disposition{TRUE};
    if (!SetFileInformationByHandle(target.get(), FileDispositionInfo,
                                    &disposition, sizeof(disposition)))
      append_cleanup_error(error,
          win32_error("delete incomplete helper staging file", GetLastError()));
    return false;
  }
  return true;
}

bool copy_helper_release_files(const std::wstring& source_path,
                               const std::wstring& target_path,
                               std::string* error) {
  if (error != nullptr) error->clear();
  if (source_path.empty() || target_path.empty() ||
      _wcsicmp(source_path.c_str(), target_path.c_str()) == 0)
    return fail(error, "portable helper source and staging paths are invalid");
  std::vector<PortableHelperReleasePin> configured_pins;
  if (!configured_release_pins(&configured_pins, error)) return false;
  if (configured_pins.empty())
    return fail(error, "portable helper staging is disabled: configure the Ed25519 release public key and key id");
  ScopedHandle source;
  uint64_t source_size = 0;
  if (!open_valid_source(source_path, &source, &source_size, error)) return false;
  const std::wstring source_directory =
      std::filesystem::path(source_path).parent_path().wstring();
  if (!verify_release_with_open_image(
          source.get(), source_path, source_size,
          portable_helper_release_manifest_path(source_directory),
          portable_helper_release_signature_path(source_directory),
          configured_pins, kConfiguredReleaseName, true, error))
    return false;

  const std::wstring target_directory =
      std::filesystem::path(target_path).parent_path().wstring();
  HANDLE raw_target = CreateFileW(target_path.c_str(),
      GENERIC_WRITE | FILE_READ_ATTRIBUTES | READ_CONTROL | WRITE_DAC | DELETE,
      FILE_SHARE_READ, nullptr, CREATE_NEW,
      FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
  if (raw_target == INVALID_HANDLE_VALUE)
    return fail(error, win32_error("CreateFile(helper staging)", GetLastError()));
  ScopedHandle target(raw_target);
  if (!copy_bytes(source.get(), target.get(), source_size, error)) {
    FILE_DISPOSITION_INFO disposition{TRUE};
    if (!SetFileInformationByHandle(target.get(), FileDispositionInfo,
                                    &disposition, sizeof(disposition)))
      append_cleanup_error(error,
          win32_error("delete incomplete helper staging file", GetLastError()));
    return false;
  }

  const std::wstring target_manifest =
      portable_helper_release_manifest_path(target_directory);
  const std::wstring target_signature =
      portable_helper_release_signature_path(target_directory);
  if (!copy_regular_file(
          portable_helper_release_manifest_path(source_directory),
          target_manifest, kMaximumReleaseManifestBytes, error) ||
      !copy_regular_file(
          portable_helper_release_signature_path(source_directory),
          target_signature, kMaximumReleaseSignatureBytes, error)) {
    std::string cleanup;
    target.reset();
    delete_file_if_present(target_path, "delete staged helper image", &cleanup);
    delete_file_if_present(target_manifest, "delete staged release manifest",
                           &cleanup);
    delete_file_if_present(target_signature, "delete staged release signature",
                           &cleanup);
    append_cleanup_error(error, cleanup);
    return false;
  }
  return true;
}

}  // namespace

bool parse_portable_helper_release_pins(
    std::string_view key_set, std::string_view legacy_public_key,
    std::string_view legacy_key_id,
    std::vector<PortableHelperReleasePin>* pins, std::string* error) {
  if (pins == nullptr) return fail(error, "missing release pins output");
  pins->clear();
  if (!legacy_public_key.empty() || !legacy_key_id.empty()) {
    if (legacy_public_key.empty() || legacy_key_id.empty())
      return fail(error, "portable helper release public key and key id must be configured together");
    pins->push_back({std::string(legacy_public_key),
                     std::string(legacy_key_id)});
  }
  size_t begin = 0;
  while (begin < key_set.size()) {
    const size_t end = key_set.find(',', begin);
    const std::string_view item = key_set.substr(
        begin, end == std::string_view::npos ? std::string_view::npos
                                             : end - begin);
    if (item.empty())
      return fail(error, "portable helper release key set contains an empty entry");
    const size_t separator = item.find(':');
    if (separator == std::string_view::npos || separator == 0 ||
        separator + 1 >= item.size())
      return fail(error, "portable helper release key set entries must be key_id:public_key");
    const std::string_view key_id = item.substr(0, separator);
    const std::string_view public_key = item.substr(separator + 1);
    if (key_id.size() != 16 || public_key.size() != 43)
      return fail(error, "portable helper release key set entry has an invalid length");
    pins->push_back({std::string(public_key), std::string(key_id)});
    if (end == std::string_view::npos) break;
    begin = end + 1;
  }
  if (!key_set.empty() && key_set.back() == ',')
    return fail(error, "portable helper release key set contains an empty entry");
  if (pins->empty()) return true;  // staging stays disabled
  return validate_release_pins(*pins, error);
}

namespace detail {

bool run_portable_helper_staging_transaction(
    const PortableHelperStagingStep& write_recovery_intent,
    const PortableHelperStagingStep& create_directory,
    const PortableHelperStagingStep& write_recovery_record,
    const PortableHelperStagingStep& copy_image,
    const PortableHelperStagingStep& validate_image,
    const PortableHelperStagingRollback& rollback,
    std::string* error) {
  if (error != nullptr) error->clear();
  if (!write_recovery_intent || !create_directory || !write_recovery_record || !copy_image ||
      !validate_image || !rollback)
    return fail(error, "portable helper staging transaction callbacks are incomplete");

  const auto rollback_after_failure = [&](bool recovery_record_written,
                                          const std::string& primary_error) {
    std::string cleanup_error;
    bool cleaned = false;
    try {
      cleaned = rollback(recovery_record_written, &cleanup_error);
    } catch (const std::exception& failure) {
      cleanup_error = failure.what();
    } catch (...) {
      cleanup_error = "portable helper staging rollback raised an exception";
    }
    if (error != nullptr) {
      *error = primary_error.empty()
          ? "portable helper staging transaction failed"
          : primary_error;
      if (!cleaned) {
        append_cleanup_error(error, cleanup_error.empty()
            ? "portable helper staging rollback remains pending"
            : cleanup_error);
      }
    }
    return false;
  };

  std::string step_error;
  bool directory_created = false;
  bool recovery_record_written = false;
  try {
    if (!write_recovery_intent(&step_error))
      return fail(error, step_error.empty()
          ? "cannot persist the portable helper staging intent"
          : step_error);
    step_error.clear();
    if (!create_directory(&step_error))
      return rollback_after_failure(false, step_error.empty()
          ? "cannot create the exclusive helper staging directory"
          : step_error);
    directory_created = true;
    step_error.clear();
    if (!write_recovery_record(&step_error))
      return rollback_after_failure(false, step_error);
    recovery_record_written = true;
    step_error.clear();
    if (!copy_image(&step_error))
      return rollback_after_failure(true, step_error);
    step_error.clear();
    if (!validate_image(&step_error))
      return rollback_after_failure(true, step_error);
  } catch (const std::exception& failure) {
    if (!directory_created) return rollback_after_failure(false, failure.what());
    return rollback_after_failure(recovery_record_written, failure.what());
  } catch (...) {
    if (!directory_created)
      return rollback_after_failure(
          false, "portable helper staging transaction raised an exception");
    return rollback_after_failure(
        recovery_record_written,
        "portable helper staging transaction raised an exception");
  }
  return true;
}

bool copy_portable_helper_image_file(const std::wstring& source_path,
                                    const std::wstring& target_path,
                                    std::string* error) {
  return copy_helper_image_file(source_path, target_path, error);
}

}  // namespace detail

std::wstring portable_helper_release_manifest_path(
    const std::wstring& image_directory) {
  return (std::filesystem::path(image_directory) /
          kPortableHelperReleaseManifestName).wstring();
}

std::wstring portable_helper_release_signature_path(
    const std::wstring& image_directory) {
  return (std::filesystem::path(image_directory) /
          kPortableHelperReleaseSignatureName).wstring();
}

bool verify_portable_helper_release(
    const std::wstring& image_path, const std::wstring& manifest_path,
    const std::wstring& signature_path,
    const std::vector<PortableHelperReleasePin>& pins,
    std::string_view expected_release_name,
    bool require_image_name, std::string* error) {
  if (error != nullptr) error->clear();
  if (image_path.empty()) return fail(error, "portable helper image path is empty");
  if (manifest_path.empty() || signature_path.empty())
    return fail(error, "portable helper release metadata path is empty");
  if (expected_release_name.empty())
    return fail(error, "portable helper release name is not configured");
  ScopedHandle image;
  uint64_t image_size = 0;
  if (!open_release_image(image_path, &image, &image_size, error)) return false;
  return verify_release_with_open_image(
      image.get(), image_path, image_size, manifest_path, signature_path,
      pins, expected_release_name, require_image_name, error);
}

bool verify_portable_helper_release(
    const std::wstring& image_path, const std::wstring& manifest_path,
    const std::wstring& signature_path, std::string_view expected_public_key,
    std::string_view expected_key_id, std::string_view expected_release_name,
    bool require_image_name, std::string* error) {
  std::vector<PortableHelperReleasePin> pins{
      {std::string(expected_public_key), std::string(expected_key_id)}};
  return verify_portable_helper_release(
      image_path, manifest_path, signature_path, pins, expected_release_name,
      require_image_name, error);
}

bool verify_configured_portable_helper_release(
    const std::wstring& image_path, bool require_image_name,
    std::string* error) {
  if (error != nullptr) error->clear();
  std::vector<PortableHelperReleasePin> pins;
  if (!configured_release_pins(&pins, error)) return false;
  if (pins.empty())
    return fail(error, "portable helper staging is disabled: configure the Ed25519 release public key and key id");
  if (image_path.empty()) return fail(error, "portable helper image path is empty");
  const std::wstring directory =
      std::filesystem::path(image_path).parent_path().wstring();
  return verify_portable_helper_release(
      image_path, portable_helper_release_manifest_path(directory),
      portable_helper_release_signature_path(directory),
      pins, kConfiguredReleaseName, require_image_name, error);
}

bool verify_configured_portable_helper_source_release(
    const std::wstring& image_path, std::string* error) {
  if (error != nullptr) error->clear();
  std::vector<PortableHelperReleasePin> configured_pins;
  if (!configured_release_pins(&configured_pins, error)) return false;
  if (configured_pins.empty())
    return fail(error, "portable helper staging is disabled: configure the Ed25519 release public key and key id");
  if (image_path.empty()) return fail(error, "portable helper image path is empty");

  std::wstring normalized;
  if (!normalize_absolute_path(image_path, &normalized))
    return fail(error, "cannot normalize the portable helper source path");
  std::vector<std::wstring> install_roots;
  if (!program_files_roots(&install_roots))
    return fail(error, "cannot resolve the Program Files install root");
  std::wstring install_root;
  for (const std::wstring& candidate : install_roots) {
    if (path_is_within(normalized, candidate)) {
      install_root = candidate;
      break;
    }
  }
  if (install_root.empty())
    return fail(error,
                "portable helper staging source must live under Program Files");
  const std::wstring directory =
      std::filesystem::path(normalized).parent_path().wstring();
  std::filesystem::path current(directory);
  while (true) {
    const std::wstring current_text = current.wstring();
    if (!path_is_within(current_text, install_root) &&
        _wcsicmp(current_text.c_str(), install_root.c_str()) != 0)
      return fail(error,
                  "portable helper install path escaped the Program Files root");
    if (!object_has_only_trusted_writers(current_text, error)) return false;
    if (_wcsicmp(current_text.c_str(), install_root.c_str()) == 0) break;
    const std::filesystem::path parent = current.parent_path();
    if (parent.empty() || parent == current)
      return fail(error,
                  "portable helper install path has no Program Files ancestor");
    current = parent;
  }
  if (!object_has_only_trusted_writers(normalized, error)) return false;
  return verify_configured_portable_helper_release(normalized, true, error);
}

bool stage_portable_helper_service_image(
    PortableHelperServiceSpec* spec, std::string* error) {
  if (error != nullptr) error->clear();
  if (spec == nullptr) return fail(error, "missing portable helper service spec output");
  *spec = {};
  PortableHelperInstanceId instance_id{};
  if (!generate_portable_helper_instance_id(&instance_id, error)) return false;
  return stage_portable_helper_service_image_for_instance(instance_id, spec,
                                                          error);
}

bool stage_portable_helper_service_image_for_instance(
    const PortableHelperInstanceId& instance_id,
    PortableHelperServiceSpec* spec, std::string* error) {
  if (error != nullptr) error->clear();
  if (spec == nullptr) return fail(error, "missing portable helper service spec output");
  *spec = {};
  if (std::none_of(instance_id.begin(), instance_id.end(),
                   [](uint8_t value) { return value != 0; }))
    return fail(error, "portable helper instance ID must be nonzero");
  std::vector<PortableHelperReleasePin> configured_pins;
  if (!configured_release_pins(&configured_pins, error)) return false;
  if (configured_pins.empty())
    return fail(error, "portable helper staging is disabled: configure the Ed25519 release public key and key id");
  std::wstring staging_directory, executable_path;
  if (!portable_helper_staging_paths(instance_id, &staging_directory,
                                     &executable_path, error))
    return false;
  if (!process_is_elevated_administrator())
    return fail(error, "portable helper staging requires a locally elevated administrator");

  PortableHelperProcessIdentity parent;
  if (!current_portable_helper_process_identity(&parent, error)) return false;
  if (parent.session_id == 0 || parent.user_sid == L"S-1-5-18")
    return fail(error, "portable helper staging requires an interactive elevated parent");
  if (!verify_configured_portable_helper_source_release(parent.image_path, error))
    return false;

  if (!ensure_staging_roots(staging_directory, error)) return false;

  if (!make_portable_helper_service_spec(instance_id, executable_path, parent,
                                         spec, error))
    return false;

  const DWORD existing_attributes = GetFileAttributesW(staging_directory.c_str());
  if (existing_attributes != INVALID_FILE_ATTRIBUTES)
    return fail(error, "portable helper instance directory already exists");
  const DWORD existing_error = GetLastError();
  if (existing_error != ERROR_FILE_NOT_FOUND &&
      existing_error != ERROR_PATH_NOT_FOUND)
    return fail(error, win32_error("GetFileAttributes(helper instance)", existing_error));

  bool directory_created = false;
  bool recovery_record_created = false;
  const auto persist_recovery_intent = [&](std::string* step_error) {
    return write_portable_helper_recovery_intent(*spec, step_error);
  };
  const auto create_directory = [&](std::string* step_error) {
    const bool created = create_exclusive_instance_directory(
        staging_directory, &directory_created, step_error);
    return created;
  };
  const auto persist_recovery_record = [&](std::string* step_error) {
    const bool written = write_portable_helper_recovery_record(*spec,
                                                                step_error);
    recovery_record_created = written;
    return written;
  };
  const auto copy_image = [&](std::string* step_error) {
    return copy_helper_release_files(parent.image_path, executable_path,
                                     step_error);
  };
  const auto validate_image = [&](std::string* step_error) {
    return chast::harden_machine_state_file(executable_path, step_error) &&
        chast::machine_state_file_trusted(executable_path, step_error) &&
        chast::harden_machine_state_file(
            portable_helper_release_manifest_path(staging_directory),
            step_error) &&
        chast::machine_state_file_trusted(
            portable_helper_release_manifest_path(staging_directory),
            step_error) &&
        chast::harden_machine_state_file(
            portable_helper_release_signature_path(staging_directory),
            step_error) &&
        chast::machine_state_file_trusted(
            portable_helper_release_signature_path(staging_directory),
            step_error) &&
        verify_configured_portable_helper_release(executable_path, false,
                                                  step_error);
  };
  const auto rollback = [&](bool recovery_record_written,
                            std::string* cleanup_error) {
    if (directory_created) {
      const bool removed = remove_created_instance(*spec,
          recovery_record_written && recovery_record_created,
          directory_created, cleanup_error);
      if (!removed) return false;
      directory_created = false;
    }
    return remove_portable_helper_recovery_intent(*spec, cleanup_error);
  };
  const bool staged = detail::run_portable_helper_staging_transaction(
      persist_recovery_intent, create_directory, persist_recovery_record,
      copy_image, validate_image, rollback, error);
  if (!staged) *spec = {};
  return staged;
}

}  // namespace chast::host
