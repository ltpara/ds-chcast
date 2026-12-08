#define NOMINMAX
#include "chast/control_cleanup_receipt.h"

#include <windows.h>
#include <openssl/sha.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <filesystem>
#include <limits>
#include <set>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#include "chast/machine_state_security.h"

namespace chast {
namespace {

constexpr uint64_t kMaxSafeInteger = UINT64_C(9007199254740991);
constexpr size_t kMaxReceiptBytes = 1u << 20;
constexpr size_t kMaxSpoolFiles = 4096;
constexpr uint64_t kMaxSpoolBytes = 64ull << 20;

bool fail(std::string* error, const char* message) {
    if (error != nullptr) *error = message;
    return false;
}

bool lower_hex(std::string_view value, size_t length) {
    if (value.size() != length) return false;
    return std::all_of(value.begin(), value.end(), [](char c) {
        return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
    });
}

bool utf8_codepoint(std::string_view text, size_t offset, size_t* length,
                    uint32_t* codepoint) {
    if (offset >= text.size() || length == nullptr || codepoint == nullptr) return false;
    const auto byte = [&text](size_t at) { return static_cast<uint8_t>(text[at]); };
    const uint8_t first = byte(offset);
    if (first < 0x80) {
        *length = 1;
        *codepoint = first;
        return true;
    }
    size_t tails = 0;
    uint32_t value = 0;
    if ((first & 0xe0) == 0xc0) { tails = 1; value = first & 0x1f; }
    else if ((first & 0xf0) == 0xe0) { tails = 2; value = first & 0x0f; }
    else if ((first & 0xf8) == 0xf0) { tails = 3; value = first & 0x07; }
    else return false;
    if (offset + tails >= text.size()) return false;
    for (size_t i = 1; i <= tails; ++i) {
        const uint8_t next = byte(offset + i);
        if ((next & 0xc0) != 0x80) return false;
        value = (value << 6) | (next & 0x3f);
    }
    if ((tails == 1 && value < 0x80) || (tails == 2 && value < 0x800) ||
        (tails == 3 && value < 0x10000) || (value >= 0xd800 && value <= 0xdfff) ||
        value > 0x10ffff) return false;
    *length = tails + 1;
    *codepoint = value;
    return true;
}

bool append_json_string(std::string_view value, std::string* out) {
    if (out == nullptr) return false;
    static constexpr char hex[] = "0123456789abcdef";
    out->push_back('"');
    for (size_t i = 0; i < value.size();) {
        size_t length = 0;
        uint32_t codepoint = 0;
        if (!utf8_codepoint(value, i, &length, &codepoint)) return false;
        if (length == 1) {
            const auto c = static_cast<unsigned char>(value[i]);
            switch (c) {
                case '"': *out += "\\\""; break;
                case '\\': *out += "\\\\"; break;
                case '\b': *out += "\\b"; break;
                case '\f': *out += "\\f"; break;
                case '\n': *out += "\\n"; break;
                case '\r': *out += "\\r"; break;
                case '\t': *out += "\\t"; break;
                default:
                    if (c < 0x20) {
                        *out += "\\u00";
                        out->push_back(hex[c >> 4]);
                        out->push_back(hex[c & 0x0f]);
                    } else if (c == '<') *out += "\\u003c";
                    else if (c == '>') *out += "\\u003e";
                    else if (c == '&') *out += "\\u0026";
                    else out->push_back(static_cast<char>(c));
            }
        } else if (codepoint == 0x2028) {
            *out += "\\u2028";
        } else if (codepoint == 0x2029) {
            *out += "\\u2029";
        } else {
            out->append(value.substr(i, length));
        }
        i += length;
    }
    out->push_back('"');
    return true;
}

void append_number(uint64_t value, std::string* out) {
    *out += std::to_string(value);
}

bool canonical_receipt(const ControlRoleReceiptSnapshot& receipt,
                       std::string* out, std::string* error) {
    if (receipt.version != 1 || receipt.subject.empty() || receipt.subject.size() > 128 ||
        receipt.subject.find('\0') != std::string::npos ||
        !lower_hex(receipt.revision, 64) || !lower_hex(receipt.runtime_id, 32) ||
        !lower_hex(receipt.source_head, 64) || receipt.policy_serial == 0 ||
        receipt.policy_serial > kMaxSafeInteger || receipt.sequence == 0 ||
        receipt.sequence > kMaxSafeInteger || receipt.resources.size() > kMaxSpoolFiles ||
        (receipt.state != "applied" && receipt.state != "cleanup_pending" && receipt.state != "complete")) {
        return fail(error, "control receipt identity, source point, state or bounds are invalid");
    }
    bool pending = false;
    std::set<std::pair<std::string, uint64_t>> seen;
    for (const auto& resource : receipt.resources) {
        if (!lower_hex(resource.session, 32) || !lower_hex(resource.revision, 64) ||
            !lower_hex(resource.evidence_digest, 64) || resource.policy_serial == 0 ||
            resource.policy_serial > receipt.policy_serial || resource.id == 0 ||
            resource.id > kMaxSafeInteger || resource.kind < 1 || resource.kind > 13 ||
            (resource.state != "verified" && resource.state != "pending") ||
            !seen.emplace(resource.session, resource.id).second) {
            return fail(error, "control receipt resource identity or state is invalid");
        }
        pending = pending || resource.state == "pending";
    }
    if ((receipt.state == "complete" && pending) ||
        (receipt.state == "cleanup_pending" && !pending)) {
        return fail(error, "control receipt state contradicts its resources");
    }

    out->clear();
    *out = "{\"version\":";
    append_number(receipt.version, out);
    *out += ",\"subject\":";
    if (!append_json_string(receipt.subject, out)) return fail(error, "control receipt subject is not valid UTF-8");
    *out += ",\"revision\":";
    if (!append_json_string(receipt.revision, out)) return false;
    *out += ",\"policy_serial\":";
    append_number(receipt.policy_serial, out);
    *out += ",\"runtime_id\":";
    if (!append_json_string(receipt.runtime_id, out)) return false;
    *out += ",\"sequence\":";
    append_number(receipt.sequence, out);
    *out += ",\"source_head\":";
    if (!append_json_string(receipt.source_head, out)) return false;
    *out += ",\"state\":";
    if (!append_json_string(receipt.state, out)) return false;
    *out += ",\"resources\":[";
    bool first = true;
    for (const auto& resource : receipt.resources) {
        if (!first) out->push_back(',');
        first = false;
        *out += "{\"session\":";
        if (!append_json_string(resource.session, out)) return false;
        *out += ",\"revision\":";
        if (!append_json_string(resource.revision, out)) return false;
        *out += ",\"policy_serial\":";
        append_number(resource.policy_serial, out);
        *out += ",\"id\":";
        append_number(resource.id, out);
        *out += ",\"kind\":";
        append_number(resource.kind, out);
        *out += ",\"state\":";
        if (!append_json_string(resource.state, out)) return false;
        *out += ",\"evidence_digest\":";
        if (!append_json_string(resource.evidence_digest, out)) return false;
        *out += '}';
    }
    *out += "]}";
    if (out->size() > kMaxReceiptBytes) return fail(error, "control receipt exceeds the canonical payload limit");
    return true;
}

std::wstring widen_ascii(const std::string& value) {
    return std::wstring(value.begin(), value.end());
}

class Handle final {
public:
    explicit Handle(HANDLE value = INVALID_HANDLE_VALUE) : value_(value) {}
    ~Handle() { if (value_ != INVALID_HANDLE_VALUE && value_ != nullptr) CloseHandle(value_); }
    Handle(const Handle&) = delete;
    Handle& operator=(const Handle&) = delete;
    Handle(Handle&& other) noexcept : value_(std::exchange(other.value_, INVALID_HANDLE_VALUE)) {}
    Handle& operator=(Handle&& other) noexcept {
        if (this != &other) {
            if (value_ != INVALID_HANDLE_VALUE && value_ != nullptr) CloseHandle(value_);
            value_ = std::exchange(other.value_, INVALID_HANDLE_VALUE);
        }
        return *this;
    }
    HANDLE get() const { return value_; }
    bool valid() const { return value_ != INVALID_HANDLE_VALUE && value_ != nullptr; }
private:
    HANDLE value_;
};

enum class ExistingFile { Missing, Matching, Conflict };

ExistingFile verify_existing(const std::wstring& path, std::string_view expected,
                             std::string* error) {
    Handle file(CreateFileW(path.c_str(), GENERIC_READ | READ_CONTROL,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
        FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
    if (!file.valid()) {
        const DWORD code = GetLastError();
        if (code == ERROR_FILE_NOT_FOUND || code == ERROR_PATH_NOT_FOUND) return ExistingFile::Missing;
        if (error) *error = "cannot open existing control receipt snapshot (error " + std::to_string(code) + ")";
        return ExistingFile::Conflict;
    }
    FILE_ATTRIBUTE_TAG_INFO tag{};
    LARGE_INTEGER size{};
    if (!GetFileInformationByHandleEx(file.get(), FileAttributeTagInfo, &tag, sizeof(tag)) ||
        (tag.FileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) ||
        !GetFileSizeEx(file.get(), &size) || size.QuadPart < 0 ||
        static_cast<uint64_t>(size.QuadPart) > kMaxReceiptBytes ||
        !machine_state_file_handle_trusted(file.get(), error)) {
        if (error && error->empty()) *error = "existing control receipt snapshot is not a trusted regular file";
        return ExistingFile::Conflict;
    }
    std::string bytes(static_cast<size_t>(size.QuadPart), '\0');
    size_t offset = 0;
    while (offset < bytes.size()) {
        DWORD got = 0;
        const DWORD wanted = static_cast<DWORD>((std::min)(bytes.size() - offset, size_t{16 * 1024}));
        if (!ReadFile(file.get(), bytes.data() + offset, wanted, &got, nullptr) || got == 0) {
            if (error) *error = "cannot read existing control receipt snapshot";
            return ExistingFile::Conflict;
        }
        offset += got;
    }
    if (bytes != expected) {
        if (error) *error = "content-addressed control receipt path contains different bytes";
        return ExistingFile::Conflict;
    }
    return ExistingFile::Matching;
}

bool spool_usage(const std::filesystem::path& directory, size_t* files,
                 uint64_t* bytes, std::string* error) {
    *files = 0;
    *bytes = 0;
    std::error_code ec;
    for (std::filesystem::directory_iterator it(directory, ec), end; it != end && !ec; it.increment(ec)) {
        if (it->is_symlink(ec) || ec) return fail(error, "receipt spool contains a reparse point or unreadable entry");
        if (it->is_directory(ec) || ec) return fail(error, "receipt spool contains an unexpected subdirectory");
        // Count every regular entry, including an interrupted .tmp publish.
        // Otherwise repeated worker crashes could leave unbounded staging
        // files outside the JSON-only quota while the source journal remains
        // correctly retained.
        if (!machine_state_file_trusted(it->path().wstring(), error)) return false;
        const auto size = it->file_size(ec);
        if (ec || size > kMaxReceiptBytes || *bytes > kMaxSpoolBytes - size)
            return fail(error, "receipt spool usage cannot be bounded safely");
        ++*files;
        if (*files > kMaxSpoolFiles)
            return fail(error, "control receipt spool reached its bounded file capacity");
        *bytes += size;
    }
    if (ec) return fail(error, "cannot enumerate control receipt spool");
    return true;
}

bool publish_one(const std::filesystem::path& directory,
                 const ControlRoleReceiptSnapshot& receipt,
                 std::string* error) {
    std::string canonical;
    std::string digest;
    if (!encode_control_role_receipt(receipt, &canonical, &digest, error)) return false;
    const auto final_path = directory / (widen_ascii(digest) + L".json");
    const ExistingFile existing = verify_existing(final_path.wstring(), canonical, error);
    if (existing == ExistingFile::Matching) return true;
    if (existing == ExistingFile::Conflict) return false;

    size_t files = 0;
    uint64_t bytes = 0;
    if (!spool_usage(directory, &files, &bytes, error)) return false;
    if (files >= kMaxSpoolFiles || canonical.size() > kMaxSpoolBytes - bytes)
        return fail(error, "control receipt spool reached its bounded capacity; source journal remains intact");

    static std::atomic<uint64_t> nonce{0};
    std::filesystem::path temporary;
    Handle staged;
    for (unsigned attempt = 0; attempt < 8; ++attempt) {
        temporary = directory / (L"." + widen_ascii(digest) + L"." +
            std::to_wstring(GetCurrentProcessId()) + L"." +
            std::to_wstring(nonce.fetch_add(1, std::memory_order_relaxed)) + L".tmp");
        staged = Handle(CreateFileW(temporary.c_str(), GENERIC_WRITE | READ_CONTROL | FILE_READ_ATTRIBUTES,
            0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_WRITE_THROUGH, nullptr));
        if (staged.valid() || GetLastError() != ERROR_FILE_EXISTS) break;
    }
    if (!staged.valid()) return fail(error, "cannot create an exclusive control receipt staging file");
    if (!machine_state_file_handle_trusted(staged.get(), error)) {
        staged = Handle();
        DeleteFileW(temporary.c_str());
        return false;
    }
    size_t offset = 0;
    while (offset < canonical.size()) {
        DWORD written = 0;
        const DWORD wanted = static_cast<DWORD>((std::min)(canonical.size() - offset, size_t{16 * 1024}));
        if (!WriteFile(staged.get(), canonical.data() + offset, wanted, &written, nullptr) || written == 0) {
            staged = Handle();
            DeleteFileW(temporary.c_str());
            return fail(error, "cannot write the complete control receipt snapshot");
        }
        offset += written;
    }
    if (!FlushFileBuffers(staged.get())) {
        staged = Handle();
        DeleteFileW(temporary.c_str());
        return fail(error, "cannot flush the control receipt snapshot");
    }
    staged = Handle();
    if (!MoveFileExW(temporary.c_str(), final_path.c_str(), MOVEFILE_WRITE_THROUGH)) {
        const DWORD code = GetLastError();
        DeleteFileW(temporary.c_str());
        if (code == ERROR_ALREADY_EXISTS || code == ERROR_FILE_EXISTS) {
            const auto after_race = verify_existing(final_path.wstring(), canonical, error);
            return after_race == ExistingFile::Matching;
        }
        if (error) *error = "cannot publish the control receipt snapshot (error " + std::to_string(code) + ")";
        return false;
    }
    return machine_state_file_trusted(final_path.wstring(), error);
}

}  // namespace

bool encode_control_role_receipt(const ControlRoleReceiptSnapshot& receipt,
                                 std::string* canonical,
                                 std::string* digest,
                                 std::string* error) {
    if (error) error->clear();
    if (canonical == nullptr || digest == nullptr) return fail(error, "control receipt output is missing");
    if (!canonical_receipt(receipt, canonical, error)) return false;
    std::array<uint8_t, SHA256_DIGEST_LENGTH> hash{};
    SHA256(reinterpret_cast<const unsigned char*>(canonical->data()), canonical->size(), hash.data());
    static constexpr char digits[] = "0123456789abcdef";
    digest->clear();
    digest->reserve(hash.size() * 2);
    for (const auto byte : hash) {
        digest->push_back(digits[byte >> 4]);
        digest->push_back(digits[byte & 0x0f]);
    }
    return true;
}

bool publish_control_role_receipts(const std::wstring& directory,
                                   const std::vector<ControlRoleReceiptSnapshot>& receipts,
                                   std::string* error) {
    if (error) error->clear();
    if (directory.empty() || !machine_state_directory_trusted(directory, error)) {
        if (error && error->empty()) *error = "control receipt spool directory is unavailable";
        return false;
    }
    const std::filesystem::path root(directory);
    for (const auto& receipt : receipts) {
        if (!publish_one(root, receipt, error)) return false;
    }
    return true;
}

}  // namespace chast
