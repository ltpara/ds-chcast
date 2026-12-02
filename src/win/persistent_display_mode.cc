#include "win/persistent_display_mode.h"
#include "win/display_topology_store.h"
#include "win/display_recovery_identity.h"
#include "chast/capture.h"
#include <algorithm>
#include <array>
#include <cstring>
#include <filesystem>
#include <limits>
#include <type_traits>

namespace chast {
namespace {
bool fail(std::string* error, const std::string& message) {
    if (error) *error = message;
    return false;
}
class WindowsBackend final : public PersistentDisplayModeBackend {
public:
    bool identity(const std::wstring& device, PersistentModeIdentity& identity, std::string* error) override {
        bool found = false;
        for (const auto& display : enumerate_displays()) if (display.device_name == device) {
            if (found) return fail(error, "ambiguous virtual display source");
            identity.adapter = display.adapter_luid; found = true;
        }
        if (!found) return fail(error, "virtual display is unavailable");
        identity.monitor.clear();
        DISPLAY_DEVICEW monitor{}; monitor.cb = sizeof(monitor);
        for (DWORD index = 0; EnumDisplayDevicesW(device.c_str(), index, &monitor, EDD_GET_DEVICE_INTERFACE_NAME); ++index) {
            if (monitor.StateFlags & DISPLAY_DEVICE_ACTIVE) {
                if (!identity.monitor.empty() || !is_usbmmidd_monitor(monitor.DeviceID))
                    return fail(error, "persistent mode requires one identified usbmmidd output");
                identity.monitor = monitor.DeviceID;
            }
            monitor = {}; monitor.cb = sizeof(monitor);
        }
        return !identity.monitor.empty() || fail(error, "cannot identify the virtual monitor");
    }
    bool query(const std::wstring& device, DWORD index, DEVMODEW& mode, std::string* error) override {
        mode = {}; mode.dmSize = sizeof(mode);
        return EnumDisplaySettingsExW(device.c_str(), index, &mode, 0) || fail(error, "cannot read virtual display mode");
    }
    LONG change(const std::wstring& device, const DEVMODEW& mode, DWORD flags) override {
        auto copy = mode;
        return ChangeDisplaySettingsExW(device.c_str(), &copy, nullptr, flags, nullptr);
    }
};
constexpr DWORD mode_fields = DM_PELSWIDTH | DM_PELSHEIGHT | DM_DISPLAYFREQUENCY | DM_BITSPERPEL;
constexpr DWORD layout_fields = DM_POSITION | DM_DISPLAYORIENTATION | DM_DISPLAYFLAGS | DM_DISPLAYFIXEDOUTPUT;
DEVMODEW mode_request(const DEVMODEW& source) {
    DEVMODEW request{}; request.dmSize = sizeof(request); request.dmFields = mode_fields;
    request.dmPelsWidth = source.dmPelsWidth; request.dmPelsHeight = source.dmPelsHeight;
    request.dmDisplayFrequency = source.dmDisplayFrequency; request.dmBitsPerPel = source.dmBitsPerPel;
    return request;
}
struct Snapshot {
    wchar_t device[256]{}, monitor[512]{};
    LUID adapter{};
    DEVMODEW original[2]{}, wanted[2]{}; // runtime, then saved per-user settings
};
struct Journal {
    uint32_t magic = 0x43504d31; // CPM1 shared guardian state.
    Snapshot snapshot;
    volatile LONG phase = 0, retained = 0, outcome = 0, skipped = 0, restored = 0;
};
enum class Result : LONG { Pending = 0, Restored = 1, Skipped = 2, Unchanged = 3, Retained = 4 };
constexpr uint32_t kPersistentModeDiskMagic = 0x314d5044; // DPM1
struct PersistentModeDiskRecord {
    uint32_t magic = kPersistentModeDiskMagic;
    uint32_t version = 1;
    Snapshot snapshot{};
    LONG phase = 0, retained = 0, outcome = 0, skipped = 0, restored = 0;
};
static_assert(std::is_trivially_copyable_v<PersistentModeDiskRecord>);
struct Handle {
    HANDLE value = nullptr;
    ~Handle() { if (value && value != INVALID_HANDLE_VALUE) CloseHandle(value); }
};
bool same_mode(const DEVMODEW& a, const DEVMODEW& b) {
    const DWORD mask = mode_fields | layout_fields;
    return (a.dmFields & mask) == (b.dmFields & mask) &&
        a.dmPelsWidth == b.dmPelsWidth && a.dmPelsHeight == b.dmPelsHeight &&
        a.dmDisplayFrequency == b.dmDisplayFrequency && a.dmBitsPerPel == b.dmBitsPerPel &&
        (!(a.dmFields & DM_POSITION) || (a.dmPosition.x == b.dmPosition.x && a.dmPosition.y == b.dmPosition.y)) &&
        (!(a.dmFields & DM_DISPLAYORIENTATION) || a.dmDisplayOrientation == b.dmDisplayOrientation) &&
        (!(a.dmFields & DM_DISPLAYFLAGS) || a.dmDisplayFlags == b.dmDisplayFlags) &&
        (!(a.dmFields & DM_DISPLAYFIXEDOUTPUT) || a.dmDisplayFixedOutput == b.dmDisplayFixedOutput);
}
bool valid_mode(const DEVMODEW& mode) {
    return mode.dmSize == sizeof(mode) && !mode.dmDriverExtra && (mode.dmFields & mode_fields) == mode_fields &&
        mode.dmPelsWidth && mode.dmPelsHeight && mode.dmPelsWidth <= 16384 && mode.dmPelsHeight <= 16384 &&
        mode.dmDisplayFrequency && mode.dmDisplayFrequency <= 1000 && mode.dmBitsPerPel && mode.dmBitsPerPel <= 128 &&
        (!(mode.dmFields & DM_DISPLAYORIENTATION) || mode.dmDisplayOrientation <= DMDO_270);
}
bool mode_from_semantic_value(const PersistentModeSemanticValue& value, DEVMODEW& mode) {
    constexpr DWORD allowed_fields = mode_fields | layout_fields;
    mode = {};
    if ((value.fields & ~allowed_fields) || (value.fields & mode_fields) != mode_fields) return false;
    mode.dmSize = sizeof(mode);
    mode.dmFields = value.fields;
    mode.dmPelsWidth = value.width;
    mode.dmPelsHeight = value.height;
    mode.dmDisplayFrequency = value.refresh_hz;
    mode.dmBitsPerPel = value.bits_per_pixel;
    mode.dmPosition.x = value.position_x;
    mode.dmPosition.y = value.position_y;
    mode.dmDisplayOrientation = value.orientation;
    mode.dmDisplayFlags = value.display_flags;
    mode.dmDisplayFixedOutput = value.fixed_output;
    return valid_mode(mode);
}
bool terminated(const wchar_t* value, size_t size) {
    return *value && std::find(value, value + size, L'\0') != value + size;
}
bool valid(const Journal& journal) {
    const auto& s = journal.snapshot;
    return journal.magic == 0x43504d31 && terminated(s.device, std::size(s.device)) &&
        terminated(s.monitor, std::size(s.monitor)) && journal.phase >= 0 && journal.phase <= 3 &&
        journal.retained >= 0 && journal.retained <= 1 && journal.skipped >= 0 && journal.skipped <= 3 &&
        journal.outcome >= LONG(Result::Pending) && journal.outcome <= LONG(Result::Retained) &&
        journal.restored >= 0 && journal.restored <= 3 && valid_mode(s.original[0]) && valid_mode(s.original[1]) &&
        valid_mode(s.wanted[0]) && valid_mode(s.wanted[1]);
}
PersistentModeSemanticValue semantic_value(const DEVMODEW& mode) {
    PersistentModeSemanticValue value;
    value.fields = mode.dmFields & (mode_fields | layout_fields);
    value.width = mode.dmPelsWidth;
    value.height = mode.dmPelsHeight;
    value.refresh_hz = mode.dmDisplayFrequency;
    value.bits_per_pixel = mode.dmBitsPerPel;
    if (mode.dmFields & DM_POSITION) {
        value.position_x = mode.dmPosition.x;
        value.position_y = mode.dmPosition.y;
    }
    if (mode.dmFields & DM_DISPLAYORIENTATION) value.orientation = mode.dmDisplayOrientation;
    if (mode.dmFields & DM_DISPLAYFLAGS) value.display_flags = mode.dmDisplayFlags;
    if (mode.dmFields & DM_DISPLAYFIXEDOUTPUT) value.fixed_output = mode.dmDisplayFixedOutput;
    return value;
}
PersistentModeDiskRecord disk_record(const Journal& journal, LONG retained_override = -1) {
    PersistentModeDiskRecord record{};
    record.snapshot = journal.snapshot;
    record.phase = InterlockedCompareExchange(const_cast<volatile LONG*>(&journal.phase), 0, 0);
    record.retained = retained_override >= 0 ? retained_override :
        InterlockedCompareExchange(const_cast<volatile LONG*>(&journal.retained), 0, 0);
    record.outcome = InterlockedCompareExchange(const_cast<volatile LONG*>(&journal.outcome), 0, 0);
    record.skipped = InterlockedCompareExchange(const_cast<volatile LONG*>(&journal.skipped), 0, 0);
    record.restored = InterlockedCompareExchange(const_cast<volatile LONG*>(&journal.restored), 0, 0);
    return record;
}
bool journal_from_disk(const void* payload, size_t size, Journal& journal, std::string* error) {
    if (!payload || size != sizeof(PersistentModeDiskRecord))
        return fail(error, "persistent mode recovery record has an unsupported size");
    PersistentModeDiskRecord record{};
    std::memcpy(&record, payload, sizeof(record));
    if (record.magic != kPersistentModeDiskMagic || record.version != 1) {
        return fail(error, "persistent mode recovery record has an unsupported format");
    }
    journal.magic = 0x43504d31;
    journal.snapshot = record.snapshot;
    InterlockedExchange(&journal.phase, record.phase);
    InterlockedExchange(&journal.retained, record.retained);
    InterlockedExchange(&journal.outcome, record.outcome);
    InterlockedExchange(&journal.skipped, record.skipped);
    InterlockedExchange(&journal.restored, record.restored);
    return valid(journal) || fail(error, "persistent mode recovery record is invalid");
}
bool same_snapshot(const Snapshot& left, const Snapshot& right) {
    return std::equal(std::begin(left.device), std::end(left.device), std::begin(right.device)) &&
        std::equal(std::begin(left.monitor), std::end(left.monitor), std::begin(right.monitor)) &&
        left.adapter.HighPart == right.adapter.HighPart && left.adapter.LowPart == right.adapter.LowPart &&
        same_mode(left.original[0], right.original[0]) && same_mode(left.original[1], right.original[1]) &&
        same_mode(left.wanted[0], right.wanted[0]) && same_mode(left.wanted[1], right.wanted[1]);
}
bool same_journal(const Journal& left, const Journal& right) {
    return same_snapshot(left.snapshot, right.snapshot) &&
        InterlockedCompareExchange(const_cast<volatile LONG*>(&left.phase), 0, 0) ==
            InterlockedCompareExchange(const_cast<volatile LONG*>(&right.phase), 0, 0) &&
        InterlockedCompareExchange(const_cast<volatile LONG*>(&left.retained), 0, 0) ==
            InterlockedCompareExchange(const_cast<volatile LONG*>(&right.retained), 0, 0) &&
        InterlockedCompareExchange(const_cast<volatile LONG*>(&left.outcome), 0, 0) ==
            InterlockedCompareExchange(const_cast<volatile LONG*>(&right.outcome), 0, 0) &&
        InterlockedCompareExchange(const_cast<volatile LONG*>(&left.skipped), 0, 0) ==
            InterlockedCompareExchange(const_cast<volatile LONG*>(&right.skipped), 0, 0) &&
        InterlockedCompareExchange(const_cast<volatile LONG*>(&left.restored), 0, 0) ==
            InterlockedCompareExchange(const_cast<volatile LONG*>(&right.restored), 0, 0);
}
bool persist(Journal& journal, HANDLE store, std::string* error, LONG retained_override = -1) {
    const auto record = disk_record(journal, retained_override);
    return append_display_topology_record(store, DisplayTopologyRecordKind::PersistentMode,
        &record, sizeof(record), error);
}
enum class Identity { Same, Changed, Unavailable };
Identity identity(PersistentDisplayModeBackend& backend, const Snapshot& snapshot, std::string* error) {
    PersistentModeIdentity actual;
    if (!backend.identity(snapshot.device, actual, error)) return Identity::Unavailable;
    return actual.monitor == snapshot.monitor && actual.adapter.HighPart == snapshot.adapter.HighPart &&
        actual.adapter.LowPart == snapshot.adapter.LowPart ? Identity::Same : Identity::Changed;
}
bool read_modes(PersistentDisplayModeBackend& backend, const Snapshot& snapshot, DEVMODEW (&modes)[2], std::string* error) {
    if (!backend.query(snapshot.device, ENUM_CURRENT_SETTINGS, modes[0], error) ||
        !backend.query(snapshot.device, ENUM_REGISTRY_SETTINGS, modes[1], error)) return false;
    return (valid_mode(modes[0]) && valid_mode(modes[1])) || fail(error, "cannot validate runtime and saved display modes");
}
Result recover(Journal& journal, PersistentDisplayModeBackend& backend, std::string* error) {
    if (!valid(journal)) { fail(error, "invalid persistent mode recovery record"); return Result::Pending; }
    if (InterlockedCompareExchange(&journal.retained, 0, 0)) return Result::Retained;
    const auto& s = journal.snapshot;
    bool pending = false;
    // Restore the saved profile first so a reboot does not apply an abandoned mode.
    for (unsigned plane : {1u, 0u}) {
        const LONG bit = LONG(1u << plane);
        if (InterlockedCompareExchange(&journal.skipped, 0, 0) & bit) continue;
        const auto target = identity(backend, s, error);
        if (target == Identity::Unavailable) { pending = true; continue; }
        if (target == Identity::Changed) { InterlockedOr(&journal.skipped, 3); break; }
        DEVMODEW current{};
        if (!backend.query(s.device, plane ? ENUM_REGISTRY_SETTINGS : ENUM_CURRENT_SETTINGS, current, error) || !valid_mode(current)) {
            pending = true; continue;
        }
        const auto confirmed = identity(backend, s, error);
        if (confirmed == Identity::Unavailable) { pending = true; continue; }
        if (confirmed == Identity::Changed) { InterlockedOr(&journal.skipped, 3); break; }
        if (same_mode(current, s.original[plane])) continue;
        if (!(InterlockedCompareExchange(&journal.phase, 0, 0) & bit) || !same_mode(current, s.wanted[plane])) {
            InterlockedOr(&journal.skipped, bit); continue;
        }
        auto restore = mode_request(s.original[plane]);
        const auto result = backend.change(s.device, restore, plane ? CDS_UPDATEREGISTRY | CDS_NORESET : 0);
        const auto after = identity(backend, s, error);
        if (after == Identity::Unavailable) { pending = true; continue; }
        if (after == Identity::Changed) { InterlockedOr(&journal.skipped, 3); break; }
        DEVMODEW actual{};
        if (!backend.query(s.device, plane ? ENUM_REGISTRY_SETTINGS : ENUM_CURRENT_SETTINGS, actual, error) || !valid_mode(actual)) {
            pending = true; continue;
        }
        const auto read_target = identity(backend, s, error);
        if (read_target == Identity::Unavailable) { pending = true; continue; }
        if (read_target == Identity::Changed) { InterlockedOr(&journal.skipped, 3); break; }
        if (same_mode(actual, s.original[plane])) { InterlockedOr(&journal.restored, bit); continue; }
        if (!same_mode(actual, s.wanted[plane])) { InterlockedOr(&journal.skipped, bit); continue; }
        fail(error, "persistent mode recovery is pending (" + std::to_string(result) + ")");
        pending = true;
    }
    if (pending && InterlockedCompareExchange(&journal.skipped, 0, 0) != 3) {
        if (error && error->empty()) *error = "persistent display mode recovery remains pending";
        return Result::Pending;
    }
    if (InterlockedCompareExchange(&journal.skipped, 0, 0)) {
        fail(error, "external or unexpected display mode changes were preserved"); return Result::Skipped;
    }
    if (error) error->clear();
    return InterlockedCompareExchange(&journal.restored, 0, 0) ? Result::Restored : Result::Unchanged;
}
bool load_mode_journal(HANDLE store, Journal& journal, bool* partial, std::string* error) {
    std::vector<DisplayTopologyRecord> records;
    if (!load_display_topology_records(store, records, partial, error) || records.empty())
        return fail(error, "persistent mode journal is empty or unreadable");
    if (!validate_display_recovery_context(records, DisplayRecoveryKind::PersistentMode, error)) return false;
    if (records.back().kind != DisplayTopologyRecordKind::PersistentMode)
        return fail(error, "persistent mode journal does not end in a CPM1 state record");
    return journal_from_disk(records.back().payload.data(), records.back().payload.size(), journal, error);
}
bool terminalize(HANDLE store, Result result, std::string* error) {
    int32_t existing_value = -1;
    std::vector<DisplayTopologyRecord> records;
    bool partial = false;
    if (!load_display_topology_records(store, records, &partial, error) || records.empty())
        return fail(error, "cannot verify the persistent mode terminal record");
    DisplayRecoveryIdentity identity;
    bool identified = false;
    if (!read_display_recovery_identity(records, DisplayRecoveryKind::PersistentMode, identity, identified, error)) return false;
    if (records.back().kind == DisplayTopologyRecordKind::Terminal) {
        if (records.back().payload.size() != sizeof(existing_value))
            return fail(error, "persistent mode terminal result has an unsupported size");
        std::memcpy(&existing_value, records.back().payload.data(), sizeof(existing_value));
        if (existing_value < LONG(Result::Restored) || existing_value > LONG(Result::Retained) ||
            existing_value != LONG(result))
            return fail(error, "persistent mode terminal result conflicts with its durable decision");
        if (!partial) return retire_display_topology_store(store, error);
    }
    const int32_t value = LONG(result);
    return append_display_topology_record(store, DisplayTopologyRecordKind::Terminal,
            &value, sizeof(value), error) && retire_display_topology_store(store, error);
}
PersistentModeRecoveryResult public_result(Result result) {
    switch (result) {
    case Result::Restored: return PersistentModeRecoveryResult::Restored;
    case Result::Skipped: return PersistentModeRecoveryResult::Skipped;
    case Result::Unchanged: return PersistentModeRecoveryResult::Unchanged;
    case Result::Retained: return PersistentModeRecoveryResult::Retained;
    default: return PersistentModeRecoveryResult::Failed;
    }
}
bool terminal_result(int32_t value, Result& result, std::string* error) {
    if (value < LONG(Result::Restored) || value > LONG(Result::Retained))
        return fail(error, "persistent mode terminal result is invalid");
    result = static_cast<Result>(value);
    return true;
}
class Guard {
public:
    Handle section, event, child;
    std::unique_ptr<DisplayChangeLease> lease;
    Journal* journal = nullptr;
    ~Guard() {
        if (event.value) SetEvent(event.value);
        if (journal) UnmapViewOfFile(journal);
    }
    bool alive() const { return child.value && WaitForSingleObject(child.value, 0) == WAIT_TIMEOUT; }
    bool finish(bool keep, PersistentDisplayModeBackend& backend, HANDLE store, std::string* error) {
        if (keep) {
            if (!alive()) return fail(error, "persistent mode guardian exited before commit");
            if (!persist(*journal, store, error, 1)) return false;
            InterlockedExchange(&journal->retained, 1);
        }
        SetEvent(event.value);
        if (WaitForSingleObject(child.value, 2000) != WAIT_OBJECT_0)
            return fail(error, "persistent display mode recovery or release remains pending");
        DWORD code = 0;
        const auto outcome = InterlockedCompareExchange(&journal->outcome, 0, 0);
        const bool confirmed = GetExitCodeProcess(child.value, &code) && outcome >= 1 && outcome <= 4 && code == DWORD(10 + outcome);
        if (journal->retained) {
            if (confirmed && outcome == LONG(Result::Retained)) return true;
            std::string retirement_error;
            if (!terminalize(store, Result::Retained, &retirement_error))
                return fail(error, "verified persistent mode was retained; guardian result was not confirmed; " + retirement_error);
            return fail(error, "verified persistent mode was retained; guardian result was not confirmed");
        }
        if (confirmed && outcome != LONG(Result::Retained)) {
            if (outcome == LONG(Result::Skipped)) fail(error, "external or unexpected display mode changes were preserved");
            return true;
        }
        const auto recovered = recover(*journal, backend, error);
        if (recovered == Result::Pending) {
            persist(*journal, store, nullptr);
            return false;
        }
        return terminalize(store, recovered, error);
    }
};
bool parse_handle(const wchar_t* value, HANDLE* output) {
    if (!value || !*value) return false;
    uintptr_t parsed = 0;
    for (const auto* p = value; *p; ++p) {
        if (*p < L'0' || *p > L'9' || parsed > (std::numeric_limits<uintptr_t>::max() - (*p - L'0')) / 10) return false;
        parsed = parsed * 10 + (*p - L'0');
    }
    if (!parsed || parsed == std::numeric_limits<uintptr_t>::max()) return false;
    *output = reinterpret_cast<HANDLE>(parsed); return true;
}
std::unique_ptr<Guard> start(const Journal& initial, std::unique_ptr<DisplayChangeLease> lease,
                             HANDLE store, const std::wstring& helper, std::string* error) {
    Journal persisted{};
    bool partial = false;
    if (!load_mode_journal(store, persisted, &partial, error) || partial || !same_journal(persisted, initial)) {
        fail(error, "persistent mode disk intent does not match its shared recovery state"); return {};
    }
    auto guard = std::make_unique<Guard>(); guard->lease = std::move(lease);
    guard->section.value = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, sizeof(Journal), nullptr);
    guard->event.value = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    Handle ready, parent;
    ready.value = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    parent.value = OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, GetCurrentProcessId());
    if (!guard->section.value || !guard->event.value || !ready.value || !parent.value) {
        fail(error, "cannot allocate persistent mode recovery handles"); return {};
    }
    guard->journal = static_cast<Journal*>(MapViewOfFile(guard->section.value, FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, sizeof(Journal)));
    if (!guard->journal) { fail(error, "cannot map persistent mode recovery record"); return {}; }
    *guard->journal = initial;
    if (!valid(*guard->journal)) { fail(error, "invalid persistent mode snapshot"); return {}; }
    const std::array<HANDLE, 6> originals = {parent.value, guard->section.value, ready.value,
        guard->event.value, guard->lease->handles()[0], store};
    const std::array<DWORD, 6> rights = {SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION,
        FILE_MAP_READ | FILE_MAP_WRITE, EVENT_MODIFY_STATE, SYNCHRONIZE, SYNCHRONIZE,
        GENERIC_READ | GENERIC_WRITE | DELETE | READ_CONTROL | WRITE_DAC | FILE_READ_ATTRIBUTES};
    std::array<Handle, 6> copies;
    std::array<HANDLE, 6> handles{};
    for (size_t i = 0; i < handles.size(); ++i) {
        if (!DuplicateHandle(GetCurrentProcess(), originals[i], GetCurrentProcess(), &copies[i].value, rights[i], TRUE, 0)) {
            fail(error, "cannot inherit persistent mode recovery handles"); return {};
        }
        handles[i] = copies[i].value;
    }
    std::wstring command = L"\"" + helper + L"\" --persistent-mode";
    for (HANDLE handle : handles) command += L" " + std::to_wstring(reinterpret_cast<uintptr_t>(handle));
    SIZE_T bytes = 0;
    InitializeProcThreadAttributeList(nullptr, 1, 0, &bytes);
    std::vector<BYTE> attributes(bytes);
    STARTUPINFOEXW startup{}; startup.StartupInfo.cb = sizeof(startup);
    startup.lpAttributeList = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attributes.data());
    if (!InitializeProcThreadAttributeList(startup.lpAttributeList, 1, 0, &bytes)) {
        fail(error, "cannot initialize persistent mode launcher"); return {};
    }
    const bool ready_attributes = UpdateProcThreadAttribute(startup.lpAttributeList, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
        handles.data(), handles.size() * sizeof(HANDLE), nullptr, nullptr) != FALSE;
    BOOL in_job = FALSE; IsProcessInJob(GetCurrentProcess(), nullptr, &in_job);
    PROCESS_INFORMATION process{};
    const bool started = ready_attributes && CreateProcessW(helper.c_str(), command.data(), nullptr, nullptr, TRUE,
        CREATE_NO_WINDOW | EXTENDED_STARTUPINFO_PRESENT | (in_job ? CREATE_BREAKAWAY_FROM_JOB : 0),
        nullptr, nullptr, &startup.StartupInfo, &process);
    const auto code = GetLastError();
    DeleteProcThreadAttributeList(startup.lpAttributeList);
    if (!started) {
        fail(error, "cannot launch persistent mode guardian (" + std::to_string(code) + ")");
        std::string retirement_error;
        if (!terminalize(store, Result::Unchanged, &retirement_error) && error && !retirement_error.empty())
            *error += "; cannot retire unused recovery journal: " + retirement_error;
        return {};
    }
    CloseHandle(process.hThread); guard->child.value = process.hProcess;
    HANDLE waits[] = {ready.value, guard->child.value};
    if (WaitForMultipleObjects(2, waits, FALSE, 5000) != WAIT_OBJECT_0) {
        fail(error, "persistent mode guardian did not acknowledge its snapshot"); return {};
    }
    return guard;
}
std::wstring helper_path() {
    wchar_t path[32768]{};
    const auto size = GetModuleFileNameW(nullptr, path, static_cast<DWORD>(std::size(path)));
    return !size || size == std::size(path) ? std::wstring() :
        (std::filesystem::path(path).parent_path() / L"chast-display-guard.exe").wstring();
}
} // namespace
bool decode_persistent_display_mode_semantics(const std::vector<uint8_t>& payload,
    PersistentDisplayModeSemantics& semantics, std::string* error) {
    semantics = {};
    if (error) error->clear();
    Journal journal{};
    if (!journal_from_disk(payload.data(), payload.size(), journal, error)) return false;
    const auto& snapshot = journal.snapshot;
    semantics.device = snapshot.device;
    semantics.monitor = snapshot.monitor;
    semantics.adapter = snapshot.adapter;
    for (size_t i = 0; i < semantics.original.size(); ++i) {
        semantics.original[i] = semantic_value(snapshot.original[i]);
        semantics.wanted[i] = semantic_value(snapshot.wanted[i]);
    }
    semantics.write_intent_mask = static_cast<uint32_t>(InterlockedCompareExchange(
        const_cast<volatile LONG*>(&journal.phase), 0, 0));
    semantics.skipped_mask = static_cast<uint32_t>(InterlockedCompareExchange(
        const_cast<volatile LONG*>(&journal.skipped), 0, 0));
    semantics.restored_mask = static_cast<uint32_t>(InterlockedCompareExchange(
        const_cast<volatile LONG*>(&journal.restored), 0, 0));
    semantics.outcome = InterlockedCompareExchange(const_cast<volatile LONG*>(&journal.outcome), 0, 0);
    semantics.retained = InterlockedCompareExchange(const_cast<volatile LONG*>(&journal.retained), 0, 0) != 0;
    return true;
}
bool observe_persistent_display_mode_planes(const PersistentDisplayModeSemantics& semantics,
    PersistentModeObservedPlanes& observed, std::string* error,
    std::shared_ptr<PersistentDisplayModeBackend> backend) {
    observed = {};
    if (error) error->clear();
    if (semantics.device.empty() || semantics.device.size() >= 256 ||
        semantics.monitor.empty() || semantics.monitor.size() >= 512 ||
        semantics.device.find(L'\0') != std::wstring::npos ||
        semantics.monitor.find(L'\0') != std::wstring::npos)
        return fail(error, "persistent mode observation has an invalid display identity");
    if (!backend) backend = std::make_shared<WindowsBackend>();

    Snapshot snapshot{};
    std::copy(semantics.device.begin(), semantics.device.end(), snapshot.device);
    std::copy(semantics.monitor.begin(), semantics.monitor.end(), snapshot.monitor);
    snapshot.adapter = semantics.adapter;
    const auto check_identity = [&]() {
        const auto result = identity(*backend, snapshot, error);
        if (result == Identity::Same) return true;
        if (result == Identity::Changed)
            fail(error, "persistent mode observation detected a changed monitor or adapter identity");
        else if (error && error->empty())
            *error = "persistent mode observation could not read the monitor identity";
        return false;
    };
    DEVMODEW samples[2][2]{};
    for (auto& sample : samples) {
        if (!check_identity() || !read_modes(*backend, snapshot, sample, error) || !check_identity())
            return false;
        for (const auto& mode : sample) {
            if (mode.dmFields & ~(mode_fields | layout_fields))
                return fail(error, "persistent mode observation contains unsupported mode fields");
        }
    }
    for (unsigned plane = 0; plane < 2; ++plane) {
        if (!same_mode(samples[0][plane], samples[1][plane]))
            return fail(error, "persistent mode observation changed between complete samples");
    }

    PersistentModeObservedPlanes candidate{};
    for (unsigned plane = 0; plane < 2; ++plane)
        candidate.planes[plane] = semantic_value(samples[1][plane]);
    observed = candidate;
    return true;
}
bool conditionally_write_persistent_display_mode_plane(
    const PersistentDisplayModeSemantics& semantics, uint32_t plane,
    const PersistentModeSemanticValue& precondition,
    const PersistentModeSemanticValue& target,
    PersistentModePlaneWriteResult& result, LONG* change_status,
    std::string* error, std::shared_ptr<PersistentDisplayModeBackend> backend) {
    result = PersistentModePlaneWriteResult::Rejected;
    if (change_status) *change_status = DISP_CHANGE_FAILED;
    if (error) error->clear();
    DEVMODEW expected_mode{}, target_mode{};
    if (plane > 1 || !mode_from_semantic_value(precondition, expected_mode) ||
        !mode_from_semantic_value(target, target_mode) || precondition.fields != target.fields)
        return fail(error, "conditional persistent mode write has an invalid plane or semantic target");
    if (!backend) backend = std::make_shared<WindowsBackend>();

    PersistentModeObservedPlanes before{};
    if (!observe_persistent_display_mode_planes(semantics, before, error, backend)) return false;
    if (before.planes[plane] == target) {
        result = PersistentModePlaneWriteResult::AlreadyTarget;
        if (error) error->clear();
        return true;
    }
    if (before.planes[plane] != precondition)
        return fail(error, "persistent mode plane no longer matches its recorded write precondition");

    const auto request = mode_request(target_mode);
    const DWORD flags = plane == 1 ? CDS_UPDATEREGISTRY | CDS_NORESET : 0;
    const LONG status = backend->change(semantics.device, request, flags);
    if (change_status) *change_status = status;

    PersistentModeObservedPlanes after{};
    if (!observe_persistent_display_mode_planes(semantics, after, error, backend)) {
        result = PersistentModePlaneWriteResult::Failed;
        return false;
    }
    if (after.planes[plane] == target) {
        result = PersistentModePlaneWriteResult::Submitted;
        if (error) error->clear();
        return true;
    }
    if (after.planes[plane] == precondition) {
        result = PersistentModePlaneWriteResult::Failed;
        if (error) *error = "persistent mode plane remains at its precondition after ChangeDisplaySettingsEx (result " +
            std::to_string(status) + ")";
        return false;
    }
    result = PersistentModePlaneWriteResult::Rejected;
    return fail(error, "persistent mode plane changed to an unapproved value during the conditional write");
}
bool set_persistent_display_mode(const std::wstring& device, const VirtualDisplayMode& wanted,
    const DisplayChangeLease& owner, std::string* error,
    std::shared_ptr<PersistentDisplayModeBackend> backend, const std::wstring& helper) {
    if (!backend) backend = std::make_shared<WindowsBackend>();
    if (error) error->clear();
    if (device.empty() || device.size() >= 256 || wanted.width < 640 || wanted.width > 7680 ||
        wanted.height < 480 || wanted.height > 4320 || wanted.refresh_hz > 1000)
        return fail(error, "invalid persistent virtual display mode");
    auto lease = owner.share_topology(error);
    if (!lease) return false;
    Snapshot snapshot;
    std::copy(device.begin(), device.end(), snapshot.device);
    PersistentModeIdentity target;
    if (!backend->identity(device, target, error)) return false;
    if (target.monitor.empty() || target.monitor.size() >= std::size(snapshot.monitor)) return fail(error, "invalid virtual monitor identity");
    std::copy(target.monitor.begin(), target.monitor.end(), snapshot.monitor); snapshot.adapter = target.adapter;
    if (!read_modes(*backend, snapshot, snapshot.original, error)) return false;
    DEVMODEW supported{};
    bool found = false;
    for (DWORD index = 0; index < 4096 && backend->query(device, index, supported, nullptr); ++index) {
        if (valid_mode(supported) && supported.dmBitsPerPel == 32 && !(supported.dmDisplayFlags & DM_INTERLACED) &&
            supported.dmPelsWidth == wanted.width && supported.dmPelsHeight == wanted.height &&
            (!wanted.refresh_hz || supported.dmDisplayFrequency == wanted.refresh_hz)) {
            for (unsigned plane = 0; plane < 2; ++plane) {
                snapshot.wanted[plane] = snapshot.original[plane];
                snapshot.wanted[plane].dmPelsWidth = supported.dmPelsWidth;
                snapshot.wanted[plane].dmPelsHeight = supported.dmPelsHeight;
                snapshot.wanted[plane].dmBitsPerPel = supported.dmBitsPerPel;
                snapshot.wanted[plane].dmDisplayFrequency = supported.dmDisplayFrequency;
            }
            // Enumeration uses the runtime orientation. The saved profile can
            // have a different orientation; retain it and rotate the dimensions.
            if ((snapshot.original[0].dmFields & DM_DISPLAYORIENTATION) &&
                (snapshot.original[1].dmFields & DM_DISPLAYORIENTATION) &&
                ((snapshot.original[0].dmDisplayOrientation ^ snapshot.original[1].dmDisplayOrientation) & 1))
                std::swap(snapshot.wanted[1].dmPelsWidth, snapshot.wanted[1].dmPelsHeight);
            found = true;
            if (wanted.refresh_hz || supported.dmDisplayFrequency == snapshot.original[0].dmDisplayFrequency) break;
        }
    }
    if (!found) return fail(error, "the virtual display does not offer the requested mode");
    DEVMODEW current[2]{};
    if (identity(*backend, snapshot, error) != Identity::Same || !read_modes(*backend, snapshot, current, error) ||
        identity(*backend, snapshot, error) != Identity::Same ||
        !same_mode(current[0], snapshot.original[0]) || !same_mode(current[1], snapshot.original[1]))
        return fail(error, "display changed while selecting the persistent mode");
    if (same_mode(current[0], snapshot.wanted[0]) && same_mode(current[1], snapshot.wanted[1])) return true;
    Journal initial; initial.snapshot = snapshot;
    Handle durable_store;
    durable_store.value = create_identified_display_recovery_store(display_persistent_mode_store_path(),
        DisplayRecoveryKind::PersistentMode, error);
    if (durable_store.value == INVALID_HANDLE_VALUE || !persist(initial, durable_store.value, error)) return false;
    const auto executable = helper.empty() ? helper_path() : helper;
    auto guard = start(initial, std::move(lease), durable_store.value, executable, error);
    if (!guard) return false;
    const auto failure = [&](const std::string& message) {
        std::string recovery;
        const bool complete = guard->finish(false, *backend, durable_store.value, &recovery);
        if (!complete && !guard->alive() && !guard->journal->retained) {
            // The parent fallback can also be refused. Keep the remaining
            // obligations in a new guardian before dropping this lease.
            std::string rearm_error;
            auto recovery_lease = guard->lease->share_topology(&rearm_error);
            Journal retry = *guard->journal; retry.outcome = 0;
            if (recovery_lease && !persist(retry, durable_store.value, &rearm_error)) recovery_lease.reset();
            auto replacement = recovery_lease ? start(retry, std::move(recovery_lease),
                durable_store.value, executable, &rearm_error) : nullptr;
            if (replacement) recovery = "persistent mode recovery continues in a replacement guardian";
            else recovery += "; cannot rearm persistent mode recovery: " + rearm_error;
            // Destruction signals recovery; inherited handles retain the
            // snapshot and topology exclusion after this function returns.
        }
        return fail(error, message + (recovery.empty() ? complete ? "" : "; recovery remains pending" : "; " + recovery));
    };
    for (unsigned plane = 0; plane < 2; ++plane) {
        if (!guard->alive()) return failure("persistent mode guardian exited before the operation");
        if (identity(*backend, snapshot, error) != Identity::Same || !read_modes(*backend, snapshot, current, error) ||
            identity(*backend, snapshot, error) != Identity::Same)
            return failure("cannot confirm persistent display mode ownership");
        for (unsigned p = 0; p < 2; ++p) {
            const auto& expected = p < plane ? snapshot.wanted[p] : snapshot.original[p];
            if (!same_mode(current[p], expected)) return failure("display changed before the persistent mode write");
        }
        if (same_mode(current[plane], snapshot.wanted[plane])) continue;
        if (!guard->alive()) return failure("persistent mode guardian exited before the write");
        InterlockedOr(&guard->journal->phase, LONG(1u << plane));
        if (!persist(*guard->journal, durable_store.value, error))
            return failure("cannot persist the persistent mode write intent");
        auto change = mode_request(snapshot.wanted[plane]);
        const LONG result = backend->change(device, change, plane ? CDS_UPDATEREGISTRY | CDS_NORESET : 0);
        if (result != DISP_CHANGE_SUCCESSFUL) return failure("persistent display mode write failed (" + std::to_string(result) + ")");
        if (identity(*backend, snapshot, error) != Identity::Same || !read_modes(*backend, snapshot, current, error) ||
            identity(*backend, snapshot, error) != Identity::Same)
            return failure("cannot read back the persistent display mode");
        for (unsigned p = 0; p < 2; ++p) {
            const auto& expected = p <= plane ? snapshot.wanted[p] : snapshot.original[p];
            if (!same_mode(current[p], expected)) return failure("persistent display mode did not match its recorded request");
        }
    }
    if (!guard->finish(true, *backend, durable_store.value, error)) {
        if (!guard->journal->retained) return failure("persistent mode guardian exited before commit");
        return false;
    }
    return true;
}

int run_persistent_display_mode_guard(int argc, wchar_t** argv, std::shared_ptr<PersistentDisplayModeBackend> backend) {
    if (argc != 8 || std::wstring(argv[1]) != L"--persistent-mode") return 2;
    std::array<Handle, 6> handles;
    for (size_t i = 0; i < handles.size(); ++i) if (!parse_handle(argv[i + 2], &handles[i].value)) return 2;
    DWORD parent_session = 0, own_session = 0;
    const auto parent_pid = GetProcessId(handles[0].value);
    if (!parent_pid || !ProcessIdToSessionId(parent_pid, &parent_session) ||
        !ProcessIdToSessionId(GetCurrentProcessId(), &own_session) || parent_session != own_session) return 2;
    if (GetFileType(handles[5].value) != FILE_TYPE_DISK) return 2;
    auto* journal = static_cast<Journal*>(MapViewOfFile(handles[1].value, FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, sizeof(Journal)));
    if (!journal) return 3;
    struct Unmap { void* value; ~Unmap() { UnmapViewOfFile(value); } } unmap{journal};
    if (!valid(*journal)) return 3;
    Journal persisted{};
    bool partial = false;
    if (!load_mode_journal(handles[5].value, persisted, &partial, nullptr) || partial ||
        !same_journal(persisted, *journal)) return 3;
    if (!SetEvent(handles[2].value)) return 4;
    HANDLE waits[] = {handles[0].value, handles[3].value};
    const auto trigger = WaitForMultipleObjects(2, waits, FALSE, INFINITE);
    if (trigger != WAIT_OBJECT_0 && trigger != WAIT_OBJECT_0 + 1) return 4;
    if (!backend) backend = std::make_shared<WindowsBackend>();
    for (;;) {
        std::vector<DisplayTopologyRecord> records;
        if (!load_display_topology_records(handles[5].value, records, &partial, nullptr) || records.empty()) return 5;
        if (records.back().kind == DisplayTopologyRecordKind::Terminal) {
            if (records.back().payload.size() != sizeof(int32_t)) return 5;
            int32_t value = -1;
            std::memcpy(&value, records.back().payload.data(), sizeof(value));
            if (value < LONG(Result::Restored) || value > LONG(Result::Retained)) return 5;
            const auto completed = static_cast<Result>(value);
            if (terminalize(handles[5].value, completed, nullptr)) return 10 + value;
            Sleep(500);
            continue;
        }
        if (records.back().kind != DisplayTopologyRecordKind::PersistentMode ||
            !journal_from_disk(records.back().payload.data(), records.back().payload.size(), persisted, nullptr) ||
            !same_snapshot(persisted.snapshot, journal->snapshot) ||
            !validate_display_recovery_context(records, DisplayRecoveryKind::PersistentMode, nullptr)) return 5;
        InterlockedExchange(&journal->phase, InterlockedCompareExchange(&persisted.phase, 0, 0));
        InterlockedExchange(&journal->retained, InterlockedCompareExchange(&persisted.retained, 0, 0));
        InterlockedExchange(&journal->outcome, InterlockedCompareExchange(&persisted.outcome, 0, 0));
        InterlockedExchange(&journal->skipped, InterlockedCompareExchange(&persisted.skipped, 0, 0));
        InterlockedExchange(&journal->restored, InterlockedCompareExchange(&persisted.restored, 0, 0));
        const auto result = recover(*journal, *backend, nullptr);
        if (result != Result::Pending) {
            InterlockedExchange(&journal->outcome, LONG(result));
            if (terminalize(handles[5].value, result, nullptr)) return 10 + int(result);
        } else if (!same_journal(persisted, *journal)) {
            persist(*journal, handles[5].value, nullptr);
        }
        Sleep(500);
    }
}

PersistentModeRecoveryResult recover_persistent_display_mode_state(std::string* error) {
    return recover_persistent_display_mode_state_at(display_persistent_mode_store_path(), error);
}

PersistentModeRecoveryResult finish_completed_persistent_display_mode_recovery(std::string* error) {
    return recover_persistent_display_mode_state_at(display_persistent_mode_store_path(), error, {}, true);
}

PersistentModeRecoveryResult recover_persistent_display_mode_state_at(const std::wstring& path,
    std::string* error, std::shared_ptr<PersistentDisplayModeBackend> backend, bool terminal_only) {
    if (error) error->clear();
    if (path.empty()) {
        fail(error, "persistent mode journal location is unavailable");
        return PersistentModeRecoveryResult::Failed;
    }
    const DWORD attributes = GetFileAttributesW(path.c_str());
    if (attributes == INVALID_FILE_ATTRIBUTES) {
        const DWORD code = GetLastError();
        if (code == ERROR_FILE_NOT_FOUND || code == ERROR_PATH_NOT_FOUND)
            return PersistentModeRecoveryResult::Unchanged;
        fail(error, "cannot inspect persistent mode recovery journal (" + std::to_string(code) + ")");
        return PersistentModeRecoveryResult::Failed;
    }
    Handle store;
    store.value = open_display_topology_store(path, error);
    if (store.value == INVALID_HANDLE_VALUE) return PersistentModeRecoveryResult::Failed;
    std::vector<DisplayTopologyRecord> records;
    bool partial = false;
    if (!load_display_topology_records(store.value, records, &partial, error) || records.empty())
        return PersistentModeRecoveryResult::Failed;
    DisplayRecoveryIdentity identity;
    bool identified = false;
    if (!read_display_recovery_identity(records, DisplayRecoveryKind::PersistentMode, identity, identified, error))
        return PersistentModeRecoveryResult::Failed;
    if (terminal_only && (partial || records.back().kind != DisplayTopologyRecordKind::Terminal)) {
        fail(error, "persistent mode recovery still requires its own evidence or action; only complete terminal metadata can be coordinated");
        return PersistentModeRecoveryResult::Failed;
    }
    if (records.back().kind == DisplayTopologyRecordKind::Terminal) {
        if (records.back().payload.size() != sizeof(int32_t)) {
            fail(error, "persistent mode terminal result has an unsupported size");
            return PersistentModeRecoveryResult::Failed;
        }
        int32_t value = -1;
        std::memcpy(&value, records.back().payload.data(), sizeof(value));
        Result completed{};
        if (!terminal_result(value, completed, error) || !terminalize(store.value, completed, error))
            return PersistentModeRecoveryResult::Failed;
        return public_result(completed);
    }
    if (records.back().kind != DisplayTopologyRecordKind::PersistentMode) {
        fail(error, "persistent mode journal has an unexpected record type");
        return PersistentModeRecoveryResult::Failed;
    }
    Journal journal{};
    if (!journal_from_disk(records.back().payload.data(), records.back().payload.size(), journal, error))
        return PersistentModeRecoveryResult::Failed;
    if (!validate_display_recovery_context(records, DisplayRecoveryKind::PersistentMode, error))
        return PersistentModeRecoveryResult::Failed;
    std::string lease_error;
    auto lease = DisplayChangeLease::topology_for_recovery(&lease_error);
    if (!lease) { if (error) *error = lease_error; return PersistentModeRecoveryResult::Failed; }
    if (!backend) backend = std::make_shared<WindowsBackend>();
    const auto result = InterlockedCompareExchange(&journal.retained, 0, 0)
        ? Result::Retained : recover(journal, *backend, error);
    if (result == Result::Pending) {
        persist(journal, store.value, nullptr);
        return PersistentModeRecoveryResult::Failed;
    }
    if (!terminalize(store.value, result, error)) return PersistentModeRecoveryResult::Failed;
    if (result != Result::Skipped && error) error->clear();
    return public_result(result);
}
} // namespace chast
