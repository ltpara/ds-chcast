#include "win/display_uninstall_topology.h"
#include "win/virtual_display_probe.h"
#include <sddl.h>
#include <algorithm>
#include <cstring>
#include <cwchar>
#include <memory>
#include <set>
#include <wtsapi32.h>

namespace chast {
namespace {
struct PackedUninstallTopology {
    UINT magic = 0x43555431; // CUT1: immutable uninstall desktop observation.
    UINT paths = 0, modes = 0, session_id = 0;
    uint64_t authentication_id = 0;
    char owner_sid[256]{};
    DISPLAYCONFIG_PATH_INFO path[64]{};
    DISPLAYCONFIG_MODE_INFO mode[256]{};
    wchar_t interfaces[64][128]{}, instances[64][200]{};
};
struct PackedUninstallTopologyV2 {
    PackedUninstallTopology original;
    UINT boot_id = 0, reserved = 0;
};
struct PackedUninstallTopologyV3 {
    PackedUninstallTopology original;
    UINT boot_id = 0, flags = 0; // bit 0: boot_id is present.
    uint64_t paired_authentication_id = 0;
};
static_assert(sizeof(PackedUninstallTopologyV3) <= 65536);
bool topology_fail(std::string* error, const char* text) {
    if (error) *error = text;
    return false;
}
bool context_valid(const DisplayUninstallDesktopContext& context) {
    if (context.owner_sid.empty() || context.owner_sid.size() >= 256 ||
        context.owner_sid.find('\0') != std::string::npos || !context.authentication_id ||
        (!context.has_boot_id && context.boot_id)) return false;
    PSID sid = nullptr;
    if (!ConvertStringSidToSidA(context.owner_sid.c_str(), &sid)) return false;
    const bool valid = IsValidSid(sid) != FALSE;
    LocalFree(sid);
    return valid;
}
bool read_token_context_impl(HANDLE token, DisplayUninstallDesktopContext& context, std::string* error) {
    if (!token || token == INVALID_HANDLE_VALUE)
        return topology_fail(error, "cannot read the uninstall desktop token");
    DWORD bytes = 0, session_id = 0;
    TOKEN_STATISTICS statistics{};
    TOKEN_ELEVATION_TYPE elevation{};
    GetTokenInformation(token, TokenUser, nullptr, 0, &bytes);
    if (!bytes || bytes > 65536) return topology_fail(error, "cannot measure the uninstall desktop owner");
    std::vector<BYTE> storage(bytes);
    if (!GetTokenInformation(token, TokenUser, storage.data(), bytes, &bytes) ||
        !GetTokenInformation(token, TokenSessionId, &session_id, sizeof(session_id), &bytes) ||
        !GetTokenInformation(token, TokenStatistics, &statistics, sizeof(statistics), &bytes) ||
        !GetTokenInformation(token, TokenElevationType, &elevation, sizeof(elevation), &bytes))
        return topology_fail(error, "cannot identify the uninstall desktop login");

    // A UAC full token and its linked filtered token can carry distinct token
    // AuthenticationIds while belonging to the same interactive logon. Store
    // the limited token ID as canonical and retain the paired full-token ID in
    // CUT3. This lets new records compare exactly across elevation state and
    // lets legacy CUT1/CUT2 records match either verified member of the pair.
    uint64_t paired_authentication_id = 0;
    if (elevation == TokenElevationTypeFull || elevation == TokenElevationTypeLimited) {
        TOKEN_LINKED_TOKEN linked{};
        if (!GetTokenInformation(token, TokenLinkedToken, &linked, sizeof(linked), &bytes) || !linked.LinkedToken)
            return topology_fail(error, "cannot resolve the paired UAC token for the uninstall desktop login");
        struct LinkedClose { HANDLE value; ~LinkedClose() { if (value) CloseHandle(value); } } linked_close{linked.LinkedToken};
        TOKEN_ELEVATION_TYPE linked_elevation{};
        TOKEN_STATISTICS linked_statistics{};
        DWORD linked_session = 0;
        DWORD linked_user_bytes = 0;
        GetTokenInformation(linked.LinkedToken, TokenUser, nullptr, 0, &linked_user_bytes);
        if (!linked_user_bytes || linked_user_bytes > 65536)
            return topology_fail(error, "cannot measure the linked filtered-token owner");
        std::vector<BYTE> linked_user(linked_user_bytes);
        if (!GetTokenInformation(linked.LinkedToken, TokenElevationType, &linked_elevation, sizeof(linked_elevation), &bytes) ||
            linked_elevation == elevation ||
            (elevation == TokenElevationTypeFull && linked_elevation != TokenElevationTypeLimited) ||
            (elevation == TokenElevationTypeLimited && linked_elevation != TokenElevationTypeFull) ||
            !GetTokenInformation(linked.LinkedToken, TokenStatistics, &linked_statistics, sizeof(linked_statistics), &bytes) ||
            !GetTokenInformation(linked.LinkedToken, TokenSessionId, &linked_session, sizeof(linked_session), &bytes) ||
            !GetTokenInformation(linked.LinkedToken, TokenUser, linked_user.data(), linked_user_bytes, &linked_user_bytes) ||
            linked_session != session_id ||
            !EqualSid(reinterpret_cast<TOKEN_USER*>(storage.data())->User.Sid,
                reinterpret_cast<TOKEN_USER*>(linked_user.data())->User.Sid))
            return topology_fail(error, "linked filtered token does not match the uninstall user and session");
        if (elevation == TokenElevationTypeFull) {
            paired_authentication_id = (uint64_t(static_cast<uint32_t>(statistics.AuthenticationId.HighPart)) << 32) |
                statistics.AuthenticationId.LowPart;
            statistics = linked_statistics;
        } else {
            paired_authentication_id = (uint64_t(static_cast<uint32_t>(linked_statistics.AuthenticationId.HighPart)) << 32) |
                linked_statistics.AuthenticationId.LowPart;
        }
    } else if (elevation != TokenElevationTypeLimited && elevation != TokenElevationTypeDefault) {
        return topology_fail(error, "uninstall desktop token has an unsupported elevation type");
    }

    LPSTR sid = nullptr;
    if (!ConvertSidToStringSidA(reinterpret_cast<TOKEN_USER*>(storage.data())->User.Sid, &sid))
        return topology_fail(error, "cannot encode the uninstall desktop owner");
    context.owner_sid = sid; LocalFree(sid);
    context.session_id = session_id;
    context.authentication_id = (uint64_t(static_cast<uint32_t>(statistics.AuthenticationId.HighPart)) << 32) |
        statistics.AuthenticationId.LowPart;
    context.paired_authentication_id = paired_authentication_id;
    return context_valid(context) || topology_fail(error, "uninstall desktop login identity is invalid");
}
bool normalized_identity(const std::wstring& text, size_t capacity) {
    return !text.empty() && text.size() < capacity && std::all_of(text.begin(), text.end(), [](wchar_t c) {
        return c >= 32 && !(c >= L'A' && c <= L'Z');
    });
}
bool pack_topology(const DisplayUninstallTopology& snapshot, PackedUninstallTopology& packed) {
    const auto& layout = snapshot.layout;
    if (!context_valid(snapshot.desktop) || snapshot.interfaces.size() != layout.paths.size() ||
        snapshot.instances.size() != layout.paths.size() ||
        (layout.paths.empty() ? !layout.modes.empty() : !display_topology::valid(layout))) return false;
    // The serialized form has deterministic zero padding, including the
    // unused tail of DISPLAYCONFIG_MODE_INFO's union.
    std::memset(&packed, 0, sizeof(packed));
    packed.magic = 0x43555431;
    packed.paths = static_cast<UINT>(layout.paths.size()); packed.modes = static_cast<UINT>(layout.modes.size());
    packed.session_id = snapshot.desktop.session_id; packed.authentication_id = snapshot.desktop.authentication_id;
    std::copy(snapshot.desktop.owner_sid.begin(), snapshot.desktop.owner_sid.end(), packed.owner_sid);
    std::set<std::wstring> interfaces, instances;
    std::set<std::pair<uint64_t, UINT>> targets;
    for (size_t i = 0; i < layout.paths.size(); ++i) {
        const auto& p = layout.paths[i]; auto& to = packed.path[i];
        const uint64_t adapter = (uint64_t(static_cast<uint32_t>(p.targetInfo.adapterId.HighPart)) << 32) |
            p.targetInfo.adapterId.LowPart;
        if (!p.targetInfo.targetAvailable || !targets.emplace(adapter, p.targetInfo.id).second ||
            !normalized_identity(snapshot.interfaces[i], 128) || !normalized_identity(snapshot.instances[i], 200) ||
            !interfaces.insert(snapshot.interfaces[i]).second || !instances.insert(snapshot.instances[i]).second)
            return false;
        to.sourceInfo.adapterId = p.sourceInfo.adapterId; to.sourceInfo.id = p.sourceInfo.id;
        to.sourceInfo.modeInfoIdx = p.sourceInfo.modeInfoIdx; to.sourceInfo.statusFlags = p.sourceInfo.statusFlags;
        to.targetInfo.adapterId = p.targetInfo.adapterId; to.targetInfo.id = p.targetInfo.id;
        to.targetInfo.modeInfoIdx = p.targetInfo.modeInfoIdx; to.targetInfo.outputTechnology = p.targetInfo.outputTechnology;
        to.targetInfo.rotation = p.targetInfo.rotation; to.targetInfo.scaling = p.targetInfo.scaling;
        to.targetInfo.refreshRate = p.targetInfo.refreshRate; to.targetInfo.scanLineOrdering = p.targetInfo.scanLineOrdering;
        to.targetInfo.targetAvailable = TRUE; to.targetInfo.statusFlags = p.targetInfo.statusFlags; to.flags = p.flags;
        std::copy(snapshot.interfaces[i].begin(), snapshot.interfaces[i].end(), packed.interfaces[i]);
        std::copy(snapshot.instances[i].begin(), snapshot.instances[i].end(), packed.instances[i]);
    }
    // Copy named fields into zeroed storage; reserved union bytes and struct
    // padding must not turn unrelated memory into durable recovery evidence.
    for (size_t i = 0; i < layout.modes.size(); ++i) {
        const auto& m = layout.modes[i]; auto& to = packed.mode[i];
        to.infoType = m.infoType; to.id = m.id; to.adapterId = m.adapterId;
        if (m.infoType == DISPLAYCONFIG_MODE_INFO_TYPE_SOURCE) {
            to.sourceMode.width = m.sourceMode.width; to.sourceMode.height = m.sourceMode.height;
            to.sourceMode.pixelFormat = m.sourceMode.pixelFormat; to.sourceMode.position = m.sourceMode.position;
        } else if (m.infoType == DISPLAYCONFIG_MODE_INFO_TYPE_TARGET) {
            const auto& s = m.targetMode.targetVideoSignalInfo; auto& t = to.targetMode.targetVideoSignalInfo;
            t.pixelRate = s.pixelRate; t.hSyncFreq = s.hSyncFreq; t.vSyncFreq = s.vSyncFreq;
            t.activeSize = s.activeSize; t.totalSize = s.totalSize;
            t.videoStandard = s.videoStandard; t.scanLineOrdering = s.scanLineOrdering;
        } else return false;
    }
    return true;
}
} // namespace
namespace display_uninstall_topology_detail {
bool read_token_context(HANDLE token, DisplayUninstallDesktopContext& context, std::string* error) {
    return read_token_context_impl(token, context, error);
}
bool read_process_token_context(DisplayUninstallDesktopContext& context, std::string* error) {
    HANDLE token = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token))
        return topology_fail(error, "cannot read the uninstall desktop token");
    struct Close { HANDLE value; ~Close() { CloseHandle(value); } } close{token};
    return read_token_context_impl(token, context, error);
}
} // namespace display_uninstall_topology_detail
bool read_display_uninstall_context(DisplayUninstallDesktopContext& context, std::string* error) {
    context = {};
    if (error) error->clear();
    const auto boot_counter = [](DWORD& value) {
        DWORD bytes = sizeof(value);
        // Microsoft documents this counter as incrementing at each successful
        // boot (oem-hvci-enablement). Do not substitute uptime/wall-clock guesses
        // or a boot-configuration entry GUID when this evidence is unavailable.
        return RegGetValueW(HKEY_LOCAL_MACHINE,
            L"SYSTEM\\CurrentControlSet\\Control\\Session Manager\\Memory Management\\PrefetchParameters",
            L"BootId", RRF_RT_REG_DWORD | RRF_SUBKEY_WOW6464KEY | RRF_ZEROONFAILURE,
            nullptr, &value, &bytes) == ERROR_SUCCESS && bytes == sizeof(value);
    };
    DWORD before = 0, after = 0;
    DisplayUninstallDesktopContext candidate;
    if (!boot_counter(before) || !display_uninstall_topology_detail::read_process_token_context(candidate, error) ||
        !boot_counter(after) || before != after)
        return topology_fail(error, "cannot read a stable Windows boot counter and uninstall login identity");
    candidate.boot_id = before; candidate.has_boot_id = true;
    context = std::move(candidate);
    return true;
}
bool display_uninstall_desktop_ready(const DisplayUninstallDesktopContext& context, std::string* error) {
    DWORD session = 0;
    if (!context_valid(context) || !context.has_boot_id || !context.session_id ||
        !ProcessIdToSessionId(GetCurrentProcessId(), &session) || session != context.session_id)
        return topology_fail(error, "compensation requires the original interactive process session");
    LPWSTR storage = nullptr; DWORD bytes = 0;
    if (!WTSQuerySessionInformationW(WTS_CURRENT_SERVER_HANDLE, session, WTSSessionInfoEx, &storage, &bytes))
        return topology_fail(error, "cannot inspect the compensation session lock and connection state");
    const auto* info = reinterpret_cast<WTSINFOEXW*>(storage);
    const bool ready = info && bytes >= sizeof(*info) && info->Level == 1 &&
        info->Data.WTSInfoExLevel1.SessionId == session &&
        info->Data.WTSInfoExLevel1.SessionState == WTSActive &&
        info->Data.WTSInfoExLevel1.SessionFlags == WTS_SESSIONSTATE_UNLOCK;
    if (storage) WTSFreeMemory(storage);
    if (!ready) return topology_fail(error, "compensation session is locked, disconnected or not verifiably active");
    const auto named = [](HANDLE object, const wchar_t* expected) {
        wchar_t name[256]{}; DWORD needed = 0;
        return object && GetUserObjectInformationW(object, UOI_NAME, name, sizeof(name), &needed) &&
            needed >= sizeof(wchar_t) && needed <= sizeof(name) && needed % sizeof(wchar_t) == 0 &&
            needed == (std::wcslen(expected) + 1) * sizeof(wchar_t) &&
            name[needed / sizeof(wchar_t) - 1] == 0 && _wcsicmp(name, expected) == 0;
    };
    if (!named(GetProcessWindowStation(), L"WinSta0") || !named(GetThreadDesktop(GetCurrentThreadId()), L"Default"))
        return topology_fail(error, "compensation process is not attached to the original interactive desktop");
    HDESK input = OpenInputDesktop(0, FALSE, DESKTOP_READOBJECTS);
    const bool input_ready = named(input, L"Default");
    if (input) CloseDesktop(input);
    return input_ready || topology_fail(error, "compensation input desktop is secure or unavailable");
}
bool encode_display_uninstall_topology(const DisplayUninstallTopology& snapshot,
    std::vector<uint8_t>& bytes, std::string* error) {
    bytes.clear();
    auto packed = std::make_unique<PackedUninstallTopologyV3>();
    if (!pack_topology(snapshot, packed->original)) return topology_fail(error, "uninstall desktop snapshot is incomplete or invalid");
    const bool boot_bound = snapshot.desktop.has_boot_id;
    const bool paired = snapshot.desktop.paired_authentication_id != 0;
    if (paired) {
        packed->original.magic = 0x43555433; // CUT3: boot evidence plus both verified linked-token IDs.
        packed->flags = boot_bound ? 1u : 0u;
        packed->boot_id = boot_bound ? snapshot.desktop.boot_id : 0;
        packed->paired_authentication_id = snapshot.desktop.paired_authentication_id;
        const auto* begin = reinterpret_cast<const uint8_t*>(packed.get());
        bytes.assign(begin, begin + sizeof(*packed));
    } else if (boot_bound) {
        packed->original.magic = 0x43555432; // CUT2: exact login plus successful-boot counter.
        packed->boot_id = snapshot.desktop.boot_id;
        const auto* begin = reinterpret_cast<const uint8_t*>(packed.get());
        bytes.assign(begin, begin + sizeof(PackedUninstallTopologyV2));
    } else {
        const auto* begin = reinterpret_cast<const uint8_t*>(&packed->original);
        bytes.assign(begin, begin + sizeof(packed->original));
    }
    if (error) error->clear();
    return true;
}
bool decode_display_uninstall_topology(const std::vector<uint8_t>& bytes,
    DisplayUninstallTopology& snapshot, std::string* error) {
    snapshot = {};
    const bool paired = bytes.size() == sizeof(PackedUninstallTopologyV3);
    const bool boot_bound = paired || bytes.size() == sizeof(PackedUninstallTopologyV2);
    if (!paired && !boot_bound && bytes.size() != sizeof(PackedUninstallTopology))
        return topology_fail(error, "invalid uninstall desktop snapshot size");
    auto storage = std::make_unique<PackedUninstallTopologyV3>();
    auto* packed = &storage->original;
    std::memcpy(storage.get(), bytes.data(), bytes.size());
    const UINT expected_magic = paired ? 0x43555433u : boot_bound ? 0x43555432u : 0x43555431u;
    const bool invalid_extension = paired
        ? (storage->flags & ~1u) || !storage->paired_authentication_id ||
            (!(storage->flags & 1u) && storage->boot_id)
        : boot_bound && storage->flags;
    if (packed->magic != expected_magic || invalid_extension ||
        packed->paths > 64 || packed->modes > 256 ||
        !std::memchr(packed->owner_sid, 0, sizeof(packed->owner_sid)))
        return topology_fail(error, "invalid uninstall desktop snapshot header");
    DisplayUninstallTopology candidate;
    candidate.desktop = {packed->owner_sid, packed->session_id, packed->authentication_id};
    candidate.desktop.boot_id = boot_bound ? storage->boot_id : 0;
    candidate.desktop.has_boot_id = paired ? (storage->flags & 1u) != 0 : boot_bound;
    candidate.desktop.paired_authentication_id = paired ? storage->paired_authentication_id : 0;
    candidate.layout.paths.assign(packed->path, packed->path + packed->paths);
    candidate.layout.modes.assign(packed->mode, packed->mode + packed->modes);
    for (UINT i = 0; i < packed->paths; ++i) {
        const auto end_interface = std::find(std::begin(packed->interfaces[i]), std::end(packed->interfaces[i]), L'\0');
        const auto end_instance = std::find(std::begin(packed->instances[i]), std::end(packed->instances[i]), L'\0');
        if (end_interface == std::end(packed->interfaces[i]) || end_instance == std::end(packed->instances[i]))
            return topology_fail(error, "unterminated uninstall output identity");
        candidate.interfaces.emplace_back(packed->interfaces[i], end_interface);
        candidate.instances.emplace_back(packed->instances[i], end_instance);
    }
    std::vector<uint8_t> canonical;
    if (!encode_display_uninstall_topology(candidate, canonical, error) || canonical != bytes)
        return topology_fail(error, "uninstall desktop snapshot is noncanonical or incomplete");
    snapshot = std::move(candidate);
    if (error) error->clear();
    return true;
}
bool same_display_uninstall_topology(const std::vector<uint8_t>& first, const std::vector<uint8_t>& second) {
    DisplayUninstallTopology decoded;
    // Conservative: a reordered CCD enumeration also requires recapture.
    return first == second && decode_display_uninstall_topology(first, decoded, nullptr);
}
namespace {
bool same_desktop_luid(LUID a, LUID b) {
    return a.LowPart == b.LowPart && a.HighPart == b.HighPart;
}
bool same_desktop_rate(DISPLAYCONFIG_RATIONAL a, DISPLAYCONFIG_RATIONAL b) {
    if (!a.Denominator || !b.Denominator) return a.Numerator == b.Numerator && a.Denominator == b.Denominator;
    return uint64_t(a.Numerator) * b.Denominator == uint64_t(b.Numerator) * a.Denominator;
}
bool same_desktop_output(const DisplayUninstallTopology& original, size_t i,
    const DisplayUninstallTopology& current, size_t j) {
    const auto& a = original.layout.paths[i]; const auto& b = current.layout.paths[j];
    if (original.interfaces[i] != current.interfaces[j] || original.instances[i] != current.instances[j] ||
        !same_desktop_luid(a.sourceInfo.adapterId, b.sourceInfo.adapterId) || a.sourceInfo.id != b.sourceInfo.id ||
        !same_desktop_luid(a.targetInfo.adapterId, b.targetInfo.adapterId) || a.targetInfo.id != b.targetInfo.id ||
        a.flags != b.flags || a.targetInfo.rotation != b.targetInfo.rotation ||
        a.targetInfo.scaling != b.targetInfo.scaling || a.targetInfo.outputTechnology != b.targetInfo.outputTechnology ||
        a.targetInfo.scanLineOrdering != b.targetInfo.scanLineOrdering ||
        !same_desktop_rate(a.targetInfo.refreshRate, b.targetInfo.refreshRate)) return false;
    const auto& x = original.layout.modes[a.sourceInfo.modeInfoIdx].sourceMode;
    const auto& y = current.layout.modes[b.sourceInfo.modeInfoIdx].sourceMode;
    if (x.width != y.width || x.height != y.height || x.pixelFormat != y.pixelFormat ||
        x.position.x != y.position.x || x.position.y != y.position.y) return false;
    const auto& s = original.layout.modes[a.targetInfo.modeInfoIdx].targetMode.targetVideoSignalInfo;
    const auto& t = current.layout.modes[b.targetInfo.modeInfoIdx].targetMode.targetVideoSignalInfo;
    return s.pixelRate == t.pixelRate && same_desktop_rate(s.hSyncFreq, t.hSyncFreq) &&
        same_desktop_rate(s.vSyncFreq, t.vSyncFreq) && s.activeSize.cx == t.activeSize.cx &&
        s.activeSize.cy == t.activeSize.cy && s.totalSize.cx == t.totalSize.cx && s.totalSize.cy == t.totalSize.cy &&
        s.scanLineOrdering == t.scanLineOrdering && s.videoStandard == t.videoStandard;
}
} // namespace
const char* display_uninstall_desktop_check_name(DisplayUninstallDesktopCheck classification) {
    using Check = DisplayUninstallDesktopCheck;
    switch (classification) {
    case Check::EvidenceMissing: return "evidence-missing";
    case Check::ContextChanged: return "context-changed";
    case Check::LayoutChanged: return "layout-changed";
    case Check::MatchesOriginal: return "matches-original";
    case Check::OriginalVirtualOutputsMissing: return "original-virtual-outputs-missing";
    }
    return "unknown";
}
DisplayUninstallDesktopAssessment assess_display_uninstall_desktop(
    const std::vector<uint8_t>& original, const std::vector<uint8_t>& current,
    const std::vector<std::wstring>& original_virtual_instances) {
    using Check = DisplayUninstallDesktopCheck;
    const auto result = [](Check classification, const char* detail) {
        return DisplayUninstallDesktopAssessment{classification, {}, detail};
    };
    DisplayUninstallTopology before, now;
    if (!decode_display_uninstall_topology(original, before, nullptr) ||
        !decode_display_uninstall_topology(current, now, nullptr) ||
        original_virtual_instances.size() > kMaxVirtualDisplayMonitors ||
        !std::is_sorted(original_virtual_instances.begin(), original_virtual_instances.end()) ||
        std::adjacent_find(original_virtual_instances.begin(), original_virtual_instances.end()) != original_virtual_instances.end() ||
        !std::all_of(original_virtual_instances.begin(), original_virtual_instances.end(),
            [](const auto& id) { return normalized_identity(id, 200); }))
        return result(Check::EvidenceMissing, "original or current desktop evidence is incomplete");
    if (before.desktop.has_boot_id != now.desktop.has_boot_id)
        return result(Check::EvidenceMissing, "original or current desktop lacks matching boot evidence; do not infer it from the other snapshot");
    if (before.desktop != now.desktop)
        return result(Check::ContextChanged, "desktop owner, session, login or boot evidence differs from the uninstall baseline");
    std::vector<bool> matched(before.instances.size());
    size_t next_priority = 0;
    for (size_t j = 0; j < now.instances.size(); ++j) {
        const auto found = std::find(before.instances.begin(), before.instances.end(), now.instances[j]);
        if (found == before.instances.end())
            return result(Check::LayoutChanged, "an output not in the original desktop is active; preserve its layout");
        const size_t i = static_cast<size_t>(found - before.instances.begin());
        if (i < next_priority)
            return result(Check::LayoutChanged, "surviving output path priorities changed; preserve the current desktop");
        next_priority = i + 1;
        if (!same_desktop_output(before, i, now, j))
            return result(Check::LayoutChanged, "an original output's identity, source or mode changed; preserve its layout");
        matched[i] = true;
    }
    DisplayUninstallDesktopAssessment assessment;
    for (size_t i = 0; i < matched.size(); ++i) {
        if (matched[i]) continue;
        if (!std::binary_search(original_virtual_instances.begin(), original_virtual_instances.end(), before.instances[i]))
            return result(Check::LayoutChanged, "an original output outside this uninstall is absent; preserve the current desktop");
        assessment.missing_original_virtual_outputs.push_back(before.instances[i]);
    }
    std::sort(assessment.missing_original_virtual_outputs.begin(), assessment.missing_original_virtual_outputs.end());
    assessment.classification = assessment.missing_original_virtual_outputs.empty()
        ? Check::MatchesOriginal : Check::OriginalVirtualOutputsMissing;
    assessment.detail = assessment.missing_original_virtual_outputs.empty()
        ? "observed desktop matches the original login, output identities and modes; compensation is not authorized"
        : "only original virtual outputs are absent; exact restoration and independent effect checks are still required";
    return assessment;
}
bool capture_display_uninstall_topology(std::vector<uint8_t>& bytes, std::string* error,
    const std::function<bool(display_topology::Snapshot&, std::string*)>& query,
    const std::function<bool(const DISPLAYCONFIG_PATH_INFO&, std::wstring&, std::wstring&, std::string*)>& identity,
    const std::function<bool(DisplayUninstallDesktopContext&, std::string*)>& context) {
    bytes.clear();
    DisplayUninstallTopology candidate;
    const auto owner = context ? context : read_display_uninstall_context;
    if (!owner(candidate.desktop, error)) return false;
    if (!candidate.desktop.has_boot_id)
        return topology_fail(error, "new uninstall snapshots require the current Windows boot counter");
    if (!(query ? query(candidate.layout, error) : display_topology::query(candidate.layout, QDC_ONLY_ACTIVE_PATHS, error))) return false;
    if (candidate.layout.paths.size() > 64 || candidate.layout.modes.size() > 256)
        return topology_fail(error, "uninstall desktop exceeds snapshot bounds");
    for (const auto& path : candidate.layout.paths) {
        std::wstring interface_path, instance;
        if (!(identity ? identity(path, interface_path, instance, error)
                       : read_display_target_identity(path, interface_path, instance, error))) return false;
        candidate.interfaces.push_back(std::move(interface_path)); candidate.instances.push_back(std::move(instance));
    }
    DisplayUninstallDesktopContext after;
    if (!owner(after, error) || after != candidate.desktop)
        return topology_fail(error, "uninstall desktop login changed while capturing layout");
    return encode_display_uninstall_topology(candidate, bytes, error);
}
} // namespace chast
