#define NOMINMAX
#include "chast/control_cleanup_receipt.h"

#include <windows.h>
#include <openssl/evp.h>
#include <openssl/sha.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstring>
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

bool utf8_text(std::string_view value, size_t limit, bool allow_empty = false) {
    return value.size() <= limit && (allow_empty || !value.empty()) &&
        value.find('\0') == std::string_view::npos &&
        (value.empty() || MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS,
            value.data(), static_cast<int>(value.size()), nullptr, 0) > 0);
}

bool hex_decode(std::string_view text, uint8_t* output, size_t size) {
    if (output == nullptr || !lower_hex(text, size * 2)) return false;
    const auto nibble = [](char c) -> uint8_t {
        return static_cast<uint8_t>(c <= '9' ? c - '0' : c - 'a' + 10);
    };
    for (size_t i = 0; i < size; ++i)
        output[i] = static_cast<uint8_t>((nibble(text[i * 2]) << 4) | nibble(text[i * 2 + 1]));
    return true;
}

std::string hex_encode(const uint8_t* data, size_t size) {
    static constexpr char digits[] = "0123456789abcdef";
    std::string output;
    output.reserve(size * 2);
    for (size_t i = 0; i < size; ++i) {
        output.push_back(digits[data[i] >> 4]);
        output.push_back(digits[data[i] & 0x0f]);
    }
    return output;
}

uint64_t read_le(const uint8_t* data, size_t width) {
    uint64_t value = 0;
    for (size_t i = 0; i < width; ++i) value |= static_cast<uint64_t>(data[i]) << (8 * i);
    return value;
}

void append_le(std::vector<uint8_t>* output, uint64_t value, size_t width) {
    for (size_t i = 0; i < width; ++i) output->push_back(static_cast<uint8_t>(value >> (8 * i)));
}

void append_text16(std::vector<uint8_t>* output, const std::string& value) {
    append_le(output, value.size(), 2);
    output->insert(output->end(), value.begin(), value.end());
}

bool receipt_ack_body(const ControlRoleReceiptAcknowledgement& ack,
                      std::vector<uint8_t>* output, std::string* error) {
    if (output == nullptr || !utf8_text(ack.device_id, 128) || !utf8_text(ack.subject, 128) ||
        !lower_hex(ack.revision, 64) || !lower_hex(ack.runtime_id, 32) ||
        !lower_hex(ack.source_head, 64) || !lower_hex(ack.digest, 64) ||
        ack.policy_serial == 0 || ack.policy_serial > kMaxSafeInteger || ack.sequence == 0 ||
        ack.sequence > kMaxSafeInteger || ack.reported_at_ms == 0 ||
        ack.reported_at_ms > static_cast<uint64_t>((std::numeric_limits<int64_t>::max)()) ||
        (ack.state != "applied" && ack.state != "cleanup_pending" && ack.state != "complete"))
        return fail(error, "receipt acknowledgment fields are invalid or outside their canonical bounds");
    std::array<uint8_t, 32> revision{}, source_head{}, digest{};
    if (!hex_decode(ack.revision, revision.data(), revision.size()) ||
        !hex_decode(ack.source_head, source_head.data(), source_head.size()) ||
        !hex_decode(ack.digest, digest.data(), digest.size()))
        return fail(error, "receipt acknowledgment contains noncanonical hexadecimal fields");
    output->assign({'C', 'R', 'A', '1'});
    append_text16(output, ack.device_id);
    output->insert(output->end(), ack.public_key.begin(), ack.public_key.end());
    append_text16(output, ack.subject);
    output->insert(output->end(), revision.begin(), revision.end());
    append_le(output, ack.policy_serial, 8);
    output->insert(output->end(), ack.runtime_id.begin(), ack.runtime_id.end());
    append_le(output, ack.sequence, 8);
    output->insert(output->end(), source_head.begin(), source_head.end());
    output->push_back(ack.state == "applied" ? 1 : ack.state == "cleanup_pending" ? 2 : 3);
    output->insert(output->end(), digest.begin(), digest.end());
    append_le(output, ack.reported_at_ms, 8);
    output->push_back(ack.current ? 1 : 0);
    return true;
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
        staged = Handle(CreateFileW(temporary.c_str(), GENERIC_WRITE | READ_CONTROL | WRITE_DAC | WRITE_OWNER | FILE_READ_ATTRIBUTES,
            0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_WRITE_THROUGH, nullptr));
        if (staged.valid() || GetLastError() != ERROR_FILE_EXISTS) break;
    }
    if (!staged.valid()) return fail(error, "cannot create an exclusive control receipt staging file");
    if (!harden_machine_state_file_handle(staged.get(), temporary.wstring(), error) ||
        !machine_state_file_handle_trusted(staged.get(), error)) {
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

bool control_role_receipt_acknowledgement_bytes(
    const ControlRoleReceiptAcknowledgement& acknowledgement,
    std::vector<uint8_t>* output, std::string* error) {
    if (error) error->clear();
    if (output == nullptr) return fail(error, "receipt acknowledgment output is missing");
    std::vector<uint8_t> body;
    if (!receipt_ack_body(acknowledgement, &body, error)) return false;
    output->swap(body);
    output->insert(output->end(), acknowledgement.signature.begin(), acknowledgement.signature.end());
    return true;
}

bool decode_control_role_receipt_acknowledgement(
    const std::vector<uint8_t>& bytes, const std::string& expected_device_id,
    const std::string& current_device_secret,
    ControlRoleReceiptAcknowledgement* output, std::string* error) {
    if (error) error->clear();
    constexpr size_t kSignatureBytes = 64;
    constexpr size_t kMinimumBytes = 260;
    constexpr size_t kMaximumBytes = 4096;
    if (output == nullptr || bytes.size() < kMinimumBytes || bytes.size() > kMaximumBytes ||
        !utf8_text(expected_device_id, 128) || current_device_secret.empty())
        return fail(error, "receipt acknowledgment size or current device identity is invalid");
    size_t at = 0;
    auto take = [&](size_t size, const uint8_t** value) {
        if (size > bytes.size() - at) return false;
        *value = bytes.data() + at;
        at += size;
        return true;
    };
    const uint8_t* field = nullptr;
    if (!take(4, &field) || std::memcmp(field, "CRA1", 4) != 0)
        return fail(error, "receipt acknowledgment magic is invalid");
    auto text16 = [&](std::string* value, size_t limit) {
        const uint8_t* length_bytes = nullptr;
        if (!take(2, &length_bytes)) return false;
        const size_t length = static_cast<size_t>(read_le(length_bytes, 2));
        const uint8_t* text = nullptr;
        if (!length || length > limit || !take(length, &text)) return false;
        value->assign(reinterpret_cast<const char*>(text), length);
        return utf8_text(*value, limit);
    };
    ControlRoleReceiptAcknowledgement parsed;
    if (!text16(&parsed.device_id, 128) || !take(parsed.public_key.size(), &field))
        return fail(error, "receipt acknowledgment device identity is malformed");
    std::copy(field, field + parsed.public_key.size(), parsed.public_key.begin());
    if (!text16(&parsed.subject, 128) || !take(32, &field))
        return fail(error, "receipt acknowledgment subject or revision is malformed");
    parsed.revision = hex_encode(field, 32);
    if (!take(8, &field)) return fail(error, "receipt acknowledgment policy serial is truncated");
    parsed.policy_serial = read_le(field, 8);
    if (!take(32, &field)) return fail(error, "receipt acknowledgment runtime ID is truncated");
    parsed.runtime_id.assign(reinterpret_cast<const char*>(field), 32);
    if (!take(8, &field)) return fail(error, "receipt acknowledgment sequence is truncated");
    parsed.sequence = read_le(field, 8);
    if (!take(32, &field)) return fail(error, "receipt acknowledgment source head is truncated");
    parsed.source_head = hex_encode(field, 32);
    if (!take(1, &field) || field[0] < 1 || field[0] > 3)
        return fail(error, "receipt acknowledgment state is invalid");
    parsed.state = field[0] == 1 ? "applied" : field[0] == 2 ? "cleanup_pending" : "complete";
    if (!take(32, &field)) return fail(error, "receipt acknowledgment digest is truncated");
    parsed.digest = hex_encode(field, 32);
    if (!take(8, &field)) return fail(error, "receipt acknowledgment timestamp is truncated");
    parsed.reported_at_ms = read_le(field, 8);
    if (!take(1, &field) || field[0] > 1)
        return fail(error, "receipt acknowledgment current flag is invalid");
    parsed.current = field[0] == 1;
    if (bytes.size() - at != kSignatureBytes)
        return fail(error, "receipt acknowledgment has trailing or missing bytes");
    std::copy(bytes.begin() + at, bytes.end(), parsed.signature.begin());
    parsed.signed_payload.assign(bytes.begin(), bytes.begin() + at);
    if (parsed.device_id != expected_device_id)
        return fail(error, "receipt acknowledgment belongs to another device");

    std::vector<uint8_t> canonical_body;
    if (!receipt_ack_body(parsed, &canonical_body, error) || canonical_body != parsed.signed_payload)
        return fail(error, "receipt acknowledgment payload is not canonical");

    const std::string seed_input = "chast-host-identity-v1\n" + current_device_secret;
    std::array<uint8_t, SHA256_DIGEST_LENGTH> seed{};
    SHA256(reinterpret_cast<const unsigned char*>(seed_input.data()), seed_input.size(), seed.data());
    EVP_PKEY* current_key = EVP_PKEY_new_raw_private_key(EVP_PKEY_ED25519, nullptr, seed.data(), seed.size());
    SecureZeroMemory(seed.data(), seed.size());
    if (!current_key) return fail(error, "cannot derive the current control receipt device key");
    std::array<uint8_t, 32> current_public{};
    size_t public_size = current_public.size();
    const bool derived = EVP_PKEY_get_raw_public_key(current_key, current_public.data(), &public_size) == 1 &&
        public_size == current_public.size();
    EVP_PKEY_free(current_key);
    if (!derived || current_public != parsed.public_key)
        return fail(error, "receipt acknowledgment signer is not the current device key");

    EVP_PKEY* public_key = EVP_PKEY_new_raw_public_key(
        EVP_PKEY_ED25519, nullptr, parsed.public_key.data(), parsed.public_key.size());
    EVP_MD_CTX* verify_context = EVP_MD_CTX_new();
    static constexpr char domain[] = "chast-control-role-receipt-ack-v1\n";
    std::vector<uint8_t> signed_message;
    signed_message.reserve(sizeof(domain) - 1 + parsed.signed_payload.size());
    signed_message.insert(signed_message.end(), domain, domain + sizeof(domain) - 1);
    signed_message.insert(signed_message.end(), parsed.signed_payload.begin(), parsed.signed_payload.end());
    const bool signature_valid = public_key && verify_context &&
        EVP_DigestVerifyInit(verify_context, nullptr, nullptr, nullptr, public_key) == 1 &&
        EVP_DigestVerify(verify_context, parsed.signature.data(), parsed.signature.size(),
            signed_message.data(), signed_message.size()) == 1;
    EVP_MD_CTX_free(verify_context);
    EVP_PKEY_free(public_key);
    if (!signature_valid) return fail(error, "receipt acknowledgment signature is invalid");
    std::array<uint8_t, SHA256_DIGEST_LENGTH> fingerprint{};
    SHA256(parsed.public_key.data(), parsed.public_key.size(), fingerprint.data());
    parsed.key_fingerprint = hex_encode(fingerprint.data(), fingerprint.size());
    *output = std::move(parsed);
    return true;
}

bool read_control_role_receipt_acknowledgement(
    const std::wstring& path, const std::string& expected_device_id,
    const std::string& current_device_secret,
    ControlRoleReceiptAcknowledgement* output, std::string* error) {
    if (error) error->clear();
    Handle file(CreateFileW(path.c_str(), GENERIC_READ | READ_CONTROL,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
        FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
    if (!file.valid()) {
        if (error) *error = "cannot open control receipt acknowledgment (Windows error " +
            std::to_string(GetLastError()) + ")";
        return false;
    }
    FILE_ATTRIBUTE_TAG_INFO tag{};
    LARGE_INTEGER size{};
    if (!GetFileInformationByHandleEx(file.get(), FileAttributeTagInfo, &tag, sizeof(tag)) ||
        (tag.FileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) ||
        !GetFileSizeEx(file.get(), &size) || size.QuadPart < 260 || size.QuadPart > 4096 ||
        !machine_state_file_handle_trusted(file.get(), error)) {
        if (error && error->empty()) *error = "control receipt acknowledgment is not a trusted bounded regular file";
        return false;
    }
    std::vector<uint8_t> bytes(static_cast<size_t>(size.QuadPart));
    size_t offset = 0;
    while (offset < bytes.size()) {
        DWORD got = 0;
        const DWORD wanted = static_cast<DWORD>((std::min)(bytes.size() - offset, size_t{4096}));
        if (!ReadFile(file.get(), bytes.data() + offset, wanted, &got, nullptr) || got == 0)
            return fail(error, "cannot read complete control receipt acknowledgment");
        offset += got;
    }
    ControlRoleReceiptAcknowledgement parsed;
    if (!decode_control_role_receipt_acknowledgement(
            bytes, expected_device_id, current_device_secret, &parsed, error)) return false;
    const std::wstring leaf = std::filesystem::path(path).filename().wstring();
    if (!std::all_of(leaf.begin(), leaf.end(), [](wchar_t c) { return c >= 0 && c <= 0x7f; }))
        return fail(error, "control receipt acknowledgment filename is not canonical ASCII");
    parsed.file_name.reserve(leaf.size());
    for (const wchar_t c : leaf) parsed.file_name.push_back(static_cast<char>(c));
    const std::string expected_name = parsed.digest + "." + parsed.key_fingerprint + ".ack";
    if (parsed.file_name != expected_name)
        return fail(error, "control receipt acknowledgment filename does not match its signed content");
    *output = std::move(parsed);
    return true;
}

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
