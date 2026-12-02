#include "display_topology.h"
#include "chast/display_privacy.h"
#include "win/display_change_lease.h"
#include "win/display_growth.h"
#include "win/display_privacy_recovery_semantics.h"
#include "win/display_topology_store.h"
#include "win/display_recovery_identity.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <filesystem>
#include <limits>
#include <utility>

namespace chast::display_topology {
namespace {
bool same_luid(LUID a, LUID b) { return a.LowPart == b.LowPart && a.HighPart == b.HighPart; }
}

bool query(Snapshot& snapshot, UINT flags, std::string* error) {
    for (int attempt = 0; attempt < 5; ++attempt) {
        UINT paths = 0, modes = 0;
        LONG code = GetDisplayConfigBufferSizes(flags, &paths, &modes);
        if (code == ERROR_SUCCESS && paths <= 4096 && modes <= 8192) {
            snapshot.paths.resize(paths);
            snapshot.modes.resize(modes);
            code = QueryDisplayConfig(flags, &paths, snapshot.paths.data(), &modes,
                                      snapshot.modes.data(), nullptr);
            if (code == ERROR_INSUFFICIENT_BUFFER) continue;
            if (code == ERROR_SUCCESS) {
                snapshot.paths.resize(paths);
                snapshot.modes.resize(modes);
                return true;
            }
        }
        if (error) *error = "cannot read display topology (" + std::to_string(code) + ")";
        return false;
    }
    if (error) *error = "display topology is changing; retry when it is stable";
    return false;
}

bool valid(const Snapshot& snapshot) {
    if (snapshot.paths.empty() || snapshot.paths.size() > 64 || snapshot.modes.size() > 256)
        return false;
    for (const auto& path : snapshot.paths) {
        const UINT source = path.sourceInfo.modeInfoIdx;
        const UINT target = path.targetInfo.modeInfoIdx;
        if (!(path.flags & DISPLAYCONFIG_PATH_ACTIVE) || source >= snapshot.modes.size() ||
            target >= snapshot.modes.size()) return false;
        const auto& s = snapshot.modes[source];
        const auto& t = snapshot.modes[target];
        if (s.infoType != DISPLAYCONFIG_MODE_INFO_TYPE_SOURCE ||
            t.infoType != DISPLAYCONFIG_MODE_INFO_TYPE_TARGET ||
            s.id != path.sourceInfo.id || t.id != path.targetInfo.id ||
            !same_luid(s.adapterId, path.sourceInfo.adapterId) ||
            !same_luid(t.adapterId, path.targetInfo.adapterId) ||
            !s.sourceMode.width || !s.sourceMode.height) return false;
    }
    return true;
}

bool isolate(const Snapshot& before, size_t index, const VirtualDisplayMode& mode,
             Snapshot& after, std::string* error) {
    if (!valid(before) || index >= before.paths.size() || mode.width < 640 ||
        mode.width > 7680 || mode.height < 480 || mode.height > 4320 ||
        !mode.refresh_hz || mode.refresh_hz > 1000) {
        if (error) *error = "invalid virtual display topology or mode";
        return false;
    }
    auto path = before.paths[index];
    auto source = before.modes[path.sourceInfo.modeInfoIdx];
    source.sourceMode.position = {0, 0};
    source.sourceMode.width = mode.width;
    source.sourceMode.height = mode.height;
    path.sourceInfo.modeInfoIdx = 0;
    // Windows chooses the target signal timing for the requested source mode.
    path.targetInfo.modeInfoIdx = DISPLAYCONFIG_PATH_MODE_IDX_INVALID;
    path.targetInfo.refreshRate = {mode.refresh_hz, 1};
    path.flags = DISPLAYCONFIG_PATH_ACTIVE;
    after.paths = {path};
    after.modes = {source};
    return true;
}
}  // namespace chast::display_topology

namespace chast {
namespace {
using display_topology::Snapshot;

struct Handle {
    HANDLE value = nullptr;
    ~Handle() { reset(); }
    void reset(HANDLE next = nullptr) {
        if (value && value != INVALID_HANDLE_VALUE) CloseHandle(value);
        value = next;
    }
    Handle() = default;
    Handle(const Handle&) = delete;
    Handle& operator=(const Handle&) = delete;
};

bool fail(std::string* error, const std::string& text) {
    if (error) *error = text;
    return false;
}

LONG apply(Snapshot snapshot, bool allow_changes) {
    return SetDisplayConfig(static_cast<UINT>(snapshot.paths.size()), snapshot.paths.data(),
                            static_cast<UINT>(snapshot.modes.size()), snapshot.modes.data(),
                            SDC_APPLY | SDC_USE_SUPPLIED_DISPLAY_CONFIG |
                                (allow_changes ? SDC_ALLOW_CHANGES : 0));
}

bool same_target(const DISPLAYCONFIG_PATH_INFO& a, const DISPLAYCONFIG_PATH_INFO& b) {
    return a.targetInfo.id == b.targetInfo.id &&
           a.targetInfo.adapterId.LowPart == b.targetInfo.adapterId.LowPart &&
           a.targetInfo.adapterId.HighPart == b.targetInfo.adapterId.HighPart;
}

std::wstring monitor_path(const DISPLAYCONFIG_PATH_INFO& path) {
    DISPLAYCONFIG_TARGET_DEVICE_NAME name{};
    name.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_TARGET_NAME;
    name.header.size = sizeof(name);
    name.header.adapterId = path.targetInfo.adapterId;
    name.header.id = path.targetInfo.id;
    return DisplayConfigGetDeviceInfo(&name.header) == ERROR_SUCCESS
               ? name.monitorDevicePath : L"";
}

struct KnownTopology { Snapshot layout; std::vector<std::wstring> monitors; };
struct PackedTopology {
    UINT paths = 0, modes = 0;
    DISPLAYCONFIG_PATH_INFO path[64]{};
    DISPLAYCONFIG_MODE_INFO mode[256]{};
    wchar_t monitor[64][128]{};
};
struct RecoveryVersion {
    PackedTopology expected, pending;
    UINT has_pending = 0;
    LONG output_delta = 0; // Signed only in CVD6; CVD5 stores an addition limit.
    UINT changed = 0, allow_changes = 0;
};
struct RecoveryData {
    uint32_t magic = 0x43564436; // CVD6 adds bounded removals; CVD5 remains readable.
    UINT attachment = 0; // Persistent attachment transaction; permits a headless baseline.
    PackedTopology original;
    RecoveryVersion versions[2];
    volatile LONG selected = 0;
    // Terminal evidence is published only after a verified result. Process
    // disappearance or an arbitrary exit code alone must never count success.
    volatile LONG outcome = 0; // 0 unset, 1 restored, 2 skipped, 3 unchanged, 4 retained.
    volatile LONG retained = 0; // Published only after verifying the complete attachment.
};
// The guardian reads only after the parent dies or explicitly hands off.
// Publish into the other slot, then atomically switch: a death during copying
// leaves the preceding complete intent, always published BEFORE an OS write.
bool publish(RecoveryData& data, const RecoveryVersion& version,
             HANDLE store = INVALID_HANDLE_VALUE, std::string* error = nullptr) {
    const LONG next = 1 - InterlockedCompareExchange(&data.selected, 0, 0);
    data.versions[next] = version;
    InterlockedExchange(&data.selected, next);
    return store == INVALID_HANDLE_VALUE || append_display_topology_record(
        store, DisplayTopologyRecordKind::Recovery, &data, sizeof(data), error);
}
bool persist_growth(DisplayGrowthJournal& growth, HANDLE store, std::string* error) {
    return store == INVALID_HANDLE_VALUE || append_display_topology_record(
        store, DisplayTopologyRecordKind::Growth, &growth, sizeof(growth), error);
}
bool persist_terminal(RecoveryData& data, HANDLE store, int32_t result, std::string* error) {
    if (store == INVALID_HANDLE_VALUE) return true;
    if (!append_display_topology_record(store, DisplayTopologyRecordKind::Recovery,
                                       &data, sizeof(data), error)) return false;
    return append_display_topology_record(store, DisplayTopologyRecordKind::Terminal,
                                           &result, sizeof(result), error);
}
const RecoveryVersion* version(RecoveryData& data) {
    const LONG selected = InterlockedCompareExchange(&data.selected, 0, 0);
    return (data.magic == 0x43564435 || data.magic == 0x43564436) &&
        data.attachment <= 1 && (selected == 0 || selected == 1)
        ? &data.versions[selected] : nullptr;
}
bool valid_request(const Snapshot& snapshot) {
    if (snapshot.paths.empty() || snapshot.paths.size() > 64 || snapshot.modes.size() > 256) return false;
    for (size_t i = 0; i < snapshot.paths.size(); ++i) {
        const auto& path = snapshot.paths[i];
        if (!(path.flags & DISPLAYCONFIG_PATH_ACTIVE) || path.sourceInfo.modeInfoIdx >= snapshot.modes.size()) return false;
        const auto& source = snapshot.modes[path.sourceInfo.modeInfoIdx];
        if (source.infoType != DISPLAYCONFIG_MODE_INFO_TYPE_SOURCE || source.id != path.sourceInfo.id ||
            !display_topology::same_luid(source.adapterId, path.sourceInfo.adapterId) ||
            !source.sourceMode.width || !source.sourceMode.height) return false;
        if (path.targetInfo.modeInfoIdx != DISPLAYCONFIG_PATH_MODE_IDX_INVALID) {
            if (path.targetInfo.modeInfoIdx >= snapshot.modes.size()) return false;
            const auto& target = snapshot.modes[path.targetInfo.modeInfoIdx];
            if (target.infoType != DISPLAYCONFIG_MODE_INFO_TYPE_TARGET || target.id != path.targetInfo.id ||
                !display_topology::same_luid(target.adapterId, path.targetInfo.adapterId)) return false;
        }
        for (size_t j = 0; j < i; ++j) if (same_target(path, snapshot.paths[j])) return false;
    }
    return true;
}
bool identify(const Snapshot& snapshot, KnownTopology& known, std::string* error) {
    if (!valid_request(snapshot)) return fail(error, "invalid display recovery topology");
    known.layout = snapshot; known.monitors.clear();
    for (const auto& path : snapshot.paths) {
        auto identity = monitor_path(path);
        if (identity.empty() || identity.size() >= 128) return fail(error, "cannot identify a display recovery target");
        known.monitors.push_back(std::move(identity));
    }
    return true;
}
bool observe(KnownTopology& state, std::string* error, bool allow_empty = false) {
    Snapshot snapshot;
    if (!display_topology::query(snapshot, QDC_ONLY_ACTIVE_PATHS, error)) return false;
    if (snapshot.paths.empty() && allow_empty) { state = {}; return true; }
    if (!display_topology::valid(snapshot)) return fail(error, "cannot validate the active display topology");
    return identify(snapshot, state, error);
}
void pack(const KnownTopology& known, PackedTopology& out) {
    out = {};
    out.paths = static_cast<UINT>(known.layout.paths.size()); out.modes = static_cast<UINT>(known.layout.modes.size());
    std::copy(known.layout.paths.begin(), known.layout.paths.end(), out.path);
    std::copy(known.layout.modes.begin(), known.layout.modes.end(), out.mode);
    for (size_t i = 0; i < known.monitors.size(); ++i)
        std::copy(known.monitors[i].begin(), known.monitors[i].end(), out.monitor[i]);
}
bool unpack(const PackedTopology& packed, KnownTopology& out) {
    if (packed.paths > 64 || packed.modes > 256) return false;
    out.layout.paths.assign(packed.path, packed.path + packed.paths);
    out.layout.modes.assign(packed.mode, packed.mode + packed.modes);
    out.monitors.clear();
    if (!packed.paths && !packed.modes) return true;
    if (!valid_request(out.layout)) return false;
    for (UINT i = 0; i < packed.paths; ++i) {
        const auto end = std::find(std::begin(packed.monitor[i]), std::end(packed.monitor[i]), L'\0');
        if (end == std::begin(packed.monitor[i]) || end == std::end(packed.monitor[i])) return false;
        out.monitors.emplace_back(packed.monitor[i], end);
    }
    return true;
}
bool same_rate(DISPLAYCONFIG_RATIONAL a, DISPLAYCONFIG_RATIONAL b) {
    if (!a.Denominator || !b.Denominator) return a.Numerator == b.Numerator && a.Denominator == b.Denominator;
    return uint64_t(a.Numerator) * b.Denominator == uint64_t(b.Numerator) * a.Denominator;
}
bool same_path(const KnownTopology& wanted, size_t i, const KnownTopology& actual, size_t j) {
    const auto& a = wanted.layout.paths[i]; const auto& b = actual.layout.paths[j];
    if (!same_target(a, b) || _wcsicmp(wanted.monitors[i].c_str(), actual.monitors[j].c_str()) != 0 ||
        a.sourceInfo.id != b.sourceInfo.id || !display_topology::same_luid(a.sourceInfo.adapterId, b.sourceInfo.adapterId)) return false;
    const auto& x = wanted.layout.modes[a.sourceInfo.modeInfoIdx].sourceMode;
    const auto& y = actual.layout.modes[b.sourceInfo.modeInfoIdx].sourceMode;
    const bool choose_timing = a.targetInfo.modeInfoIdx == DISPLAYCONFIG_PATH_MODE_IDX_INVALID;
    const bool choose_rate = choose_timing && !a.targetInfo.refreshRate.Numerator && !a.targetInfo.refreshRate.Denominator;
    if (x.width != y.width || x.height != y.height || x.position.x != y.position.x || x.position.y != y.position.y ||
        x.pixelFormat != y.pixelFormat || a.targetInfo.rotation != b.targetInfo.rotation ||
        (a.targetInfo.scaling != b.targetInfo.scaling && !(choose_timing && a.targetInfo.scaling == DISPLAYCONFIG_SCALING_PREFERRED)) ||
        a.targetInfo.outputTechnology != b.targetInfo.outputTechnology ||
        (!choose_rate && !same_rate(a.targetInfo.refreshRate, b.targetInfo.refreshRate)) ||
        (a.targetInfo.scanLineOrdering != b.targetInfo.scanLineOrdering &&
         !(choose_timing && a.targetInfo.scanLineOrdering == DISPLAYCONFIG_SCANLINE_ORDERING_UNSPECIFIED))) return false;
    if (choose_timing) return true; // Only explicit pre-write timing requests may leave timing unspecified.
    if (b.targetInfo.modeInfoIdx == DISPLAYCONFIG_PATH_MODE_IDX_INVALID) return false;
    const auto& s = wanted.layout.modes[a.targetInfo.modeInfoIdx].targetMode.targetVideoSignalInfo;
    const auto& t = actual.layout.modes[b.targetInfo.modeInfoIdx].targetMode.targetVideoSignalInfo;
    return s.pixelRate == t.pixelRate && same_rate(s.hSyncFreq, t.hSyncFreq) && same_rate(s.vSyncFreq, t.vSyncFreq) &&
        s.activeSize.cx == t.activeSize.cx && s.activeSize.cy == t.activeSize.cy &&
        s.totalSize.cx == t.totalSize.cx && s.totalSize.cy == t.totalSize.cy &&
        s.scanLineOrdering == t.scanLineOrdering && s.videoStandard == t.videoStandard;
}
int32_t change_delta(LONG encoded) { return encoded; }
bool valid_change_delta(LONG encoded) {
    const auto delta = change_delta(encoded);
    return delta >= -int32_t(kMaxVirtualDisplayMonitors) && delta <= int32_t(kMaxVirtualDisplayMonitors);
}
bool valid_recorded_output_delta(const RecoveryData& data, LONG encoded) {
    if (data.magic == 0x43564435) return encoded >= 0 && encoded <= LONG(kMaxVirtualDisplayMonitors);
    return data.magic == 0x43564436 && valid_change_delta(encoded);
}
bool matches(const KnownTopology& wanted, const KnownTopology& actual, int32_t delta = 0) {
    if (delta >= 0) {
        if (actual.layout.paths.size() < wanted.layout.paths.size() ||
            actual.layout.paths.size() > wanted.layout.paths.size() + static_cast<size_t>(delta)) return false;
        std::vector<bool> used(actual.layout.paths.size());
        for (size_t i = 0; i < wanted.layout.paths.size(); ++i) {
            size_t j = 0;
            while (j < used.size() && (used[j] || !same_path(wanted, i, actual, j))) ++j;
            if (j == used.size()) return false;
            used[j] = true;
        }
        for (size_t j = 0; j < used.size(); ++j)
            if (!used[j] && !is_usbmmidd_monitor(actual.monitors[j])) return false;
        return true;
    }
    const auto removals = static_cast<size_t>(-delta);
    if (actual.layout.paths.size() > wanted.layout.paths.size() ||
        actual.layout.paths.size() + removals < wanted.layout.paths.size()) return false;
    std::vector<bool> used(wanted.layout.paths.size());
    for (size_t j = 0; j < actual.layout.paths.size(); ++j) {
        size_t i = 0;
        while (i < used.size() && (used[i] || !same_path(wanted, i, actual, j))) ++i;
        if (i == used.size()) return false;
        used[i] = true;
    }
    size_t missing = 0;
    for (size_t i = 0; i < used.size(); ++i) {
        if (used[i]) continue;
        if (!is_usbmmidd_monitor(wanted.monitors[i]) || ++missing > removals) return false;
    }
    return true;
}
bool owned(RecoveryData& data, const KnownTopology& current) {
    const auto* v = version(data);
    KnownTopology expected, pending;
    if (!v || v->has_pending > 1 || v->changed > 1 || v->allow_changes > 1 ||
        !valid_recorded_output_delta(data, v->output_delta) ||
        !unpack(v->expected, expected)) return false;
    const auto delta = change_delta(v->output_delta);
    return matches(expected, current, delta) ||
        (v->has_pending && unpack(v->pending, pending) && matches(pending, current, delta));
}
bool initialize(RecoveryData& data, const Snapshot& saved, std::string* error, bool attachment = false) {
    KnownTopology known;
    if (!(attachment && saved.paths.empty() && saved.modes.empty()) &&
        (!display_topology::valid(saved) || !identify(saved, known, error))) return false;
    data.magic = 0x43564436; data.attachment = attachment;
    data.selected = 0; data.outcome = 0; data.retained = 0;
    pack(known, data.original); pack(known, data.versions[0].expected);
    data.versions[0].has_pending = data.versions[0].output_delta = data.versions[0].changed = data.versions[0].allow_changes = 0;
    return true;
}
using TopologyRestore = DisplayTopologyRestore;
TopologyRestore restore_owned(RecoveryData& data, std::string* error, DisplayGrowthJournal* growth = nullptr,
                              HANDLE store = INVALID_HANDLE_VALUE) {
    if (!display_installer_idle(error)) return TopologyRestore::Failed;
    if (store != INVALID_HANDLE_VALUE) {
        std::vector<DisplayTopologyRecord> records;
        bool partial = false;
        if (!load_display_topology_records(store, records, &partial, error) ||
            !validate_display_recovery_context(records, DisplayRecoveryKind::Topology, error)) return TopologyRestore::Failed;
    }
    if (growth && (!display_growth_ready(*growth, error) || !persist_growth(*growth, store, error)))
        return TopologyRestore::Failed;
    KnownTopology original, current;
    const auto* v = version(data);
    KnownTopology expected, pending;
    if (!v || v->has_pending > 1 || v->changed > 1 || v->allow_changes > 1 ||
        !valid_recorded_output_delta(data, v->output_delta) ||
        !unpack(data.original, original) || (!data.attachment && original.layout.paths.empty()) ||
        !unpack(v->expected, expected) ||
        (v->has_pending && !unpack(v->pending, pending))) {
        fail(error, "invalid display recovery journal"); return TopologyRestore::Failed;
    }
    const LONG retained = InterlockedCompareExchange(&data.retained, 0, 0);
    if (retained) {
        if (retained == 1 && data.attachment) return TopologyRestore::Unchanged;
        fail(error, "invalid display attachment disposition"); return TopologyRestore::Failed;
    }
    if (!observe(current, error, true)) return TopologyRestore::Failed;
    // Persistent headless preparation must never undo its only usable desktop.
    // There is no original active output to restore; report preservation, not success.
    if (original.layout.paths.empty()) {
        if (current.layout.paths.empty()) return TopologyRestore::Unchanged;
        fail(error, "the original desktop was headless; preserved the available display");
        return TopologyRestore::Skipped;
    }
    if (matches(original, current)) return v->changed ? TopologyRestore::Restored : TopologyRestore::Unchanged;
    Snapshot all;
    if (!display_topology::query(all, QDC_ALL_PATHS, error)) return TopologyRestore::Failed;
    const auto surviving_match = [&](const KnownTopology& recorded) {
        KnownTopology surviving = recorded;
        surviving.layout.paths.clear(); surviving.monitors.clear();
        for (size_t i = 0; i < recorded.layout.paths.size(); ++i) {
            if (std::none_of(all.paths.begin(), all.paths.end(), [&](const auto& p) {
                return p.targetInfo.targetAvailable && same_target(recorded.layout.paths[i], p);
            })) continue;
            surviving.layout.paths.push_back(recorded.layout.paths[i]); surviving.monitors.push_back(recorded.monitors[i]);
        }
        return matches(surviving, current, std::max<int32_t>(0, change_delta(v->output_delta)));
    };
    if (!owned(data, current) && !surviving_match(expected) && !(v->has_pending && surviving_match(pending))) {
        fail(error, "display layout changed externally; preserved the current layout"); return TopologyRestore::Skipped;
    }
    KnownTopology wanted = original;
    wanted.layout.paths.clear(); wanted.monitors.clear();
    for (size_t i = 0; i < original.layout.paths.size(); ++i) {
        const auto& path = original.layout.paths[i];
        const auto found = std::find_if(all.paths.begin(), all.paths.end(), [&](const auto& p) { return p.targetInfo.targetAvailable && same_target(path, p); });
        if (found == all.paths.end()) continue;
        const auto identity = monitor_path(*found);
        if (identity.empty()) { fail(error, "cannot identify an original display"); return TopologyRestore::Failed; }
        if (_wcsicmp(identity.c_str(), original.monitors[i].c_str()) != 0) {
            fail(error, "an original display was replaced; preserved the current layout"); return TopologyRestore::Skipped;
        }
        wanted.layout.paths.push_back(path); wanted.monitors.push_back(original.monitors[i]);
    }
    if (wanted.layout.paths.empty()) { fail(error, "no original display is currently available"); return TopologyRestore::Failed; }
    bool primary = false;
    for (const auto& path : wanted.layout.paths) {
        const auto& mode = wanted.layout.modes[path.sourceInfo.modeInfoIdx].sourceMode;
        primary = primary || (mode.position.x == 0 && mode.position.y == 0);
    }
    if (!primary) {
        const auto origin = wanted.layout.modes[wanted.layout.paths[0].sourceInfo.modeInfoIdx].sourceMode.position;
        std::vector<bool> moved(wanted.layout.modes.size());
        for (const auto& path : wanted.layout.paths) {
            const auto index = path.sourceInfo.modeInfoIdx;
            if (moved[index]) continue;
            moved[index] = true;
            auto& mode = wanted.layout.modes[index];
            const int64_t x = int64_t(mode.sourceMode.position.x) - origin.x, y = int64_t(mode.sourceMode.position.y) - origin.y;
            if (x < LONG_MIN || x > LONG_MAX || y < LONG_MIN || y > LONG_MAX) {
                fail(error, "display recovery coordinates overflow"); return TopologyRestore::Failed;
            }
            mode.sourceMode.position = {static_cast<LONG>(x), static_cast<LONG>(y)};
        }
    }
    if (matches(wanted, current)) return TopologyRestore::Restored;
    // Recheck after enumeration, before the write. A later external edit is
    // detected again before every retry; Windows offers no atomic compare/set.
    KnownTopology fresh;
    if (!observe(fresh, error, true)) return TopologyRestore::Failed;
    if (!matches(current, fresh)) { fail(error, "display layout changed before recovery"); return TopologyRestore::Skipped; }
    auto next = std::make_unique<RecoveryVersion>(*v);
    // An empty desktop after unplugging the private output is recoverable,
    // but must not replace the last identifiable expected layout in the journal.
    if (!current.layout.paths.empty()) pack(current, next->expected);
    pack(wanted, next->pending);
    next->has_pending = next->changed = 1; next->output_delta = 0;
    if (!publish(data, *next, store, error)) return TopologyRestore::Failed;
    const LONG code = apply(wanted.layout, next->allow_changes != 0);
    KnownTopology after;
    if (!observe(after, error)) return TopologyRestore::Failed;
    if (code == ERROR_SUCCESS && matches(wanted, after)) return TopologyRestore::Restored;
    // Keep only the pre-write and intended states. An unexpected readback
    // may be an external edit, and must never become new recovery ownership.
    next->allow_changes = 1;
    if (!publish(data, *next, store, error)) return TopologyRestore::Failed;
    fail(error, "original display topology was not restored exactly (" + std::to_string(code) + ")");
    return TopologyRestore::Failed;
}
bool apply_recorded(RecoveryData& data, const Snapshot& wanted, std::string* error,
                    const std::function<bool()>& can_write = {},
                    HANDLE store = INVALID_HANDLE_VALUE, DisplayGrowthJournal* growth = nullptr) {
    KnownTopology before, intent;
    const bool headless = data.attachment && !data.original.paths;
    if (!observe(before, error, headless) || !identify(wanted, intent, error)) return false;
    if (!owned(data, before)) return fail(error, "display layout changed before applying the operation");
    auto next = std::make_unique<RecoveryVersion>(*version(data));
    pack(before, next->expected); pack(intent, next->pending);
    next->has_pending = 1; next->allow_changes = 0;
    if (!publish(data, *next, store, error) || (growth && !persist_growth(*growth, store, error))) return false;
    if (can_write && !can_write()) return fail(error, "display recovery helper exited before the operation");
    KnownTopology fresh;
    if (!observe(fresh, error, headless)) return false;
    if (!matches(before, fresh)) return fail(error, "display layout changed before the operation");
    const LONG code = apply(wanted, true);
    KnownTopology actual;
    if (!observe(actual, error)) return false;
    if (!matches(intent, actual)) return fail(error, "Windows did not apply the recorded display layout");
    KnownTopology original;
    if (!unpack(data.original, original)) return fail(error, "invalid original display topology");
    next->changed = next->changed || !matches(original, actual);
    pack(actual, next->expected); next->has_pending = 0;
    if (!publish(data, *next, store, error)) return false;
    return code == ERROR_SUCCESS || fail(error, "display operation failed (" + std::to_string(code) + ")");
}
using TopologyWriter = std::function<bool(const Snapshot&, std::string*)>;
bool attach_outputs(uint32_t count, const TopologyWriter& writer, std::string* error);

std::wstring recovery_helper_path() {
    wchar_t exe[32768]{};
    const DWORD size = GetModuleFileNameW(nullptr, exe, static_cast<DWORD>(std::size(exe)));
    return !size || size == std::size(exe) ? std::wstring() :
        (std::filesystem::path(exe).parent_path() / L"chast-display-guard.exe").wstring();
}

std::wstring recovery_store_path() {
    return display_topology_store_path();
}

class WindowsDisplayPrivacy final : public DisplayPrivacyBackend {
public:
    WindowsDisplayPrivacy(std::string resolution, std::wstring package, bool management = false)
        : resolution_(std::move(resolution)), package_(std::move(package)), management_(management) {}
    ~WindowsDisplayPrivacy() override {
        // A timed-out restore is left to the independent guardian. Its event,
        // snapshot and desktop lease survive closing these parent handles.
        if (restore_.value) SetEvent(restore_.value);
        // A clean owner teardown is another handoff opportunity if the old
        // guardian died. Never run display writes from the destructor.
        if (armed_ && (!guard_.value || WaitForSingleObject(guard_.value, 0) == WAIT_OBJECT_0)) {
            restoring_ = true;
            if (!poll_restore(nullptr)) {
                try { launch_guard(nullptr); } catch (...) { /* Destructors cannot report allocation failure. */ }
            }
        }
        if (!armed_ && store_.value && store_.value != INVALID_HANDLE_VALUE &&
            (!guard_.value || WaitForSingleObject(guard_.value, 0) == WAIT_OBJECT_0)) {
            const int32_t unchanged = 3;
            std::string ignored;
            if (persist_terminal(*recovery_, store_.value, unchanged, &ignored))
                retire_display_topology_store(store_.value, &ignored);
        }
        if (recovery_) UnmapViewOfFile(recovery_);
        if (growth_) UnmapViewOfFile(growth_);
    }

    bool arm(std::string* error) override {
        if (guard_.value) return fail(error, "display recovery is already armed");
        // Take the lease before reading the topology, so another process
        // cannot finish a topology change between the snapshot and ownership.
        auto lease = DisplayChangeLease::topology(error);
        if (!lease) return false;
        const auto status = classify_virtual_display_probe(probe_virtual_display());
        if (status.state != VirtualDisplayState::Active &&
            status.state != VirtualDisplayState::Installed) return fail(error, status.detail);
        Snapshot snapshot;
        if (!display_topology::query(snapshot, QDC_ONLY_ACTIVE_PATHS, error) ||
            !display_topology::valid(snapshot)) return fail(error, "cannot save the active display topology");
        bool physical = false;
        for (const auto& path : snapshot.paths) {
            const auto monitor = monitor_path(path);
            if (monitor.empty()) return fail(error, "cannot identify an active display");
            physical = physical || !is_usbmmidd_monitor(monitor);
        }
        if (!physical && !management_) return fail(error, "there are no physical displays to hide");
        return arm_saved(snapshot, std::move(lease), recovery_helper_path(), error);
    }
    // Same launcher for production and isolated process tests; the public
    // factory always uses the fixed sibling executable and OS snapshot above.
    bool arm_saved(const Snapshot& snapshot, std::unique_ptr<DisplayChangeLease> lease,
                   const std::wstring& helper, std::string* error, bool attachment = false,
                   const std::wstring& store_path = {}) {
        if (guard_.value) return fail(error, "display topology recovery is already armed");
        if (!lease) return fail(error, "display topology recovery requires its exclusive capability");
        if (helper.empty()) return fail(error, "display topology recovery helper path is unavailable");
        if (!display_topology::valid(snapshot) && !(attachment && snapshot.paths.empty() && snapshot.modes.empty()))
            return fail(error, "display topology recovery snapshot is invalid");
        saved_ = snapshot;
        // Existence is the lease: the guardian retains it even after its owner
        // crashes. No second host can take another snapshot of a private desktop.
        if (recovery_) { UnmapViewOfFile(recovery_); recovery_ = nullptr; }
        restoring_ = false; result_ = TopologyRestore::Unchanged;
        section_.reset(CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0,
                                         sizeof(RecoveryData), nullptr));
        restore_.reset(CreateEventW(nullptr, TRUE, FALSE, nullptr));
        if (!section_.value || !restore_.value)
            return fail(error, "cannot allocate display recovery handles");
        recovery_ = static_cast<RecoveryData*>(MapViewOfFile(section_.value, FILE_MAP_READ | FILE_MAP_WRITE,
                                                            0, 0, sizeof(RecoveryData)));
        if (!recovery_) return fail(error, "cannot map display recovery snapshot");
        if (!initialize(*recovery_, snapshot, error, attachment)) return false;
        if (growth_) { UnmapViewOfFile(growth_); growth_ = nullptr; }
        growth_section_.reset(CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0,
                                                sizeof(DisplayGrowthJournal), nullptr));
        growth_ = static_cast<DisplayGrowthJournal*>(MapViewOfFile(growth_section_.value, FILE_MAP_READ | FILE_MAP_WRITE,
                                                                 0, 0, sizeof(DisplayGrowthJournal)));
        if (!growth_) return fail(error, "cannot allocate the display growth journal");
        *growth_ = DisplayGrowthJournal{};
        const auto durable_path = store_path.empty() ? recovery_store_path() : store_path;
        store_.reset(create_identified_display_recovery_store(durable_path, DisplayRecoveryKind::Topology, error));
        if (store_.value == INVALID_HANDLE_VALUE) return false;
        if (!append_display_topology_record(store_.value, DisplayTopologyRecordKind::Recovery,
                                            recovery_, sizeof(*recovery_), error) ||
            !persist_growth(*growth_, store_.value, error)) return false;
        if (!lease->retain_growth_journal(growth_section_.value, error) ||
            !lease->retain_topology_store(store_.value, error)) return false;
        lease_ = std::move(lease);
        helper_ = helper;
        if (!launch_guard(error)) return false;
        HANDLE waits[] = {ready_.value, guard_.value};
        const DWORD startup = WaitForMultipleObjects(2, waits, FALSE, 5000);
        if (startup != WAIT_OBJECT_0) {
            SetEvent(restore_.value);
            // Keep the process handle even if startup is slow. A timeout does
            // not prove it exited and must never authorize a second writer.
            if (startup == WAIT_OBJECT_0 + 1) {
                DWORD code = 0;
                if (GetExitCodeProcess(guard_.value, &code))
                    return fail(error, "display recovery helper rejected its snapshot (" + std::to_string(code) + ")");
            }
            return fail(error, "display recovery helper did not acknowledge the snapshot");
        }
        armed_ = true;
        return true;
    }
private:
    bool launch_guard(std::string* error) {
        if (guard_.value && WaitForSingleObject(guard_.value, 0) != WAIT_OBJECT_0)
            return fail(error, "previous display recovery helper is still running or cannot be inspected");
        if (!recovery_ || !growth_ || !lease_ || !store_.value || store_.value == INVALID_HANDLE_VALUE ||
            helper_.empty() || !version(*recovery_) ||
            !valid_display_growth_journal(*growth_))
            return fail(error, "cannot hand off an invalid display recovery journal");
        InterlockedExchange(&recovery_->outcome, 0);
        if (!append_display_topology_record(store_.value, DisplayTopologyRecordKind::Recovery,
                                            recovery_, sizeof(*recovery_), error) ||
            !persist_growth(*growth_, store_.value, error)) return false;
        Handle parent;
        parent.reset(OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, GetCurrentProcessId()));
        ready_.reset(CreateEventW(nullptr, TRUE, FALSE, nullptr));
        if (!parent.value || !ready_.value) return fail(error, "cannot allocate display recovery handoff handles");
        const std::array<HANDLE, 7> originals = {parent.value, section_.value, ready_.value,
                                               restore_.value, lease_->handles()[0], growth_section_.value,
                                               store_.value};
        const std::array<DWORD, 7> rights = {SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION,
            FILE_MAP_READ | FILE_MAP_WRITE, EVENT_MODIFY_STATE, SYNCHRONIZE, SYNCHRONIZE,
            FILE_MAP_READ | FILE_MAP_WRITE,
            GENERIC_READ | GENERIC_WRITE | DELETE | READ_CONTROL | WRITE_DAC | FILE_READ_ATTRIBUTES};
        std::array<Handle, 7> inherited;
        std::array<HANDLE, 7> handles{};
        for (size_t i = 0; i < handles.size(); ++i) {
            if (!DuplicateHandle(GetCurrentProcess(), originals[i], GetCurrentProcess(),
                                 &inherited[i].value, rights[i], TRUE, 0))
                return fail(error, "cannot duplicate display recovery handles");
            handles[i] = inherited[i].value;
        }
        std::wstring command = L"\"" + helper_ + L"\"";
        for (HANDLE h : handles) command += L" " + std::to_wstring(reinterpret_cast<uintptr_t>(h));
        SIZE_T bytes = 0;
        InitializeProcThreadAttributeList(nullptr, 1, 0, &bytes);
        std::vector<BYTE> storage(bytes);
        STARTUPINFOEXW startup{};
        startup.StartupInfo.cb = sizeof(startup);
        startup.lpAttributeList = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(storage.data());
        if (!InitializeProcThreadAttributeList(startup.lpAttributeList, 1, 0, &bytes))
            return fail(error, "cannot create recovery process attributes");
        const bool attributes = UpdateProcThreadAttribute(startup.lpAttributeList, 0,
            PROC_THREAD_ATTRIBUTE_HANDLE_LIST, handles.data(), sizeof(handles), nullptr, nullptr) != FALSE;
        BOOL in_job = FALSE;
        if (!IsProcessInJob(GetCurrentProcess(), nullptr, &in_job)) {
            DeleteProcThreadAttributeList(startup.lpAttributeList);
            return fail(error, "cannot inspect display recovery caller job membership");
        }
        PROCESS_INFORMATION child{};
        const DWORD flags = CREATE_NO_WINDOW | EXTENDED_STARTUPINFO_PRESENT |
                            (in_job ? CREATE_BREAKAWAY_FROM_JOB : 0);
        // Only a proved dead guardian can reach this point. The reset outcome
        // and current intent have already been flushed before process launch.
        const bool started = attributes && CreateProcessW(helper_.c_str(), command.data(), nullptr,
            nullptr, TRUE, flags, nullptr, nullptr, &startup.StartupInfo, &child);
        const DWORD create_error = GetLastError();
        DeleteProcThreadAttributeList(startup.lpAttributeList);
        if (!started) return fail(error, "cannot start independent display recovery helper (" +
                                  std::to_string(create_error) + ")");
        CloseHandle(child.hThread);
        guard_.reset(child.hProcess);
        return true;
    }
    bool rearm_recovery(std::string* error) {
        const auto now = GetTickCount64();
        if (now < retry_guard_after_)
            return fail(error, "display recovery is pending; replacement helper retry is scheduled");
        retry_guard_after_ = now + 500;
        std::string launch_error;
        if (!launch_guard(&launch_error)) {
            if (error) *error += (error->empty() ? "" : "; ") + std::string("cannot rearm display recovery: ") + launch_error;
            return false;
        }
        if (error) *error += (error->empty() ? "" : "; ") + std::string("display recovery remains pending in a replacement helper");
        return false;
    }
public:
    bool configure(uint32_t count, std::vector<std::wstring>* monitors, std::string* error) override {
        if (!management_ || !guard_alive() || count > kMaxVirtualDisplayMonitors)
            return fail(error, "display management is not armed or the count is invalid");
        // Never deactivate a pre-existing virtual output: the driver cannot
        // target deletion, and those outputs may be the only headless desktop.
        uint32_t baseline = 0;
        for (const auto& path : saved_.paths) if (is_usbmmidd_monitor(monitor_path(path))) ++baseline;
        if (count < baseline) return fail(error, "cannot remove virtual displays that predate this session");
        auto provider = make_virtual_display_provider(VirtualDisplayProviderKind::Usbmmidd, package_);
        const auto status = provider->status();
        VirtualDisplayInstallRecord record;
        if (!read_install_record(&record) || !record.owned)
            return fail(error, "remote display management requires a driver installed through chast");
        if (!begin_growth(count, error)) return false;
        // This guardian already owns attachment and recovery. The provider
        // must not launch a competing inner topology guardian.
        if (status.active_monitors < count && !provider->set_monitor_count(count, error, lease_.get(), false)) return false;
        if (count && !attach_outputs(count, [&](const Snapshot& wanted, std::string* detail) {
            return apply_owned(wanted, detail);
        }, error)) return false;
        Snapshot current;
        if (!display_topology::query(current, QDC_ONLY_ACTIVE_PATHS, error)) return false;
        uint32_t retained = baseline;
        std::erase_if(current.paths, [&](const auto& path) {
            if (!is_usbmmidd_monitor(monitor_path(path))) return false;
            if (std::any_of(saved_.paths.begin(), saved_.paths.end(), [&](const auto& p) { return same_target(p, path); }))
                return false;
            return retained++ >= count;
        });
        if (current.paths.empty() || !display_topology::valid(current))
            return fail(error, "the requested layout would leave no usable desktop");
        if (!apply_owned(current, error)) return false;
        if (!display_topology::query(current, QDC_ONLY_ACTIVE_PATHS, error)) return false;
        monitors->clear();
        for (const auto& path : current.paths) {
            const auto monitor = monitor_path(path);
            if (is_usbmmidd_monitor(monitor)) monitors->push_back(monitor);
        }
        if (monitors->size() != count) return fail(error, "Windows did not apply the requested virtual display count");
        return confirm(error) && intact(error);
    }

    bool toggle(const std::wstring& monitor, bool enabled,
                std::vector<std::wstring>* monitors, std::string* error) override {
        if (!management_ || !guard_alive()) return fail(error, "display management is not armed");
        if (!check_owned(error)) return false;
        VirtualDisplayInstallRecord record;
        if (!read_install_record(&record) || !record.owned)
            return fail(error, "remote display management requires a driver installed through chast");
        const auto probe = probe_virtual_display();
        if (!probe.scan_error.empty() || !probe.conflicting_driver.empty())
            return fail(error, "virtual display scan failed or another driver is present");
        Snapshot current, all;
        if (!display_topology::query(current, QDC_ONLY_ACTIVE_PATHS, error) ||
            !display_topology::query(all, QDC_ALL_PATHS, error)) return false;
        const auto matches = [&](const auto& path) {
            return path.targetInfo.targetAvailable && _wcsicmp(monitor_path(path).c_str(), monitor.c_str()) == 0;
        };
        if (!is_usbmmidd_monitor(monitor) || !std::any_of(all.paths.begin(), all.paths.end(), matches))
            return fail(error, "the selected virtual output is no longer available");
        const bool active = std::any_of(current.paths.begin(), current.paths.end(), matches);
        if (active != enabled) {
            if (!enabled) {
                std::erase_if(current.paths, matches);
                if (current.paths.empty()) return fail(error, "cannot disable the last active desktop output");
                // If this output was primary, place a surviving source at the origin.
                bool primary = false;
                for (const auto& path : current.paths) {
                    const auto& mode = current.modes[path.sourceInfo.modeInfoIdx].sourceMode;
                    primary = primary || (mode.position.x == 0 && mode.position.y == 0);
                }
                if (!primary) {
                    const auto origin = current.modes[current.paths.front().sourceInfo.modeInfoIdx].sourceMode.position;
                    for (auto& mode : current.modes) if (mode.infoType == DISPLAYCONFIG_MODE_INFO_TYPE_SOURCE) {
                        mode.sourceMode.position.x -= origin.x;
                        mode.sourceMode.position.y -= origin.y;
                    }
                }
            } else {
                bool attached = false;
                for (auto path : all.paths) {
                    if (!matches(path)) continue;
                    const bool used = std::any_of(current.paths.begin(), current.paths.end(), [&](const auto& p) {
                        return same_target(p, path) ||
                            (p.sourceInfo.adapterId.LowPart == path.sourceInfo.adapterId.LowPart &&
                             p.sourceInfo.adapterId.HighPart == path.sourceInfo.adapterId.HighPart &&
                             p.sourceInfo.id == path.sourceInfo.id);
                    });
                    if (used) continue;
                    DISPLAYCONFIG_MODE_INFO source{};
                    source.infoType = DISPLAYCONFIG_MODE_INFO_TYPE_SOURCE;
                    source.id = path.sourceInfo.id;
                    source.adapterId = path.sourceInfo.adapterId;
                    source.sourceMode.width = 1920;
                    source.sourceMode.height = 1080;
                    source.sourceMode.pixelFormat = DISPLAYCONFIG_PIXELFORMAT_32BPP;
                    for (const auto& p : current.paths) {
                        const auto& mode = current.modes[p.sourceInfo.modeInfoIdx].sourceMode;
                        source.sourceMode.position.x = std::max(source.sourceMode.position.x,
                            mode.position.x + static_cast<LONG>(mode.width));
                    }
                    path.sourceInfo.modeInfoIdx = static_cast<UINT>(current.modes.size());
                    path.targetInfo.modeInfoIdx = DISPLAYCONFIG_PATH_MODE_IDX_INVALID;
                    path.flags = DISPLAYCONFIG_PATH_ACTIVE;
                    current.paths.push_back(path);
                    current.modes.push_back(source);
                    attached = true;
                    break;
                }
                if (!attached) return fail(error, "no desktop source is available for the selected virtual output");
            }
            if (!apply_owned(current, error)) return false;
        }
        std::vector<VirtualDisplayOutput> outputs;
        if (!enumerate_virtual_display_outputs(outputs, error)) return false;
        monitors->clear();
        bool verified = false;
        for (const auto& output : outputs) {
            if (output.active) monitors->push_back(output.identity);
            if (_wcsicmp(output.identity.c_str(), monitor.c_str()) == 0) verified = output.active == enabled;
        }
        if (!verified) return fail(error, "Windows did not apply the selected output state");
        return confirm(error) && intact(error);
    }

    bool prepare(std::wstring* device, std::string* error) override {
        if (!begin_growth(1, error)) return false;
        auto provider = make_virtual_display_provider(VirtualDisplayProviderKind::Usbmmidd, package_);
        const auto status = provider->status();
        if (status.state != VirtualDisplayState::Active && status.state != VirtualDisplayState::Installed)
            return fail(error, status.detail);
        if (status.active_monitors == 0) {
            VirtualDisplayInstallRecord record;
            if (!read_install_record(&record) || !record.owned)
                return fail(error, "enable an existing virtual display or install the driver through chast first");
            if (!provider->set_monitor_count(1, error, lease_.get(), false)) return false;
        }
        Snapshot current;
        bool attempted_attach = false;
        for (int attempt = 0; attempt < 30; ++attempt) {
            if (!guard_alive()) return fail(error, "display recovery helper exited");
            if (display_topology::query(current, QDC_ONLY_ACTIVE_PATHS, error)) {
                for (const auto& path : current.paths) {
                    const auto monitor = monitor_path(path);
                    if (is_usbmmidd_monitor(monitor)) {
                        monitor_ = monitor;
                        *device = monitor;
                        return confirm(error);
                    }
                }
                // A previous private session leaves its temporary monitor
                // detached. Reattach it beside the physical desktop before
                // proving GPU capture; never remove another app's monitor.
                if (!attempted_attach && attempt >= 5) {
                    attempted_attach = true;
                    if (!attach_outputs(1, [&](const Snapshot& wanted, std::string* detail) {
                        return apply_owned(wanted, detail);
                    }, error)) return false;
                }
            }
            Sleep(100);
        }
        return fail(error, "the virtual monitor has no active desktop output");
    }

    bool isolate(std::string* error) override {
        if (!guard_alive()) return fail(error, "display recovery helper exited before activation");
        Snapshot current, isolated;
        if (!display_topology::query(current, QDC_ONLY_ACTIVE_PATHS, error)) return false;
        size_t index = current.paths.size();
        for (size_t i = 0; i < current.paths.size(); ++i) {
            if (_wcsicmp(monitor_path(current.paths[i]).c_str(), monitor_.c_str()) == 0) index = i;
        }
        std::string normalized;
        if (!parse_virtual_display_resolution(resolution_, normalized))
            return fail(error, "invalid virtual display resolution");
        const size_t split = normalized.find('x');
        const auto provider = make_virtual_display_provider(VirtualDisplayProviderKind::Usbmmidd, package_);
        const auto mode = select_virtual_display_mode(provider->modes(),
            static_cast<uint32_t>(std::stoul(normalized.substr(0, split))),
            static_cast<uint32_t>(std::stoul(normalized.substr(split + 1))));
        if (!display_topology::isolate(current, index, mode, isolated, error)) return false;
        if (!apply_owned(isolated, error)) return false;
        return intact(error);
    }

    bool restore(std::string* error) override {
        if (!armed_) return true;
        restoring_ = true;
        result_ = TopologyRestore::Failed;
        SetEvent(restore_.value);
        if (!guard_.value) return rearm_recovery(error);
        if (WaitForSingleObject(guard_.value, 10000) != WAIT_OBJECT_0)
            return fail(error, "the recovery helper is retrying the original display topology");
        if (poll_restore(error)) return true;
        if (recovery_ && InterlockedCompareExchange(&recovery_->retained, 0, 0))
            return rearm_recovery(error);
        result_ = recovery_ && growth_ ? restore_owned(*recovery_, error, growth_, store_.value) : TopologyRestore::Failed;
        if (result_ == TopologyRestore::Failed) return rearm_recovery(error);
        if (!persist_terminal(*recovery_, store_.value, static_cast<int32_t>(result_), error) ||
            !retire_display_topology_store(store_.value, error)) return false;
        if (error && result_ != TopologyRestore::Skipped) error->clear();
        finish_restore();
        return true;
    }
    bool restore_step(std::string* error) override {
        if (!armed_) return true;
        restoring_ = true; result_ = TopologyRestore::Failed;
        SetEvent(restore_.value);
        if (!guard_.value) return rearm_recovery(error);
        if (WaitForSingleObject(guard_.value, 0) != WAIT_OBJECT_0)
            return fail(error, "the recovery helper is retrying the original display topology");
        return restore(error);
    }
    bool poll_restore(std::string* error) override {
        if (!armed_) return true;
        if (!guard_.value) return fail(error, "display recovery has no running helper; handoff remains pending");
        if (!restoring_ || !recovery_ || WaitForSingleObject(guard_.value, 0) != WAIT_OBJECT_0) return false;
        DWORD code = 1;
        if (!GetExitCodeProcess(guard_.value, &code)) return false;
        const LONG outcome = InterlockedCompareExchange(&recovery_->outcome, 0, 0);
        const LONG retained = InterlockedCompareExchange(&recovery_->retained, 0, 0);
        if (code == 0 && outcome == 1 && !retained) result_ = TopologyRestore::Restored;
        else if (code == 5 && outcome == 2 && !retained) result_ = TopologyRestore::Skipped;
        else if (code == 6 && outcome == 3 && !retained) result_ = TopologyRestore::Unchanged;
        else if (code == 7 && outcome == 4 && recovery_->attachment &&
                 retained == 1) result_ = TopologyRestore::Unchanged;
        else return fail(error, "the recovery helper exited without a confirmed display result");
        if (error) *error = result_ == TopologyRestore::Skipped
            ? recovery_->attachment && !recovery_->original.paths
                ? "the original desktop was headless; preserved the available display"
                : "display layout changed externally; preserved the current layout"
            : std::string();
        finish_restore();
        return true;
    }
private:
    void finish_restore() {
        armed_ = false;
        guard_.reset();
        ready_.reset();
        restore_.reset();
        monitor_.clear();
        lease_.reset();
        if (recovery_) { UnmapViewOfFile(recovery_); recovery_ = nullptr; }
        section_.reset();
        if (growth_) { UnmapViewOfFile(growth_); growth_ = nullptr; }
        growth_section_.reset();
        store_.reset();
    }
public:
    TopologyRestore restore_result() const override { return result_; }

    bool intact(std::string* error) override {
        if (!guard_alive()) return fail(error, "display recovery helper is no longer running");
        if (!check_owned(error)) return false;
        Snapshot current;
        if (!display_topology::query(current, QDC_ONLY_ACTIVE_PATHS, error)) return false;
        if (management_) return display_topology::valid(current);
        if (current.paths.size() != 1 ||
            _wcsicmp(monitor_path(current.paths[0]).c_str(), monitor_.c_str()) != 0)
            return fail(error, "the private display topology changed");
        return true;
    }
private:
    bool check_owned(std::string* error) const {
        KnownTopology current;
        return guard_alive() && recovery_ && observe(current, error, recovery_->attachment != 0) &&
            (owned(*recovery_, current) || fail(error, "display layout changed externally; refusing the old operation"));
    }
public:
    std::unique_ptr<DisplayChangeLease> creation_capability(std::string* error) const {
        return lease_ ? lease_->share_topology(error) : nullptr;
    }
    bool begin_growth(UINT count, std::string* error) {
        if (!check_owned(error)) return false;
        if (!growth_ || !display_growth_ready(*growth_, error)) return false;
        // Only verified completed work can be replaced by the next batch.
        *growth_ = DisplayGrowthJournal{};
        if (!persist_growth(*growth_, store_.value, error)) return false;
        auto next = std::make_unique<RecoveryVersion>(*version(*recovery_));
        KnownTopology expected;
        if (!unpack(next->expected, expected)) return fail(error, "invalid display growth baseline");
        const auto existing = static_cast<UINT>(std::count_if(expected.monitors.begin(), expected.monitors.end(), is_usbmmidd_monitor));
        const int32_t delta = static_cast<int32_t>(count) - static_cast<int32_t>(existing);
        if (delta < -int32_t(kMaxVirtualDisplayMonitors) || delta > int32_t(kMaxVirtualDisplayMonitors))
            return fail(error, "display change exceeds the recoverable output limit");
        next->output_delta = static_cast<LONG>(delta);
        return publish(*recovery_, *next, store_.value, error);
    }
private:
    bool confirm(std::string* error) {
        KnownTopology current;
        if (!guard_alive() || !recovery_ || !growth_ || !display_growth_ready(*growth_, error) ||
            !persist_growth(*growth_, store_.value, error) || !observe(current, error)) return false;
        if (!owned(*recovery_, current)) return fail(error, "display layout changed outside the recorded operation");
        auto next = std::make_unique<RecoveryVersion>(*version(*recovery_));
        KnownTopology original;
        if (!unpack(recovery_->original, original)) return fail(error, "invalid original display topology");
        next->changed = next->changed || !matches(original, current);
        pack(current, next->expected); next->has_pending = next->output_delta = 0;
        return publish(*recovery_, *next, store_.value, error);
    }
public:
    bool retain_attachment(std::string* error) {
        if (!recovery_ || !recovery_->attachment) return fail(error, "only persistent attachments can be retained");
        if (!confirm(error)) return false;
        // Once published, parent death and explicit handoff both preserve the
        // verified layout. No later timeout may roll this decision back.
        InterlockedExchange(&recovery_->retained, 1);
        if (!append_display_topology_record(store_.value, DisplayTopologyRecordKind::Recovery,
                                            recovery_, sizeof(*recovery_), error)) return false;
        return restore(error);
    }
    // Internal Win32 transaction boundary, exercised without a real driver.
    bool apply_owned(const Snapshot& wanted, std::string* error) {
        if (!guard_alive() || !recovery_) return false;
        operation_may_have_changed_ = true;
        return apply_recorded(*recovery_, wanted, error, [&] { return guard_alive(); }, store_.value, growth_);
    }
private:
    bool guard_alive() const {
        return armed_ && !restoring_ && guard_.value && WaitForSingleObject(guard_.value, 0) == WAIT_TIMEOUT;
    }
    std::string resolution_;
    std::wstring package_;
    std::wstring monitor_;
    std::wstring helper_;
    bool management_ = false;
    Snapshot saved_;
    RecoveryData* recovery_ = nullptr;
    DisplayGrowthJournal* growth_ = nullptr;
    bool restoring_ = false;
    bool armed_ = false;
    bool operation_may_have_changed_ = false;
    ULONGLONG retry_guard_after_ = 0;
    TopologyRestore result_ = TopologyRestore::Unchanged;
    // Retained in the parent as well as the child, including fallback restore
    // after an unexpected guardian exit.
    std::unique_ptr<DisplayChangeLease> lease_;
    Handle guard_, restore_, section_, growth_section_, ready_, store_;
};

bool parse_handle(const wchar_t* text, HANDLE* handle) {
    if (!text || !*text) return false;
    uintptr_t value = 0;
    for (const wchar_t* p = text; *p; ++p) {
        if (*p < L'0' || *p > L'9' || value > (UINTPTR_MAX - (*p - L'0')) / 10) return false;
        value = value * 10 + (*p - L'0');
    }
    if (!value || value == UINTPTR_MAX) return false;
    *handle = reinterpret_cast<HANDLE>(value);
    DWORD flags = 0;
    return GetHandleInformation(*handle, &flags) != FALSE;
}
}  // namespace

bool decode_display_privacy_recovery_semantics(const std::vector<uint8_t>& payload,
    DisplayPrivacyRecoverySemantics& semantics, std::string* error) {
    semantics = {};
    if (error) error->clear();
    if (payload.size() != sizeof(RecoveryData))
        return fail(error, "CVD6 recovery payload has an unsupported size");
    RecoveryData data{};
    std::memcpy(&data, payload.data(), sizeof(data));
    if (data.magic != 0x43564436)
        return fail(error, "only complete CVD6 evidence can be semantically coordinated");
    const auto* selected = version(data);
    if (!selected || selected->has_pending > 1 || selected->changed > 1 || selected->allow_changes > 1 ||
        !valid_recorded_output_delta(data, selected->output_delta))
        return fail(error, "CVD6 selected recovery version is invalid");
    const LONG outcome = InterlockedCompareExchange(&data.outcome, 0, 0);
    const LONG retained = InterlockedCompareExchange(&data.retained, 0, 0);
    if (outcome < 0 || outcome > 4 || retained < 0 || retained > 1 || (retained && !data.attachment))
        return fail(error, "CVD6 recovery outcome or attachment disposition is invalid");

    const auto decode_topology = [](const PackedTopology& packed,
        DisplayPrivacyTopologySemantics& output) {
        KnownTopology known;
        if (!unpack(packed, known) || known.monitors.size() != known.layout.paths.size()) return false;
        for (size_t i = 0; i < known.monitors.size(); ++i) {
            if (!known.layout.paths[i].targetInfo.targetAvailable) return false;
            for (size_t j = 0; j < i; ++j)
                if (_wcsicmp(known.monitors[i].c_str(), known.monitors[j].c_str()) == 0) return false;
        }
        output.layout = std::move(known.layout);
        output.monitor_interfaces = std::move(known.monitors);
        return true;
    };
    DisplayPrivacyRecoverySemantics candidate;
    if (!decode_topology(data.original, candidate.original) ||
        (!data.attachment && candidate.original.layout.paths.empty()) ||
        !decode_topology(selected->expected, candidate.selected.expected) ||
        (!data.attachment && candidate.selected.expected.layout.paths.empty()))
        return fail(error, "CVD6 original or expected topology is incomplete or ambiguous");
    if (selected->has_pending && !decode_topology(selected->pending, candidate.selected.pending))
        return fail(error, "CVD6 pending topology is incomplete or ambiguous");
    candidate.format_version = 6;
    candidate.attachment = data.attachment != 0;
    candidate.selected.has_pending = selected->has_pending != 0;
    candidate.selected.output_delta = change_delta(selected->output_delta);
    candidate.selected.changed = selected->changed != 0;
    candidate.selected.allow_changes = selected->allow_changes != 0;
    candidate.selected_version = static_cast<uint32_t>(InterlockedCompareExchange(&data.selected, 0, 0));
    candidate.outcome = outcome;
    candidate.retained = retained != 0;
    semantics = std::move(candidate);
    return true;
}

DisplayPrivacyRecoveryPayloadClass classify_display_privacy_recovery_payload(
    const std::vector<uint8_t>& payload) {
    if (payload.size() != sizeof(RecoveryData)) return DisplayPrivacyRecoveryPayloadClass::Invalid;
    uint32_t magic = 0;
    std::memcpy(&magic, payload.data(), sizeof(magic));
    if (magic == 0x43564435) return DisplayPrivacyRecoveryPayloadClass::LegacyCvd5;
    if (magic == 0x43564436) return DisplayPrivacyRecoveryPayloadClass::Cvd6;
    return DisplayPrivacyRecoveryPayloadClass::Invalid;
}

std::unique_ptr<DisplayPrivacyBackend> make_display_privacy_backend(
    const std::string& resolution, const std::wstring& package_dir) {
    return std::make_unique<WindowsDisplayPrivacy>(resolution, package_dir);
}

std::unique_ptr<DisplayPrivacyBackend> make_display_management_backend(const std::wstring& package_dir) {
    return std::make_unique<WindowsDisplayPrivacy>("1920x1080", package_dir, true);
}

bool enumerate_virtual_display_outputs(std::vector<VirtualDisplayOutput>& outputs, std::string* error) {
    Snapshot all, active;
    if (!display_topology::query(all, QDC_ALL_PATHS, error) ||
        !display_topology::query(active, QDC_ONLY_ACTIVE_PATHS, error)) return false;
    outputs.clear();
    for (const auto& path : all.paths) {
        if (!path.targetInfo.targetAvailable) continue;
        const auto identity = monitor_path(path);
        if (!is_usbmmidd_monitor(identity) || std::any_of(outputs.begin(), outputs.end(), [&](const auto& output) {
                return _wcsicmp(output.identity.c_str(), identity.c_str()) == 0;
            })) continue;
        outputs.push_back({identity, std::any_of(active.paths.begin(), active.paths.end(), [&](const auto& p) {
            return same_target(p, path);
        })});
    }
    if (outputs.size() > kMaxVirtualDisplayMonitors) return fail(error, "too many virtual outputs for this provider");
    return true;
}

uint32_t attached_virtual_display_count() {
    Snapshot current;
    std::string ignored;
    if (!display_topology::query(current, QDC_ONLY_ACTIVE_PATHS, &ignored)) return 0;
    return static_cast<uint32_t>(std::count_if(current.paths.begin(), current.paths.end(), [](const auto& path) {
        return is_usbmmidd_monitor(monitor_path(path));
    }));
}

namespace {
bool attach_outputs(uint32_t count, const TopologyWriter& writer, std::string* error) {
    if (!count || count > kMaxVirtualDisplayMonitors) return fail(error, "invalid virtual monitor count");
    const auto probe = probe_virtual_display();
    if (!probe.scan_error.empty() || !probe.conflicting_driver.empty())
        return fail(error, "virtual display scan failed or another driver is present");
    for (uint32_t attempt = 0; attempt < count; ++attempt) {
        Snapshot current, all;
        if (!display_topology::query(current, QDC_ONLY_ACTIVE_PATHS, error)) break;
        uint32_t active = 0;
        for (const auto& path : current.paths) if (is_usbmmidd_monitor(monitor_path(path))) ++active;
        if (active >= count) return true;
        if (!display_topology::query(all, QDC_ALL_PATHS, error)) break;
        bool attached = false;
        for (auto path : all.paths) {
            if (!path.targetInfo.targetAvailable || !is_usbmmidd_monitor(monitor_path(path))) continue;
            const bool used = std::any_of(current.paths.begin(), current.paths.end(), [&](const auto& p) {
                return same_target(p, path) ||
                    (p.sourceInfo.adapterId.LowPart == path.sourceInfo.adapterId.LowPart &&
                     p.sourceInfo.adapterId.HighPart == path.sourceInfo.adapterId.HighPart &&
                     p.sourceInfo.id == path.sourceInfo.id);
            });
            if (used) continue;
            DISPLAYCONFIG_MODE_INFO source{};
            source.infoType = DISPLAYCONFIG_MODE_INFO_TYPE_SOURCE;
            source.id = path.sourceInfo.id;
            source.adapterId = path.sourceInfo.adapterId;
            source.sourceMode.width = 1920;
            source.sourceMode.height = 1080;
            source.sourceMode.pixelFormat = DISPLAYCONFIG_PIXELFORMAT_32BPP;
            for (const auto& mode : current.modes) {
                if (mode.infoType == DISPLAYCONFIG_MODE_INFO_TYPE_SOURCE)
                    source.sourceMode.position.x = std::max(source.sourceMode.position.x,
                        mode.sourceMode.position.x + static_cast<LONG>(mode.sourceMode.width));
            }
            path.sourceInfo.modeInfoIdx = static_cast<UINT>(current.modes.size());
            path.targetInfo.modeInfoIdx = DISPLAYCONFIG_PATH_MODE_IDX_INVALID;
            path.flags = DISPLAYCONFIG_PATH_ACTIVE;
            current.paths.push_back(path);
            current.modes.push_back(source);
            if (!writer(current, error)) return false;
            attached = true;
            break;
        }
        if (!attached) break;
    }
    Snapshot current;
    if (display_topology::query(current, QDC_ONLY_ACTIVE_PATHS, error)) {
        uint32_t active = 0;
        for (const auto& path : current.paths) if (is_usbmmidd_monitor(monitor_path(path))) ++active;
        if (active >= count) return true;
    }
    return fail(error, "could not attach the requested virtual monitors");
}
} // namespace

namespace {
bool attach_transaction(uint32_t count, const DisplayChangeLease* owner,
                        const std::wstring& helper, std::string* error,
                        const std::function<bool(const DisplayChangeLease&, std::string*)>& create = {}) {
    if ((!count && !create) || count > kMaxVirtualDisplayMonitors) return fail(error, "invalid virtual monitor count");
    auto lease = owner ? owner->share_topology(error) : DisplayChangeLease::topology(error);
    if (!lease) return false;
    Snapshot original;
    if (!display_topology::query(original, QDC_ONLY_ACTIVE_PATHS, error)) return false;
    uint32_t active = 0;
    for (const auto& path : original.paths) if (is_usbmmidd_monitor(monitor_path(path))) ++active;
    if (!create && active >= count && display_topology::valid(original)) return true;
    WindowsDisplayPrivacy transaction("1920x1080", L"", true);
    if (!transaction.arm_saved(original, std::move(lease), helper, error, true)) return false;
    auto creation_lease = create ? transaction.creation_capability(error) : nullptr;
    if (create && !creation_lease) return false;
    const bool created = !create || (transaction.begin_growth(count, error) && create(*creation_lease, error));
    const bool attached = created && (count == 0 || attach_outputs(count, [&](const Snapshot& wanted, std::string* detail) {
        return transaction.apply_owned(wanted, detail);
    }, error));
    if (attached && transaction.retain_attachment(error)) return true;
    std::string recovery_error;
    const bool restored = transaction.restore(&recovery_error);
    if (error && !recovery_error.empty()) *error += "; " + recovery_error;
    if (!restored && error) *error += "; display recovery or release remains pending";
    return false;
}
} // namespace

bool attach_virtual_display_outputs(uint32_t count, std::string* error, const DisplayChangeLease* owner) {
    return attach_transaction(count, owner, recovery_helper_path(), error);
}

bool change_and_attach_virtual_display_outputs(uint32_t count, const DisplayChangeLease& owner,
    const std::function<bool(const DisplayChangeLease&, std::string*)>& change, std::string* error) {
    if (!change) return fail(error, "virtual display change callback is missing");
    return attach_transaction(count, &owner, recovery_helper_path(), error, change);
}

bool create_and_attach_virtual_display_outputs(uint32_t count, const DisplayChangeLease& owner,
    const std::function<bool(const DisplayChangeLease&, std::string*)>& create, std::string* error) {
    return change_and_attach_virtual_display_outputs(count, owner, create, error);
}

int run_display_recovery_guard(int argc, wchar_t** argv) {
    if (argc != 8) return 2;
    std::array<Handle, 7> handles;
    for (size_t i = 0; i < handles.size(); ++i) {
        if (!parse_handle(argv[i + 1], &handles[i].value)) return 2;
    }
    DWORD parent_session = 0, own_session = 0;
    const DWORD parent_pid = GetProcessId(handles[0].value);
    if (!parent_pid || !ProcessIdToSessionId(parent_pid, &parent_session) ||
        !ProcessIdToSessionId(GetCurrentProcessId(), &own_session) || parent_session != own_session) return 2;
    auto* data = static_cast<RecoveryData*>(MapViewOfFile(handles[1].value,
        FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, sizeof(RecoveryData)));
    if (!data) return 3;
    struct Unmap { void* data; ~Unmap() { UnmapViewOfFile(data); } } unmap{data};
    auto* growth = static_cast<DisplayGrowthJournal*>(MapViewOfFile(handles[5].value,
        FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, sizeof(DisplayGrowthJournal)));
    if (!growth) return 3;
    Unmap unmap_growth{growth};
    if (!valid_display_growth_journal(*growth)) return 3;
    std::vector<DisplayTopologyRecord> records;
    bool partial = false;
    if (!load_display_topology_records(handles[6].value, records, &partial, nullptr) || partial ||
        !validate_display_recovery_context(records, DisplayRecoveryKind::Topology, nullptr)) return 3;
    const auto find_last = [&](DisplayTopologyRecordKind kind) -> const DisplayTopologyRecord* {
        for (auto it = records.rbegin(); it != records.rend(); ++it) if (it->kind == kind) return &*it;
        return nullptr;
    };
    const auto* saved_recovery = find_last(DisplayTopologyRecordKind::Recovery);
    const auto* saved_growth = find_last(DisplayTopologyRecordKind::Growth);
    if (!saved_recovery || saved_recovery->payload.size() != sizeof(*data) ||
        std::memcmp(saved_recovery->payload.data(), data, sizeof(*data)) ||
        !saved_growth || saved_growth->payload.size() != sizeof(*growth) ||
        std::memcmp(saved_growth->payload.data(), growth, sizeof(*growth))) return 3;
    KnownTopology original;
    if (!version(*data) || !unpack(data->original, original) ||
        (!display_topology::valid(original.layout) && !(data->attachment && original.layout.paths.empty()))) return 3;
    if (!SetEvent(handles[2].value)) return 4;
    HANDLE waits[] = {handles[0].value, handles[3].value};
    const DWORD result = WaitForMultipleObjects(2, waits, FALSE, INFINITE);
    if (result != WAIT_OBJECT_0 && result != WAIT_OBJECT_0 + 1) return 4;
    const LONG retained = InterlockedCompareExchange(&data->retained, 0, 0);
    if (retained == 1 && data->attachment) {
        InterlockedExchange(&data->outcome, 4);
        if (!persist_terminal(*data, handles[6].value, 4, nullptr) ||
            !retire_display_topology_store(handles[6].value, nullptr)) return 8;
        return 7;
    }
    if (retained) return 3;
    // The guardian deliberately outlives the host and retries through a
    // disconnected monitor / locked desktop until a usable original output
    // is available. Restarting Windows uses its unchanged persistent topology.
    for (;;) {
        std::string error;
        const auto restored = restore_owned(*data, &error, growth, handles[6].value);
        if (restored != TopologyRestore::Failed) {
            const LONG outcome = restored == TopologyRestore::Skipped ? 2 :
                restored == TopologyRestore::Unchanged ? 3 : 1;
            InterlockedExchange(&data->outcome, outcome);
            if (!persist_terminal(*data, handles[6].value, outcome, nullptr) ||
                !retire_display_topology_store(handles[6].value, nullptr)) return 8;
            if (restored == TopologyRestore::Skipped) return 5;
            if (restored == TopologyRestore::Unchanged) return 6;
            return 0;
        }
        Sleep(1000);
    }
}

DisplayTopologyRestore recover_display_topology_state(std::string* error) {
    return recover_display_topology_state_at(display_topology_store_path(), error);
}

DisplayTopologyRestore finish_completed_display_topology_recovery(std::string* error) {
    return recover_display_topology_state_at(display_topology_store_path(), error, true);
}

DisplayTopologyRestore recover_display_topology_state_at(const std::wstring& path,
                                                          std::string* error, bool terminal_only) {
    if (error) error->clear();
    if (path.empty()) { fail(error, "topology journal location is unavailable"); return TopologyRestore::Failed; }
    const DWORD attributes = GetFileAttributesW(path.c_str());
    if (attributes == INVALID_FILE_ATTRIBUTES) {
        const DWORD code = GetLastError();
        if (code == ERROR_FILE_NOT_FOUND || code == ERROR_PATH_NOT_FOUND) return TopologyRestore::Unchanged;
        fail(error, "cannot inspect the topology recovery journal (" + std::to_string(code) + ")");
        return TopologyRestore::Failed;
    }
    Handle store;
    store.reset(open_display_topology_store(path, error));
    if (store.value == INVALID_HANDLE_VALUE) return TopologyRestore::Failed;
    std::vector<DisplayTopologyRecord> records;
    bool partial = false;
    if (!load_display_topology_records(store.value, records, &partial, error) || records.empty())
        return TopologyRestore::Failed;
    DisplayRecoveryIdentity identity;
    bool identified = false;
    if (!read_display_recovery_identity(records, DisplayRecoveryKind::Topology, identity, identified, error))
        return TopologyRestore::Failed;
    if (terminal_only && (partial || records.back().kind != DisplayTopologyRecordKind::Terminal)) {
        fail(error, "topology recovery still requires its own evidence or action; only complete terminal metadata can be coordinated");
        return TopologyRestore::Failed;
    }
    const auto find_last = [&](DisplayTopologyRecordKind kind) -> const DisplayTopologyRecord* {
        for (auto it = records.rbegin(); it != records.rend(); ++it) if (it->kind == kind) return &*it;
        return nullptr;
    };
    const auto* terminal = find_last(DisplayTopologyRecordKind::Terminal);
    const auto* recovery = find_last(DisplayTopologyRecordKind::Recovery);
    const auto* growth_record = find_last(DisplayTopologyRecordKind::Growth);
    int32_t terminal_value = -1;
    if (terminal && terminal->sequence == records.back().sequence &&
        terminal->payload.size() == sizeof(terminal_value)) {
        std::memcpy(&terminal_value, terminal->payload.data(), sizeof(terminal_value));
        if (terminal_value < 0 || terminal_value > 4) {
            fail(error, "topology terminal result is invalid"); return TopologyRestore::Failed;
        }
        if (partial && !append_display_topology_record(store.value, DisplayTopologyRecordKind::Terminal,
                                                       &terminal_value, sizeof(terminal_value), error))
            return TopologyRestore::Failed;
        if (!retire_display_topology_store(store.value, error)) return TopologyRestore::Failed;
        if (terminal_value == 2) {
            fail(error, "display layout changed externally; the current layout was preserved");
            return TopologyRestore::Skipped;
        }
        return terminal_value == 1 ? TopologyRestore::Restored : TopologyRestore::Unchanged;
    }
    if (terminal_only) {
        fail(error, "topology terminal result is incomplete or unsupported; preserve pending evidence");
        return TopologyRestore::Failed;
    }
    if (!recovery || recovery->payload.size() != sizeof(RecoveryData) || !growth_record ||
        growth_record->payload.size() != sizeof(DisplayGrowthJournal)) {
        fail(error, "topology or growth journal is missing or has an unsupported format");
        return TopologyRestore::Failed;
    }
    RecoveryData data{};
    DisplayGrowthJournal growth{};
    std::memcpy(&data, recovery->payload.data(), sizeof(data));
    std::memcpy(&growth, growth_record->payload.data(), sizeof(growth));
    if (!version(data) || !valid_display_growth_journal(growth)) {
        fail(error, "topology or growth journal is invalid");
        return TopologyRestore::Failed;
    }
    std::string lease_error;
    if (!validate_display_recovery_context(records, DisplayRecoveryKind::Topology, error)) return TopologyRestore::Failed;
    auto lease = DisplayChangeLease::topology_for_recovery(&lease_error);
    if (!lease) { if (error) *error = lease_error; return TopologyRestore::Failed; }
    const auto result = restore_owned(data, error, &growth, store.value);
    if (result == TopologyRestore::Failed) return result;
    const int32_t outcome = result == TopologyRestore::Skipped ? 2 :
        result == TopologyRestore::Unchanged ? 3 : 1;
    if (!persist_terminal(data, store.value, outcome, error) ||
        !retire_display_topology_store(store.value, error)) return TopologyRestore::Failed;
    if (result == TopologyRestore::Skipped && error && error->empty())
        *error = "display layout changed externally; the current layout was preserved";
    else if (result != TopologyRestore::Skipped && error) error->clear();
    return result;
}
}  // namespace chast
