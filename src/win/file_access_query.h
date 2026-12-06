#pragma once
#include <windows.h>
#include <sddl.h>
#include <new>
#include "chast/file_access_owner.h"

namespace chast::detail {
inline uint64_t access_luid(const LUID& value) { return (static_cast<uint64_t>(static_cast<uint32_t>(value.HighPart)) << 32) | value.LowPart; }
// Caller must acknowledge its original query intent before reaching here.
inline FileAccessResult query_original_access(const FileAccessIntent& i) {
    FileAccessResult r; r.sequence = i.sequence; r.api = i.api; r.handle = i.handle; r.borrow = i.borrow; r.executed = 1;
    const auto h = reinterpret_cast<HANDLE>(static_cast<uintptr_t>(i.handle));
    if (i.api == FileAccessApi::Statistics || i.api == FileAccessApi::Revalidate) {
        TOKEN_STATISTICS stats{}; DWORD returned = 0;
        r.values[0] = GetTokenInformation(h, TokenStatistics, &stats, sizeof(stats), &returned);
        r.errors[0] = r.values[0] ? 0 : GetLastError(); r.returned = returned;
        if (r.values[0]) { auto& id = r.identity; id.token = access_luid(stats.TokenId); id.authentication = access_luid(stats.AuthenticationId); id.modified = access_luid(stats.ModifiedId);
            id.expires = stats.ExpirationTime.QuadPart; id.type = stats.TokenType; id.impersonation = stats.TokenType == TokenImpersonation ? stats.ImpersonationLevel : 0;
            id.groups = stats.GroupCount; id.privileges = stats.PrivilegeCount; }
    } else if (i.api == FileAccessApi::Session) {
        DWORD session = 0, returned = 0; r.values[0] = GetTokenInformation(h, TokenSessionId, &session, sizeof(session), &returned);
        r.errors[0] = r.values[0] ? 0 : GetLastError(); r.returned = returned; if (r.values[0]) r.identity.session = session;
    } else if (i.api == FileAccessApi::User) {
        DWORD needed = 0; r.values[0] = GetTokenInformation(h, TokenUser, nullptr, 0, &needed);
        r.errors[0] = r.values[0] ? 0 : GetLastError(); r.required = needed;
        if (r.values[0] || r.errors[0] != ERROR_INSUFFICIENT_BUFFER || needed < sizeof(TOKEN_USER) || needed > 65536) return r;
        std::vector<uint8_t> bytes;try{bytes.resize(needed);}catch(const std::bad_alloc&){return r;}DWORD returned = 0; r.executed = 3;
        r.values[1] = GetTokenInformation(h, TokenUser, bytes.data(), needed, &returned);
        r.errors[1] = r.values[1] ? 0 : GetLastError(); r.returned = returned;
        if (!r.values[1] || returned > bytes.size() || returned < sizeof(TOKEN_USER)) return r;
        const auto sid = reinterpret_cast<TOKEN_USER*>(bytes.data())->User.Sid;
        const auto begin = reinterpret_cast<uintptr_t>(bytes.data()), address = reinterpret_cast<uintptr_t>(sid);
        if (address < begin || address - begin > returned || returned - (address - begin) < 8) return r;
        const auto length = 8u + 4u * *(reinterpret_cast<const uint8_t*>(sid) + 1);
        if (length > returned - (address - begin) || !IsValidSid(sid)) return r;
        LPWSTR text = nullptr; r.executed = 7; r.values[2] = ConvertSidToStringSidW(sid, &text); r.errors[2] = r.values[2] ? 0 : GetLastError();
        if (r.values[2]) {try{for (const auto* c = text; *c; ++c) r.identity.sid.push_back(static_cast<char>(*c));}catch(const std::bad_alloc&){r.identity.sid.clear();}}
        if (text) LocalFree(text);
    }
    return r;
}
} // namespace chast::detail
