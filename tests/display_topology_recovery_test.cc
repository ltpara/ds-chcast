// Compile the production topology backend with an in-memory CCD boundary.
// None of these tests calls the real SetDisplayConfig or a display driver.
#define NOMINMAX
#include <windows.h>
#include "win/display_topology.h"
#include "win/display_installer.h"
#include "win/display_growth.h"
#include "win/display_recovery_semantics.h"
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <functional>
#include <stdexcept>
#include <chrono>
#include <filesystem>
#include "display_recovery_identity_fixture.h"

namespace {
using chast::display_topology::Snapshot;
Snapshot attachment_available();
Snapshot test_current, test_available;
int writes = 0, failures = 0;
bool query_failed = false, write_failed = false, strict_failed = false;
bool identity_failed = false, replaced_identity = false;
std::function<void(Snapshot&)> after_write;
struct TestPacked {
    UINT paths = 0, modes = 0;
    DISPLAYCONFIG_PATH_INFO path[64]{};
    DISPLAYCONFIG_MODE_INFO mode[256]{};
};
struct TestShared {
    TestPacked active, all;
    volatile LONG ready = 0, failed = 0, guard_pid = 0, write_count = 0, restore_attempts = 0;
    volatile LONG deny_restore = 0, replacement = 0;
    volatile LONG raw_creations = 0, guardian_starts = 0;
    volatile LONG installer_release = 0, installer_pid = 0;
    volatile LONG pnp_count = 0, pnp_error = 0;
    volatile LONG deny_parent_restore = 0, launch_attempts = 0, deny_relaunch = 0;
    volatile LONG hold_replacement = 0, release_replacement = 0;
    volatile LONG fail_replacement_startup = 0;
    volatile LONG hold_initial_startup = 0;
    volatile LONG owner_pid = 0;
    char owner_error[512]{};
    LONG crash_stage = 0;
};
TestShared* test_shared = nullptr;
HANDLE test_mutex = nullptr;
bool test_owner = false;
std::wstring topology_test_store_root() {
    wchar_t temp[MAX_PATH]{};
    const DWORD size = GetTempPathW(static_cast<DWORD>(std::size(temp)), temp);
    return !size || size >= std::size(temp) ? std::wstring() :
        (std::filesystem::path(temp) / (L"chast-topology-store-" +
            std::to_wstring(GetCurrentProcessId()))).wstring();
}
struct TopologyStoreCleanup {
    std::wstring root;
    std::wstring previous_local_app_data;
    bool had_local_app_data = false;
    bool create() {
        root = topology_test_store_root();
        if (root.empty()) return false;
        if (!CreateDirectoryW(root.c_str(), nullptr) && GetLastError() != ERROR_ALREADY_EXISTS) {
            const DWORD code = GetLastError();
            std::printf("topology test directory %ls error=%lu\n", root.c_str(), code);
            return false;
        }
        wchar_t previous[MAX_PATH]{};
        const DWORD previous_size = GetEnvironmentVariableW(L"LOCALAPPDATA", previous,
                                                              static_cast<DWORD>(std::size(previous)));
        if (previous_size && previous_size < std::size(previous)) {
            previous_local_app_data.assign(previous, previous_size);
            had_local_app_data = true;
        }
        return SetEnvironmentVariableW(L"LOCALAPPDATA", root.c_str()) != FALSE;
    }
    ~TopologyStoreCleanup() {
        if (root.empty()) return;
        const auto state = std::filesystem::path(root) / L"Chast" / L"DisplayRecovery";
        WIN32_FIND_DATAW entry{};
        const auto pattern = (state / L"display-topology-*").wstring();
        HANDLE find = FindFirstFileW(pattern.c_str(), &entry);
        if (find != INVALID_HANDLE_VALUE) {
            do {
                if (!(entry.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) &&
                    !(entry.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT))
                    DeleteFileW((state / entry.cFileName).c_str());
            } while (FindNextFileW(find, &entry));
            FindClose(find);
        }
        RemoveDirectoryW(state.c_str());
        RemoveDirectoryW((state.parent_path()).c_str());
        RemoveDirectoryW(root.c_str());
        SetEnvironmentVariableW(L"LOCALAPPDATA",
            had_local_app_data ? previous_local_app_data.c_str() : nullptr);
    }
};
struct TestLock {
    TestLock() { if (test_mutex) WaitForSingleObject(test_mutex, INFINITE); }
    ~TestLock() { if (test_mutex) ReleaseMutex(test_mutex); }
};
Snapshot unpack_test(const TestPacked& value) {
    Snapshot out;
    out.paths.assign(value.path, value.path + value.paths);
    out.modes.assign(value.mode, value.mode + value.modes);
    return out;
}
void pack_test(const Snapshot& value, TestPacked& out) {
    out.paths = static_cast<UINT>(value.paths.size()); out.modes = static_cast<UINT>(value.modes.size());
    std::copy(value.paths.begin(), value.paths.end(), out.path);
    std::copy(value.modes.begin(), value.modes.end(), out.mode);
}
Snapshot read_test(UINT flags) {
    TestLock lock;
    return test_shared ? unpack_test(flags == QDC_ALL_PATHS ? test_shared->all : test_shared->active)
                       : flags == QDC_ALL_PATHS ? test_available : test_current;
}
void check(bool value, const char* message) {
    std::printf("%s %s\n", value ? "ok  " : "FAIL", message);
    if (!value) ++failures;
}
LONG WINAPI sizes(UINT flags, UINT* paths, UINT* modes) {
    if (query_failed) return ERROR_ACCESS_DENIED;
    const auto state = read_test(flags);
    *paths = static_cast<UINT>(state.paths.size());
    *modes = static_cast<UINT>(state.modes.size());
    return ERROR_SUCCESS;
}
LONG WINAPI query(UINT flags, UINT* paths, DISPLAYCONFIG_PATH_INFO* path,
                  UINT* modes, DISPLAYCONFIG_MODE_INFO* mode, DISPLAYCONFIG_TOPOLOGY_ID*) {
    if (query_failed) return ERROR_ACCESS_DENIED;
    const auto state = read_test(flags);
    if (*paths < state.paths.size() || *modes < state.modes.size()) return ERROR_INSUFFICIENT_BUFFER;
    std::copy(state.paths.begin(), state.paths.end(), path);
    std::copy(state.modes.begin(), state.modes.end(), mode);
    *paths = static_cast<UINT>(state.paths.size()); *modes = static_cast<UINT>(state.modes.size());
    return ERROR_SUCCESS;
}
LONG WINAPI device(DISPLAYCONFIG_DEVICE_INFO_HEADER* header) {
    if (identity_failed) return ERROR_ACCESS_DENIED;
    if (header->type != DISPLAYCONFIG_DEVICE_INFO_GET_TARGET_NAME) return ERROR_NOT_SUPPORTED;
    auto* name = reinterpret_cast<DISPLAYCONFIG_TARGET_DEVICE_NAME*>(header);
    const auto identity = (header->id >= 50 ? L"VIRTUAL#test-" : L"MONITOR#test-") + std::to_wstring(header->adapterId.LowPart) + L"-" +
        std::to_wstring(header->id) + ((test_shared && test_shared->replacement) || replaced_identity ? L"-replaced" : L"");
    wcscpy_s(name->monitorDevicePath, identity.c_str());
    return ERROR_SUCCESS;
}
LONG WINAPI apply(UINT paths, DISPLAYCONFIG_PATH_INFO* path, UINT modes,
                  DISPLAYCONFIG_MODE_INFO* mode, UINT flags) {
    ++writes;
    check((flags & SDC_SAVE_TO_DATABASE) == 0, "restoration never persists display settings");
    Snapshot requested;
    requested.paths.assign(path, path + paths); requested.modes.assign(mode, mode + modes);
    // Model CCD selecting a concrete signal timing for a source-only attach request.
    const auto available = read_test(QDC_ALL_PATHS);
    for (auto& output : requested.paths) if (output.targetInfo.modeInfoIdx == DISPLAYCONFIG_PATH_MODE_IDX_INVALID) {
        const auto found = std::find_if(available.paths.begin(), available.paths.end(), [&](const auto& candidate) {
            return candidate.targetInfo.id == output.targetInfo.id;
        });
        if (found == available.paths.end() || found->targetInfo.modeInfoIdx >= available.modes.size()) return ERROR_INVALID_PARAMETER;
        output.targetInfo.modeInfoIdx = static_cast<UINT>(requested.modes.size());
        requested.modes.push_back(available.modes[found->targetInfo.modeInfoIdx]);
    }
    if (test_shared) {
        if (test_owner && test_shared->deny_parent_restore) return ERROR_GEN_FAILURE;
        if (test_owner && test_shared->crash_stage == 1) {
            InterlockedExchange(&test_shared->ready, 1); Sleep(INFINITE);
        }
        if (!test_owner) {
            InterlockedIncrement(&test_shared->restore_attempts);
            if (test_shared->deny_restore) return ERROR_GEN_FAILURE;
        }
        {
            TestLock lock;
            pack_test(requested, test_shared->active); InterlockedIncrement(&test_shared->write_count);
        }
        if (test_owner && test_shared->crash_stage == 2) {
            InterlockedExchange(&test_shared->ready, 1); Sleep(INFINITE);
        }
        return ERROR_SUCCESS;
    }
    if (write_failed || (strict_failed && !(flags & SDC_ALLOW_CHANGES))) return ERROR_GEN_FAILURE;
    test_current = requested;
    if (after_write) after_write(test_current);
    return ERROR_SUCCESS;
}
BOOL WINAPI signal_event(HANDLE event) {
    if (test_shared && test_owner && test_shared->crash_stage == 3) {
        InterlockedExchange(&test_shared->ready, 1); Sleep(INFINITE);
    }
    if (test_shared && test_owner && test_shared->crash_stage == 5) {
        test_shared->crash_stage = 0;
        HANDLE guardian = OpenProcess(PROCESS_TERMINATE | SYNCHRONIZE, FALSE, test_shared->guard_pid);
        if (guardian) { TerminateProcess(guardian, 0); WaitForSingleObject(guardian, 3000); CloseHandle(guardian); }
    }
    return SetEvent(event);
}
BOOL WINAPI launch_topology_guard(LPCWSTR app, LPWSTR command, LPSECURITY_ATTRIBUTES process_security,
    LPSECURITY_ATTRIBUTES thread_security, BOOL inherit, DWORD flags, LPVOID environment,
    LPCWSTR directory, LPSTARTUPINFOW startup, LPPROCESS_INFORMATION process) {
    if (test_shared && test_owner) {
        const LONG attempt = InterlockedIncrement(&test_shared->launch_attempts);
        if (attempt > 1 && test_shared->deny_relaunch) { SetLastError(ERROR_ACCESS_DENIED); return FALSE; }
    }
    return CreateProcessW(app, command, process_security, thread_security, inherit, flags, environment, directory, startup, process);
}
Snapshot desktop() {
    Snapshot result;
    for (UINT i = 0; i < 2; ++i) {
        DISPLAYCONFIG_MODE_INFO source{}, target{};
        source.infoType = DISPLAYCONFIG_MODE_INFO_TYPE_SOURCE; source.id = i + 10; source.adapterId = {1, 0};
        source.sourceMode = {1920, 1080, DISPLAYCONFIG_PIXELFORMAT_32BPP, {static_cast<LONG>(i * 1920), 0}};
        target.infoType = DISPLAYCONFIG_MODE_INFO_TYPE_TARGET; target.id = i + 20; target.adapterId = {1, 0};
        auto& signal = target.targetMode.targetVideoSignalInfo;
        signal.pixelRate = 148500000; signal.hSyncFreq = {67500, 1}; signal.vSyncFreq = {60, 1};
        signal.activeSize = {1920, 1080}; signal.totalSize = {2200, 1125};
        signal.scanLineOrdering = DISPLAYCONFIG_SCANLINE_ORDERING_PROGRESSIVE;
        DISPLAYCONFIG_PATH_INFO path{};
        path.flags = DISPLAYCONFIG_PATH_ACTIVE;
        path.sourceInfo.adapterId = source.adapterId; path.sourceInfo.id = source.id; path.sourceInfo.modeInfoIdx = 2 * i;
        path.targetInfo.adapterId = target.adapterId; path.targetInfo.id = target.id; path.targetInfo.modeInfoIdx = 2 * i + 1;
        path.targetInfo.rotation = DISPLAYCONFIG_ROTATION_IDENTITY; path.targetInfo.scaling = DISPLAYCONFIG_SCALING_IDENTITY;
        path.targetInfo.refreshRate = {60, 1}; path.targetInfo.targetAvailable = TRUE;
        path.targetInfo.scanLineOrdering = DISPLAYCONFIG_SCANLINE_ORDERING_PROGRESSIVE;
        result.paths.push_back(path); result.modes.push_back(source); result.modes.push_back(target);
    }
    return result;
}
void reset() {
    test_current = desktop(); test_available = test_current; writes = 0;
    query_failed = write_failed = strict_failed = identity_failed = replaced_identity = false; after_write = {};
}
}

namespace chast {
VirtualDisplayProbe memory_growth_probe() {
    VirtualDisplayProbe probe;
    probe.platform_supported = probe.adapter_present = probe.service_registered = true;
    probe.adapter_instances = {L"root\\usbmmidd\\test"};
    probe.active_monitors = test_shared ? test_shared->pnp_count : 0;
    for (uint32_t i = 0; i < probe.active_monitors; ++i)
        probe.monitor_instances.push_back(L"monitor\\memory" + std::to_wstring(i));
    if (test_shared && test_shared->pnp_error) probe.scan_error = "simulated incomplete PnP scan";
    return probe;
}
bool test_growth_ready(DisplayGrowthJournal& journal, std::string* error) {
    return display_growth_ready(journal, error, memory_growth_probe,
        [](const std::vector<std::wstring>& added, std::string* detail) {
            const auto current = read_test(QDC_ONLY_ACTIVE_PATHS);
            for (const auto& id : added) {
                const bool present = std::any_of(current.paths.begin(), current.paths.end(), [&](const auto& path) {
                    return path.targetInfo.id >= 50 && id == L"monitor\\memory" + std::to_wstring(path.targetInfo.id - 50);
                });
                if (!present) { if (detail) *detail = "simulated delayed active target"; return false; }
            }
            return true;
        },
        [](const std::vector<std::wstring>& removed, std::string* detail) {
            const auto current = read_test(QDC_ONLY_ACTIVE_PATHS);
            for (const auto& id : removed) {
                const bool present = std::any_of(current.paths.begin(), current.paths.end(), [&](const auto& path) {
                    return path.targetInfo.id >= 50 && id == L"monitor\\memory" + std::to_wstring(path.targetInfo.id - 50);
                });
                if (present) { if (detail) *detail = "simulated removed target remains active"; return false; }
            }
            return true;
        });
}
bool memory_targets(const std::vector<std::wstring>& ids, bool should_be_active, std::string* error) {
    const auto current = read_test(QDC_ONLY_ACTIVE_PATHS);
    for (const auto& id : ids) {
        const auto marker = id.rfind(L"memory");
        if (marker == std::wstring::npos) { if (error) *error = "unknown memory monitor identity"; return false; }
        const auto suffix = id.substr(marker + 6);
        const auto target = 50u + static_cast<UINT>(std::stoul(suffix));
        const bool present = std::any_of(current.paths.begin(), current.paths.end(), [&](const auto& path) {
            return path.targetInfo.id == target;
        });
        if (present != should_be_active) {
            if (error) *error = should_be_active ? "simulated target has not attached" : "simulated removed target remains active";
            return false;
        }
    }
    return true;
}
bool test_virtual_identity(const std::wstring& identity) { return identity.starts_with(L"VIRTUAL#"); }
VirtualDisplayProbe test_virtual_probe() { VirtualDisplayProbe p; p.platform_supported = p.adapter_present = true; return p; }
class TestProvider final : public VirtualDisplayProvider {
public:
    VirtualDisplayProviderKind kind() const override { return VirtualDisplayProviderKind::Usbmmidd; }
    VirtualDisplayStatus status() const override {
        VirtualDisplayStatus value; value.state = VirtualDisplayState::Installed; return value;
    }
    std::vector<VirtualDisplayMode> modes() const override { return usbmmidd_default_modes(); }
    bool install(std::string*, const chast::DisplayChangeLease* = nullptr) override { return false; }
    bool uninstall(std::string*, const chast::DisplayChangeLease* = nullptr) override { return false; }
    bool set_monitor_count(uint32_t, std::string* error, const DisplayChangeLease* owner, bool attach) override {
        if (!owner || attach) { if (error) *error = "outer guardian did not retain attachment ownership"; return false; }
        if (test_shared) InterlockedIncrement(&test_shared->raw_creations);
        return true;
    }
    bool select_mode(const VirtualDisplayMode&, std::string*, const DisplayChangeLease*) override { return false; }
};
std::unique_ptr<VirtualDisplayProvider> test_make_provider(VirtualDisplayProviderKind, const std::wstring&) {
    return std::make_unique<TestProvider>();
}
bool test_install_record(VirtualDisplayInstallRecord* record) { record->owned = true; return true; }
}
#define is_usbmmidd_monitor test_virtual_identity
#define probe_virtual_display test_virtual_probe
#define make_virtual_display_provider test_make_provider
#define read_install_record test_install_record
#define GetDisplayConfigBufferSizes ::sizes
#define QueryDisplayConfig ::query
#define DisplayConfigGetDeviceInfo ::device
#define SetDisplayConfig ::apply
#define SetEvent ::signal_event
#define display_growth_ready test_growth_ready
#define CreateProcessW ::launch_topology_guard
#include "../src/win/display_privacy.cc"
#undef CreateProcessW
#undef display_growth_ready
#undef GetDisplayConfigBufferSizes
#undef QueryDisplayConfig
#undef DisplayConfigGetDeviceInfo
#undef SetDisplayConfig
#undef SetEvent
#undef is_usbmmidd_monitor
#undef probe_virtual_display
#undef make_virtual_display_provider
#undef read_install_record

int unit_tests() {
    using chast::TopologyRestore;
    const auto armed = [] {
        auto data = std::make_unique<chast::RecoveryData>();
        check(chast::initialize(*data, test_current, nullptr), "arm recovery against memory display identities");
        return data;
    };
    const auto change = [](chast::RecoveryData& data) {
        auto wanted = test_current; wanted.paths.resize(1); wanted.modes[0].sourceMode.width = 1280;
        check(chast::apply_recorded(data, wanted, nullptr), "apply recorded temporary topology");
    };
    {
        reset();
        auto data = armed();
        const auto encode_recovery = [](const chast::RecoveryData& value) {
            std::vector<uint8_t> bytes(sizeof(value));
            std::memcpy(bytes.data(), &value, sizeof(value));
            return bytes;
        };
        chast::DisplayPrivacyRecoverySemantics topology;
        auto bytes = encode_recovery(*data);
        check(chast::decode_display_privacy_recovery_semantics(bytes, topology, nullptr) &&
              topology.format_version == 6 && topology.original.layout.paths.size() == 2 &&
              topology.original.monitor_interfaces[0] == L"MONITOR#test-1-20" &&
              topology.selected.expected.layout.paths.size() == 2 && !topology.selected.has_pending,
              "decode CVD6 original and expected CCD outputs as semantic evidence, not a chosen target");

        auto pending_version = *chast::version(*data);
        pending_version.has_pending = 1;
        pending_version.pending = pending_version.expected;
        pending_version.output_delta = -1;
        check(chast::publish(*data, pending_version), "publish an isolated CVD6 pending snapshot fixture");
        bytes = encode_recovery(*data);
        check(chast::decode_display_privacy_recovery_semantics(bytes, topology, nullptr) &&
              topology.selected.has_pending && topology.selected.pending.layout.paths.size() == 2 &&
              topology.selected.output_delta == -1,
              "decode CVD6 pending as progress evidence while retaining original as its distinct target");

        auto truncated = bytes; truncated.pop_back();
        topology.format_version = 99;
        check(!chast::decode_display_privacy_recovery_semantics(truncated, topology, nullptr) &&
              topology.format_version == 0, "reject truncated CVD6 and clear partial semantic output");
        auto legacy = *data; legacy.magic = 0x43564435;
        check(!chast::decode_display_privacy_recovery_semantics(encode_recovery(legacy), topology, nullptr),
              "reject CVD5 as insufficient evidence for coordinated recovery");
        auto ambiguous = *data;
        std::copy(std::begin(ambiguous.original.monitor[0]), std::end(ambiguous.original.monitor[0]),
            ambiguous.original.monitor[1]);
        check(!chast::decode_display_privacy_recovery_semantics(encode_recovery(ambiguous), topology, nullptr),
              "reject duplicate CVD6 monitor-interface identities as ambiguous");
        check(chast::decode_display_privacy_recovery_semantics(bytes, topology, nullptr),
              "reload valid CVD6 semantics after negative decoder cases");

        chast::DisplayUninstallTopology uninstall;
        uninstall.desktop.owner_sid = "S-1-5-21-1-2-3-1001";
        uninstall.desktop.session_id = 1;
        uninstall.desktop.authentication_id = 42;
        uninstall.desktop.boot_id = 8;
        uninstall.desktop.has_boot_id = true;
        uninstall.layout = test_current;
        uninstall.interfaces = {L"monitor#test-1-20", L"monitor#test-1-21"};
        uninstall.instances = {L"monitor\\instance-20", L"monitor\\instance-21"};
        std::vector<uint8_t> uninstall_bytes;
        check(chast::encode_display_uninstall_topology(uninstall, uninstall_bytes, nullptr),
              "encode an isolated CUT2 baseline with exact CCD/interface/PnP associations");
        chast::DisplayUninstallTopology decoded_uninstall;
        check(chast::decode_display_uninstall_topology(uninstall_bytes, decoded_uninstall, nullptr),
              "decode the canonical CUT2 output mapping fixture");
        chast::PersistentDisplayModeSemantics mode;
        mode.device = L"\\\\.\\DISPLAY1";
        mode.monitor = L"MONITOR#test-1-20";
        mode.adapter = {1, 0};
        mode.original[0].fields = DM_PELSWIDTH | DM_PELSHEIGHT | DM_DISPLAYFREQUENCY | DM_BITSPERPEL;
        mode.original[0].width = 1920;
        mode.original[0].height = 1080;
        mode.original[0].refresh_hz = 60;
        mode.original[0].bits_per_pixel = 32;
        auto baseline_mapping = chast::map_persistent_mode_output_to_uninstall(mode, decoded_uninstall);
        check(baseline_mapping.classification == chast::DisplayRecoveryOutputMappingClass::UniqueBaselineMatch &&
              baseline_mapping.uninstall_output_index == 0 &&
              baseline_mapping.monitor_instance == L"monitor\\instance-20" &&
              baseline_mapping.target_adapter.LowPart == 1 && baseline_mapping.target_id == 20,
              "map a selected CPM1 output to CUT2 without requiring any CVD6 transaction");
        auto missing_baseline_mode = mode;
        missing_baseline_mode.monitor = L"monitor#not-in-baseline";
        baseline_mapping = chast::map_persistent_mode_output_to_uninstall(missing_baseline_mode, decoded_uninstall);
        check(baseline_mapping.classification == chast::DisplayRecoveryOutputMappingClass::ModeOutputMissingFromUninstallBaseline,
              "classify a CPM1 monitor absent from CUT2 without fabricating a CVD6 snapshot");
        auto wrong_baseline_adapter = mode;
        ++wrong_baseline_adapter.adapter.LowPart;
        baseline_mapping = chast::map_persistent_mode_output_to_uninstall(wrong_baseline_adapter, decoded_uninstall);
        check(baseline_mapping.classification == chast::DisplayRecoveryOutputMappingClass::IdentityConflict,
              "reject a CPM1 adapter LUID that conflicts with the matched CUT2 monitor interface");
        auto ambiguous_baseline = decoded_uninstall;
        ambiguous_baseline.interfaces[1] = ambiguous_baseline.interfaces[0];
        baseline_mapping = chast::map_persistent_mode_output_to_uninstall(mode, ambiguous_baseline);
        check(baseline_mapping.classification == chast::DisplayRecoveryOutputMappingClass::Ambiguous,
              "reject a duplicated CUT2 interface rather than resolving CPM1 identity by array order");

        auto mapping = chast::map_persistent_mode_output(mode, decoded_uninstall, topology);
        check(mapping.classification == chast::DisplayRecoveryOutputMappingClass::UniqueOutputMatch &&
              mapping.uninstall_output_index == 0 && mapping.monitor_instance == L"monitor\\instance-20",
              "cross-check the unique CPM1-to-CUT2 mapping against the selected CVD6 output identities");
        auto source_only = topology;
        source_only.selected.expected.layout.paths[0].targetInfo.modeInfoIdx = DISPLAYCONFIG_PATH_MODE_IDX_INVALID;
        mapping = chast::map_persistent_mode_output(mode, decoded_uninstall, source_only);
        check(mapping.classification == chast::DisplayRecoveryOutputMappingClass::UniqueOutputMatch,
              "identity mapping accepts a valid CVD6 source-only request with no selected target timing");
        const auto compare_layout = [&](const chast::DisplayPrivacyTopologySemantics& candidate,
            const chast::PersistentDisplayModeSemantics& persistent) {
            return chast::assess_persistent_runtime_mode_compatibility(persistent, decoded_uninstall,
                mapping, candidate.monitor_interfaces[0], candidate.layout.paths[0], candidate.layout.modes);
        };
        auto compatibility = compare_layout(topology.original, mode);
        check(compatibility.classification == chast::DisplayRecoveryModeCompatibilityClass::Compatible &&
              !compatibility.conflicting_fields && !compatibility.unverified_fields,
              "exact CPM1 runtime size, depth and integral refresh agree with the mapped CVD6 target");
        compatibility = chast::assess_persistent_runtime_mode_compatibility(mode, decoded_uninstall, mapping,
            decoded_uninstall.interfaces[0], decoded_uninstall.layout.paths[0], decoded_uninstall.layout.modes);
        check(compatibility.classification == chast::DisplayRecoveryModeCompatibilityClass::Compatible,
              "the same CPM1 runtime mode agrees with the exact CUT2 baseline target");
        auto rotated_mode = mode;
        rotated_mode.original[0].fields |= DM_POSITION | DM_DISPLAYORIENTATION;
        rotated_mode.original[0].position_x = -1280;
        rotated_mode.original[0].orientation = DMDO_90;
        auto rotated_layout = topology.original;
        rotated_layout.layout.paths[0].targetInfo.rotation = DISPLAYCONFIG_ROTATION_ROTATE90;
        rotated_layout.layout.modes[rotated_layout.layout.paths[0].sourceInfo.modeInfoIdx].sourceMode.position = {1280, 0};
        compatibility = compare_layout(rotated_layout, rotated_mode);
        check(compatibility.classification == chast::DisplayRecoveryModeCompatibilityClass::Compatible,
              "CPM1 runtime compatibility ignores rotation and source position it does not write");
        compatibility = compare_layout(source_only.selected.expected, mode);
        check(compatibility.classification == chast::DisplayRecoveryModeCompatibilityClass::Compatible,
              "an explicit integer path refresh remains comparable when CVD6 leaves signal timing unselected");
        auto different_expected = topology.selected.expected;
        different_expected.layout.modes[different_expected.layout.paths[0].sourceInfo.modeInfoIdx].sourceMode.width = 1600;
        compatibility = compare_layout(different_expected, mode);
        check(compatibility.classification == chast::DisplayRecoveryModeCompatibilityClass::Conflict &&
              (compatibility.conflicting_fields & chast::DisplayRecoveryModeWidth),
              "a CVD6 expected layout that disagrees with CPM1 is reported as conflict without choosing either target");
        auto different_resolution = mode;
        different_resolution.original[0].width = 1600;
        compatibility = compare_layout(topology.original, different_resolution);
        check(compatibility.classification == chast::DisplayRecoveryModeCompatibilityClass::Conflict &&
              (compatibility.conflicting_fields & chast::DisplayRecoveryModeWidth),
              "a definite CPM1 runtime width mismatch is classified as a target conflict");
        auto incomplete_runtime_mode = mode;
        incomplete_runtime_mode.original[0].fields &= ~uint32_t(DM_DISPLAYFREQUENCY);
        compatibility = compare_layout(topology.original, incomplete_runtime_mode);
        check(compatibility.classification == chast::DisplayRecoveryModeCompatibilityClass::InvalidEvidence,
              "runtime comparison rejects a CPM1 mode missing a required field instead of returning compatibility");
        auto unknown_runtime_field = mode;
        unknown_runtime_field.original[0].fields |= uint32_t(1) << 31;
        auto oversized_runtime_mode = mode;
        oversized_runtime_mode.original[0].width = 20000;
        auto unflagged_runtime_layout = mode;
        unflagged_runtime_layout.original[0].position_x = 10;
        check(compare_layout(topology.original, unknown_runtime_field).classification ==
                chast::DisplayRecoveryModeCompatibilityClass::InvalidEvidence &&
              compare_layout(topology.original, oversized_runtime_mode).classification ==
                chast::DisplayRecoveryModeCompatibilityClass::InvalidEvidence &&
              compare_layout(topology.original, unflagged_runtime_layout).classification ==
                chast::DisplayRecoveryModeCompatibilityClass::InvalidEvidence,
              "runtime comparison rejects unknown fields, out-of-range modes and undeclared layout values");
        auto different_depth = mode;
        different_depth.original[0].bits_per_pixel = 16;
        compatibility = compare_layout(topology.original, different_depth);
        check(compatibility.classification == chast::DisplayRecoveryModeCompatibilityClass::Conflict &&
              (compatibility.conflicting_fields & chast::DisplayRecoveryModePixelFormat),
              "a definite CPM1 depth/pixel-format mismatch is classified as a target conflict");
        auto fractional = topology.original;
        fractional.layout.paths[0].targetInfo.refreshRate = {60000, 1001};
        fractional.layout.modes[1].targetMode.targetVideoSignalInfo.vSyncFreq = {60000, 1001};
        compatibility = compare_layout(fractional, mode);
        check(compatibility.classification == chast::DisplayRecoveryModeCompatibilityClass::InsufficientEvidence &&
              (compatibility.unverified_fields & chast::DisplayRecoveryModeRefresh),
              "fractional CCD refresh is never rounded to invent CPM1 compatibility");
        auto wrong_target_adapter = topology.original.layout.paths[0];
        wrong_target_adapter.targetInfo.adapterId.LowPart++;
        compatibility = chast::assess_persistent_runtime_mode_compatibility(mode, decoded_uninstall, mapping,
            topology.original.monitor_interfaces[0], wrong_target_adapter, topology.original.layout.modes);
        check(compatibility.classification == chast::DisplayRecoveryModeCompatibilityClass::IdentityConflict,
              "mode comparison rejects a CCD target adapter that diverges from CUT2 identity");

        auto missing_mode = mode; missing_mode.monitor = L"monitor#not-in-baseline";
        mapping = chast::map_persistent_mode_output(missing_mode, decoded_uninstall, topology);
        check(mapping.classification == chast::DisplayRecoveryOutputMappingClass::ModeOutputMissingFromUninstallBaseline,
              "classify an unmapped CPM1 monitor as insufficient evidence");
        auto wrong_adapter = mode; wrong_adapter.adapter.LowPart++;
        mapping = chast::map_persistent_mode_output(wrong_adapter, decoded_uninstall, topology);
        check(mapping.classification == chast::DisplayRecoveryOutputMappingClass::IdentityConflict,
              "same interface with a different CPM1 adapter LUID is an identity conflict");
        auto duplicate_uninstall = decoded_uninstall;
        duplicate_uninstall.interfaces[1] = duplicate_uninstall.interfaces[0];
        mapping = chast::map_persistent_mode_output(mode, duplicate_uninstall, topology);
        check(mapping.classification == chast::DisplayRecoveryOutputMappingClass::Ambiguous,
              "multiple CUT2 matches for one CPM1 interface are not resolved by array order");

        auto changed_target = topology;
        changed_target.selected.expected.layout.paths[0].targetInfo.id = 99;
        changed_target.selected.expected.layout.modes[1].id = 99;
        mapping = chast::map_persistent_mode_output(mode, decoded_uninstall, changed_target);
        check(mapping.classification == chast::DisplayRecoveryOutputMappingClass::IdentityConflict,
              "CVD6 interface mapped to a different CCD target conflicts with the CUT2 binding");
        auto no_overlap = topology;
        for (auto* snapshot : {&no_overlap.original, &no_overlap.selected.expected, &no_overlap.selected.pending}) {
            for (size_t i = 0; i < snapshot->layout.paths.size(); ++i) {
                snapshot->monitor_interfaces[i] = L"OTHER#monitor-" + std::to_wstring(i);
                snapshot->layout.paths[i].targetInfo.id += 100;
                snapshot->layout.modes[snapshot->layout.paths[i].targetInfo.modeInfoIdx].id += 100;
            }
        }
        mapping = chast::map_persistent_mode_output(mode, decoded_uninstall, no_overlap);
        check(mapping.classification == chast::DisplayRecoveryOutputMappingClass::NotPresentInTopologyTransaction,
              "report absence from CVD6's complete output set without calling it globally independent");

        auto matrix = chast::assess_persistent_runtime_mode_candidates(mode, decoded_uninstall, topology);
        const auto candidate = [&](chast::DisplayRecoveryModeCandidateKind kind)
            -> const chast::DisplayRecoveryModeCandidate* {
            const auto found = std::find_if(matrix.candidates.begin(), matrix.candidates.end(),
                [&](const auto& entry) { return entry.kind == kind; });
            return found == matrix.candidates.end() ? nullptr : &*found;
        };
        check(matrix.mapping_complete &&
              matrix.output_mapping.classification == chast::DisplayRecoveryOutputMappingClass::UniqueOutputMatch &&
              matrix.topology_mapping.classification == chast::DisplayRecoveryTopologyMappingClass::Complete &&
              matrix.candidates.size() == 4 && candidate(chast::DisplayRecoveryModeCandidateKind::UninstallBaseline) &&
              candidate(chast::DisplayRecoveryModeCandidateKind::TopologyOriginal) &&
              candidate(chast::DisplayRecoveryModeCandidateKind::TopologyExpected) &&
              candidate(chast::DisplayRecoveryModeCandidateKind::TopologyPending) &&
              candidate(chast::DisplayRecoveryModeCandidateKind::TopologyExpected)->compatibility.classification ==
                chast::DisplayRecoveryModeCompatibilityClass::Compatible,
              "assemble a non-selecting compatibility matrix across CUT2 and every CVD6 candidate");

        auto matrix_conflict = topology;
        matrix_conflict.selected.expected.layout.modes[0].sourceMode.width = 1600;
        auto conflict_matrix = chast::assess_persistent_runtime_mode_candidates(mode, decoded_uninstall, matrix_conflict);
        const auto conflict_candidate = std::find_if(conflict_matrix.candidates.begin(), conflict_matrix.candidates.end(),
            [](const auto& entry) { return entry.kind == chast::DisplayRecoveryModeCandidateKind::TopologyExpected; });
        check(conflict_matrix.mapping_complete && conflict_candidate != conflict_matrix.candidates.end() &&
              conflict_candidate->compatibility.classification == chast::DisplayRecoveryModeCompatibilityClass::Conflict &&
              candidate(chast::DisplayRecoveryModeCandidateKind::UninstallBaseline)->compatibility.classification ==
                chast::DisplayRecoveryModeCompatibilityClass::Compatible,
              "report a candidate-specific mode conflict without preferring CUT2 or mutating the other candidate");

        auto output_absent_from_expected = topology;
        output_absent_from_expected.selected.expected.layout.paths = {
            output_absent_from_expected.selected.expected.layout.paths[1]};
        output_absent_from_expected.selected.expected.monitor_interfaces = {
            output_absent_from_expected.selected.expected.monitor_interfaces[1]};
        auto absent_matrix = chast::assess_persistent_runtime_mode_candidates(
            mode, decoded_uninstall, output_absent_from_expected);
        const auto absent_expected = std::find_if(absent_matrix.candidates.begin(), absent_matrix.candidates.end(),
            [](const auto& entry) { return entry.kind == chast::DisplayRecoveryModeCandidateKind::TopologyExpected; });
        check(absent_matrix.mapping_complete && absent_expected != absent_matrix.candidates.end() &&
              !absent_expected->output_present &&
              absent_expected->compatibility.classification == chast::DisplayRecoveryModeCompatibilityClass::InvalidEvidence,
              "distinguish output absence in one CVD6 candidate from a mode conflict or failed identity map");

        auto output_absent_from_all_topologies = topology;
        for (auto* snapshot : {&output_absent_from_all_topologies.original,
                &output_absent_from_all_topologies.selected.expected,
                &output_absent_from_all_topologies.selected.pending}) {
            snapshot->layout.paths = {snapshot->layout.paths[1]};
            snapshot->monitor_interfaces = {snapshot->monitor_interfaces[1]};
        }
        auto no_overlap_matrix = chast::assess_persistent_runtime_mode_candidates(
            mode, decoded_uninstall, output_absent_from_all_topologies);
        check(no_overlap_matrix.mapping_complete &&
              no_overlap_matrix.output_mapping.classification ==
                chast::DisplayRecoveryOutputMappingClass::NotPresentInTopologyTransaction &&
              no_overlap_matrix.candidates.size() == 4 &&
              std::all_of(no_overlap_matrix.candidates.begin() + 1, no_overlap_matrix.candidates.end(),
                [](const auto& entry) { return !entry.output_present; }) &&
              no_overlap_matrix.candidates[0].compatibility.classification ==
                chast::DisplayRecoveryModeCompatibilityClass::Compatible,
              "preserve the CUT2 comparison while explicitly reporting no CPM1-output overlap with CVD6");

        auto invalid_map_topology = topology;
        invalid_map_topology.selected.expected.layout.paths[0].targetInfo.id = 99;
        invalid_map_topology.selected.expected.layout.modes[1].id = 99;
        auto invalid_map_matrix = chast::assess_persistent_runtime_mode_candidates(
            mode, decoded_uninstall, invalid_map_topology);
        check(!invalid_map_matrix.mapping_complete && invalid_map_matrix.candidates.empty() &&
              invalid_map_matrix.topology_mapping.classification ==
                chast::DisplayRecoveryTopologyMappingClass::IdentityConflict,
              "publish no candidate rows when a complete CVD6-to-CUT2 identity mapping cannot be established");

        auto topology_mapping = chast::map_display_privacy_topology_to_uninstall(decoded_uninstall, topology);
        check(topology_mapping.classification == chast::DisplayRecoveryTopologyMappingClass::Complete &&
              topology_mapping.original.size() == 2 && topology_mapping.expected.size() == 2 &&
              topology_mapping.pending.size() == 2 && topology_mapping.has_pending &&
              topology_mapping.original[0].monitor_interface == topology.original.monitor_interfaces[0] &&
              topology_mapping.original[0].monitor_instance == decoded_uninstall.instances[0] &&
              topology_mapping.expected[1].uninstall_output_index == 1,
              "map every original, expected and pending CVD6 output to its unique CUT2 identity");

        auto source_rerouted = topology;
        auto& rerouted_path = source_rerouted.selected.expected.layout.paths[0];
        ++rerouted_path.sourceInfo.id;
        source_rerouted.selected.expected.layout.modes[rerouted_path.sourceInfo.modeInfoIdx].id = rerouted_path.sourceInfo.id;
        topology_mapping = chast::map_display_privacy_topology_to_uninstall(decoded_uninstall, source_rerouted);
        check(topology_mapping.classification == chast::DisplayRecoveryTopologyMappingClass::Complete &&
              topology_mapping.expected[0].recovery_source_id == rerouted_path.sourceInfo.id &&
              topology_mapping.expected[0].uninstall_source_id == decoded_uninstall.layout.paths[0].sourceInfo.id,
              "preserve distinct source-routing evidence without treating source IDs as monitor identity");

        auto baseline_missing_output = decoded_uninstall;
        baseline_missing_output.layout.paths.resize(1);
        baseline_missing_output.interfaces.resize(1);
        baseline_missing_output.instances.resize(1);
        topology_mapping = chast::map_display_privacy_topology_to_uninstall(baseline_missing_output, topology);
        check(topology_mapping.classification == chast::DisplayRecoveryTopologyMappingClass::OutputMissingFromUninstallBaseline &&
              topology_mapping.failed_snapshot == 0 && topology_mapping.failed_output_index == 1 &&
              topology_mapping.original.empty() && topology_mapping.expected.empty() && topology_mapping.pending.empty(),
              "fail the entire CVD6 map when any output is absent from CUT2, without exposing partial bindings");

        auto target_mismatch = topology;
        target_mismatch.selected.expected.layout.paths[0].targetInfo.id = 99;
        target_mismatch.selected.expected.layout.modes[1].id = 99;
        topology_mapping = chast::map_display_privacy_topology_to_uninstall(decoded_uninstall, target_mismatch);
        check(topology_mapping.classification == chast::DisplayRecoveryTopologyMappingClass::IdentityConflict &&
              topology_mapping.failed_snapshot == 1 && topology_mapping.failed_output_index == 0 &&
              topology_mapping.original.empty() && topology_mapping.expected.empty() && topology_mapping.pending.empty(),
              "reject a monitor-interface/target-ID disagreement and publish no earlier snapshot bindings");

        auto duplicate_baseline = decoded_uninstall;
        duplicate_baseline.layout.paths[1] = duplicate_baseline.layout.paths[0];
        duplicate_baseline.interfaces[1] = duplicate_baseline.interfaces[0];
        duplicate_baseline.instances[1] = duplicate_baseline.instances[0];
        topology_mapping = chast::map_display_privacy_topology_to_uninstall(duplicate_baseline, topology);
        check(topology_mapping.classification == chast::DisplayRecoveryTopologyMappingClass::Ambiguous &&
              topology_mapping.failed_output_index == 1 && topology_mapping.original.empty(),
              "classify duplicate CUT2 identity evidence as ambiguous rather than selecting array order");

        auto source_only_topology = topology;
        for (auto* snapshot : {&source_only_topology.original, &source_only_topology.selected.expected,
                &source_only_topology.selected.pending})
            for (auto& path : snapshot->layout.paths)
                path.targetInfo.modeInfoIdx = DISPLAYCONFIG_PATH_MODE_IDX_INVALID;
        topology_mapping = chast::map_display_privacy_topology_to_uninstall(decoded_uninstall, source_only_topology);
        check(topology_mapping.classification == chast::DisplayRecoveryTopologyMappingClass::Complete &&
              topology_mapping.original.size() == 2 && topology_mapping.pending.size() == 2,
              "map source-only CVD6 paths by monitor and target identity when target timing is unselected");

        auto pending_missing = topology;
        pending_missing.selected.pending.monitor_interfaces[1] = L"MONITOR#unrelated";
        topology_mapping = chast::map_display_privacy_topology_to_uninstall(decoded_uninstall, pending_missing);
        check(topology_mapping.classification == chast::DisplayRecoveryTopologyMappingClass::IdentityConflict &&
              topology_mapping.failed_snapshot == 2 && topology_mapping.failed_output_index == 1 &&
              topology_mapping.original.empty() && topology_mapping.expected.empty() && topology_mapping.pending.empty(),
              "pending identity disagreement invalidates the full CVD6-to-CUT2 map atomically");

        auto two_plane_mode = mode;
        constexpr uint32_t saved_fields = DM_PELSWIDTH | DM_PELSHEIGHT | DM_DISPLAYFREQUENCY |
            DM_BITSPERPEL | DM_POSITION | DM_DISPLAYORIENTATION;
        two_plane_mode.original[0] = {DM_PELSWIDTH | DM_PELSHEIGHT | DM_DISPLAYFREQUENCY | DM_BITSPERPEL,
            1920, 1080, 60, 32};
        two_plane_mode.wanted[0] = two_plane_mode.original[0];
        two_plane_mode.wanted[0].width = 2560;
        two_plane_mode.wanted[0].height = 1440;
        two_plane_mode.original[1] = {saved_fields, 1600, 900, 60, 32, -1600, 0, DMDO_DEFAULT};
        two_plane_mode.wanted[1] = {saved_fields, 1440, 2560, 60, 32, -1600, 0, DMDO_90};
        auto plane_state = chast::assess_persistent_mode_plane_observation(
            two_plane_mode, 0, two_plane_mode.original[0]);
        const auto saved_plane_state = chast::assess_persistent_mode_plane_observation(
            two_plane_mode, 1, two_plane_mode.original[1]);
        check(plane_state == chast::PersistentModePlaneObservationClass::MatchesOriginal &&
              saved_plane_state == chast::PersistentModePlaneObservationClass::MatchesOriginal,
              "classify runtime and saved-registry observations independently against their distinct originals");
        plane_state = chast::assess_persistent_mode_plane_observation(
            two_plane_mode, 1, two_plane_mode.wanted[1]);
        check(plane_state == chast::PersistentModePlaneObservationClass::MatchesWanted,
              "identify a saved-registry plane still at this CPM1 transaction's requested value");
        two_plane_mode.wanted[1] = two_plane_mode.original[1];
        plane_state = chast::assess_persistent_mode_plane_observation(
            two_plane_mode, 1, two_plane_mode.original[1]);
        check(plane_state == chast::PersistentModePlaneObservationClass::MatchesOriginalAndWanted,
              "represent an unchanged saved-registry plane that matches both recorded values");
        auto externally_changed_saved = two_plane_mode.original[1];
        externally_changed_saved.width++;
        plane_state = chast::assess_persistent_mode_plane_observation(
            two_plane_mode, 1, externally_changed_saved);
        check(plane_state == chast::PersistentModePlaneObservationClass::MatchesNeither,
              "classify a saved-registry value matching neither CPM1 endpoint without choosing a replacement");
        externally_changed_saved.width = 0;
        auto incomplete_saved = two_plane_mode.original[1];
        incomplete_saved.fields &= ~uint32_t(DM_DISPLAYFREQUENCY);
        check(chast::assess_persistent_mode_plane_observation(two_plane_mode, 1, externally_changed_saved) ==
                chast::PersistentModePlaneObservationClass::InvalidEvidence &&
              chast::assess_persistent_mode_plane_observation(two_plane_mode, 1, incomplete_saved) ==
                chast::PersistentModePlaneObservationClass::InvalidEvidence &&
              chast::assess_persistent_mode_plane_observation(two_plane_mode, 2, two_plane_mode.original[0]) ==
                chast::PersistentModePlaneObservationClass::InvalidEvidence,
              "reject malformed/field-incomplete observations and out-of-range CPM1 planes");
    }
    {
        reset(); auto data = armed(); change(*data); const int before = writes;
        chast::Handle job, child, thread;
        job.value = CreateJobObjectW(nullptr, chast::display_installer_job_name);
        wchar_t self[32768]{}; GetModuleFileNameW(nullptr, self, 32768);
        std::wstring command = L"\"" + std::wstring(self) + L"\"";
        STARTUPINFOW startup{}; startup.cb = sizeof(startup); PROCESS_INFORMATION process{};
        const bool launched = job.value && CreateProcessW(self, command.data(), nullptr, nullptr, FALSE,
            CREATE_SUSPENDED | CREATE_NO_WINDOW, nullptr, nullptr, &startup, &process);
        check(launched, "launch a suspended inert process for installer recovery exclusion");
        if (launched) {
            child.value = process.hProcess; thread.value = process.hThread;
            check(AssignProcessToJobObject(job.value, child.value) != FALSE, "associate the inert process with the installer job");
            check(chast::restore_owned(*data, nullptr) == TopologyRestore::Failed && writes == before,
                  "topology recovery waits for installer processes without writing a stale layout");
            check(TerminateProcess(child.value, 0) && WaitForSingleObject(child.value, 3000) == WAIT_OBJECT_0,
                  "finish only the suspended test process before recovery");
            check(chast::restore_owned(*data, nullptr) == TopologyRestore::Restored && writes == before + 1,
                  "topology recovery resumes after the installer process tree drains");
        }
    }
    for (int fault = 0; fault < 3; ++fault) {
        reset(); auto data = armed(); change(*data);
        after_write = [fault](Snapshot& value) {
            if (fault == 0) value.modes[0].sourceMode.width = 1280;
            if (fault == 1) value.modes[0].sourceMode.position.x = 200;
            if (fault == 2) value.paths[0].targetInfo.rotation = DISPLAYCONFIG_ROTATION_ROTATE90;
        };
        check(chast::restore_owned(*data, nullptr) == TopologyRestore::Failed,
              "matching output ids alone do not prove exact topology restoration");
    }
    reset(); auto data = armed(); change(*data);
    check(chast::restore_owned(*data, nullptr) == TopologyRestore::Restored, "exact restoration succeeds");
    reset(); data = armed();
    check(chast::restore_owned(*data, nullptr) == TopologyRestore::Unchanged && writes == 0, "arming without changes never writes the desktop");
    for (int fault = 0; fault < 4; ++fault) {
        reset(); data = armed(); change(*data); const int before = writes;
        if (fault == 0) test_current.modes[0].sourceMode.width = 1600;
        if (fault == 1) test_current.modes[0].sourceMode.position.x = 120;
        if (fault == 2) test_current.paths[0].targetInfo.rotation = DISPLAYCONFIG_ROTATION_ROTATE90;
        if (fault == 3) test_current.paths[0].targetInfo.refreshRate = {75, 1};
        check(chast::restore_owned(*data, nullptr) == TopologyRestore::Skipped && writes == before, "external geometry or timing changes are preserved without a write");
    }
    reset(); data = armed(); change(*data); query_failed = true;
    check(chast::restore_owned(*data, nullptr) == TopologyRestore::Failed, "unreadable desktop retains recovery");
    query_failed = false;
    check(chast::restore_owned(*data, nullptr) == TopologyRestore::Restored, "read failure can recover later");
    reset(); data = armed(); change(*data); write_failed = true;
    check(chast::restore_owned(*data, nullptr) == TopologyRestore::Failed, "driver failure retains recovery");
    write_failed = false;
    check(chast::restore_owned(*data, nullptr) == TopologyRestore::Restored, "driver refusal can recover later");
    reset(); data = armed(); change(*data); write_failed = true;
    check(chast::restore_owned(*data, nullptr) == TopologyRestore::Failed, "first restore refuses");
    write_failed = false; test_current.modes[0].sourceMode.width = 1600;
    const int before = writes;
    check(chast::restore_owned(*data, nullptr) == TopologyRestore::Skipped && writes == before, "retry never overwrites an edit made after the failed restore");
    reset(); data = armed(); change(*data);
    std::reverse(test_current.paths.begin(), test_current.paths.end());
    test_current.paths[0].targetInfo.refreshRate = {60000, 1000};
    check(chast::restore_owned(*data, nullptr) == TopologyRestore::Restored, "equivalent rational timing and path order retain ownership");
    reset(); data = armed(); change(*data);
    test_available.paths.erase(test_available.paths.begin() + 1);
    check(chast::restore_owned(*data, nullptr) == TopologyRestore::Restored && test_current.paths.size() == 1, "unavailable original outputs do not prevent restoring the survivor");
    reset(); data = armed(); change(*data);
    test_available.paths.clear();
    check(chast::restore_owned(*data, nullptr) == TopologyRestore::Failed, "no original output available keeps recovery pending");
    test_available = desktop();
    check(chast::restore_owned(*data, nullptr) == TopologyRestore::Restored, "a returning original output can be restored");
    reset(); data = armed();
    auto wanted = test_current; wanted.paths.resize(1); wanted.modes[0].sourceMode.width = 1280;
    check(!chast::apply_recorded(*data, wanted, nullptr, [] { return false; }) && writes == 0, "guardian loss after recording intent prevents the write");
    check(chast::restore_owned(*data, nullptr) != TopologyRestore::Failed && writes == 0, "death before a write leaves the unchanged desktop untouched");
    reset(); data = armed(); wanted = test_current; wanted.paths.resize(1); wanted.modes[0].sourceMode.width = 1280;
    after_write = [](Snapshot&) { query_failed = true; };
    check(!chast::apply_recorded(*data, wanted, nullptr), "post-write observation failure is not reported as success");
    query_failed = false; after_write = {};
    check(chast::restore_owned(*data, nullptr) == TopologyRestore::Restored, "pre-write pending snapshot covers a lost acknowledgement");
    reset(); data = armed(); change(*data); strict_failed = true;
    check(chast::restore_owned(*data, nullptr) == TopologyRestore::Failed, "strict restore refusal remains pending");
    check(chast::restore_owned(*data, nullptr) == TopologyRestore::Restored, "driver-selected timing fallback still requires an exact verified layout");
    reset(); data = armed();
    wanted = test_current; wanted.paths.resize(1); wanted.modes[0].sourceMode.width = 1280;
    check(!chast::apply_recorded(*data, wanted, nullptr, [] { test_current.modes[0].sourceMode.position.x = 200; return true; }) && writes == 0,
          "external edit after recording intent cancels the write");
    check(chast::restore_owned(*data, nullptr) == TopologyRestore::Skipped && writes == 0, "cancelled transaction preserves the external edit");
    reset(); data = armed(); change(*data);
    data->versions[1 - data->selected] = {};
    check(chast::restore_owned(*data, nullptr) == TopologyRestore::Restored, "an incomplete inactive journal slot does not replace the last complete intent");
    reset(); data = armed(); change(*data); data->selected = 2;
    check(chast::restore_owned(*data, nullptr) == TopologyRestore::Failed && writes == 1, "invalid active journal index cannot trigger a write");
    reset(); data = armed(); change(*data); data->versions[data->selected].has_pending = 2;
    check(chast::restore_owned(*data, nullptr) == TopologyRestore::Failed && writes == 1, "malformed journal flags cannot trigger a write");
    reset(); data = armed();
    wanted = test_current; wanted.modes[0].sourceMode.width = 1280;
    check(chast::apply_recorded(*data, wanted, nullptr), "apply a layout retaining both outputs");
    std::reverse(test_current.paths.begin(), test_current.paths.end());
    std::swap(test_current.modes[0], test_current.modes[2]);
    std::swap(test_current.modes[1], test_current.modes[3]);
    for (auto& path : test_current.paths) { path.sourceInfo.modeInfoIdx ^= 2; path.targetInfo.modeInfoIdx ^= 2; }
    check(chast::restore_owned(*data, nullptr) == TopologyRestore::Restored, "path and mode-array reordering is semantically equivalent");
    for (bool remove_primary : {false, true}) {
        reset(); data = armed(); wanted = test_current;
        wanted.modes[0].sourceMode.width = wanted.modes[2].sourceMode.width = 1280;
        check(chast::apply_recorded(*data, wanted, nullptr), "temporary layout changes both original outputs");
        const auto missing = remove_primary ? 0 : 1;
        test_current.paths.erase(test_current.paths.begin() + missing);
        test_available.paths.erase(test_available.paths.begin() + missing);
        check(chast::restore_owned(*data, nullptr) == TopologyRestore::Restored && test_current.paths.size() == 1,
              "unplugging an owned output still restores the surviving original output");
        const auto& source = test_current.modes[test_current.paths[0].sourceInfo.modeInfoIdx].sourceMode;
        check(source.width == 1920 && source.position.x == 0, "surviving original output restores its mode and becomes primary when needed");
    }
    reset(); data = armed(); change(*data); identity_failed = true;
    check(chast::restore_owned(*data, nullptr) == TopologyRestore::Failed && writes == 1, "identity query failure retains recovery without writing");
    identity_failed = false; replaced_identity = true;
    check(chast::restore_owned(*data, nullptr) == TopologyRestore::Skipped && writes == 1, "same target id with a replacement monitor never inherits recovery ownership");
    reset(); data = armed();
    auto extended = desktop();
    extended.paths[1].targetInfo.id = extended.modes[3].id = 50;
    extended.paths.erase(extended.paths.begin());
    extended.modes[2].sourceMode.position.x = 0;
    check(chast::apply_recorded(*data, extended, nullptr), "record a synthetic virtual-only desktop");
    test_current.paths.clear(); test_current.modes.clear();
    write_failed = true;
    check(chast::restore_owned(*data, nullptr) == TopologyRestore::Failed, "empty desktop with a refusing driver retains the identifiable recovery intent");
    write_failed = false;
    check(chast::restore_owned(*data, nullptr) == TopologyRestore::Restored && test_current.paths.size() == 2,
          "disappearing private output restores available originals even when no output remains active");
    for (int growth = 0; growth < 3; ++growth) {
        reset(); data = armed();
        auto next = std::make_unique<chast::RecoveryVersion>(*chast::version(*data)); next->output_delta = 1;
        if (growth == 0) data->magic = 0x43564435; // Legacy CVD5 addition limit remains readable.
        chast::publish(*data, *next);
        auto extra = desktop();
        auto source = extra.modes[0]; source.id = 50; source.sourceMode.position.x = 3840;
        auto target = extra.modes[1]; target.id = growth == 1 ? 40 : 50;
        auto path = extra.paths[0]; path.sourceInfo.id = 50; path.targetInfo.id = target.id;
        path.sourceInfo.modeInfoIdx = 4; path.targetInfo.modeInfoIdx = 5;
        test_current.paths.push_back(path); test_current.modes.push_back(source); test_current.modes.push_back(target);
        if (growth == 2) test_current.modes[0].sourceMode.width = 1600;
        const auto result = chast::restore_owned(*data, nullptr);
        check(growth == 0 ? result == TopologyRestore::Restored && writes == 1
                          : result == TopologyRestore::Skipped && writes == 0,
              "recorded growth permits only bounded verified virtual additions and unchanged baseline outputs");
    }
    reset();
    test_current = attachment_available(); test_available = test_current;
    std::string removal_error;
    auto removal = std::make_unique<chast::RecoveryData>();
    check(chast::initialize(*removal, test_current, &removal_error, true),
          "arm a CVD6 recovery baseline containing one virtual output");
    removal->versions[0].output_delta = -1;
    test_current = desktop(); test_available = test_current;
    chast::KnownTopology observed;
    check(chast::observe(observed, &removal_error) && chast::owned(*removal, observed),
          "CVD6 ownership accepts exactly one missing virtual output after a confirmed removal");
    auto physical_loss = test_current;
    physical_loss.paths.erase(physical_loss.paths.begin());
    test_current = physical_loss;
    check(chast::observe(observed, &removal_error) && !chast::owned(*removal, observed),
          "a removal allowance never claims a missing physical display");
    removal->versions[0].output_delta = -5;
    check(!chast::valid_recorded_output_delta(*removal, removal->versions[0].output_delta),
          "a corrupt removal allowance outside the supported count is rejected");
    return failures ? 1 : 0;
}

void growth_journal_tests() {
    using namespace chast;
    auto journal = std::make_unique<DisplayGrowthJournal>();
    VirtualDisplayProbe baseline = memory_growth_probe(), current = baseline;
    LONG slot = -1; std::string error;
    bool active = false;
    const auto read = [&] { return current; };
    const auto targets = [&](const std::vector<std::wstring>& ids, std::string*) {
        return active && ids == std::vector<std::wstring>{L"monitor\\memory0"};
    };
    check(display_growth_ready(*journal, &error, read, targets), "an empty growth journal has no invented recovery obligation");
    check(prepare_display_growth_step(*journal, baseline, slot, &error) && slot == 0 && journal->count == 0,
          "preparing baseline bytes does not publish a submitted command");
    journal->count = 1;
    check(!display_growth_ready(*journal, &error, read, targets), "unknown command execution never counts as no change");
    journal->steps[0].execution = 2;
    check(!display_growth_ready(*journal, &error, read, targets), "drained command with unchanged PnP remains pending");
    current.active_monitors = 1; current.monitor_instances = {L"monitor\\memory0"};
    check(!display_growth_ready(*journal, &error, read, targets), "new PnP identity alone cannot settle delayed active output");
    active = true; current.scan_error = "partial scan";
    check(!display_growth_ready(*journal, &error, read, targets), "incomplete scan cannot settle growth even when CCD is ready");
    current.scan_error.clear(); current.adapter_instances = {L"root\\replacement"};
    check(!display_growth_ready(*journal, &error, read, targets), "an adapter replacement cannot settle the old growth command");
    current.adapter_instances = baseline.adapter_instances;
    current.active_monitors = 2; current.monitor_instances.push_back(L"monitor\\memory1");
    check(!display_growth_ready(*journal, &error, read, targets), "multiple unowned additions leave growth pending");
    current.active_monitors = 1; current.monitor_instances.resize(1);
    unsigned reads = 0;
    check(!display_growth_ready(*journal, &error, [&] {
        auto observed = current; if (++reads == 3) observed.scan_error = "changed during CCD read"; return observed;
    }, targets), "PnP changes during CCD confirmation cannot settle growth");
    check(display_growth_ready(*journal, &error, read, targets) && journal->settled == 1,
          "exact PnP addition and active target settle the delayed effect");
    active = false;
    check(display_growth_ready(*journal, &error, read, targets),
          "later recovery retries do not require an already detached output to reappear");
    current = baseline;
    check(!display_growth_ready(*journal, &error, read, targets),
          "external PnP changes after effect confirmation cannot authorize a stale recovery");
    check(!prepare_display_growth_step(*journal, baseline, slot, &error), "settled journals cannot accept an unreset batch");
    *journal = DisplayGrowthJournal{};
    check(prepare_display_growth_step(*journal, baseline, slot, &error), "prepare a separately cancelled command");
    journal->count = 1; journal->steps[0].execution = 1;
    check(display_growth_ready(*journal, &error, read, targets), "job evidence that nothing launched permits unchanged recovery");
    journal->magic = 0;
    check(!display_growth_ready(*journal, &error, read, targets), "a corrupt growth journal never releases recovery");
    *journal = DisplayGrowthJournal{}; journal->count = 5;
    check(!display_growth_ready(*journal, &error, read, targets), "out of bounds command count is rejected");
    *journal = DisplayGrowthJournal{}; journal->settled = 2;
    check(!display_growth_ready(*journal, &error, read, targets), "invalid completion evidence is rejected");
    *journal = DisplayGrowthJournal{};
    check(prepare_display_growth_step(*journal, baseline, slot, &error), "prepare identity validation case");
    journal->count = 1; journal->steps[0].execution = 2;
    journal->steps[0].before.adapter[0][0] = L'\0';
    check(!display_growth_ready(*journal, &error, read, targets), "malformed baseline identity cannot authorize recovery");

    *journal = DisplayGrowthJournal{};
    baseline.active_monitors = 2;
    baseline.monitor_instances = {L"monitor\\memory0", L"monitor\\memory1"};
    current = baseline;
    bool removed_inactive = false;
    auto removed = [&](const std::vector<std::wstring>& ids, std::string* detail) {
        return removed_inactive && ids == std::vector<std::wstring>{L"monitor\\memory1"};
    };
    check(prepare_display_growth_step(*journal, baseline, slot, &error, false) &&
          journal->magic == kDisplayRemovalJournalMagic,
          "a removal step uses an explicitly directional journal before launch");
    journal->count = 1; journal->steps[0].execution = 2;
    current.active_monitors = 1; current.monitor_instances = {L"monitor\\memory0"};
    check(!display_growth_ready(*journal, &error, read, {}, removed),
          "exact PnP deletion remains pending while the removed CCD target is active");
    removed_inactive = true;
    check(display_growth_ready(*journal, &error, read, {}, removed) && journal->settled == 1,
          "exact PnP deletion and inactive CCD identity settle removal");
    removed_inactive = false;
    check(!display_growth_ready(*journal, &error, read, {}, removed),
          "a reappearing CCD target keeps even a settled removal guardian pending");
    removed_inactive = true;
    current = baseline;
    check(!display_growth_ready(*journal, &error, read, {}, removed),
          "a later PnP reappearance cannot authorize stale removal recovery");

    *journal = DisplayGrowthJournal{}; current = baseline;
    check(prepare_display_growth_step(*journal, baseline, slot, &error, false), "prepare an exact-removal rejection case");
    journal->count = 1; journal->steps[0].execution = 2;
    current.active_monitors = 0; current.monitor_instances.clear();
    check(!display_growth_ready(*journal, &error, read, {}, removed),
          "a command deleting multiple outputs cannot be mistaken for one owned removal");
}

void durable_store_failure_tests() {
    const auto path = chast::display_topology_store_path();
    std::string error;
    HANDLE store = chast::create_display_topology_store(path, &error);
    check(store != INVALID_HANDLE_VALUE, "create an isolated durable topology journal for corruption checks");
    if (store == INVALID_HANDLE_VALUE) return;
    const uint32_t marker = 0x43564435;
    check(chast::append_display_topology_record(store, chast::DisplayTopologyRecordKind::Recovery,
        &marker, sizeof(marker), &error), "flush a complete topology intent before damaging its checksum");
    CloseHandle(store);

    HANDLE raw = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE | FILE_READ_ATTRIBUTES,
        FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    LARGE_INTEGER size{};
    bool damaged = raw != INVALID_HANDLE_VALUE && GetFileSizeEx(raw, &size) && size.QuadPart > 0;
    uint8_t original = 0;
    DWORD bytes = 0;
    LARGE_INTEGER tail{};
    if (damaged) {
        tail.QuadPart = size.QuadPart - 1;
        damaged = SetFilePointerEx(raw, tail, nullptr, FILE_BEGIN) &&
            ReadFile(raw, &original, sizeof(original), &bytes, nullptr) && bytes == sizeof(original);
        const uint8_t corrupt = static_cast<uint8_t>(original ^ 0x40);
        if (damaged) damaged = SetFilePointerEx(raw, tail, nullptr, FILE_BEGIN) &&
            WriteFile(raw, &corrupt, sizeof(corrupt), &bytes, nullptr) && bytes == sizeof(corrupt) &&
            FlushFileBuffers(raw);
    }
    if (raw != INVALID_HANDLE_VALUE) CloseHandle(raw);
    check(damaged, "damage only the isolated journal checksum");
    if (!damaged) { DeleteFileW(path.c_str()); return; }

    const int writes_before = writes;
    check(!chast::DisplayChangeLease::topology(nullptr) &&
        !chast::DisplayChangeLease::mode(L"corrupt-topology", nullptr),
        "a corrupt durable journal blocks both topology and mode operations");
    const auto recovery = chast::recover_display_topology_state_at(path, &error);
    check(recovery == chast::DisplayTopologyRestore::Failed && writes == writes_before &&
        GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES,
        "corrupt topology recovery fails closed without writing or deleting its pending evidence");
    DeleteFileW(path.c_str());
}

namespace {
void require(bool value, const char* message) {
    check(value, message);
    if (!value) throw std::runtime_error(message);
}
struct ProcessHandle {
    HANDLE value = nullptr;
    ~ProcessHandle() { if (value) CloseHandle(value); }
};
struct MemoryScope {
    ProcessHandle section, mutex;
    MemoryScope(const std::wstring& name, bool create, bool assert_open = true) {
        section.value = create ? CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, sizeof(TestShared), name.c_str())
                               : OpenFileMappingW(FILE_MAP_ALL_ACCESS, FALSE, name.c_str());
        mutex.value = CreateMutexW(nullptr, FALSE, (name + L"-mutex").c_str());
        test_mutex = mutex.value;
        if (section.value) test_shared = static_cast<TestShared*>(MapViewOfFile(section.value, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(TestShared)));
        if (assert_open) require(test_shared && mutex.value, "open memory-only display backend");
        if (create) { *test_shared = {}; pack_test(desktop(), test_shared->active); pack_test(desktop(), test_shared->all); }
    }
    ~MemoryScope() { if (test_shared) UnmapViewOfFile(test_shared); test_shared = nullptr; test_mutex = nullptr; }
};
std::wstring self_path() {
    wchar_t path[32768]{};
    GetModuleFileNameW(nullptr, path, static_cast<DWORD>(std::size(path)));
    return path;
}
template<class F> bool until(F predicate, int milliseconds = 6000) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(milliseconds);
    do { if (predicate()) return true; Sleep(10); } while (std::chrono::steady_clock::now() < deadline);
    return false;
}
int owner_main(const std::wstring& name, const std::wstring& scenario) {
    MemoryScope memory(name, false);
    test_owner = true;
    InterlockedExchange(&test_shared->owner_pid, static_cast<LONG>(GetCurrentProcessId()));
    SetEnvironmentVariableW(L"CHAST_TOPOLOGY_GUARD_TEST_MAP", name.c_str());
    chast::WindowsDisplayPrivacy owner("1920x1080", L"", true);
    std::string error;
    auto lease = chast::DisplayChangeLease::topology(&error);
    const bool armed = owner.arm_saved(read_test(QDC_ONLY_ACTIVE_PATHS), std::move(lease), self_path(), &error);
    if (!armed) strncpy_s(test_shared->owner_error, error.c_str(), _TRUNCATE);
    require(armed, "production launcher arms the independent topology guard");
    auto wanted = read_test(QDC_ONLY_ACTIVE_PATHS);
    wanted.paths.resize(1); wanted.modes[0].sourceMode.width = 1280;
    const bool applied = owner.apply_owned(wanted, &error);
    if (!applied) strncpy_s(test_shared->owner_error, error.c_str(), _TRUNCATE);
    require(applied, "production owner applies the recorded memory topology");
    if (scenario == L"all-crash") {
        InterlockedExchange(&test_shared->ready, 1);
        Sleep(INFINITE);
        return 0;
    }
    if (scenario == L"async-normal" || scenario == L"async-external" || scenario == L"forged-exit") {
        InterlockedExchange(&test_shared->deny_restore, 1);
        require(!owner.restore_step(&error), "nonblocking handoff reports pending while guardian is alive");
        require(until([] { return test_shared->restore_attempts > 0; }), "guardian attempted recovery independently");
        require(!owner.poll_restore(&error), "read-only polling cannot invent completion while the driver refuses");
        if (scenario == L"forged-exit") {
            ProcessHandle guard;
            guard.value = OpenProcess(PROCESS_TERMINATE | SYNCHRONIZE, FALSE, test_shared->guard_pid);
            require(guard.value && TerminateProcess(guard.value, 0) && WaitForSingleObject(guard.value, 3000) == WAIT_OBJECT_0,
                    "terminate the isolated guardian with a misleading zero exit status");
            require(!owner.poll_restore(&error) && test_shared->write_count == 1,
                    "zero exit without published outcome does not count as restored or write the desktop");
        }
        if (scenario == L"async-external") { TestLock lock; test_shared->active.mode[0].sourceMode.width = 1600; }
        InterlockedExchange(&test_shared->deny_restore, 0);
        if (scenario == L"forged-exit") require(owner.restore_step(&error), "unconfirmed exit falls back to verified parent restoration");
        else require(until([&] { return owner.poll_restore(&error); }), "read-only polling collects the guardian's terminal evidence");
        const auto expected = scenario == L"async-external" ? chast::TopologyRestore::Skipped : chast::TopologyRestore::Restored;
        require(owner.restore_result() == expected, "guardian evidence distinguishes asynchronous restore and skip");
        return 0;
    }
    if (scenario == L"normal" || scenario == L"parent-fallback" || scenario == L"parent-skipped") {
        if (scenario == L"parent-skipped") {
            TestLock lock; test_shared->active.mode[0].sourceMode.width = 1600;
        }
        if (scenario == L"parent-fallback") {
            ProcessHandle guard;
            guard.value = OpenProcess(PROCESS_TERMINATE | SYNCHRONIZE, FALSE, test_shared->guard_pid);
            require(guard.value && TerminateProcess(guard.value, 73) && WaitForSingleObject(guard.value, 3000) == WAIT_OBJECT_0,
                    "terminate only the isolated guardian to exercise parent fallback");
        }
        const auto expected = scenario == L"parent-skipped" ? chast::TopologyRestore::Skipped : chast::TopologyRestore::Restored;
        const bool restored = owner.restore(&error);
        if (!restored || owner.restore_result() != expected)
            strncpy_s(test_shared->owner_error, error.c_str(), _TRUNCATE);
        if (!restored || owner.restore_result() != expected)
            std::printf("restore detail: %s result=%u\n", error.c_str(), static_cast<unsigned>(owner.restore_result()));
        require(restored && owner.restore_result() == expected,
                "parent receives the exact restored or skipped result");
        if (scenario == L"parent-skipped") require(!error.empty(), "skipped recovery carries an explanation");
        return 0;
    }
    if (scenario == L"handoff") return 0;
    InterlockedExchange(&test_shared->ready, 1);
    Sleep(INFINITE);
    return 0;
}
void process_test(const std::wstring& scenario, unsigned index) {
    const auto name = L"chast-topology-guard-test-" + std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(index);
    MemoryScope memory(name, true);
    test_shared->crash_stage = scenario == L"before" ? 1 : scenario == L"during" ? 2 : 0;
    ProcessHandle owner, guard;
    struct Cleanup {
        ProcessHandle& owner; ProcessHandle& guard;
        ~Cleanup() {
            InterlockedExchange(&test_shared->deny_restore, 0);
            if (owner.value && WaitForSingleObject(owner.value, 0) == WAIT_TIMEOUT) {
                TerminateProcess(owner.value, 99); WaitForSingleObject(owner.value, 3000);
            }
            if (!guard.value && test_shared->guard_pid)
                guard.value = OpenProcess(SYNCHRONIZE | PROCESS_TERMINATE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, test_shared->guard_pid);
            if (guard.value && WaitForSingleObject(guard.value, 5000) == WAIT_TIMEOUT) {
                TerminateProcess(guard.value, 99); WaitForSingleObject(guard.value, 3000);
            }
        }
    } cleanup{owner, guard};
    const auto exe = self_path();
    std::wstring command = L"\"" + exe + L"\" --owner " + name + L" " + scenario;
    STARTUPINFOW startup{}; startup.cb = sizeof(startup); PROCESS_INFORMATION child{};
    require(CreateProcessW(exe.c_str(), command.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &startup, &child) != FALSE,
            "spawn isolated topology owner");
    CloseHandle(child.hThread); owner.value = child.hProcess;
    if (scenario == L"all-crash") {
        require(until([&] { return test_shared->ready != 0; }), "owner records a changed topology before both recovery processes exit");
        guard.value = OpenProcess(SYNCHRONIZE | PROCESS_TERMINATE | PROCESS_QUERY_LIMITED_INFORMATION,
            FALSE, test_shared->guard_pid);
        require(guard.value != nullptr, "open the independent guardian for the simultaneous-exit case");
        require(TerminateProcess(guard.value, 23) && WaitForSingleObject(guard.value, 3000) == WAIT_OBJECT_0,
            "terminate the guardian so only the durable journal remains");
        require(TerminateProcess(owner.value, 23) && WaitForSingleObject(owner.value, 3000) == WAIT_OBJECT_0,
            "terminate the topology owner after removing its guardian");
        require(!chast::DisplayChangeLease::topology(nullptr), "durable pending state blocks a fresh topology owner");
        const auto store_path = chast::display_topology_store_path();
        std::string error;
        const LONG writes_before = test_shared->write_count;
        require(chast::recover_display_topology_state_at(store_path, &error, true) == chast::DisplayTopologyRestore::Failed &&
            test_shared->write_count == writes_before && GetFileAttributesW(store_path.c_str()) != INVALID_FILE_ATTRIBUTES,
            "metadata-only coordination refuses a valid unresolved topology without performing its recovery write");
        ++recovery_identity_fixture::context.boot_id;
        const auto wrong_boot = chast::recover_display_topology_state_at(store_path, &error);
        --recovery_identity_fixture::context.boot_id;
        require(wrong_boot == chast::DisplayTopologyRestore::Failed && test_shared->write_count == writes_before &&
            GetFileAttributesW(store_path.c_str()) != INVALID_FILE_ATTRIBUTES,
            "a later boot cannot restore an identified topology or retire its pending evidence");
        ++recovery_identity_fixture::context.authentication_id;
        const auto wrong_login = chast::recover_display_topology_state_at(store_path, &error);
        --recovery_identity_fixture::context.authentication_id;
        require(wrong_login == chast::DisplayTopologyRestore::Failed && test_shared->write_count == writes_before &&
            GetFileAttributesW(store_path.c_str()) != INVALID_FILE_ATTRIBUTES,
            "a different login cannot reuse the original topology recovery identity");
        const auto result = chast::recover_display_topology_state_at(store_path, &error);
        require(result == chast::DisplayTopologyRestore::Restored,
            "a fresh process restores the saved topology from CVD5 and CDG1 disk records");
        require(read_test(QDC_ONLY_ACTIVE_PATHS).modes[0].sourceMode.width == 1920 && test_shared->write_count == 2,
            "new-process recovery restores exactly once without repeating the owner write");
        require(chast::DisplayChangeLease::topology(nullptr) != nullptr,
            "terminal disk record retires the pending topology exclusion");
        DeleteFileW((store_path + L".last").c_str());
        return;
    }
    if (scenario == L"normal" || scenario == L"handoff" || scenario == L"parent-fallback" || scenario == L"parent-skipped" ||
        scenario == L"async-normal" || scenario == L"async-external" || scenario == L"forged-exit") {
        require(WaitForSingleObject(owner.value, 12000) == WAIT_OBJECT_0, "normal owner completes topology recovery");
        DWORD exit = 99;
        const bool got_exit = GetExitCodeProcess(owner.value, &exit) != FALSE;
        if (!got_exit || exit != 0) std::printf("normal owner exit detail: got=%d code=%lu helper=%ld error=%s\n",
            got_exit, exit, test_shared->failed, test_shared->owner_error);
        require(got_exit && exit == 0, "normal owner reports no failure");
        const bool skipped = scenario == L"parent-skipped" || scenario == L"async-external";
        require(until([&] { return read_test(QDC_ONLY_ACTIVE_PATHS).paths.size() == (skipped ? 1u : 2u); }) &&
                test_shared->write_count == (skipped ? 1 : 2),
                "normal release restores once");
        return;
    }
    require(until([&] { return test_shared->ready || WaitForSingleObject(owner.value, 0) == WAIT_OBJECT_0; }) && test_shared->ready,
            "owner reaches selected crash boundary after guardian readiness");
    guard.value = OpenProcess(SYNCHRONIZE | PROCESS_TERMINATE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, test_shared->guard_pid);
    require(guard.value != nullptr, "supervisor observes independent topology guardian");
    require(!chast::DisplayChangeLease::mode(L"test-topology-guard-output", nullptr), "topology guard excludes temporary resolution changes");
    if (scenario == L"external") {
        TestLock lock; test_shared->active.mode[0].sourceMode.width = 1600;
    }
    if (scenario == L"identity") InterlockedExchange(&test_shared->replacement, 1);
    if (scenario == L"retry" || scenario == L"retry-external") InterlockedExchange(&test_shared->deny_restore, 1);
    require(TerminateProcess(owner.value, 23) && WaitForSingleObject(owner.value, 3000) == WAIT_OBJECT_0,
            "terminate only the isolated owner at the recorded boundary");
    if (scenario == L"retry" || scenario == L"retry-external") {
        require(until([] { return test_shared->restore_attempts >= 1; }) && WaitForSingleObject(guard.value, 0) == WAIT_TIMEOUT,
                "orphan guardian retains failed recovery");
        const auto observed = chast::DisplayChangeLease::observe();
        require(observed.known && observed.topology && !chast::DisplayChangeLease::topology(nullptr),
                "orphan topology occupation remains observable and excludes another owner");
        if (scenario == L"retry-external") { TestLock lock; test_shared->active.mode[0].sourceMode.width = 1600; }
        InterlockedExchange(&test_shared->deny_restore, 0);
    }
    require(WaitForSingleObject(guard.value, 6000) == WAIT_OBJECT_0, "guardian terminates after verified recovery or external-state refusal");
    const bool skipped = scenario == L"external" || scenario == L"identity" || scenario == L"retry-external";
    DWORD exit = 99;
    require(GetExitCodeProcess(guard.value, &exit) && exit == (skipped ? 5u : scenario == L"before" ? 6u : 0u),
            "guardian exit distinguishes restored and externally skipped layouts");
    require(chast::DisplayChangeLease::topology(nullptr) != nullptr, "terminal guardian releases shared topology occupation");
    const auto actual = read_test(QDC_ONLY_ACTIVE_PATHS);
    require(actual.paths.size() == (skipped ? 1u : 2u) &&
            actual.modes[0].sourceMode.width == (scenario == L"identity" ? 1280u : skipped ? 1600u : 1920u),
            "crash recovery preserves external state and restores only owned state");
    require(test_shared->write_count == (scenario == L"before" ? 0 : skipped ? 1 : 2), "guardian performs no invented or repeated writes");
}

Snapshot attachment_available() {
    auto all = desktop();
    auto source = all.modes[0], target = all.modes[1];
    auto path = all.paths[0];
    source.id = path.sourceInfo.id = 50; source.sourceMode.position.x = 3840;
    target.id = path.targetInfo.id = 50;
    path.sourceInfo.modeInfoIdx = 4; path.targetInfo.modeInfoIdx = 5;
    all.paths.push_back(path); all.modes.push_back(source); all.modes.push_back(target);
    return all;
}
int attachment_owner(const std::wstring& name, const std::wstring& scenario) {
    MemoryScope memory(name, false);
    test_owner = true;
    SetEnvironmentVariableW(L"CHAST_TOPOLOGY_GUARD_TEST_MAP", name.c_str());
    std::string error;
    if (scenario.starts_with(L"growth-")) {
        const bool headless = scenario.find(L"headless") != std::wstring::npos;
        const bool failed = scenario.find(L"failure") != std::wstring::npos;
        const auto create = [&](const chast::DisplayChangeLease& capability, std::string* detail) {
            require(test_shared->guardian_starts == 1 && capability.share_topology(detail) != nullptr,
                    "growth starts only after a topology guardian owns the pre-creation baseline");
            if (scenario == L"growth-before") { InterlockedExchange(&test_shared->ready, 1); Sleep(INFINITE); }
            if (scenario == L"growth-installer") {
                ProcessHandle package;
                package.value = CreateFileW(self_path().c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
                require(package.value != INVALID_HANDLE_VALUE, "retain the inert test executable as the package handle");
                DWORD code = 99;
                return chast::run_display_installer(self_path(), {L"--growth-driver", name}, L"", 7000, &code,
                    detail, capability, {reinterpret_cast<uintptr_t>(package.value)}, self_path()) && code == 0;
            }
            auto created = attachment_available();
            if (headless) created.paths.erase(created.paths.begin(), created.paths.begin() + 2);
            {
                TestLock lock;
                pack_test(created, test_shared->active); InterlockedIncrement(&test_shared->raw_creations);
            }
            if (scenario == L"growth-after" || scenario == L"growth-external") {
                InterlockedExchange(&test_shared->ready, 1); Sleep(INFINITE);
            }
            if (failed && detail) *detail = "simulated partial provider failure";
            return !failed;
        };
        const bool ok = chast::attach_transaction(1, nullptr, self_path(), &error, create);
        if (ok == failed) std::printf("growth detail: %s\n", error.c_str());
        require(ok != failed, "growth confirms its retained or failed result");
        return 0;
    }
    if (scenario == L"managed-count" || scenario == L"privacy-prepare") {
        const bool management = scenario == L"managed-count";
        chast::WindowsDisplayPrivacy temporary("1920x1080", L"", management);
        auto capability = chast::DisplayChangeLease::topology(&error);
        require(temporary.arm_saved(read_test(QDC_ONLY_ACTIVE_PATHS), std::move(capability), self_path(), &error),
                "temporary layout owns its guardian before provider creation");
        if (management) {
            std::vector<std::wstring> outputs;
            require(temporary.configure(1, &outputs, &error) && outputs.size() == 1,
                    "production management records its own raw-provider attachment");
        } else {
            std::wstring monitor;
            require(temporary.prepare(&monitor, &error) && !monitor.empty() && temporary.isolate(&error),
                    "production privacy prepares and isolates through its own recorded writes");
        }
        require(test_shared->raw_creations == 1 && test_shared->guardian_starts == 1,
                "temporary preparation never launches a competing persistent guardian");
        require(temporary.restore(&error) && temporary.restore_result() == chast::DisplayTopologyRestore::Restored,
                "temporary owner restores the original layout instead of retaining an inner attachment");
        return 0;
    }
    auto owner = scenario == L"shared-owner" || scenario.starts_with(L"removal-")
        ? chast::DisplayChangeLease::topology(&error) : nullptr;
    if (scenario == L"shared-owner" || scenario.starts_with(L"removal-"))
        require(owner != nullptr, "outer operation holds an explicit topology capability");
    if (scenario.starts_with(L"removal-")) {
        const auto change = [&](const chast::DisplayChangeLease& capability, std::string* detail) {
            ProcessHandle package;
            package.value = CreateFileW(self_path().c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
            require(package.value != INVALID_HANDLE_VALUE && capability.growth_journal(),
                    "removal starts with a retained direction-specific journal");
            const auto baseline = chast::memory_growth_probe(); DWORD code = 99;
            require(chast::run_display_installer(self_path(), {L"--late-growth-driver", L"0"}, L"", 7000,
                &code, detail, capability, {reinterpret_cast<uintptr_t>(package.value)}, self_path(),
                &baseline, nullptr, false) && code == 0,
                "supervised enableidd 0 test process drains before device observation");
            InterlockedExchange(&test_shared->pnp_count, 0);
            if (scenario == L"removal-late") {
                InterlockedExchange(&test_shared->ready, 1);
                Sleep(INFINITE);
                return false;
            }
            { TestLock lock; pack_test(desktop(), test_shared->active); pack_test(desktop(), test_shared->all); }
            const bool confirmed = chast::confirm_display_growth_step(capability,
                chast::memory_growth_probe(), detail,
                [](const auto& ids, std::string* failure_detail) {
                    return chast::memory_targets(ids, true, failure_detail);
                },
                [](const auto& ids, std::string* failure_detail) {
                    return chast::memory_targets(ids, false, failure_detail);
                });
            require(confirmed, "removal is confirmed only after exact PnP loss and CCD target departure");
            if (scenario == L"removal-failure" && detail) *detail = "simulated failure after confirmed removal";
            return scenario != L"removal-failure";
        };
        const bool ok = chast::attach_transaction(0, owner.get(), self_path(), &error, change);
        const bool expected = scenario == L"removal-success";
        if (ok != expected) std::printf("removal detail: %s\n", error.c_str());
        require(ok == expected, "removal reports either a retained result or the original failure");
        owner.reset();
        require(chast::DisplayChangeLease::topology(nullptr) != nullptr,
                "completed or recovered removal releases all topology capabilities");
        return 0;
    }
    const bool failure = scenario == L"failure" || scenario == L"headless-failure";
    const bool missing = scenario == L"missing-helper" || scenario == L"unchanged";
    const auto helper = missing ? self_path() + L".missing" : self_path();
    const bool attached = chast::attach_transaction(failure ? 2u : 1u, owner.get(), helper, &error);
    const bool expected = !failure && scenario != L"missing-helper" && scenario != L"commit-exit";
    if (attached != expected) std::printf("attachment detail: %s\n", error.c_str());
    require(attached == expected, "attachment reports verified success or its actual failure");
    if (!expected) require(!error.empty(), "failed attachment preserves a diagnostic");
    if (scenario == L"shared-owner") {
        require(!chast::DisplayChangeLease::topology(nullptr), "retiring nested guardian preserves the outer capability");
        owner.reset();
        require(chast::DisplayChangeLease::topology(nullptr) != nullptr, "outer operation releases only after its own lifetime ends");
    }
    if (scenario == L"headless-failure") require(error.find("headless") != std::string::npos,
        "partial headless attachment explains why its usable output was preserved");
    return 0;
}
int late_growth_owner(const std::wstring& name, const std::wstring& scenario) {
    MemoryScope memory(name, false); test_owner = true;
    SetEnvironmentVariableW(L"CHAST_TOPOLOGY_GUARD_TEST_MAP", name.c_str());
    std::string error;
    const bool normal = scenario.starts_with(L"normal-");
    const unsigned commands = scenario == L"normal-two" ? 2u : 1u;
    const auto create = [&](const chast::DisplayChangeLease& capability, std::string* detail) {
        ProcessHandle package;
        package.value = CreateFileW(self_path().c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                                   OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        require(package.value != INVALID_HANDLE_VALUE && capability.growth_journal(),
                "the topology guardian owns the growth journal before installer launch");
        for (unsigned command_index = 0; command_index < commands; ++command_index) {
            const auto baseline = chast::memory_growth_probe(); DWORD code = 99;
            const bool ok = chast::run_display_installer(scenario == L"not-launched" ? self_path() + L".missing" : self_path(),
                {L"--late-growth-driver", scenario == L"late-nonzero" ? L"17" : L"0"}, L"", 7000, &code,
                detail, capability, {reinterpret_cast<uintptr_t>(package.value)}, self_path(), &baseline);
            require(ok == (scenario != L"not-launched"), "installer launch is finished before simulating delayed driver effects");
            if (ok) require(code == (scenario == L"late-nonzero" ? 17u : 0u), "nonzero installer status remains distinct from delayed effects");
            if (normal) {
                InterlockedExchange(&test_shared->pnp_count, command_index + 1);
                auto arrived = attachment_available();
                if (command_index) {
                    auto source = arrived.modes[4], target = arrived.modes[5];
                    auto path = arrived.paths[2]; source.id = path.sourceInfo.id = 51;
                    target.id = path.targetInfo.id = 51; source.sourceMode.position.x = 5760;
                    path.sourceInfo.modeInfoIdx = 6; path.targetInfo.modeInfoIdx = 7;
                    arrived.paths.push_back(path); arrived.modes.push_back(source); arrived.modes.push_back(target);
                }
                { TestLock lock; pack_test(arrived, test_shared->active); pack_test(arrived, test_shared->all); }
                require(chast::confirm_display_growth_step(capability, chast::memory_growth_probe(), detail,
                    [](const auto& ids, std::string* error) { return chast::memory_targets(ids, true, error); },
                    [](const auto& ids, std::string* error) { return chast::memory_targets(ids, false, error); }),
                    "normal caller publishes each exact PnP and active-target result");
                continue;
            }
            if (scenario == L"late-observed") {
                InterlockedExchange(&test_shared->pnp_count, 1);
                { TestLock lock; pack_test(attachment_available(), test_shared->active); }
                require(chast::confirm_display_growth_step(capability, chast::memory_growth_probe(), detail,
                    [](const auto& ids, std::string* error) { return chast::memory_targets(ids, true, error); },
                    [](const auto& ids, std::string* error) { return chast::memory_targets(ids, false, error); }),
                    "publish the exact PnP and CCD observation before parent death");
            }
            InterlockedExchange(&test_shared->ready, 1); Sleep(INFINITE);
            return false;
        }
        return true;
    };
    const bool result = chast::attach_transaction(commands, nullptr, self_path(), &error, create);
    if (!result) std::printf("late owner detail: %s\n", error.c_str());
    require(normal && result, "normal growth confirms and retains all completed command effects");
    return 0;
}
void late_growth_test(const std::wstring& scenario, unsigned index) {
    const auto name = L"chast-late-growth-" + std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(index);
    MemoryScope memory(name, true);
    const bool headless = scenario == L"late-headless";
    if (headless) pack_test({}, test_shared->active);
    pack_test(attachment_available(), test_shared->all);
    ProcessHandle owner, guardian;
    struct Cleanup {
        ProcessHandle& owner; ProcessHandle& guardian;
        ~Cleanup() {
            for (HANDLE handle : {owner.value, guardian.value}) {
                if (handle && WaitForSingleObject(handle, 0) == WAIT_TIMEOUT) {
                    TerminateProcess(handle, 99); WaitForSingleObject(handle, 3000);
                }
            }
        }
    } cleanup{owner, guardian};
    std::wstring command = L"\"" + self_path() + L"\" --late-growth-owner " + name + L" " + scenario;
    STARTUPINFOW startup{}; startup.cb = sizeof(startup); PROCESS_INFORMATION child{};
    require(CreateProcessW(self_path().c_str(), command.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW,
        nullptr, nullptr, &startup, &child) != FALSE, "launch isolated owner for a driver effect after installer exit");
    owner.value = child.hProcess; CloseHandle(child.hThread);
    if (scenario.starts_with(L"normal-")) {
        require(WaitForSingleObject(owner.value, 10000) == WAIT_OBJECT_0, "normal growth owner completes the guarded transaction");
        DWORD code = 99;
        require(GetExitCodeProcess(owner.value, &code) && code == 0, "normal growth owner verified the retained result");
        require(read_test(QDC_ONLY_ACTIVE_PATHS).paths.size() == (scenario == L"normal-two" ? 4u : 3u) && test_shared->write_count == 0,
                "confirmed growth retains newly active outputs without a rollback write");
        require(chast::DisplayChangeLease::topology(nullptr) != nullptr, "confirmed growth releases all journal capabilities");
        return;
    }
    require(until([&] { return test_shared->ready || WaitForSingleObject(owner.value, 0) == WAIT_OBJECT_0; }) && test_shared->ready,
            "installer process tree and its supervisor have already completed");
    guardian.value = OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION | PROCESS_TERMINATE, FALSE, test_shared->guard_pid);
    require(guardian.value && TerminateProcess(owner.value, 23) && WaitForSingleObject(owner.value, 3000) == WAIT_OBJECT_0,
            "terminate only the owner before the asynchronous device effect");
    if (scenario == L"late-observed") {
        require(WaitForSingleObject(guardian.value, 6000) == WAIT_OBJECT_0,
                "a removal or addition with both PnP and CCD proof can recover immediately");
        DWORD code = 99;
        require(GetExitCodeProcess(guardian.value, &code) && code == 0 &&
                read_test(QDC_ONLY_ACTIVE_PATHS).paths.size() == 2 && test_shared->write_count == 1,
                "fully confirmed late growth restores only the original physical layout");
        require(chast::DisplayChangeLease::topology(nullptr) != nullptr,
                "confirmed late growth recovery releases the retained capability");
        return;
    }
    if (scenario != L"not-launched") {
        require(WaitForSingleObject(guardian.value, 1100) == WAIT_TIMEOUT && !chast::DisplayChangeLease::topology(nullptr) &&
                test_shared->write_count == 0, "unchanged PnP after installer exit does not release the recovery guardian");
        InterlockedExchange(&test_shared->pnp_count, 1);
        require(WaitForSingleObject(guardian.value, 1100) == WAIT_TIMEOUT && test_shared->write_count == 0,
                "PnP arrival without an active CCD target keeps restoration pending");
        if (scenario == L"late-scan") InterlockedExchange(&test_shared->pnp_error, 1);
        if (scenario == L"late-retry") InterlockedExchange(&test_shared->deny_restore, 1);
        auto arrived = attachment_available();
        if (headless) arrived.paths.erase(arrived.paths.begin(), arrived.paths.begin() + 2);
        if (scenario == L"late-external") arrived.modes[0].sourceMode.width = 1600;
        { TestLock lock; pack_test(arrived, test_shared->active); }
        if (scenario == L"late-scan") {
            require(WaitForSingleObject(guardian.value, 1100) == WAIT_TIMEOUT && test_shared->write_count == 0,
                    "incomplete PnP scans cannot release a pending effect even after CCD arrival");
            InterlockedExchange(&test_shared->pnp_error, 0);
        }
        if (scenario == L"late-retry") {
            require(until([] { return test_shared->restore_attempts > 0; }) && WaitForSingleObject(guardian.value, 0) == WAIT_TIMEOUT,
                    "a failed restore retains the guardian after delayed effect confirmation");
            InterlockedExchange(&test_shared->deny_restore, 0);
        }
    }
    require(WaitForSingleObject(guardian.value, 6000) == WAIT_OBJECT_0,
            "the guardian terminates only after evidence permits restoration or preservation");
    DWORD code = 99;
    const bool skipped = headless || scenario == L"late-external";
    const bool unchanged = scenario == L"not-launched";
    require(GetExitCodeProcess(guardian.value, &code) && code == (skipped ? 5u : unchanged ? 6u : 0u),
            "late effect recovery reports the actual restored, preserved or unlaunched outcome");
    const auto result = read_test(QDC_ONLY_ACTIVE_PATHS);
    require(result.paths.size() == (headless ? 1u : scenario == L"late-external" ? 3u : 2u) &&
            test_shared->write_count == (skipped || unchanged ? 0 : 1),
            "late recovery preserves headless and external layouts and restores owned changes once");
    require(chast::DisplayChangeLease::topology(nullptr) != nullptr, "late effect completion releases the retained capability");
}
void attachment_test(const std::wstring& scenario, unsigned index) {
    const auto name = L"chast-attachment-test-" + std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(index);
    MemoryScope memory(name, true);
    const bool growth = scenario.starts_with(L"growth-");
    const bool removal = scenario.starts_with(L"removal-");
    const bool headless = scenario.find(L"headless") != std::wstring::npos;
    pack_test(attachment_available(), test_shared->all);
    if (removal) {
        InterlockedExchange(&test_shared->pnp_count, 1);
        pack_test(attachment_available(), test_shared->active);
    }
    if (headless) pack_test({}, test_shared->active);
    if (scenario == L"unchanged") pack_test(attachment_available(), test_shared->active);
    const bool before = scenario == L"before" || scenario == L"headless-before" || scenario == L"growth-before";
    const bool retained = scenario == L"retained" || scenario == L"headless-retained";
    const bool during = scenario == L"during" || scenario == L"headless-during" || scenario == L"external" || scenario == L"retry" ||
        scenario == L"growth-after" || scenario == L"growth-external" || scenario == L"growth-installer" ||
        scenario == L"removal-late";
    test_shared->crash_stage = growth ? 0 : before ? 1 : during ? 2 : retained ? 3 : scenario == L"commit-exit" ? 5 : 0;
    ProcessHandle owner, guardian;
    struct Cleanup {
        ProcessHandle& owner; ProcessHandle& guardian;
        ~Cleanup() {
            InterlockedExchange(&test_shared->installer_release, 1);
            InterlockedExchange(&test_shared->deny_restore, 0);
            if (owner.value && WaitForSingleObject(owner.value, 0) == WAIT_TIMEOUT) {
                TerminateProcess(owner.value, 99); WaitForSingleObject(owner.value, 3000);
            }
            if (!guardian.value && test_shared->guard_pid)
                guardian.value = OpenProcess(SYNCHRONIZE | PROCESS_TERMINATE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, test_shared->guard_pid);
            if (guardian.value && WaitForSingleObject(guardian.value, 5000) == WAIT_TIMEOUT) {
                TerminateProcess(guardian.value, 99); WaitForSingleObject(guardian.value, 3000);
            }
        }
    } cleanup{owner, guardian};
    const auto exe = self_path();
    std::wstring command = L"\"" + exe + L"\" --attachment " + name + L" " + scenario;
    STARTUPINFOW startup{}; startup.cb = sizeof(startup); PROCESS_INFORMATION child{};
    require(CreateProcessW(exe.c_str(), command.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &startup, &child) != FALSE,
            "spawn isolated persistent attachment owner");
    CloseHandle(child.hThread); owner.value = child.hProcess;
    if (before || during || retained) {
        require(until([&] { return test_shared->ready || WaitForSingleObject(owner.value, 0) == WAIT_OBJECT_0; }) && test_shared->ready,
                "attachment reaches the selected write or retention boundary");
        guardian.value = OpenProcess(SYNCHRONIZE | PROCESS_TERMINATE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, test_shared->guard_pid);
        require(guardian.value != nullptr && !chast::DisplayChangeLease::mode(L"test-attachment-output", nullptr),
                "attachment guardian owns exclusion before the parent can disappear");
        if (scenario == L"external" || scenario == L"growth-external") { TestLock lock; test_shared->active.mode[0].sourceMode.width = 1600; }
        if (scenario == L"retry") InterlockedExchange(&test_shared->deny_restore, 1);
        require(TerminateProcess(owner.value, 23) && WaitForSingleObject(owner.value, 3000) == WAIT_OBJECT_0,
                "terminate only the memory-backed attachment owner");
        if (scenario == L"removal-late") {
            require(WaitForSingleObject(guardian.value, 1100) == WAIT_TIMEOUT &&
                    !chast::DisplayChangeLease::topology(nullptr) && test_shared->write_count == 0,
                    "deleted PnP identity with a still-active CCD target keeps recovery pending");
            { TestLock lock; pack_test(desktop(), test_shared->active); pack_test(desktop(), test_shared->all); }
        }
        if (scenario == L"growth-installer") {
            require(!chast::display_installer_idle() && !chast::DisplayChangeLease::topology(nullptr),
                    "orphaned provider command retains exclusion until it finishes changing topology");
            require(WaitForSingleObject(guardian.value, 1100) == WAIT_TIMEOUT && test_shared->restore_attempts == 0,
                    "topology guardian cannot finish or write while an installer can still create outputs");
            InterlockedExchange(&test_shared->installer_release, 1);
        }
        if (scenario == L"retry") {
            require(until([] { return test_shared->restore_attempts > 0; }) && WaitForSingleObject(guardian.value, 0) == WAIT_TIMEOUT &&
                    !chast::DisplayChangeLease::topology(nullptr), "failed orphan attachment recovery retains its exclusion");
            InterlockedExchange(&test_shared->deny_restore, 0);
        }
        require(WaitForSingleObject(guardian.value, 6000) == WAIT_OBJECT_0, "attachment guardian reaches a verified terminal result");
        DWORD code = 99;
        const DWORD expected = retained ? 7u : before ? 6u : headless || scenario == L"external" || scenario == L"growth-external" ? 5u : 0u;
        require(GetExitCodeProcess(guardian.value, &code) && code == expected,
                "guardian distinguishes retained, unchanged, skipped and restored attachment outcomes");
    } else {
        require(WaitForSingleObject(owner.value, 12000) == WAIT_OBJECT_0, "persistent attachment transaction completes");
        DWORD code = 99;
        const bool exited_ok = GetExitCodeProcess(owner.value, &code) && code == 0;
        if (!exited_ok) std::printf("attachment child exit code=%lu scenario=%ls\n", code, scenario.c_str());
        require(exited_ok, "attachment owner verifies the requested outcome");
    }
    const auto current = read_test(QDC_ONLY_ACTIVE_PATHS);
    if (removal) {
        require(current.paths.size() == 2 && test_shared->write_count == 0 && test_shared->pnp_count == 0,
                "confirmed removal leaves the surviving physical desktop without replaying display writes");
        require(until([] { return chast::DisplayChangeLease::topology(nullptr) != nullptr; }),
                "removal transaction releases the retained topology capability");
        return;
    }
    const bool temporary = scenario == L"managed-count" || scenario == L"privacy-prepare";
    const bool rolled_back = temporary || scenario == L"failure" || scenario == L"during" || scenario == L"retry" ||
        scenario == L"growth-failure" || scenario == L"growth-after" || scenario == L"growth-installer";
    const bool untouched = before || scenario == L"missing-helper";
    const size_t count = scenario == L"unchanged" ? 3u : untouched || rolled_back ? (headless ? 0u : 2u) : headless ? 1u : 3u;
    require(current.paths.size() == count, "attachment keeps committed outputs and never removes a headless host's usable output");
    const LONG wanted_writes = scenario == L"unchanged" || untouched ? 0 : scenario == L"privacy-prepare" ? 3 : rolled_back ? 2 : 1;
    if (growth) require(test_shared->write_count == (rolled_back ? 1 : 0),
        "growth restoration owns the pre-creation desktop and does not repeat already attached writes");
    else if (temporary) require(test_shared->restore_attempts == 1 && test_shared->write_count == 3,
        "temporary attachment has two recorded layout writes and exactly one guardian restoration");
    else require(test_shared->write_count == wanted_writes, "attachment has exactly the expected writes and no post-commit rollback");
    if (scenario == L"external" || scenario == L"growth-external") require(current.modes[0].sourceMode.width == 1600, "operator edits survive incomplete attachment recovery");
    if (scenario == L"unchanged" || scenario == L"missing-helper") require(test_shared->guard_pid == 0, "no helper or display write is invented for a no-op or failed launch");
    require(until([] { return chast::DisplayChangeLease::topology(nullptr) != nullptr; }),
            "finished attachment releases all nested capabilities");
}

int replacement_owner(const std::wstring& name, const std::wstring& scenario) {
    MemoryScope memory(name, false); test_owner = true;
    SetEnvironmentVariableW(L"CHAST_TOPOLOGY_GUARD_TEST_MAP", name.c_str());
    auto owner = std::make_unique<chast::WindowsDisplayPrivacy>("1920x1080", L"", true);
    std::string error;
    const bool growth = scenario == L"growth";
    const bool retained = scenario == L"retained";
    if (scenario == L"initial-timeout") {
        InterlockedExchange(&test_shared->hold_initial_startup, 1);
        require(!owner->arm_saved(read_test(QDC_ONLY_ACTIVE_PATHS), chast::DisplayChangeLease::topology(&error),
                                 self_path(), &error), "initial ready timeout refuses to arm a topology transaction");
        auto wanted = read_test(QDC_ONLY_ACTIVE_PATHS); wanted.paths.resize(1);
        require(!owner->apply_owned(wanted, &error) && !owner->begin_growth(1, &error) && test_shared->write_count == 0,
                "a retained but unready process handle cannot authorize topology writes or driver growth");
        InterlockedExchange(&test_shared->ready, 1);
        require(until([] { return test_shared->release_replacement != 0; }), "supervisor releases initial startup after refusal checks");
        owner.reset();
        return 0;
    }
    require(owner->arm_saved(read_test(QDC_ONLY_ACTIVE_PATHS), chast::DisplayChangeLease::topology(&error),
                            self_path(), &error, growth || retained), "arm original guardian for replacement test");
    if (growth) {
        require(owner->begin_growth(1, &error), "publish pre-creation topology before delayed growth");
        auto capability = owner->creation_capability(&error);
        ProcessHandle package;
        package.value = CreateFileW(self_path().c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                                   OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        auto before = chast::memory_growth_probe(); DWORD code = 99;
        require(capability && package.value != INVALID_HANDLE_VALUE && chast::run_display_installer(self_path(),
            {L"--late-growth-driver", L"0"}, L"", 7000, &code, &error, *capability,
            {reinterpret_cast<uintptr_t>(package.value)}, self_path(), &before) && code == 0,
            "finish a real inert installer while its device effect is still pending");
    } else {
        auto wanted = read_test(QDC_ONLY_ACTIVE_PATHS);
        wanted.paths.resize(1); wanted.modes[0].sourceMode.width = 1280;
        require(owner->apply_owned(wanted, &error), "write a recorded memory-only temporary topology");
    }
    if (retained) {
        test_shared->crash_stage = 5;
        require(!owner->retain_attachment(&error), "retention survives guardian death but release is initially pending");
        require(until([&] { return owner->poll_restore(&error); }), "replacement confirms retained disposition without restoring it");
        require(test_shared->guardian_starts == 2 && test_shared->write_count == 1,
                "retained attachment replacement neither replays nor rolls back display writes");
        return 0;
    }
    ProcessHandle installer_job, inert_installer, inert_thread;
    if (scenario == L"installer-active") {
        installer_job.value = CreateJobObjectW(nullptr, chast::display_installer_job_name);
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
        limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        std::wstring inert_command = L"\"" + self_path() + L"\" --inert-never-resumed";
        STARTUPINFOW startup{}; startup.cb = sizeof(startup); PROCESS_INFORMATION process{};
        require(installer_job.value && SetInformationJobObject(installer_job.value, JobObjectExtendedLimitInformation,
                &limits, sizeof(limits)) && CreateProcessW(self_path().c_str(), inert_command.data(), nullptr, nullptr,
                FALSE, CREATE_NO_WINDOW | CREATE_SUSPENDED, nullptr, nullptr, &startup, &process),
                "launch only an inert suspended test process for the installer exclusion boundary");
        inert_installer.value = process.hProcess; inert_thread.value = process.hThread;
        require(AssignProcessToJobObject(installer_job.value, inert_installer.value) != FALSE,
                "put the inert process in the installer job before recovery handoff");
        InterlockedExchange(&test_shared->installer_pid, process.dwProcessId);
    }
    InterlockedExchange(&test_shared->deny_parent_restore, 1);
    InterlockedExchange(&test_shared->deny_restore, 1);
    ProcessHandle old;
    old.value = OpenProcess(SYNCHRONIZE | PROCESS_TERMINATE, FALSE, test_shared->guard_pid);
    require(old.value && TerminateProcess(old.value, 0) && WaitForSingleObject(old.value, 3000) == WAIT_OBJECT_0,
            "terminate only the isolated original guardian without publishing completion");
    if (scenario == L"launch-retry") InterlockedExchange(&test_shared->deny_relaunch, 1);
    if (scenario == L"delayed-start") InterlockedExchange(&test_shared->hold_replacement, 1);
    if (scenario == L"failed-start") InterlockedExchange(&test_shared->fail_replacement_startup, 1);
    if (scenario == L"destructor") owner.reset();
    else {
        const auto start = GetTickCount64();
        require(!(scenario == L"explicit" ? owner->restore(&error) : owner->restore_step(&error)),
                "failed parent restoration remains pending during guardian replacement");
        require(owner->restore_result() == chast::DisplayTopologyRestore::Failed && !error.empty(),
                "starting a replacement cannot count as completed recovery");
        if (scenario == L"delayed-start") {
            require(GetTickCount64() - start < 2000, "replacement handoff does not wait for the new helper's ready acknowledgment");
            for (int i = 0; i < 5; ++i)
                require(!owner->poll_restore(&error) && !owner->restore_step(&error), "live unready replacement remains pending");
            require(test_shared->launch_attempts == 2, "slow startup never authorizes a duplicate recovery writer");
        }
        if (scenario == L"launch-retry") {
            require(test_shared->launch_attempts == 2 && test_shared->guardian_starts == 1 &&
                    !chast::DisplayChangeLease::topology(nullptr), "failed relaunch keeps the original journal and lease in its owner");
            const LONG attempts = test_shared->launch_attempts, writes_before = test_shared->write_count;
            require(!owner->poll_restore(&error) && attempts == test_shared->launch_attempts && writes_before == test_shared->write_count,
                    "read-only polling neither launches a helper nor writes after failed relaunch");
            InterlockedExchange(&test_shared->deny_relaunch, 0); Sleep(550);
            require(!owner->restore_step(&error), "an explicit retry can replace a previously failed helper launch");
        }
    }
    require(until([] { return test_shared->guardian_starts >= 2; }), "a new independent guardian inherits the existing journals");
    if (scenario == L"second-crash" || scenario == L"failed-start") {
        ProcessHandle second;
        second.value = OpenProcess(SYNCHRONIZE | PROCESS_TERMINATE, FALSE, test_shared->guard_pid);
        if (scenario == L"second-crash") {
            require(second.value && TerminateProcess(second.value, 0) && WaitForSingleObject(second.value, 3000) == WAIT_OBJECT_0,
                    "simulate a second guardian loss while the original recovery remains pending");
        } else {
            require(second.value && WaitForSingleObject(second.value, 3000) == WAIT_OBJECT_0,
                    "a replacement can exit before acknowledging its inherited snapshots");
            const auto attempts = test_shared->launch_attempts, writes_before = test_shared->write_count;
            require(!owner->poll_restore(&error) && attempts == test_shared->launch_attempts && writes_before == test_shared->write_count,
                    "zero exit of an unready replacement is neither completed recovery nor a trigger for status writes");
            InterlockedExchange(&test_shared->fail_replacement_startup, 0);
        }
        Sleep(550);
        require(!owner->restore_step(&error) && until([] { return test_shared->guardian_starts == 3; }),
                "another explicit retry reuses the same uncompleted journal after a second crash");
    }
    require(!chast::DisplayChangeLease::topology(nullptr), "replacement retains topology exclusion across parent handoff");
    InterlockedExchange(&test_shared->ready, 1); Sleep(INFINITE);
    return 1;
}
void replacement_test(const std::wstring& scenario, unsigned index) {
    const auto name = L"chast-guardian-replacement-" + std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(index);
    MemoryScope memory(name, true); pack_test(attachment_available(), test_shared->all);
    ProcessHandle owner, guardian, installer_job;
    struct Cleanup {
        ProcessHandle& owner; ProcessHandle& guardian;
        ~Cleanup() {
            if (owner.value && WaitForSingleObject(owner.value, 0) == WAIT_TIMEOUT) {
                TerminateProcess(owner.value, 99); WaitForSingleObject(owner.value, 3000);
            }
            if (!guardian.value && test_shared->guard_pid)
                guardian.value = OpenProcess(SYNCHRONIZE | PROCESS_TERMINATE, FALSE, test_shared->guard_pid);
            if (guardian.value && WaitForSingleObject(guardian.value, 0) == WAIT_TIMEOUT) {
                TerminateProcess(guardian.value, 99); WaitForSingleObject(guardian.value, 3000);
            }
        }
    } cleanup{owner, guardian};
    std::wstring command = L"\"" + self_path() + L"\" --replacement " + name + L" " + scenario;
    STARTUPINFOW startup{}; startup.cb = sizeof(startup); PROCESS_INFORMATION child{};
    require(CreateProcessW(self_path().c_str(), command.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW,
        nullptr, nullptr, &startup, &child) != FALSE, "launch isolated owner for guardian replacement");
    owner.value = child.hProcess; CloseHandle(child.hThread);
    if (scenario == L"retained") {
        require(WaitForSingleObject(owner.value, 10000) == WAIT_OBJECT_0, "retained replacement finishes");
        DWORD code = 99;
        require(GetExitCodeProcess(owner.value, &code) && code == 0, "retained replacement evidence was verified by its owner");
        require(read_test(QDC_ONLY_ACTIVE_PATHS).paths.size() == 1 && test_shared->write_count == 1,
                "retained topology remains intact after replacement");
        require(chast::DisplayChangeLease::topology(nullptr) != nullptr, "retained result releases occupation");
        return;
    }
    require(until([&] { return test_shared->ready || WaitForSingleObject(owner.value, 0) == WAIT_OBJECT_0; }, 10000) && test_shared->ready,
            "owner hands off to the replacement guardian before its own exit");
    guardian.value = OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION | PROCESS_TERMINATE, FALSE, test_shared->guard_pid);
    if (scenario == L"initial-timeout") {
        require(guardian.value && WaitForSingleObject(guardian.value, 0) == WAIT_TIMEOUT &&
                !chast::DisplayChangeLease::topology(nullptr) && test_shared->launch_attempts == 1,
                "initial timeout retains its live helper and never launches a duplicate");
        InterlockedExchange(&test_shared->release_replacement, 1);
        require(WaitForSingleObject(owner.value, 3000) == WAIT_OBJECT_0 && WaitForSingleObject(guardian.value, 3000) == WAIT_OBJECT_0,
                "unarmed owner and late initial guardian release without changing displays");
        DWORD code = 99;
        require(GetExitCodeProcess(owner.value, &code) && code == 0 && test_shared->write_count == 0 &&
                chast::DisplayChangeLease::topology(nullptr) != nullptr, "failed initial arm never creates a recovery write or leaks occupation");
        return;
    }
    if (scenario == L"installer-active") {
        installer_job.value = OpenJobObjectW(JOB_OBJECT_QUERY | JOB_OBJECT_TERMINATE, FALSE, chast::display_installer_job_name);
        require(installer_job.value != nullptr, "retain the isolated installer job across test owner death");
    }
    require(guardian.value && TerminateProcess(owner.value, 23) && WaitForSingleObject(owner.value, 3000) == WAIT_OBJECT_0,
            "terminate only the owner after replacement handoff");
    require(WaitForSingleObject(guardian.value, 1100) == WAIT_TIMEOUT && !chast::DisplayChangeLease::topology(nullptr),
            "replacement survives parent death and retains its recovery obligation");
    if (scenario == L"external") { TestLock lock; test_shared->active.mode[0].sourceMode.width = 1600; }
    if (scenario == L"growth") {
        InterlockedExchange(&test_shared->pnp_count, 1);
        require(WaitForSingleObject(guardian.value, 1100) == WAIT_TIMEOUT && test_shared->write_count == 0,
                "replacement retains CDG1 effects through a PnP-only arrival");
        TestLock lock; pack_test(attachment_available(), test_shared->active);
    }
    InterlockedExchange(&test_shared->release_replacement, 1);
    InterlockedExchange(&test_shared->deny_restore, 0);
    if (scenario == L"installer-active") {
        require(WaitForSingleObject(guardian.value, 1100) == WAIT_TIMEOUT && test_shared->write_count == 1,
                "replacement waits for the still-running installer instead of restoring too early");
        require(TerminateJobObject(installer_job.value, 0) != FALSE,
                "terminate only the suspended test installer before permitting restoration");
    }
    require(WaitForSingleObject(guardian.value, 6000) == WAIT_OBJECT_0, "replacement reaches a verified final recovery outcome");
    DWORD code = 99; const bool skipped = scenario == L"external";
    require(GetExitCodeProcess(guardian.value, &code) && code == (skipped ? 5u : 0u),
            "replacement preserves restored versus externally skipped result semantics");
    const auto current = read_test(QDC_ONLY_ACTIVE_PATHS);
    require(current.paths.size() == (skipped ? 1u : 2u) && current.modes[0].sourceMode.width == (skipped ? 1600u : 1920u),
            "replacement uses the original snapshot instead of saving the already changed desktop");
    require(test_shared->write_count == (skipped || scenario == L"growth" ? 1 : 2),
            "replacement restores exactly once and never replays the original user write");
    require(chast::DisplayChangeLease::topology(nullptr) != nullptr, "confirmed replacement recovery releases the shared capability");
}
}

int wmain(int argc, wchar_t** argv) {
    try {
        if (argc >= 2 && (std::wstring(argv[1]) == L"--installer" || std::wstring(argv[1]) == L"--installer-growth"))
            return chast::run_display_installer_guard(argc, argv);
        if (argc == 3 && std::wstring(argv[1]) == L"--late-growth-driver") return std::wstring(argv[2]) == L"17" ? 17 : 0;
        if (argc == 4 && std::wstring(argv[1]) == L"--late-growth-owner") return late_growth_owner(argv[2], argv[3]);
        if (argc == 4 && std::wstring(argv[1]) == L"--replacement") return replacement_owner(argv[2], argv[3]);
        if (argc == 3 && std::wstring(argv[1]) == L"--growth-driver") {
            MemoryScope memory(argv[2], false);
            InterlockedExchange(&test_shared->installer_pid, GetCurrentProcessId());
            InterlockedExchange(&test_shared->ready, 1);
            require(until([] { return test_shared->installer_release != 0; }), "supervisor releases the orphaned simulated driver command");
            TestLock lock; pack_test(attachment_available(), test_shared->active);
            InterlockedIncrement(&test_shared->raw_creations); return 0;
        }
        if (argc == 4 && std::wstring(argv[1]) == L"--owner") return owner_main(argv[2], argv[3]);
        if (argc == 4 && std::wstring(argv[1]) == L"--attachment") return attachment_owner(argv[2], argv[3]);
        if (argc >= 2 && argv[1][0] >= L'0' && argv[1][0] <= L'9') {
            if (argc != 8) return 80 + argc;
            wchar_t name[256]{};
            if (!GetEnvironmentVariableW(L"CHAST_TOPOLOGY_GUARD_TEST_MAP", name, 256)) return 2;
            HANDLE probe_section = OpenFileMappingW(FILE_MAP_ALL_ACCESS, FALSE, name);
            HANDLE probe_mutex = OpenMutexW(SYNCHRONIZE | MUTEX_MODIFY_STATE, FALSE,
                (std::wstring(name) + L"-mutex").c_str());
            if (probe_section) CloseHandle(probe_section);
            if (probe_mutex) CloseHandle(probe_mutex);
            if (!probe_section || !probe_mutex) return 44;
            MemoryScope memory(name, false, false);
            if (!test_shared || !test_mutex) return 45;
            InterlockedExchange(&test_shared->guard_pid, static_cast<LONG>(GetCurrentProcessId()));
            InterlockedIncrement(&test_shared->guardian_starts);
            if (test_shared->guardian_starts == 1 && test_shared->hold_initial_startup)
                require(until([] { return test_shared->release_replacement != 0; }, 15000), "supervisor releases delayed initial guardian startup");
            if (test_shared->guardian_starts > 1 && test_shared->fail_replacement_startup) return 0;
            if (test_shared->guardian_starts > 1 && test_shared->hold_replacement)
                require(until([] { return test_shared->release_replacement != 0; }, 15000), "supervisor releases delayed replacement startup");
            const int result = chast::run_display_recovery_guard(argc, argv);
            InterlockedExchange(&test_shared->failed, result);
            return result;
        }
        TopologyStoreCleanup store_cleanup;
        if (!store_cleanup.create()) {
            std::puts("FAIL create isolated topology journal test directory"); return 1;
        }
        if (unit_tests()) return 1;
        growth_journal_tests();
        durable_store_failure_tests();
        if (failures) return 1;
        unsigned index = 0;
        for (const auto* scenario : {L"normal", L"handoff", L"before", L"during", L"after", L"external", L"identity", L"retry", L"retry-external", L"parent-fallback", L"parent-skipped", L"async-normal", L"async-external", L"forged-exit", L"all-crash"}) {
            std::printf("\nscenario %ls\n", scenario); process_test(scenario, ++index);
        }
        std::puts("topology recovery process scenarios: 15/15 PASS");
        for (const auto* scenario : {L"success", L"headless-success", L"failure", L"headless-failure", L"missing-helper",
                L"unchanged", L"shared-owner", L"before", L"during", L"retained", L"external", L"retry",
                L"headless-before", L"headless-during", L"headless-retained", L"commit-exit", L"managed-count", L"privacy-prepare",
                L"removal-success", L"removal-failure", L"removal-late"}) {
            std::printf("\nattachment %ls\n", scenario); attachment_test(scenario, ++index);
        }
        std::puts("attachment, removal and temporary-owner process scenarios: 21/21 PASS");
        for (const auto* scenario : {L"growth-success", L"growth-failure", L"growth-before", L"growth-after",
                L"growth-external", L"growth-headless", L"growth-headless-failure", L"growth-installer"}) {
            std::printf("\ngrowth %ls\n", scenario); attachment_test(scenario, ++index);
        }
        std::puts("pre-creation topology process scenarios: 8/8 PASS");
        for (const auto* scenario : {L"late", L"late-observed", L"late-nonzero", L"late-external", L"late-scan",
                L"late-headless", L"not-launched", L"late-retry", L"normal-one", L"normal-two"}) {
            std::printf("\ndelayed growth %ls\n", scenario); late_growth_test(scenario, ++index);
        }
        std::puts("post-installer growth handoff process scenarios: 10/10 PASS");
        for (const auto* scenario : {L"explicit", L"step", L"destructor", L"launch-retry", L"delayed-start",
                L"external", L"second-crash", L"growth", L"retained", L"failed-start", L"installer-active", L"initial-timeout"}) {
            std::printf("\nreplacement %ls\n", scenario); replacement_test(scenario, ++index);
        }
        std::puts("topology guardian replacement process scenarios: 12/12 PASS");
        return 0;
    } catch (const std::exception& error) { std::printf("FAIL %s\n", error.what()); return 1; }
}
