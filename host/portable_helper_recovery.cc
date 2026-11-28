#define NOMINMAX
#include "portable_helper_recovery.h"

#include <windows.h>
#include <shlobj.h>

#include <algorithm>
#include <array>
#include <cwchar>
#include <filesystem>
#include <limits>
#include <map>
#include <set>
#include <string>
#include <utility>

#include "chast/machine_state_security.h"

namespace chast::host {
namespace {

constexpr std::array<uint8_t, 8> kMagic = {'C', 'H', 'A', 'S', 'T', 'H', 'R', '1'};
constexpr uint32_t kVersion = 1;
constexpr size_t kMaximumRecordBytes = 128 * 1024;
constexpr size_t kMaximumStringCharacters = 32767;
constexpr size_t kMaximumRecoveryCandidates = 4096;
constexpr wchar_t kRecordName[] = L"recovery.dat";
constexpr wchar_t kTemporaryName[] = L"recovery.tmp";
constexpr wchar_t kIntentSuffix[] = L".intent";
constexpr wchar_t kIntentTemporarySuffix[] = L".intent.tmp";

class ScopedHandle {
 public:
  explicit ScopedHandle(HANDLE value = INVALID_HANDLE_VALUE) : value_(value) {}
  ~ScopedHandle() {
    if (valid()) CloseHandle(value_);
  }
  ScopedHandle(const ScopedHandle&) = delete;
  ScopedHandle& operator=(const ScopedHandle&) = delete;
  ScopedHandle(ScopedHandle&& other) noexcept
      : value_(std::exchange(other.value_, INVALID_HANDLE_VALUE)) {}
  ScopedHandle& operator=(ScopedHandle&& other) noexcept {
    if (this != &other) {
      if (valid()) CloseHandle(value_);
      value_ = std::exchange(other.value_, INVALID_HANDLE_VALUE);
    }
    return *this;
  }
  HANDLE get() const { return value_; }
  bool valid() const { return value_ != INVALID_HANDLE_VALUE && value_ != nullptr; }
  HANDLE release() { return std::exchange(value_, INVALID_HANDLE_VALUE); }

 private:
  HANDLE value_;
};

bool fail(std::string* error, const char* message) {
  if (error != nullptr) *error = message;
  return false;
}

bool fail(std::string* error, const std::string& message) {
  if (error != nullptr) *error = message;
  return false;
}

std::string win32_error(const char* operation, DWORD code) {
  return std::string(operation) + " failed (Win32 error " +
      std::to_string(code) + ")";
}

std::wstring instance_id_hex(const PortableHelperInstanceId& instance_id) {
  constexpr wchar_t digits[] = L"0123456789abcdef";
  std::wstring value;
  value.reserve(instance_id.size() * 2);
  for (const uint8_t byte : instance_id) {
    value.push_back(digits[byte >> 4]);
    value.push_back(digits[byte & 0x0f]);
  }
  return value;
}

bool helper_root_for_instance(const PortableHelperInstanceId& instance_id,
                              std::filesystem::path* helper_root,
                              std::string* error) {
  if (helper_root == nullptr)
    return fail(error, "missing helper recovery root output");
  std::wstring staging_directory, executable_path;
  if (!portable_helper_staging_paths(instance_id, &staging_directory,
                                     &executable_path, error))
    return false;
  *helper_root = std::filesystem::path(staging_directory).parent_path();
  return true;
}

void put32(std::vector<uint8_t>* output, uint32_t value) {
  for (unsigned shift = 0; shift < 32; shift += 8)
    output->push_back(static_cast<uint8_t>(value >> shift));
}

void put64(std::vector<uint8_t>* output, uint64_t value) {
  for (unsigned shift = 0; shift < 64; shift += 8)
    output->push_back(static_cast<uint8_t>(value >> shift));
}

bool put_string(std::vector<uint8_t>* output, const std::wstring& value,
                std::string* error) {
  if (output == nullptr || value.size() > kMaximumStringCharacters ||
      value.find(L'\0') != std::wstring::npos)
    return fail(error, "portable helper recovery string is invalid or too long");
  put32(output, static_cast<uint32_t>(value.size()));
  for (wchar_t character : value) {
    const uint16_t unit = static_cast<uint16_t>(character);
    output->push_back(static_cast<uint8_t>(unit));
    output->push_back(static_cast<uint8_t>(unit >> 8));
  }
  return true;
}

class Reader final {
 public:
  explicit Reader(const std::vector<uint8_t>& bytes) : bytes_(bytes) {}

  bool take(void* output, size_t length) {
    if (output == nullptr || length > bytes_.size() - offset_) return false;
    std::copy_n(bytes_.begin() + static_cast<ptrdiff_t>(offset_), length,
                static_cast<uint8_t*>(output));
    offset_ += length;
    return true;
  }

  bool get32(uint32_t* value) {
    uint8_t bytes[4]{};
    if (value == nullptr || !take(bytes, sizeof(bytes))) return false;
    *value = static_cast<uint32_t>(bytes[0]) |
        (static_cast<uint32_t>(bytes[1]) << 8) |
        (static_cast<uint32_t>(bytes[2]) << 16) |
        (static_cast<uint32_t>(bytes[3]) << 24);
    return true;
  }

  bool get64(uint64_t* value) {
    uint8_t bytes[8]{};
    if (value == nullptr || !take(bytes, sizeof(bytes))) return false;
    *value = 0;
    for (unsigned index = 0; index < sizeof(bytes); ++index)
      *value |= static_cast<uint64_t>(bytes[index]) << (index * 8);
    return true;
  }

  bool get_string(std::wstring* value) {
    uint32_t characters = 0;
    if (value == nullptr || !get32(&characters) ||
        characters > kMaximumStringCharacters ||
        static_cast<size_t>(characters) > (bytes_.size() - offset_) / 2)
      return false;
    value->clear();
    value->reserve(characters);
    for (uint32_t index = 0; index < characters; ++index) {
      uint8_t units[2]{};
      if (!take(units, sizeof(units))) return false;
      const uint16_t unit = static_cast<uint16_t>(units[0]) |
          static_cast<uint16_t>(static_cast<uint16_t>(units[1]) << 8);
      if (unit == 0) return false;
      value->push_back(static_cast<wchar_t>(unit));
    }
    return true;
  }

  bool done() const { return offset_ == bytes_.size(); }

 private:
  const std::vector<uint8_t>& bytes_;
  size_t offset_ = 0;
};

bool specs_match(const PortableHelperServiceSpec& left,
                 const PortableHelperServiceSpec& right) {
  return left.instance_id == right.instance_id &&
      left.service_name == right.service_name &&
      _wcsicmp(left.staging_directory.c_str(), right.staging_directory.c_str()) == 0 &&
      _wcsicmp(left.executable_path.c_str(), right.executable_path.c_str()) == 0 &&
      left.parent.process_id == right.parent.process_id &&
      left.parent.session_id == right.parent.session_id &&
      left.parent.creation_time == right.parent.creation_time &&
      _wcsicmp(left.parent.image_path.c_str(), right.parent.image_path.c_str()) == 0 &&
      left.parent.user_sid == right.parent.user_sid &&
      left.parent.logon_sid == right.parent.logon_sid;
}

bool trusted_parent_directories(const PortableHelperServiceSpec& spec,
                                std::string* error) {
  const std::filesystem::path instance(spec.staging_directory);
  const auto helper_root = instance.parent_path();
  const auto chast_root = helper_root.parent_path();
  return chast::machine_state_directory_trusted(spec.staging_directory, error) &&
      chast::machine_state_directory_trusted(helper_root.wstring(), error) &&
      chast::machine_state_directory_trusted(chast_root.wstring(), error);
}

bool write_all(HANDLE file, const std::vector<uint8_t>& bytes,
               std::string* error) {
  size_t offset = 0;
  while (offset < bytes.size()) {
    const DWORD request = static_cast<DWORD>(std::min<size_t>(
        bytes.size() - offset, std::numeric_limits<DWORD>::max()));
    DWORD written = 0;
    if (!WriteFile(file, bytes.data() + offset, request, &written, nullptr))
      return fail(error, win32_error("WriteFile(helper recovery record)", GetLastError()));
    if (written == 0) return fail(error, "helper recovery write made no progress");
    offset += written;
  }
  if (!FlushFileBuffers(file))
    return fail(error, win32_error("FlushFileBuffers(helper recovery record)", GetLastError()));
  return true;
}

bool remove_file_by_path_if_present(const std::wstring& path,
                                    std::string* error) {
  const DWORD attributes = GetFileAttributesW(path.c_str());
  if (attributes == INVALID_FILE_ATTRIBUTES) {
    const DWORD code = GetLastError();
    if (code == ERROR_FILE_NOT_FOUND || code == ERROR_PATH_NOT_FOUND) return true;
    return fail(error, win32_error("GetFileAttributes(helper recovery file)", code));
  }
  if ((attributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) != 0)
    return fail(error, "refusing to remove a non-regular recovery file");
  ScopedHandle file(CreateFileW(path.c_str(), DELETE | READ_CONTROL | FILE_READ_ATTRIBUTES,
      FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
  if (!file.valid())
    return fail(error, win32_error("OpenFile(helper recovery cleanup)", GetLastError()));
  FILE_ATTRIBUTE_TAG_INFO tag{};
  BY_HANDLE_FILE_INFORMATION info{};
  if (!GetFileInformationByHandleEx(file.get(), FileAttributeTagInfo,
                                    &tag, sizeof(tag)) ||
      (tag.FileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) != 0 ||
      !GetFileInformationByHandle(file.get(), &info) || info.nNumberOfLinks != 1)
    return fail(error, "recovery file changed type or link count before cleanup");
  FILE_DISPOSITION_INFO disposition{TRUE};
  if (!SetFileInformationByHandle(file.get(), FileDispositionInfo,
                                  &disposition, sizeof(disposition)))
    return fail(error, win32_error("delete helper recovery file", GetLastError()));
  return true;
}

bool write_recovery_record_file(const PortableHelperServiceSpec& spec,
                                const std::wstring& final_path,
                                const std::wstring& temporary_path,
                                const detail::PortableHelperRecoveryFileHardenAction& harden_temporary,
                                const detail::PortableHelperRecoveryFileAction& verify_final,
                                std::string* error) {
  if (!harden_temporary || !verify_final)
    return fail(error, "portable helper recovery file security callbacks are incomplete");
  std::vector<uint8_t> encoded;
  if (!encode_portable_helper_recovery_record(spec, &encoded, error)) return false;
  // Keep the CREATE_NEW handle through ACL hardening. Reopening this path for
  // WRITE_DAC/WRITE_OWNER conflicts with the transaction's FILE_SHARE_READ mode.
  ScopedHandle file(CreateFileW(temporary_path.c_str(),
      GENERIC_WRITE | READ_CONTROL | WRITE_DAC | WRITE_OWNER | DELETE,
      FILE_SHARE_READ,
      nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT,
      nullptr));
  if (!file.valid())
    return fail(error, win32_error("CreateFile(helper recovery temporary)", GetLastError()));
  if (!write_all(file.get(), encoded, error)) {
    FILE_DISPOSITION_INFO disposition{TRUE};
    SetFileInformationByHandle(file.get(), FileDispositionInfo,
                               &disposition, sizeof(disposition));
    return false;
  }
  if (!harden_temporary(temporary_path, file.get(), error)) {
    if (error != nullptr && error->empty())
      *error = "harden portable helper recovery temporary failed";
    FILE_DISPOSITION_INFO disposition{TRUE};
    SetFileInformationByHandle(file.get(), FileDispositionInfo,
                               &disposition, sizeof(disposition));
    return false;
  }
  file = ScopedHandle();
  if (!MoveFileExW(temporary_path.c_str(), final_path.c_str(), MOVEFILE_WRITE_THROUGH)) {
    const DWORD code = GetLastError();
    remove_file_by_path_if_present(temporary_path, nullptr);
    return fail(error, win32_error("MoveFileEx(helper recovery record)", code));
  }
  if (!verify_final(final_path, error)) {
    if (error != nullptr && error->empty())
      *error = "verify published portable helper recovery file failed";
    remove_file_by_path_if_present(final_path, nullptr);
    return false;
  }
  return true;
}

bool read_recovery_record_file(const std::wstring& path,
                               PortableHelperServiceSpec* actual,
                               const detail::PortableHelperRecoveryFileAction& verify_file,
                               std::string* error) {
  if (actual == nullptr)
    return fail(error, "missing helper recovery spec output");
  *actual = {};
  if (!verify_file)
    return fail(error, "portable helper recovery file trust callback is missing");
  const DWORD attributes = GetFileAttributesW(path.c_str());
  if (attributes == INVALID_FILE_ATTRIBUTES)
    return fail(error, win32_error("GetFileAttributes(helper recovery record)", GetLastError()));
  if ((attributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) != 0)
    return fail(error, "helper recovery record is not a regular file");
  if (!verify_file(path, error)) return false;

  ScopedHandle file(CreateFileW(path.c_str(), GENERIC_READ | FILE_READ_ATTRIBUTES,
      FILE_SHARE_READ, nullptr, OPEN_EXISTING,
      FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_SEQUENTIAL_SCAN, nullptr));
  if (!file.valid())
    return fail(error, win32_error("OpenFile(helper recovery record)", GetLastError()));
  FILE_ATTRIBUTE_TAG_INFO tag{};
  BY_HANDLE_FILE_INFORMATION info{};
  if (!GetFileInformationByHandleEx(file.get(), FileAttributeTagInfo,
                                    &tag, sizeof(tag)) ||
      (tag.FileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) != 0 ||
      !GetFileInformationByHandle(file.get(), &info) || info.nNumberOfLinks != 1)
    return fail(error, "helper recovery record has an unsafe file type or link count");
  const uint64_t size = (static_cast<uint64_t>(info.nFileSizeHigh) << 32) |
                        info.nFileSizeLow;
  if (size == 0 || size > kMaximumRecordBytes)
    return fail(error, "helper recovery record size is invalid");
  std::vector<uint8_t> encoded(static_cast<size_t>(size));
  size_t offset = 0;
  while (offset < encoded.size()) {
    DWORD read = 0;
    const DWORD request = static_cast<DWORD>(std::min<size_t>(
        encoded.size() - offset, std::numeric_limits<DWORD>::max()));
    if (!ReadFile(file.get(), encoded.data() + offset, request, &read, nullptr))
      return fail(error, win32_error("ReadFile(helper recovery record)", GetLastError()));
    if (read == 0) return fail(error, "helper recovery record was truncated");
    offset += read;
  }
  return decode_portable_helper_recovery_record(encoded, actual, error);
}

bool instance_id_from_directory_name(const wchar_t* name,
                                     PortableHelperInstanceId* instance_id) {
  if (name == nullptr || instance_id == nullptr || wcslen(name) != 32) return false;
  auto digit = [](wchar_t value, uint8_t* result) {
    if (value >= L'0' && value <= L'9') {
      *result = static_cast<uint8_t>(value - L'0');
      return true;
    }
    if (value >= L'a' && value <= L'f') {
      *result = static_cast<uint8_t>(value - L'a' + 10);
      return true;
    }
    if (value >= L'A' && value <= L'F') {
      *result = static_cast<uint8_t>(value - L'A' + 10);
      return true;
    }
    return false;
  };
  *instance_id = {};
  for (size_t index = 0; index < instance_id->size(); ++index) {
    uint8_t high = 0, low = 0;
    if (!digit(name[index * 2], &high) || !digit(name[index * 2 + 1], &low))
      return false;
    (*instance_id)[index] = static_cast<uint8_t>((high << 4) | low);
  }
  return std::any_of(instance_id->begin(), instance_id->end(),
                     [](uint8_t value) { return value != 0; });
}

bool instance_id_from_intent_name(const wchar_t* name, bool temporary,
                                  PortableHelperInstanceId* instance_id) {
  if (name == nullptr || instance_id == nullptr) return false;
  const std::wstring suffix = temporary ? kIntentTemporarySuffix : kIntentSuffix;
  const std::wstring value(name);
  if (value.size() != 32 + suffix.size() ||
      _wcsicmp(value.c_str() + 32, suffix.c_str()) != 0)
    return false;
  const std::wstring hex = value.substr(0, 32);
  return instance_id_from_directory_name(hex.c_str(), instance_id);
}

void recovery_detail(PortableHelperRecoveryReport* report,
                     const std::wstring& instance, const std::string& detail) {
  if (report == nullptr) return;
  std::string label;
  if (!instance.empty()) {
    const int length = WideCharToMultiByte(CP_UTF8, 0, instance.data(),
        static_cast<int>(instance.size()), nullptr, 0, nullptr, nullptr);
    if (length > 0) {
      label.resize(static_cast<size_t>(length));
      if (WideCharToMultiByte(CP_UTF8, 0, instance.data(),
              static_cast<int>(instance.size()), label.data(), length,
              nullptr, nullptr) != length)
        label.clear();
    }
  }
  report->details.push_back(std::string("instance ") +
      (label.empty() ? std::string("<unknown>") : label) + ": " + detail);
}

bool parent_process_is_alive(const PortableHelperProcessIdentity& expected,
                             bool* alive, std::string* error) {
  if (alive == nullptr) return fail(error, "missing parent liveness output");
  *alive = false;
  HANDLE raw = OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION,
                           FALSE, expected.process_id);
  if (raw == nullptr) {
    const DWORD code = GetLastError();
    if (code == ERROR_INVALID_PARAMETER) return true;
    return fail(error, win32_error("OpenProcess(helper parent)", code));
  }
  ScopedHandle process(raw);
  const DWORD wait = WaitForSingleObject(raw, 0);
  if (wait == WAIT_OBJECT_0) return true;
  if (wait != WAIT_TIMEOUT)
    return fail(error, win32_error("WaitForSingleObject(helper parent)", GetLastError()));

  PortableHelperProcessIdentity actual;
  if (!query_portable_helper_process_identity(expected.process_id, &actual, error))
    return false;
  *alive = actual.process_id == expected.process_id &&
      actual.session_id == expected.session_id &&
      actual.creation_time == expected.creation_time &&
      _wcsicmp(actual.image_path.c_str(), expected.image_path.c_str()) == 0 &&
      actual.user_sid == expected.user_sid && actual.logon_sid == expected.logon_sid;
  if (*alive) {
    const DWORD final_wait = WaitForSingleObject(raw, 0);
    if (final_wait == WAIT_OBJECT_0) {
      *alive = false;
    } else if (final_wait != WAIT_TIMEOUT) {
      return fail(error, win32_error("recheck helper parent process", GetLastError()));
    }
  }
  return true;
}

}  // namespace

namespace detail {

bool persist_portable_helper_recovery_file(
    const PortableHelperServiceSpec& spec, const std::wstring& final_path,
    const std::wstring& temporary_path,
    const PortableHelperRecoveryFileHardenAction& harden_temporary,
    const PortableHelperRecoveryFileAction& verify_final,
    std::string* error) {
  if (error != nullptr) error->clear();
  if (final_path.empty() || temporary_path.empty())
    return fail(error, "portable helper recovery file paths are empty");
  return write_recovery_record_file(spec, final_path, temporary_path,
                                    harden_temporary, verify_final, error);
}

bool load_portable_helper_recovery_file(
    const std::wstring& path, PortableHelperServiceSpec* actual,
    const PortableHelperRecoveryFileAction& verify_file,
    std::string* error) {
  if (error != nullptr) error->clear();
  if (path.empty()) return fail(error, "portable helper recovery file path is empty");
  return read_recovery_record_file(path, actual, verify_file, error);
}

}  // namespace detail

bool encode_portable_helper_recovery_record(
    const PortableHelperServiceSpec& spec, std::vector<uint8_t>* encoded,
    std::string* error) {
  if (error != nullptr) error->clear();
  if (encoded == nullptr) return fail(error, "missing helper recovery output");
  encoded->clear();
  PortableHelperServiceSpec canonical;
  if (!make_portable_helper_service_spec(spec.instance_id, spec.executable_path,
                                         spec.parent, &canonical, error) ||
      !specs_match(spec, canonical))
    return fail(error, "portable helper recovery spec is not canonical");

  encoded->insert(encoded->end(), kMagic.begin(), kMagic.end());
  put32(encoded, kVersion);
  encoded->insert(encoded->end(), spec.instance_id.begin(), spec.instance_id.end());
  put32(encoded, spec.parent.process_id);
  put32(encoded, spec.parent.session_id);
  put64(encoded, spec.parent.creation_time);
  if (!put_string(encoded, spec.parent.image_path, error) ||
      !put_string(encoded, spec.parent.user_sid, error) ||
      !put_string(encoded, spec.parent.logon_sid, error)) {
    encoded->clear();
    return false;
  }
  if (encoded->size() > kMaximumRecordBytes) {
    encoded->clear();
    return fail(error, "portable helper recovery record exceeds its size limit");
  }
  return true;
}

bool decode_portable_helper_recovery_record(
    const std::vector<uint8_t>& encoded, PortableHelperServiceSpec* spec,
    std::string* error) {
  if (error != nullptr) error->clear();
  if (spec == nullptr) return fail(error, "missing helper recovery spec output");
  *spec = {};
  if (encoded.size() < kMagic.size() + sizeof(uint32_t) +
          kPortableHelperInstanceIdBytes + 2 * sizeof(uint32_t) + sizeof(uint64_t) ||
      encoded.size() > kMaximumRecordBytes)
    return fail(error, "portable helper recovery record length is invalid");
  Reader reader(encoded);
  std::array<uint8_t, kMagic.size()> magic{};
  uint32_t version = 0;
  PortableHelperInstanceId instance{};
  PortableHelperProcessIdentity parent;
  if (!reader.take(magic.data(), magic.size()) || magic != kMagic ||
      !reader.get32(&version) || version != kVersion ||
      !reader.take(instance.data(), instance.size()) ||
      !reader.get32(&parent.process_id) ||
      !reader.get32(&parent.session_id) ||
      !reader.get64(&parent.creation_time) ||
      !reader.get_string(&parent.image_path) ||
      !reader.get_string(&parent.user_sid) ||
      !reader.get_string(&parent.logon_sid) || !reader.done())
    return fail(error, "portable helper recovery record is malformed or unsupported");

  std::wstring staging_directory, executable_path;
  if (!portable_helper_staging_paths(instance, &staging_directory,
                                     &executable_path, error))
    return false;
  return make_portable_helper_service_spec(instance, executable_path, parent,
                                           spec, error);
}

bool portable_helper_recovery_record_path(
    const PortableHelperServiceSpec& spec, std::wstring* path,
    std::string* error) {
  if (error != nullptr) error->clear();
  if (path == nullptr) return fail(error, "missing helper recovery path output");
  path->clear();
  std::vector<uint8_t> ignored;
  if (!encode_portable_helper_recovery_record(spec, &ignored, error)) return false;
  *path = (std::filesystem::path(spec.staging_directory) / kRecordName).wstring();
  return true;
}

bool portable_helper_recovery_intent_path(
    const PortableHelperInstanceId& instance_id, std::wstring* path,
    std::string* error) {
  if (error != nullptr) error->clear();
  if (path == nullptr) return fail(error, "missing helper recovery intent path output");
  path->clear();
  std::filesystem::path helper_root;
  if (!helper_root_for_instance(instance_id, &helper_root, error)) return false;
  *path = (helper_root / (instance_id_hex(instance_id) + kIntentSuffix)).wstring();
  return true;
}

bool write_portable_helper_recovery_record(
    const PortableHelperServiceSpec& spec, std::string* error) {
  if (error != nullptr) error->clear();
  if (!trusted_parent_directories(spec, error)) return false;
  std::wstring final_path;
  if (!portable_helper_recovery_record_path(spec, &final_path, error)) return false;
  const auto temporary_path = (std::filesystem::path(spec.staging_directory) /
                               kTemporaryName).wstring();
  return detail::persist_portable_helper_recovery_file(
      spec, final_path, temporary_path,
      [](const std::wstring& path, void* file_handle, std::string* detail) {
        return chast::harden_machine_state_file_handle(file_handle, path, detail);
      },
      [](const std::wstring& path, std::string* detail) {
        return chast::machine_state_file_trusted(path, detail);
      }, error);
}

bool write_portable_helper_recovery_intent(
    const PortableHelperServiceSpec& spec, std::string* error) {
  if (error != nullptr) error->clear();
  const std::filesystem::path instance(spec.staging_directory);
  const auto helper_root = instance.parent_path();
  const auto chast_root = helper_root.parent_path();
  if (!chast::machine_state_directory_trusted(helper_root.wstring(), error) ||
      !chast::machine_state_directory_trusted(chast_root.wstring(), error))
    return false;
  std::wstring final_path;
  if (!portable_helper_recovery_intent_path(spec.instance_id, &final_path, error))
    return false;
  const std::wstring temporary_path = final_path + L".tmp";
  return detail::persist_portable_helper_recovery_file(
      spec, final_path, temporary_path,
      [](const std::wstring& path, void* file_handle, std::string* detail) {
        return chast::harden_machine_state_file_handle(file_handle, path, detail);
      },
      [](const std::wstring& path, std::string* detail) {
        return chast::machine_state_file_trusted(path, detail);
      }, error);
}

bool read_portable_helper_recovery_record(
    const PortableHelperServiceSpec& expected,
    PortableHelperServiceSpec* actual, std::string* error) {
  if (error != nullptr) error->clear();
  if (actual == nullptr) return fail(error, "missing helper recovery spec output");
  *actual = {};
  if (!read_portable_helper_recovery_record_for_instance(
          expected.instance_id, actual, error))
    return false;
  PortableHelperServiceSpec canonical_expected;
  if (!make_portable_helper_service_spec(expected.instance_id,
          expected.executable_path, expected.parent, &canonical_expected, error) ||
      !specs_match(*actual, canonical_expected)) {
    *actual = {};
    return fail(error, "helper recovery record does not match the expected instance");
  }
  return true;
}

bool read_portable_helper_recovery_record_for_instance(
    const PortableHelperInstanceId& instance_id,
    PortableHelperServiceSpec* actual, std::string* error) {
  if (error != nullptr) error->clear();
  if (actual == nullptr) return fail(error, "missing helper recovery spec output");
  *actual = {};
  std::wstring staging_directory, executable_path;
  if (!portable_helper_staging_paths(instance_id, &staging_directory,
                                     &executable_path, error))
    return false;
  // The parent portion is intentionally absent here; the instance ID alone
  // derives the directory and filename. The file itself supplies the parent
  // identity, which is validated by the decoder before returning.
  const auto path = (std::filesystem::path(staging_directory) / kRecordName).wstring();
  const std::filesystem::path instance(staging_directory);
  if (!chast::machine_state_directory_trusted(staging_directory, error) ||
      !chast::machine_state_directory_trusted(instance.parent_path().wstring(), error) ||
      !chast::machine_state_directory_trusted(
          instance.parent_path().parent_path().wstring(), error))
    return false;
  if (!detail::load_portable_helper_recovery_file(
          path, actual,
          [](const std::wstring& file, std::string* detail) {
            return chast::machine_state_file_trusted(file, detail);
          }, error))
    return false;
  if (actual->instance_id != instance_id ||
      _wcsicmp(actual->staging_directory.c_str(), staging_directory.c_str()) != 0 ||
      _wcsicmp(actual->executable_path.c_str(), executable_path.c_str()) != 0) {
    *actual = {};
    return fail(error, "helper recovery record path does not match its instance ID");
  }
  return true;
}

bool read_portable_helper_recovery_intent_for_instance(
    const PortableHelperInstanceId& instance_id,
    PortableHelperServiceSpec* actual, std::string* error) {
  if (error != nullptr) error->clear();
  if (actual == nullptr) return fail(error, "missing helper recovery intent output");
  *actual = {};
  std::filesystem::path helper_root;
  if (!helper_root_for_instance(instance_id, &helper_root, error)) return false;
  const auto chast_root = helper_root.parent_path();
  if (!chast::machine_state_directory_trusted(helper_root.wstring(), error) ||
      !chast::machine_state_directory_trusted(chast_root.wstring(), error))
    return false;
  std::wstring path;
  if (!portable_helper_recovery_intent_path(instance_id, &path, error) ||
      !detail::load_portable_helper_recovery_file(
          path, actual,
          [](const std::wstring& file, std::string* detail) {
            return chast::machine_state_file_trusted(file, detail);
          }, error))
    return false;
  std::wstring staging_directory, executable_path;
  if (!portable_helper_staging_paths(instance_id, &staging_directory,
                                     &executable_path, error) ||
      actual->instance_id != instance_id ||
      _wcsicmp(actual->staging_directory.c_str(), staging_directory.c_str()) != 0 ||
      _wcsicmp(actual->executable_path.c_str(), executable_path.c_str()) != 0) {
    *actual = {};
    return fail(error, "helper recovery intent does not match its instance ID");
  }
  return true;
}

bool remove_portable_helper_recovery_record(
    const PortableHelperServiceSpec& expected, std::string* error) {
  PortableHelperServiceSpec actual;
  if (!read_portable_helper_recovery_record(expected, &actual, error)) return false;
  std::wstring path;
  if (!portable_helper_recovery_record_path(expected, &path, error)) return false;
  return remove_file_by_path_if_present(path, error);
}

bool remove_portable_helper_recovery_intent(
    const PortableHelperServiceSpec& expected, std::string* error) {
  if (error != nullptr) error->clear();
  std::wstring path;
  if (!portable_helper_recovery_intent_path(expected.instance_id, &path, error))
    return false;
  const DWORD attributes = GetFileAttributesW(path.c_str());
  if (attributes == INVALID_FILE_ATTRIBUTES) {
    const DWORD code = GetLastError();
    if (code == ERROR_FILE_NOT_FOUND || code == ERROR_PATH_NOT_FOUND) return true;
    return fail(error, win32_error("GetFileAttributes(helper recovery intent)", code));
  }
  PortableHelperServiceSpec actual;
  if (!read_portable_helper_recovery_intent_for_instance(
          expected.instance_id, &actual, error) || !specs_match(actual, expected))
    return fail(error, "helper recovery intent does not match the expected instance");
  return remove_file_by_path_if_present(path, error);
}

bool remove_portable_helper_recovery_temporary(
    const PortableHelperServiceSpec& expected, std::string* error) {
  if (error != nullptr) error->clear();
  PortableHelperServiceSpec recorded;
  if (!read_portable_helper_recovery_intent_for_instance(
          expected.instance_id, &recorded, error) || !specs_match(recorded, expected))
    return fail(error, "helper recovery intent does not authorize temporary cleanup");
  const auto path = (std::filesystem::path(expected.staging_directory) /
                     kTemporaryName).wstring();
  const DWORD attributes = GetFileAttributesW(expected.staging_directory.c_str());
  if (attributes == INVALID_FILE_ATTRIBUTES) {
    const DWORD code = GetLastError();
    if (code == ERROR_FILE_NOT_FOUND || code == ERROR_PATH_NOT_FOUND) return true;
    return fail(error, win32_error("GetFileAttributes(helper staging)", code));
  }
  if ((attributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) !=
      FILE_ATTRIBUTE_DIRECTORY ||
      !chast::machine_state_directory_trusted(expected.staging_directory, error))
    return fail(error, "helper staging directory is unsafe for temporary cleanup");
  const DWORD temporary_attributes = GetFileAttributesW(path.c_str());
  if (temporary_attributes == INVALID_FILE_ATTRIBUTES) {
    const DWORD code = GetLastError();
    if (code == ERROR_FILE_NOT_FOUND || code == ERROR_PATH_NOT_FOUND) return true;
    return fail(error, win32_error("GetFileAttributes(helper recovery temporary)", code));
  }
  if ((temporary_attributes &
       (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) != 0)
    return fail(error, "helper recovery temporary is not a trusted regular file");
  return detail::harden_and_remove_interrupted_recovery_file(
      path,
      [](const std::wstring& file, std::string* detail) {
        return chast::harden_machine_state_file(file, detail);
      },
      [](const std::wstring& file, std::string* detail) {
        return chast::machine_state_file_trusted(file, detail);
      },
      [](const std::wstring& file, std::string* detail) {
        return remove_file_by_path_if_present(file, detail);
      }, error);
}

namespace detail {

bool remove_recovery_record_then_directory(
    const std::wstring& directory,
    const PortableHelperCleanupAction& remove_record,
    const PortableHelperCleanupAction& remove_directory,
    const PortableHelperDirectoryAbsentCheck& directory_is_absent,
    const PortableHelperCleanupAction& restore_record,
    std::string* error) {
  if (error != nullptr) error->clear();
  if (directory.empty() || !remove_record || !remove_directory ||
      !directory_is_absent || !restore_record)
    return fail(error, "portable helper directory cleanup transaction is incomplete");

  std::string remove_record_error;
  if (!remove_record(&remove_record_error)) {
    if (remove_record_error.empty())
      remove_record_error = "remove portable helper recovery record failed";
    return fail(error, remove_record_error);
  }

  std::string remove_directory_error;
  if (remove_directory(&remove_directory_error)) return true;
  if (remove_directory_error.empty())
    remove_directory_error = "remove portable helper staging directory failed";

  bool absent = false;
  std::string absence_error;
  if (directory_is_absent(directory, &absent, &absence_error) && absent)
    return true;

  std::string restore_error;
  if (restore_record(&restore_error))
    return fail(error, remove_directory_error);
  if (restore_error.empty())
    restore_error = "restore portable helper recovery record failed";

  std::string combined_error = remove_directory_error +
      "; restoring the recovery record also failed: " + restore_error;
  if (!absence_error.empty())
    combined_error += "; directory absence check failed: " + absence_error;
  return fail(error, combined_error);
}

bool remove_recovery_intent_after_directory_absent(
    const std::wstring& directory, bool intent_present,
    const PortableHelperDirectoryAbsentCheck& directory_is_absent,
    const PortableHelperCleanupAction& remove_intent, std::string* error) {
  if (error != nullptr) error->clear();
  if (directory.empty() || !directory_is_absent ||
      (intent_present && !remove_intent))
    return fail(error, "portable helper recovery-intent cleanup is incomplete");
  if (!intent_present) return true;

  bool absent = false;
  std::string absence_error;
  if (!directory_is_absent(directory, &absent, &absence_error)) {
    return fail(error, absence_error.empty()
        ? "cannot confirm helper staging directory removal"
        : absence_error);
  }
  if (!absent)
    return fail(error, "helper recovery intent is retained while its directory exists");
  std::string remove_error;
  if (!remove_intent(&remove_error))
    return fail(error, remove_error.empty()
        ? "remove portable helper recovery intent failed" : remove_error);
  return true;
}

bool harden_and_remove_interrupted_recovery_file(
    const std::wstring& path,
    const PortableHelperRecoveryFileAction& harden_file,
    const PortableHelperRecoveryFileAction& verify_file,
    const PortableHelperRecoveryFileAction& remove_file,
    std::string* error) {
  if (error != nullptr) error->clear();
  if (path.empty() || !harden_file || !verify_file || !remove_file)
    return fail(error, "portable helper temporary-file cleanup is incomplete");
  std::string detail;
  if (!harden_file(path, &detail))
    return fail(error, detail.empty()
        ? "harden interrupted portable helper recovery file failed" : detail);
  detail.clear();
  if (!verify_file(path, &detail))
    return fail(error, detail.empty()
        ? "verify interrupted portable helper recovery file failed" : detail);
  detail.clear();
  if (!remove_file(path, &detail))
    return fail(error, detail.empty()
        ? "remove interrupted portable helper recovery file failed" : detail);
  return true;
}

}  // namespace detail

namespace detail {

bool enumerate_portable_helper_recovery_root(
    const std::wstring& helper_root,
    const PortableHelperRecoveryIntentReader& read_intent,
    const PortableHelperRecoveryContinueCheck& should_continue,
    PortableHelperRecoveryRootEntries* entries, std::string* error) {
  if (error != nullptr) error->clear();
  if (entries == nullptr || helper_root.empty() || !read_intent)
    return fail(error, "portable helper recovery root enumeration is incomplete");
  *entries = {};

  const std::wstring pattern = (std::filesystem::path(helper_root) / L"*").wstring();
  WIN32_FIND_DATAW entry{};
  HANDLE find = FindFirstFileW(pattern.c_str(), &entry);
  if (find == INVALID_HANDLE_VALUE) {
    const DWORD code = GetLastError();
    if (code == ERROR_FILE_NOT_FOUND) return true;
    return fail(error, win32_error("FindFirstFile(helper recovery root)", code));
  }

  bool enumeration_ok = true;
  bool interrupted = false;
  size_t candidate_count = 0;
  DWORD enumeration_error = ERROR_SUCCESS;
  do {
    if (should_continue && !should_continue()) {
      interrupted = true;
      break;
    }
    if (wcscmp(entry.cFileName, L".") == 0 || wcscmp(entry.cFileName, L"..") == 0)
      continue;
    if (++candidate_count > kMaximumRecoveryCandidates) {
      enumeration_ok = false;
      enumeration_error = ERROR_TOO_MANY_NAMES;
      break;
    }

    PortableHelperInstanceId instance_id{};
    const DWORD type_attributes = entry.dwFileAttributes &
        (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT);
    if (instance_id_from_directory_name(entry.cFileName, &instance_id)) {
      const std::wstring key = instance_id_hex(instance_id);
      if (wcscmp(entry.cFileName, key.c_str()) != 0 ||
          type_attributes != FILE_ATTRIBUTE_DIRECTORY) {
        ++entries->report.invalid;
        recovery_detail(&entries->report, entry.cFileName,
            type_attributes == FILE_ATTRIBUTE_DIRECTORY
                ? "helper instance directory name is not canonical"
                : "canonical helper instance path is not a plain directory");
        entries->invalid_intents.insert(key);
        continue;
      }
      entries->directories.emplace(key, instance_id);
      continue;
    }

    if (instance_id_from_intent_name(entry.cFileName, false, &instance_id)) {
      const std::wstring key = instance_id_hex(instance_id);
      if (wcscmp(entry.cFileName, (key + kIntentSuffix).c_str()) != 0) {
        ++entries->report.invalid;
        recovery_detail(&entries->report, entry.cFileName,
                       "helper recovery intent name is not canonical");
        entries->invalid_intents.insert(key);
        continue;
      }
      if (type_attributes != 0) {
        ++entries->report.invalid;
        recovery_detail(&entries->report, entry.cFileName,
                       "helper recovery intent is not a regular file");
        entries->invalid_intents.insert(key);
        continue;
      }
      PortableHelperServiceSpec spec;
      std::string detail;
      if (!entries->intents.emplace(key, PortableHelperServiceSpec{}).second ||
          !read_intent(instance_id, &spec, &detail)) {
        entries->invalid_intents.insert(key);
        ++entries->report.invalid;
        recovery_detail(&entries->report, entry.cFileName,
            detail.empty() ? "duplicate or invalid helper recovery intent" : detail);
        continue;
      }
      entries->intents[key] = std::move(spec);
      continue;
    }

    if (instance_id_from_intent_name(entry.cFileName, true, &instance_id)) {
      const std::wstring key = instance_id_hex(instance_id);
      const std::wstring expected_name = key + kIntentTemporarySuffix;
      if (wcscmp(entry.cFileName, expected_name.c_str()) != 0 ||
          type_attributes != 0) {
        ++entries->report.invalid;
        recovery_detail(&entries->report, entry.cFileName,
            type_attributes != 0
                ? "helper recovery intent temporary is not a regular file"
                : "helper recovery intent temporary name is not canonical");
        entries->invalid_intents.insert(key);
        continue;
      }
      entries->intent_temporaries.push_back({key,
          (std::filesystem::path(helper_root) / entry.cFileName).wstring()});
      continue;
    }

    if (type_attributes != FILE_ATTRIBUTE_DIRECTORY) {
      ++entries->report.invalid;
      recovery_detail(&entries->report, entry.cFileName,
                     "unexpected file or reparse point in the helper recovery root");
      continue;
    }
    ++entries->report.invalid;
    recovery_detail(&entries->report, entry.cFileName,
                   "unexpected directory in the helper recovery root");
  } while (FindNextFileW(find, &entry));
  if (enumeration_ok && !interrupted) {
    enumeration_error = GetLastError();
    enumeration_ok = enumeration_error == ERROR_NO_MORE_FILES;
  }
  FindClose(find);
  entries->report.interrupted = interrupted;
  if (!enumeration_ok)
    return fail(error, win32_error("enumerate helper recovery root", enumeration_error));
  return true;
}

bool select_portable_helper_recovery_records(
    const std::map<std::wstring, PortableHelperInstanceId>& directories,
    const std::map<std::wstring, PortableHelperServiceSpec>& intents,
    const std::set<std::wstring>& invalid_intents,
    const PortableHelperRecoveryRecordCheck& check_record,
    std::vector<PortableHelperServiceSpec>* records,
    PortableHelperRecoveryReport* report, std::string* error,
    const PortableHelperRecoveryContinueCheck& should_continue) {
  if (error != nullptr) error->clear();
  if (records == nullptr || report == nullptr || !check_record)
    return fail(error, "portable helper recovery candidate selection is incomplete");
  records->clear();

  std::set<std::wstring> keys;
  for (const auto& [key, ignored] : directories) {
    (void)ignored;
    keys.insert(key);
  }
  for (const auto& [key, ignored] : intents) {
    (void)ignored;
    keys.insert(key);
  }

  for (const auto& key : keys) {
    if (should_continue && !should_continue()) {
      report->interrupted = true;
      break;
    }
    if (invalid_intents.contains(key)) continue;
    const auto intent = intents.find(key);
    const auto directory = directories.find(key);
    if (intent != intents.end()) {
      if (directory != directories.end()) {
        PortableHelperServiceSpec recorded;
        std::string detail;
        const auto state = check_record(intent->second.instance_id,
                                        &intent->second, &recorded, &detail);
        if (state == PortableHelperRecoveryRecordState::Invalid) {
          ++report->invalid;
          recovery_detail(report, key, detail.empty()
              ? "recovery record conflicts with its durable intent" : detail);
          continue;
        }
        if (state == PortableHelperRecoveryRecordState::Unavailable) {
          ++report->pending;
          recovery_detail(report, key, detail.empty()
              ? "recovery record could not be checked" : detail);
          continue;
        }
      }
      // A valid root intent is sufficient even if the instance directory or
      // recovery.dat was never created (or was removed during an earlier try).
      records->push_back(intent->second);
      continue;
    }

    if (directory == directories.end()) continue;
    PortableHelperServiceSpec recorded;
    std::string detail;
    const auto state = check_record(directory->second, nullptr, &recorded, &detail);
    if (state == PortableHelperRecoveryRecordState::Valid) {
      records->push_back(std::move(recorded));
      continue;
    }
    if (state == PortableHelperRecoveryRecordState::Unavailable) {
      ++report->pending;
      recovery_detail(report, key, detail.empty()
          ? "recovery record could not be checked" : detail);
    } else {
      ++report->invalid;
      recovery_detail(report, key, detail.empty()
          ? "recovery record is invalid and no intent exists" : detail);
    }
  }
  return true;
}

bool cleanup_stale_portable_helper_intent_temporaries(
    const std::vector<PortableHelperRecoveryIntentTemporary>& temporaries,
    const std::set<std::wstring>& directory_keys,
    const std::set<std::wstring>& intent_keys,
    const PortableHelperRecoveryTemporaryCleanup& cleanup,
    PortableHelperRecoveryReport* report, size_t* removed,
    std::string* error,
    const PortableHelperRecoveryContinueCheck& should_continue) {
  if (error != nullptr) error->clear();
  if (report == nullptr || removed == nullptr || !cleanup)
    return fail(error, "portable helper intent-temporary cleanup is incomplete");
  *removed = 0;
  for (const auto& temporary : temporaries) {
    if (should_continue && !should_continue()) {
      report->interrupted = true;
      break;
    }
    if (directory_keys.contains(temporary.key) ||
        intent_keys.contains(temporary.key)) {
      ++report->invalid;
      recovery_detail(report, temporary.path,
          "recovery intent temporary conflicts with an existing instance");
      continue;
    }
    std::string detail;
    if (!cleanup(temporary.path, &detail)) {
      ++report->pending;
      recovery_detail(report, temporary.path, detail.empty()
          ? "stale recovery intent temporary could not be removed" : detail);
      continue;
    }
    ++*removed;
  }
  return true;
}

}  // namespace detail

bool recover_portable_helper_records(
    const std::vector<PortableHelperServiceSpec>& records,
    const PortableHelperParentLivenessCheck& parent_is_alive,
    PortableHelperServiceBackend& backend,
    PortableHelperRecoveryReport* report, std::string* error,
    const PortableHelperRecoveryContinueCheck& should_continue) {
  if (error != nullptr) error->clear();
  if (report == nullptr) return fail(error, "missing portable helper recovery report");
  *report = {};
  if (!parent_is_alive)
    return fail(error, "missing portable helper parent liveness checker");

  const auto stop_requested = [&] {
    if (!should_continue || should_continue()) return false;
    report->interrupted = true;
    return true;
  };
  for (const auto& spec : records) {
    if (stop_requested()) break;
    ++report->inspected;
    std::vector<uint8_t> canonical;
    std::string detail;
    if (!encode_portable_helper_recovery_record(spec, &canonical, &detail)) {
      ++report->invalid;
      recovery_detail(report, spec.service_name, detail);
      continue;
    }

    bool alive = false;
    detail.clear();
    if (!parent_is_alive(spec.parent, &alive, &detail)) {
      ++report->pending;
      recovery_detail(report, spec.service_name,
          detail.empty() ? "cannot establish the parent process identity" : detail);
      continue;
    }
    if (alive) {
      ++report->active;
      continue;
    }

    if (!backend.Stop(spec, &detail)) {
      ++report->pending;
      recovery_detail(report, spec.service_name,
          detail.empty() ? "helper service could not be stopped" : detail);
      continue;
    }
    if (stop_requested()) break;
    detail.clear();
    if (!backend.DeleteIfOwned(spec, &detail)) {
      ++report->pending;
      recovery_detail(report, spec.service_name,
          detail.empty() ? "helper service could not be removed" : detail);
      continue;
    }
    if (stop_requested()) break;
    detail.clear();
    if (!backend.RemoveStagedImage(spec, &detail)) {
      ++report->pending;
      recovery_detail(report, spec.service_name,
          detail.empty() ? "helper staged image could not be removed" : detail);
      continue;
    }
    ++report->cleaned;
  }
  return true;
}

bool scan_and_recover_portable_helper_instances(
    PortableHelperServiceBackend& backend,
    PortableHelperRecoveryReport* report, std::string* error,
    const PortableHelperRecoveryContinueCheck& should_continue) {
  if (error != nullptr) error->clear();
  if (report == nullptr) return fail(error, "missing portable helper recovery report");
  *report = {};
  if (!chast::process_can_harden_machine_state())
    return fail(error, "portable helper recovery requires an elevated administrator or LocalSystem token");

  PWSTR raw_program_data = nullptr;
  const HRESULT known_folder = SHGetKnownFolderPath(
      FOLDERID_ProgramData, KF_FLAG_DEFAULT, nullptr, &raw_program_data);
  if (FAILED(known_folder) || raw_program_data == nullptr)
    return fail(error, "cannot resolve ProgramData for helper recovery");
  const std::filesystem::path program_data(raw_program_data);
  CoTaskMemFree(raw_program_data);
  const auto chast_root = program_data / L"Chast";
  const auto helper_root = chast_root / L"PortableHelper";

  const DWORD chast_attributes = GetFileAttributesW(chast_root.c_str());
  if (chast_attributes == INVALID_FILE_ATTRIBUTES) {
    const DWORD code = GetLastError();
    if (code == ERROR_FILE_NOT_FOUND || code == ERROR_PATH_NOT_FOUND) return true;
    return fail(error, win32_error("GetFileAttributes(Chast state root)", code));
  }
  if ((chast_attributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) !=
      FILE_ATTRIBUTE_DIRECTORY)
    return fail(error, "Chast machine state root is not a plain directory");
  if (!chast::machine_state_directory_trusted(chast_root.wstring(), error)) return false;

  const DWORD helper_attributes = GetFileAttributesW(helper_root.c_str());
  if (helper_attributes == INVALID_FILE_ATTRIBUTES) {
    const DWORD code = GetLastError();
    if (code == ERROR_FILE_NOT_FOUND || code == ERROR_PATH_NOT_FOUND) return true;
    return fail(error, win32_error("GetFileAttributes(helper recovery root)", code));
  }
  if ((helper_attributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) !=
      FILE_ATTRIBUTE_DIRECTORY)
    return fail(error, "portable helper recovery root is not a plain directory");
  if (!chast::machine_state_directory_trusted(helper_root.wstring(), error)) return false;

  detail::PortableHelperRecoveryRootEntries root_entries;
  if (!detail::enumerate_portable_helper_recovery_root(
          helper_root.wstring(),
          [](const PortableHelperInstanceId& id,
             PortableHelperServiceSpec* intent, std::string* read_error) {
            return read_portable_helper_recovery_intent_for_instance(
                id, intent, read_error);
          }, should_continue, &root_entries, error))
    return false;
  auto& directories = root_entries.directories;
  auto& intents = root_entries.intents;
  auto& invalid_intents = root_entries.invalid_intents;
  auto& intent_temporaries = root_entries.intent_temporaries;
  auto& scan_report = root_entries.report;
  if (scan_report.interrupted) {
    report->invalid = scan_report.invalid;
    report->details = std::move(scan_report.details);
    report->interrupted = true;
    return true;
  }

  if (should_continue && !should_continue()) {
    report->invalid = scan_report.invalid;
    report->details = std::move(scan_report.details);
    report->interrupted = true;
    return true;
  }

  // A recovery-intent temporary is created before any instance directory.
  // If its final intent name and instance directory are both absent, it is
  // either an interrupted pre-stage write or an in-flight writer. The writer
  // holds a non-delete-shared handle, so a concurrent cleanup attempt fails
  // safely and is retried on the next scan.
  std::set<std::wstring> directory_keys;
  for (const auto& [key, id] : directories) {
    (void)id;
    directory_keys.insert(key);
  }
  std::set<std::wstring> intent_keys;
  for (const auto& [key, spec] : intents) {
    (void)spec;
    intent_keys.insert(key);
  }
  intent_keys.insert(invalid_intents.begin(), invalid_intents.end());
  size_t stale_intents_removed = 0;
  const auto finish_interrupted_scan = [&] {
    report->cleaned = stale_intents_removed;
    report->pending = scan_report.pending;
    report->invalid = scan_report.invalid;
    report->details = std::move(scan_report.details);
    report->interrupted = true;
    return true;
  };
  if (!detail::cleanup_stale_portable_helper_intent_temporaries(
          intent_temporaries, directory_keys, intent_keys,
          [](const std::wstring& path, std::string* message) {
            const DWORD attributes = GetFileAttributesW(path.c_str());
            if (attributes == INVALID_FILE_ATTRIBUTES) {
              const DWORD code = GetLastError();
              if (message)
                *message = win32_error("GetFileAttributes(recovery intent temporary)", code);
              return false;
            }
            if ((attributes &
                 (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) != 0) {
              if (message) *message = "recovery intent temporary is not a regular file";
              return false;
            }
            return detail::harden_and_remove_interrupted_recovery_file(
                path,
                [](const std::wstring& file, std::string* detail) {
                  return chast::harden_machine_state_file(file, detail);
                },
                [](const std::wstring& file, std::string* detail) {
                  return chast::machine_state_file_trusted(file, detail);
                },
                [](const std::wstring& file, std::string* detail) {
                  return remove_file_by_path_if_present(file, detail);
                }, message);
          }, &scan_report, &stale_intents_removed, error, should_continue))
    return false;
  if (scan_report.interrupted) return finish_interrupted_scan();

  if (should_continue && !should_continue()) {
    scan_report.interrupted = true;
    return finish_interrupted_scan();
  }

  std::vector<PortableHelperServiceSpec> records;
  const auto check_record = [](
      const PortableHelperInstanceId& id,
      const PortableHelperServiceSpec* expected,
      PortableHelperServiceSpec* actual, std::string* message) {
    if (actual == nullptr) {
      if (message) *message = "missing recovery record output";
      return detail::PortableHelperRecoveryRecordState::Invalid;
    }
    std::wstring staging_directory, executable_path;
    if (!portable_helper_staging_paths(id, &staging_directory,
                                       &executable_path, message))
      return detail::PortableHelperRecoveryRecordState::Invalid;
    const auto record_path =
        (std::filesystem::path(staging_directory) / kRecordName).wstring();
    const DWORD attributes = GetFileAttributesW(record_path.c_str());
    if (attributes == INVALID_FILE_ATTRIBUTES) {
      const DWORD code = GetLastError();
      if (code == ERROR_FILE_NOT_FOUND || code == ERROR_PATH_NOT_FOUND)
        return detail::PortableHelperRecoveryRecordState::Missing;
      if (message) *message = win32_error("GetFileAttributes(helper recovery record)", code);
      return detail::PortableHelperRecoveryRecordState::Unavailable;
    }
    if (!read_portable_helper_recovery_record_for_instance(id, actual, message))
      return detail::PortableHelperRecoveryRecordState::Invalid;
    if (expected != nullptr && !specs_match(*actual, *expected)) {
      if (message) *message = "recovery record conflicts with its durable intent";
      return detail::PortableHelperRecoveryRecordState::Invalid;
    }
    return detail::PortableHelperRecoveryRecordState::Valid;
  };
  if (!detail::select_portable_helper_recovery_records(
          directories, intents, invalid_intents, check_record, &records,
          &scan_report, error, should_continue))
    return false;
  if (scan_report.interrupted) return finish_interrupted_scan();

  if (should_continue && !should_continue()) {
    scan_report.interrupted = true;
    return finish_interrupted_scan();
  }

  PortableHelperRecoveryReport recovery_report;
  if (!recover_portable_helper_records(records, parent_process_is_alive,
                                       backend, &recovery_report, error,
                                       should_continue))
    return false;
  report->inspected = recovery_report.inspected;
  report->active = recovery_report.active;
  report->cleaned = recovery_report.cleaned + stale_intents_removed;
  report->pending = recovery_report.pending + scan_report.pending;
  report->invalid = scan_report.invalid + recovery_report.invalid;
  report->details = std::move(scan_report.details);
  report->details.insert(report->details.end(), recovery_report.details.begin(),
                         recovery_report.details.end());
  report->interrupted = recovery_report.interrupted;
  return true;
}

}  // namespace chast::host
