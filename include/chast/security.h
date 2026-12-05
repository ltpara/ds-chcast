#pragma once

// Security primitives shared by the host, the viewer and the tools.
//
// Everything Windows-specific (CNG, DPAPI) lives in security.cc so callers
// deal in inert strings and byte vectors: a password hash, a TOTP secret,
// a protected blob and an ECDSA device key.

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace chast {

// ----- random -----

// Fills `out` from the system CSPRNG. False only when the OS call fails.
bool secure_random(uint8_t* out, size_t size);

// `length` characters from an alphabet without look-alikes (no 0/O/1/I).
std::string random_token(size_t length = 8);

// Exactly `digits` decimal digits, uniform, leading zeros allowed.
std::string random_digits(size_t digits = 6);

// ----- encoding -----

std::string hex_encode(const uint8_t* data, size_t size);
std::string hex_encode(const std::vector<uint8_t>& data);
bool hex_decode(const std::string& text, std::vector<uint8_t>& out);

std::string base64_encode(const uint8_t* data, size_t size);
std::string base64_encode(const std::vector<uint8_t>& data);
bool base64_decode(const std::string& text, std::vector<uint8_t>& out);

// Constant-time equality for secrets. Length is allowed to leak.
bool constant_time_equal(const void* a, const void* b, size_t size);

// ----- hashing -----

// Incremental SHA-256 for content hashing (clipboard echo suppression, file
// digests). update() may be called any number of times; finish() drains the
// object, so a second digest needs reset(). ready() is false when the OS
// provider could not be opened.
class Sha256 {
public:
    Sha256();
    ~Sha256();
    Sha256(const Sha256&) = delete;
    Sha256& operator=(const Sha256&) = delete;
    Sha256(Sha256&&) noexcept;
    Sha256& operator=(Sha256&&) noexcept;

    bool update(const void* data, size_t size);
    bool finish(std::array<uint8_t, 32>& digest);
    void reset();
    bool ready() const;
    // Releases both BCrypt handles. A failed close retains the handle for retry.
    bool close();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

bool sha256(const uint8_t* data, size_t size, std::array<uint8_t, 32>& digest);

// ----- password hashing -----

inline constexpr uint32_t kPasswordHashIterations = 600000;
inline constexpr size_t kPasswordSaltBytes = 16;
inline constexpr size_t kPasswordHashBytes = 32;

// Encoded as pbkdf2-sha256$<iterations>$<salt hex>$<hash hex>.
std::string hash_password(const std::string& password);
std::string hash_password_with_salt(const std::string& password,
                                    const std::vector<uint8_t>& salt,
                                    uint32_t iterations = kPasswordHashIterations);
bool verify_password(const std::string& password, const std::string& encoded);
// True when `encoded` is a well-formed hash below the current iteration
// count, so a successful login should replace it with a fresh hash.
bool password_hash_needs_rehash(const std::string& encoded);

// ----- TOTP -----

// A fresh 20-byte secret, base32 encoded without padding.
std::string generate_totp_secret();
bool parse_totp_secret(const std::string& base32, std::vector<uint8_t>& key);

// RFC 6238, SHA-1, six digits by default.
uint32_t totp_code(const std::vector<uint8_t>& key, uint64_t unix_seconds,
                   uint32_t step_seconds = 30, uint32_t digits = 6);
// Accepts the code at `unix_seconds` and +/- `window` steps. The comparison
// is constant time. When `matched_step` is not null it receives the RFC 6238
// time step that matched, so a stateful caller can refuse a second use of the
// same or an older step.
bool verify_totp(const std::string& base32_secret, const std::string& code,
                 uint64_t unix_seconds, int window = 1,
                 uint64_t* matched_step = nullptr);
std::string totp_uri(const std::string& secret_base32, const std::string& issuer,
                     const std::string& account);

// ----- DPAPI -----

enum class SecretScope {
    CurrentUser,
    LocalMachine,
};

bool protect_secret(const std::string& plaintext, SecretScope scope,
                    const std::string& entropy, std::string& protected_base64,
                    std::string* error);
bool unprotect_secret(const std::string& protected_base64, SecretScope scope,
                      const std::string& entropy, std::string& plaintext,
                      std::string* error);

// ----- device identity -----

// An ECDSA P-256 keypair. The public key is a BCRYPT_ECCPUBLIC_BLOB (72 bytes
// for P-256); signatures are the raw 64-byte r||s pair over SHA-256(message).
class DeviceIdentity {
public:
    ~DeviceIdentity();
    DeviceIdentity(const DeviceIdentity&) = delete;
    DeviceIdentity& operator=(const DeviceIdentity&) = delete;

    static std::unique_ptr<DeviceIdentity> generate(std::string* error);
    // Loads a DPAPI-protected private key. Returns nullptr when the file is
    // missing or cannot be decrypted; load_or_create handles the first case.
    static std::unique_ptr<DeviceIdentity> load(const std::string& path,
                                                std::string* error);
    static std::unique_ptr<DeviceIdentity> load_or_create(const std::string& path,
                                                          std::string* error);

    bool save(const std::string& path, std::string* error) const;
    const std::vector<uint8_t>& public_key() const;
    std::vector<uint8_t> private_key_blob() const;

    bool sign(const uint8_t* data, size_t size, std::vector<uint8_t>& signature,
              std::string* error) const;
    bool sign(const std::vector<uint8_t>& message, std::vector<uint8_t>& signature,
              std::string* error) const;

    // The local computer name, UTF-8; a display hint for the trust list.
    std::string name() const;

    static bool verify(const std::vector<uint8_t>& public_key, const uint8_t* data,
                       size_t size, const std::vector<uint8_t>& signature);

private:
    DeviceIdentity();
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// ----- IPv4 CIDR -----

struct Ipv4Range {
    uint32_t address = 0;  // host byte order
    uint8_t prefix = 0;
};

bool parse_ipv4(const std::string& text, uint32_t& address);
bool parse_ipv4_cidr(const std::string& text, Ipv4Range& range);
bool ipv4_in_range(uint32_t address, const Ipv4Range& range);
bool ipv4_in_ranges(uint32_t address, const std::vector<Ipv4Range>& ranges);
std::string format_ipv4(uint32_t address);

// ----- IPv6 CIDR -----

struct Ipv6Range {
    std::array<uint8_t, 16> address{};  // network byte order
    uint8_t prefix = 0;
};

// Accepts the RFC 4291 literal forms, including "::" compression and a
// trailing dotted quad. A "%zone" suffix is ignored, because a scoped
// link-local address still names one host.
bool parse_ipv6(const std::string& text, std::array<uint8_t, 16>& address);
bool parse_ipv6_cidr(const std::string& text, Ipv6Range& range);
bool ipv6_in_range(const std::array<uint8_t, 16>& address, const Ipv6Range& range);
bool ipv6_in_ranges(const std::array<uint8_t, 16>& address,
                    const std::vector<Ipv6Range>& ranges);
// RFC 5952 text of the masked network, e.g. "2001:db8::/64". Two prefixes of
// the same network produce the same string, so it doubles as a map key.
std::string format_ipv6_prefix(const std::array<uint8_t, 16>& address, uint8_t prefix);

// ----- either family -----

// One address in either family. An IPv4-mapped IPv6 form (::ffff:a.b.c.d) is
// folded to plain IPv4, so a dual-stack listener matches IPv4 rules and a
// mapped peer shares the IPv4 lockout bucket.
struct IpAddress {
    bool ipv6 = false;
    std::array<uint8_t, 16> bytes{};  // IPv4 lives in bytes[0..3]
};

struct IpRange {
    bool ipv6 = false;
    std::array<uint8_t, 16> address{};  // IPv4 lives in address[0..3]
    uint8_t prefix = 0;
};

// A bare literal; surrounding brackets and a "%zone" suffix are accepted.
bool parse_ip_address(const std::string& text, IpAddress& address);
// An entry of a mixed-family list. A mapped entry such as
// "::ffff:10.0.0.0/104" becomes the IPv4 range 10.0.0.0/8; mapped forms
// covering more than the IPv4 block are rejected.
bool parse_ip_cidr(const std::string& text, IpRange& range);
bool ip_in_range(const IpAddress& address, const IpRange& range);
bool ip_in_ranges(const IpAddress& address, const std::vector<IpRange>& ranges);
// Canonical text of one list entry, e.g. "10.0.0.0/8" or "2001:db8::/32". What
// it prints parses back to the same range.
std::string format_ip_range(const IpRange& range);

}  // namespace chast
