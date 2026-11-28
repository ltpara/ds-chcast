#include "win/display_installer.h"
#include "win/display_growth.h"
#include "win/display_driver_store.h"
#include "win/display_topology_store.h"
#include "chast/machine_state_security.h"
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <stdexcept>
#include <chrono>

namespace {
void require(bool ok, const char* text) {
    std::printf("%s %s\n", ok ? "ok  " : "FAIL", text);
    if (!ok) throw std::runtime_error(text);
}
struct Handle { HANDLE value = nullptr; ~Handle() { if (value && value != INVALID_HANDLE_VALUE) CloseHandle(value); } };
struct State {
    chast::DisplayGrowthJournal growth; // Section prefix also mapped by the real helper.
    volatile LONG ready = 0, guardian = 0, installer = 0, descendant = 0, writes = 0;
    volatile LONG release = 0, checkpoint = 0, result = -1;
    volatile LONG commands = 0, confirmed = 0;
    volatile LONG effect_stage = 0, effect_checks = 0, effect_observed = 0;
    volatile LONG ownership_commits = 0;
    DWORD code = 99;
};
State* state = nullptr;
bool owner_process = false;
bool deny_store_directory = false, deny_store_file = false, deny_store_hardening = false;
bool fail_store_flush = false, short_store_write = false;
std::wstring store_root() {
    wchar_t root[32768]{};
    const auto size = GetEnvironmentVariableW(L"CHAST_DRIVER_STORE_ROOT", root, 32768);
    return size && size < 32768 ? std::wstring(root, size) : std::wstring();
}
std::wstring topology_store_path() {
    wchar_t path[32768]{};
    const auto size = GetEnvironmentVariableW(L"CHAST_INSTALLER_TEST_TOPOLOGY_STORE", path,
                                               static_cast<DWORD>(std::size(path)));
    return size && size < std::size(path) ? std::wstring(path, size) : std::wstring();
}
bool store_directory_trusted(const std::wstring& path, std::string*) {
    auto normalized = path.starts_with(L"\\\\?\\") ? path.substr(4) : path;
    return !deny_store_directory && !store_root().empty() && normalized == store_root() + L"\\chast";
}
bool store_file_trusted(void* file, std::string*) {
    wchar_t path[32768]{};
    const auto size = GetFinalPathNameByHandleW(file, path, 32768, FILE_NAME_NORMALIZED);
    return !deny_store_file && size && size < 32768 &&
        store_directory_trusted(std::filesystem::path(path).parent_path().wstring(), nullptr);
}
bool store_harden(void* file, const std::wstring&, std::string*) { return !deny_store_hardening && store_file_trusted(file, nullptr); }
bool store_path_trusted(const std::wstring& path, std::string*) {
    return !deny_store_file && store_directory_trusted(std::filesystem::path(path).parent_path().wstring(), nullptr);
}
BOOL WINAPI store_flush(HANDLE file) { return fail_store_flush ? FALSE : FlushFileBuffers(file); }
BOOL WINAPI store_write(HANDLE file, LPCVOID bytes, DWORD size, LPDWORD written, LPOVERLAPPED overlapped) {
    return WriteFile(file, bytes, short_store_write && size ? size - 1 : size, written, overlapped);
}
chast::VirtualDisplayProbe driver_probe(chast::DisplayDriverAction action, bool completed) {
    chast::VirtualDisplayProbe p; p.platform_supported = true;
    const bool present = action == chast::DisplayDriverAction::Install ? completed :
        action == chast::DisplayDriverAction::Remove ? !completed : true;
    if (present) {
        p.adapter_present = p.service_registered = true;
        p.adapter_instances = {L"root\\usbmmidd\\test"};
    }
    if (action == chast::DisplayDriverAction::Stop && !completed) {
        p.monitor_instances = {L"monitor\\old"}; p.active_monitors = 1;
    }
    return p;
}
bool effect_ready(chast::DisplayDriverEffectJournal& journal, std::string* error) {
    InterlockedIncrement(&state->effect_checks);
    if (state->checkpoint == 2) {
        while (state->effect_stage != 1) Sleep(10);
        return true; // Exit-zero helper without a published completion.
    }
    const bool result = chast::display_driver_effect_ready(journal, error, [&] {
        auto p = driver_probe(journal.action, state->effect_stage == 1);
        if (state->effect_stage == 2) p.scan_error = "injected incomplete scan";
        if (state->effect_stage == 3) { p.adapter_present = p.service_registered = true;
            p.adapter_instances = {L"root\\usbmmidd\\external", L"root\\usbmmidd\\test"}; }
        return p;
    }, [&](const auto&, std::string*) { return state->effect_stage == 1; });
    if (result) InterlockedExchange(&state->effect_observed, journal.outcome);
    return result;
}
BOOL WINAPI create_process(LPCWSTR app, LPWSTR command, LPSECURITY_ATTRIBUTES process_security,
    LPSECURITY_ATTRIBUTES thread_security, BOOL inherit, DWORD flags, LPVOID environment,
    LPCWSTR directory, LPSTARTUPINFOW startup, LPPROCESS_INFORMATION process) {
    if (state && owner_process && std::wstring(command).find(L" \"--fake\" ") != std::wstring::npos && state->checkpoint == 1) {
        InterlockedExchange(&state->ready, 1); Sleep(INFINITE);
    }
    return CreateProcessW(app, command, process_security, thread_security, inherit, flags, environment, directory, startup, process);
}
}
bool test_commit_virtual_display_install_transaction(bool previous_present,
    const std::string& previous_json, const std::string& resulting_json, std::string* error) {
    chast::VirtualDisplayInstallRecord resulting;
    chast::VirtualDisplayInstallRecord previous;
    std::string detail;
    const bool valid = previous_present &&
        chast::parse_virtual_display_install_json(previous_json, &previous, &detail) &&
        chast::parse_virtual_display_install_json(resulting_json, &resulting, &detail) &&
        !resulting.transaction_id.empty() && resulting.owned;
    if (!valid) {
        if (error) *error = "test ownership metadata was not preserved";
        return false;
    }
    InterlockedIncrement(&state->ownership_commits);
    if (error) error->clear();
    return true;
}
// All filesystem operations are real; only ACL checks/hardening are replaced
// within this source include, scoped to this test's unique temporary directory.
#define machine_state_directory_trusted ::store_directory_trusted
#define machine_state_file_handle_trusted ::store_file_trusted
#define harden_machine_state_file_handle ::store_harden
#define machine_state_file_trusted ::store_path_trusted
#define FlushFileBuffers ::store_flush
#define WriteFile ::store_write
#define commit_virtual_display_install_transaction ::test_commit_virtual_display_install_transaction
#include "../src/win/display_driver_store.cc"
#undef machine_state_directory_trusted
#undef machine_state_file_handle_trusted
#undef harden_machine_state_file_handle
#undef machine_state_file_trusted
#undef FlushFileBuffers
#undef WriteFile
#undef commit_virtual_display_install_transaction
// Exercise the production launcher; only a checkpoint before the fake program
// is intercepted. No test ever invokes a driver installer or display API.
#define CreateProcessW ::create_process
#define display_driver_effect_ready ::effect_ready
#include "../src/win/display_installer.cc"
#undef CreateProcessW
#undef display_driver_effect_ready
#include "host/virtual_display_driver.h"

namespace {
struct Mapping {
    Handle handle;
    explicit Mapping(const std::wstring& name, bool create) {
        handle.value = create ? CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, sizeof(State), name.c_str())
                              : OpenFileMappingW(FILE_MAP_ALL_ACCESS, FALSE, name.c_str());
        if (handle.value) state = static_cast<State*>(MapViewOfFile(handle.value, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(State)));
        require(state != nullptr, "open isolated installer test state");
        if (create) *state = {};
    }
    ~Mapping() { if (state) UnmapViewOfFile(state); state = nullptr; }
};
std::wstring executable() { wchar_t path[32768]{}; GetModuleFileNameW(nullptr, path, 32768); return path; }
std::wstring map_name() { wchar_t name[256]{}; GetEnvironmentVariableW(L"CHAST_INSTALLER_TEST_MAP", name, 256); return name; }
std::wstring package_name() { wchar_t name[32768]{}; GetEnvironmentVariableW(L"CHAST_INSTALLER_TEST_FILE", name, 32768); return name; }
template<class F> bool until(F predicate) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(7);
    do { if (predicate()) return true; Sleep(10); } while (std::chrono::steady_clock::now() < deadline);
    return false;
}
void stop(DWORD pid) {
    if (!pid) return;
    Handle process; process.value = OpenProcess(PROCESS_TERMINATE | SYNCHRONIZE, FALSE, pid);
    if (process.value && WaitForSingleObject(process.value, 0) == WAIT_TIMEOUT) {
        TerminateProcess(process.value, 99); WaitForSingleObject(process.value, 3000);
    }
}
bool file_locked() {
    Handle file; file.value = CreateFileW(package_name().c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    return file.value == INVALID_HANDLE_VALUE && GetLastError() == ERROR_SHARING_VIOLATION;
}
struct StoreDirectory {
    std::wstring root, old_program_data;
    explicit StoreDirectory(unsigned index) {
        wchar_t temp[32768]{}, old[32768]{};
        GetTempPathW(32768, temp);
        const auto length = GetEnvironmentVariableW(L"ProgramData", old, 32768);
        if (length && length < 32768) old_program_data.assign(old, length);
        root = (std::filesystem::path(temp) / (L"chast-driver-store-" + std::to_wstring(GetCurrentProcessId()) +
            L"-" + std::to_wstring(GetTickCount64()) + L"-" + std::to_wstring(index))).wstring();
        require(CreateDirectoryW(root.c_str(), nullptr) && CreateDirectoryW((root + L"\\chast").c_str(), nullptr),
            "create a unique driver journal test directory");
        SetEnvironmentVariableW(L"CHAST_DRIVER_STORE_ROOT", root.c_str());
        SetEnvironmentVariableW(L"ProgramData", root.c_str());
    }
    ~StoreDirectory() {
        // Only fixture-created names in this unique directory are removed.
        DeleteFileW((root + L"\\chast\\display-driver.pending").c_str());
        DeleteFileW((root + L"\\chast\\display-driver.pending.last").c_str());
        DeleteFileW((root + L"\\chast\\alias").c_str());
        RemoveDirectoryW((root + L"\\chast").c_str()); RemoveDirectoryW(root.c_str());
        SetEnvironmentVariableW(L"CHAST_DRIVER_STORE_ROOT", nullptr);
        SetEnvironmentVariableW(L"ProgramData", old_program_data.empty() ? nullptr : old_program_data.c_str());
    }
};
void store_tests() {
    using chast::DisplayDriverAction;
    using chast::DisplayDriverEffectJournal;
    unsigned index = 0;
    for (const auto* name : {L"prepared", L"intent", L"drained", L"terminal", L"torn", L"flush", L"corrupt", L"untrusted", L"hardlink", L"retire-retry"}) {
        StoreDirectory dir(++index);
        const auto path = chast::display_driver_pending_path();
        DisplayDriverEffectJournal journal;
        std::string error;
        require(chast::prepare_display_driver_effect(journal, {DisplayDriverAction::Install,
            driver_probe(DisplayDriverAction::Install, false)}, &error), "prepare journal baseline");
        Handle file;
        file.value = chast::create_display_driver_store(path, journal, &error);
        require(file.value != INVALID_HANDLE_VALUE && !chast::display_driver_disk_idle(), "created durable baseline blocks new display operations");
        require(chast::create_display_driver_store(path, journal, &error) == INVALID_HANDLE_VALUE,
            "a second transaction cannot overwrite existing evidence");
        require(!chast::recover_display_driver_store(path, &error), "live writer prevents a second recovery owner");
        const std::wstring scenario = name;
        if (scenario != L"prepared" && scenario != L"untrusted" && scenario != L"hardlink" && scenario != L"retire-retry") {
            journal.execution = 1;
            short_store_write = scenario == L"torn"; fail_store_flush = scenario == L"flush";
            const bool wrote = chast::append_display_driver_store(file.value, journal, &error);
            require(wrote == (!short_store_write && !fail_store_flush), "intent write reports short write and flush failures");
            short_store_write = fail_store_flush = false;
        }
        if (scenario == L"drained" || scenario == L"terminal") {
            journal.execution = 3;
            require(chast::append_display_driver_store(file.value, journal, &error), "record process drain independently of device effect");
            if (scenario == L"terminal") {
                require(chast::display_driver_effect_ready(journal, &error, [&] { return driver_probe(DisplayDriverAction::Install, true); }) &&
                    chast::append_display_driver_store(file.value, journal, &error), "flush terminal effect before retiring pending name");
            }
        }
        if (scenario == L"corrupt") {
            LARGE_INTEGER start{}; DWORD written = 0; BYTE byte = 0;
            require(SetFilePointerEx(file.value, start, nullptr, FILE_BEGIN) && WriteFile(file.value, &byte, 1, &written, nullptr), "inject damaged header into test record only");
        }
        CloseHandle(file.value); file.value = nullptr;
        if (scenario == L"hardlink") require(CreateHardLinkW((dir.root + L"\\chast\\alias").c_str(), path.c_str(), nullptr), "create test-only hardlink for journal rejection");
        deny_store_file = scenario == L"untrusted";
        int reads = 0;
        const auto reader = [&] { ++reads; return driver_probe(DisplayDriverAction::Install, true); };
        const bool expected = scenario == L"prepared" || scenario == L"drained" || scenario == L"terminal" || scenario == L"retire-retry";
        Handle blocking_last;
        if (scenario == L"retire-retry") {
            blocking_last.value = CreateFileW((path + L".last").c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, CREATE_NEW,
                FILE_ATTRIBUTE_NORMAL, nullptr);
            require(blocking_last.value != INVALID_HANDLE_VALUE && !chast::recover_display_driver_store(path, &error, reader) &&
                !chast::display_driver_disk_idle(), "failed terminal rename retains pending record for explicit retry");
            CloseHandle(blocking_last.value); blocking_last.value = nullptr;
        }
        const bool recovered = chast::recover_display_driver_store(path, &error, reader);
        deny_store_file = false;
        if (recovered != expected) std::printf("store %ls: %s\n", name, error.c_str());
        require(recovered == expected, "recovery only reconciles proved execution with intact trusted evidence");
        require(chast::display_driver_disk_idle() == expected, "uncertain or corrupt records remain blocking after all old handles close");
        require(reads == (scenario == L"drained" ? 2 : 0), "unknown execution cannot be promoted by observing a new device");
        if (expected) {
            Handle last; last.value = CreateFileW((path + L".last").c_str(), GENERIC_READ | READ_CONTROL,
                FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
            DisplayDriverEffectJournal saved;
            require(last.value != INVALID_HANDLE_VALUE && chast::load_display_driver_store(last.value, saved, &error) &&
                saved.outcome == (scenario == L"prepared" || scenario == L"retire-retry" ? 1 : 2), "terminal result remains available in last record");
        }
    }
    {
        StoreDirectory dir(++index);
        const auto path = chast::display_driver_pending_path();
        std::string error;
        DisplayDriverEffectJournal journal;
        require(chast::prepare_display_driver_effect(journal, {DisplayDriverAction::Install,
            driver_probe(DisplayDriverAction::Install, false)}, &error),
            "prepare a CDP1 compatibility fixture");
        chast::driver_store_detail::FrameV1 legacy{};
        legacy.sequence = 1;
        legacy.journal = journal;
        legacy.checksum = chast::driver_store_detail::hash_record(legacy);
        Handle file;
        file.value = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE | DELETE | READ_CONTROL,
            FILE_SHARE_READ, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_WRITE_THROUGH, nullptr);
        require(file.value != INVALID_HANDLE_VALUE, "create isolated CDP1 journal");
        DWORD bytes = 0;
        require(WriteFile(file.value, &legacy, sizeof(legacy), &bytes, nullptr) &&
                    bytes == sizeof(legacy) && FlushFileBuffers(file.value),
            "write a byte-accurate CDP1 baseline frame");
        CloseHandle(file.value);
        file.value = nullptr;
        require(chast::recover_display_driver_store(path, &error) && chast::display_driver_disk_idle(),
            "CDP1 baseline is recovered and appended without changing its frame format");
        Handle last;
        last.value = CreateFileW((path + L".last").c_str(), GENERIC_READ | READ_CONTROL,
            FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
        DisplayDriverEffectJournal recovered;
        require(last.value != INVALID_HANDLE_VALUE &&
                    chast::load_display_driver_store(last.value, recovered, &error) &&
                    recovered.outcome == 1,
            "the recovered CDP1 result remains readable after retirement");
    }
    {
        StoreDirectory dir(++index);
        const auto path = chast::display_driver_pending_path();
        std::string error;
        DisplayDriverEffectJournal journal;
        require(chast::prepare_display_driver_effect(journal, {DisplayDriverAction::Install,
            driver_probe(DisplayDriverAction::Install, false)}, &error),
            "prepare a CDP2 compatibility fixture");
        chast::VirtualDisplayInstallRecord previous;
        previous.package_version = "previous";
        previous.package_sha256 = std::string(64, 'd');
        previous.installed_at = "2024-01-01T00:00:00Z";
        chast::VirtualDisplayInstallRecord resulting;
        resulting.package_version = "next";
        resulting.package_sha256 = std::string(64, 'e');
        resulting.installed_at = "2026-11-29T00:00:00Z";
        resulting.transaction_id = std::string(32, '4');
        resulting.owned = true;
        chast::DisplayDriverInstallMetadata metadata;
        metadata.transaction_id = resulting.transaction_id;
        metadata.package_sha256 = resulting.package_sha256;
        metadata.previous_present = true;
        metadata.previous_record_json = chast::virtual_display_install_json(previous);
        metadata.resulting_record_json = chast::virtual_display_install_json(resulting);
        chast::driver_store_detail::FrameV2 frames[3]{};
        require(chast::driver_store_detail::pack_install(&metadata, frames[0].install),
            "encode CDP2 install ownership metadata");
        frames[0].sequence = 1;
        frames[0].journal = journal;
        frames[1] = frames[0];
        frames[1].sequence = 2;
        frames[1].journal.execution = 1;
        frames[2] = frames[1];
        frames[2].sequence = 3;
        frames[2].journal.execution = 3;
        for (auto& frame : frames) frame.checksum = chast::driver_store_detail::hash_record(frame);

        Handle file;
        file.value = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE | DELETE | READ_CONTROL,
            FILE_SHARE_READ, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_WRITE_THROUGH, nullptr);
        require(file.value != INVALID_HANDLE_VALUE, "create isolated CDP2 journal");
        DWORD bytes = 0;
        require(WriteFile(file.value, frames, sizeof(frames), &bytes, nullptr) &&
                    bytes == sizeof(frames) && FlushFileBuffers(file.value),
            "write byte-accurate CDP2 baseline, intent and drained frames");
        CloseHandle(file.value);
        file.value = nullptr;
        unsigned reads = 0, commits = 0;
        const auto reader = [&] { ++reads; return driver_probe(DisplayDriverAction::Install, true); };
        const auto commit = [&](const chast::DisplayDriverInstallMetadata& loaded, std::string*) {
            ++commits;
            return loaded.transaction_id == metadata.transaction_id &&
                loaded.package_sha256 == metadata.package_sha256 &&
                loaded.previous_record_json == metadata.previous_record_json &&
                loaded.resulting_record_json == metadata.resulting_record_json;
        };
        require(chast::recover_display_driver_store(path, &error, reader, {}, commit) &&
                    chast::display_driver_disk_idle() && reads == 2 && commits == 1,
            "CDP2 appends a confirmed effect in its original format and commits install ownership");
        Handle last;
        last.value = CreateFileW((path + L".last").c_str(), GENERIC_READ | READ_CONTROL,
            FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
        chast::DisplayDriverEffectJournal recovered;
        chast::DisplayDriverInstallMetadata saved;
        bool metadata_present = false;
        require(last.value != INVALID_HANDLE_VALUE &&
                    chast::load_display_driver_store(last.value, recovered, &error) &&
                    recovered.outcome == 2 &&
                    chast::load_display_driver_store_install(last.value, saved,
                        &metadata_present, &error) && metadata_present &&
                    saved.transaction_id == metadata.transaction_id,
            "retired CDP2 keeps both terminal effect and ownership metadata readable");
        CloseHandle(last.value);
        last.value = nullptr;

        file.value = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE | DELETE | READ_CONTROL,
            FILE_SHARE_READ, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_WRITE_THROUGH, nullptr);
        require(file.value != INVALID_HANDLE_VALUE, "create a second isolated legacy unknown-install journal");
        DWORD unknown_bytes = 0;
        require(WriteFile(file.value, frames, sizeof(chast::driver_store_detail::FrameV2) * 2,
                    &unknown_bytes, nullptr) &&
                    unknown_bytes == sizeof(chast::driver_store_detail::FrameV2) * 2 &&
                    FlushFileBuffers(file.value),
            "write a CDP2 unknown-install intent for acknowledgment compatibility checks");
        CloseHandle(file.value);
        file.value = nullptr;
        unsigned acknowledgment_reads = 0;
        require(!chast::acknowledge_unchanged_unknown_display_driver_store(path, &error,
                    [&] { ++acknowledgment_reads; return driver_probe(DisplayDriverAction::Install, false); }) &&
                    acknowledgment_reads == 0 && !chast::display_driver_disk_idle(),
            "CDP2 unknown execution remains pending without scans because it cannot hold a CDP3 audit frame");
    }
    {
        StoreDirectory dir(++index);
        const auto path = chast::display_driver_pending_path();
        std::string error;
        chast::VirtualDisplayInstallRecord previous;
        previous.package_version = "previous";
        previous.package_sha256 = std::string(64, 'b');
        previous.installed_at = "2024-01-01T00:00:00Z";
        previous.owned = false;
        chast::VirtualDisplayInstallRecord resulting;
        resulting.package_version = "next";
        resulting.package_sha256 = std::string(64, 'a');
        resulting.installed_at = "2026-11-29T00:00:00Z";
        resulting.transaction_id = std::string(32, '2');
        resulting.owned = true;
        chast::DisplayDriverInstallMetadata metadata;
        metadata.transaction_id = resulting.transaction_id;
        metadata.package_sha256 = resulting.package_sha256;
        metadata.previous_present = true;
        metadata.previous_record_json = chast::virtual_display_install_json(previous);
        metadata.resulting_record_json = chast::virtual_display_install_json(resulting);
        chast::DisplayDriverEffectJournal journal;
        require(chast::prepare_display_driver_effect(journal, {DisplayDriverAction::Install,
            driver_probe(DisplayDriverAction::Install, false)}, &error), "prepare install ownership journal");
        Handle file;
        file.value = chast::create_display_driver_store(path, journal, &error, &metadata);
        require(file.value != INVALID_HANDLE_VALUE, "persist install identity, package digest and prior owned record before launch");
        chast::DisplayDriverInstallMetadata loaded;
        bool present = false;
        require(chast::load_display_driver_store_install(file.value, loaded, &present, &error) && present &&
            loaded.transaction_id == metadata.transaction_id && loaded.package_sha256 == metadata.package_sha256 &&
            loaded.previous_present && loaded.previous_record_json == metadata.previous_record_json &&
            loaded.resulting_record_json == metadata.resulting_record_json,
            "durable install metadata survives a fresh journal read");
        bool premature_commit = false;
        require(!chast::commit_display_driver_store_install(file.value, &error,
            [&](const auto&, std::string*) { premature_commit = true; return true; }) && !premature_commit,
            "ownership cannot commit before the install effect is terminal");
        journal.execution = 1;
        require(chast::append_display_driver_store(file.value, journal, &error), "persist install execution intent");
        journal.execution = 3;
        require(chast::append_display_driver_store(file.value, journal, &error), "persist drained install process tree");
        CloseHandle(file.value);
        file.value = nullptr;
        unsigned reads = 0, commits = 0;
        const auto reader = [&] { ++reads; return driver_probe(DisplayDriverAction::Install, true); };
        const auto commit = [&](const chast::DisplayDriverInstallMetadata& value, std::string* detail) {
            ++commits;
            const bool matches = value.transaction_id == metadata.transaction_id &&
                value.package_sha256 == metadata.package_sha256 && value.previous_present &&
                value.previous_record_json == metadata.previous_record_json &&
                value.resulting_record_json == metadata.resulting_record_json;
            if (detail) *detail = commits == 1 ? "injected ownership-record write failure" : std::string();
            return matches && commits > 1;
        };
        require(!chast::recover_display_driver_store(path, &error, reader, {}, commit) &&
            !chast::display_driver_disk_idle(), "failed ownership write leaves the confirmed transaction pending");
        require(chast::recover_display_driver_store(path, &error, reader, {}, commit) &&
            chast::display_driver_disk_idle() && reads == 2 && commits == 2,
            "fresh recovery retries ownership commit without repeating device observation");
    }
    {
        StoreDirectory dir(++index);
        const auto path = chast::display_driver_pending_path();
        std::string error;
        DisplayDriverEffectJournal journal;
        require(chast::prepare_display_driver_effect(journal, {DisplayDriverAction::Install,
            driver_probe(DisplayDriverAction::Install, false)}, &error),
            "prepare unknown install for an unchanged-baseline acknowledgment");
        chast::VirtualDisplayInstallRecord resulting;
        resulting.package_version = "test-version";
        resulting.package_sha256 = std::string(64, 'c');
        resulting.installed_at = chast::virtual_display_timestamp_utc();
        resulting.transaction_id = std::string(32, '3');
        resulting.owned = true;
        chast::DisplayDriverInstallMetadata metadata;
        metadata.transaction_id = resulting.transaction_id;
        metadata.package_sha256 = resulting.package_sha256;
        metadata.resulting_record_json = chast::virtual_display_install_json(resulting);
        Handle file;
        file.value = chast::create_display_driver_store(path, journal, &error, &metadata);
        require(file.value != INVALID_HANDLE_VALUE, "persist install ownership evidence before unknown execution");
        journal.execution = 1;
        require(chast::append_display_driver_store(file.value, journal, &error),
            "persist the install execution intent before administrator review");
        CloseHandle(file.value);
        file.value = nullptr;

        unsigned reads = 0;
        chast::DisplayDriverRecoveryAcknowledgment decision;
        const auto unchanged = [&] {
            ++reads;
            return driver_probe(DisplayDriverAction::Install, false);
        };
        require(chast::acknowledge_unchanged_unknown_display_driver_store(path, &error,
                    unchanged, &decision) && reads == 2 && chast::display_driver_disk_idle(),
            "administrator acknowledgment retires only two complete unchanged baseline scans");
        require(decision.decision_id.size() == 32 && decision.actor_sid.starts_with("S-") &&
                    decision.acknowledged_at.size() == 20,
            "administrator decision retains an ID, actor SID and UTC timestamp");
        Handle last;
        last.value = CreateFileW((path + L".last").c_str(), GENERIC_READ | READ_CONTROL,
            FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
        chast::DisplayDriverRecoveryAcknowledgment saved;
        bool present = false;
        require(last.value != INVALID_HANDLE_VALUE &&
                    chast::load_display_driver_store_acknowledgment(last.value, saved, &present, &error) &&
                    present && saved.decision_id == decision.decision_id &&
                    saved.actor_sid == decision.actor_sid &&
                    saved.acknowledged_at == decision.acknowledged_at,
            "the terminal journal preserves the administrator's exact acknowledgment");
    }
    for (const auto* scenario : {L"changed", L"scan-error"}) {
        StoreDirectory dir(++index);
        const auto path = chast::display_driver_pending_path();
        std::string error;
        DisplayDriverEffectJournal journal;
        require(chast::prepare_display_driver_effect(journal, {DisplayDriverAction::Install,
            driver_probe(DisplayDriverAction::Install, false)}, &error),
            "prepare an unknown install for fail-closed acknowledgment tests");
        Handle file;
        file.value = chast::create_display_driver_store(path, journal, &error);
        require(file.value != INVALID_HANDLE_VALUE, "create isolated unknown-install journal");
        journal.execution = 1;
        require(chast::append_display_driver_store(file.value, journal, &error),
            "persist isolated unknown-install intent");
        CloseHandle(file.value);
        file.value = nullptr;

        unsigned reads = 0;
        const std::wstring kind = scenario;
        const auto changing = [&] {
            ++reads;
            auto probe = driver_probe(DisplayDriverAction::Install, kind == L"changed" && reads == 2);
            if (kind == L"scan-error") probe.scan_error = "injected incomplete device scan";
            return probe;
        };
        require(!chast::acknowledge_unchanged_unknown_display_driver_store(path, &error,
                    changing) && reads == 2 && !chast::display_driver_disk_idle(),
            "device changes or incomplete scans leave an unknown install pending");
    }
    for (const auto action : {DisplayDriverAction::Stop, DisplayDriverAction::Remove}) {
        StoreDirectory dir(++index);
        const auto path = chast::display_driver_pending_path();
        std::string error;
        DisplayDriverEffectJournal journal;
        require(chast::prepare_display_driver_effect(journal,
                    {action, driver_probe(action, false)}, &error),
            "prepare an unknown stop/remove transaction");
        Handle file;
        file.value = chast::create_display_driver_store(path, journal, &error);
        require(file.value != INVALID_HANDLE_VALUE, "create isolated stop/remove journal");
        journal.execution = 1;
        require(chast::append_display_driver_store(file.value, journal, &error),
            "persist stop/remove execution intent");
        CloseHandle(file.value);
        file.value = nullptr;
        unsigned reads = 0;
        require(!chast::acknowledge_unchanged_unknown_display_driver_store(path, &error,
                    [&] { ++reads; return driver_probe(action, false); }) &&
                    reads == 0 && !chast::display_driver_disk_idle(),
            "unchanged-install acknowledgment refuses unknown stop and remove operations");
    }
    {
        StoreDirectory dir(++index);
        const auto path = chast::display_driver_pending_path();
        std::string error;
        DisplayDriverEffectJournal journal;
        require(chast::prepare_display_driver_effect(journal, {DisplayDriverAction::Install,
            driver_probe(DisplayDriverAction::Install, false)}, &error),
            "prepare acknowledgment-retirement retry fixture");
        Handle file;
        file.value = chast::create_display_driver_store(path, journal, &error);
        require(file.value != INVALID_HANDLE_VALUE, "create acknowledgment-retirement journal");
        journal.execution = 1;
        require(chast::append_display_driver_store(file.value, journal, &error),
            "persist acknowledgment-retirement intent");
        CloseHandle(file.value);
        file.value = nullptr;
        Handle blocking_last;
        blocking_last.value = CreateFileW((path + L".last").c_str(), GENERIC_READ | GENERIC_WRITE,
            0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
        require(blocking_last.value != INVALID_HANDLE_VALUE,
            "block only the isolated terminal-result destination");
        unsigned reads = 0;
        const auto unchanged = [&] {
            ++reads;
            return driver_probe(DisplayDriverAction::Install, false);
        };
        chast::DisplayDriverRecoveryAcknowledgment decision;
        require(!chast::acknowledge_unchanged_unknown_display_driver_store(path, &error,
                    unchanged, &decision) && reads == 2 && !chast::display_driver_disk_idle(),
            "failed terminal rename keeps the flushed acknowledgment and pending name");
        CloseHandle(blocking_last.value);
        blocking_last.value = nullptr;
        chast::DisplayDriverRecoveryAcknowledgment saved;
        bool present = false;
        {
            Handle pending;
            pending.value = CreateFileW(path.c_str(), GENERIC_READ | READ_CONTROL,
                FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
            require(pending.value != INVALID_HANDLE_VALUE &&
                        chast::load_display_driver_store_acknowledgment(pending.value, saved,
                            &present, &error) && present,
                "failed rename leaves the durable acknowledgment available for retry");
        }
        require(chast::acknowledge_unchanged_unknown_display_driver_store(path, &error,
                    unchanged, &decision) && reads == 2 && chast::display_driver_disk_idle() &&
                    decision.decision_id == saved.decision_id,
            "retry retires the saved decision without rescanning or creating another decision");
    }
    {
        StoreDirectory dir(++index); const auto path = chast::display_driver_pending_path(); std::string error;
        for (int repeat = 0; repeat < 2; ++repeat) {
            DisplayDriverEffectJournal journal;
            require(chast::prepare_display_driver_effect(journal, {DisplayDriverAction::Install,
                driver_probe(DisplayDriverAction::Install, false)}, &error), "prepare sequential durable transactions");
            Handle file; file.value = chast::create_display_driver_store(path, journal, &error);
            require(file.value != INVALID_HANDLE_VALUE, "completed transaction allows a fresh no-replace journal");
            CloseHandle(file.value); file.value = nullptr;
            require(chast::recover_display_driver_store(path, &error), "successive completion replaces only the previous last-result record");
        }
    }
    {
        StoreDirectory dir(++index); std::string error;
        DisplayDriverEffectJournal journal;
        require(chast::prepare_display_driver_effect(journal, {DisplayDriverAction::Install,
            driver_probe(DisplayDriverAction::Install, false)}, &error), "prepare trust refusal fixture");
        deny_store_directory = true;
        require(chast::create_display_driver_store(chast::display_driver_pending_path(), journal, &error) == INVALID_HANDLE_VALUE &&
            chast::display_driver_disk_idle(), "untrusted directory refusal creates no driver journal");
        deny_store_directory = false; deny_store_hardening = true;
        require(chast::create_display_driver_store(chast::display_driver_pending_path(), journal, &error) == INVALID_HANDLE_VALUE &&
            !chast::display_driver_disk_idle(), "failed hardening retains the incomplete record as pending");
        deny_store_hardening = false;
    }
    std::printf("driver journal filesystem scenarios: %u/%u PASS\n", index, index);
}
int owner(const std::wstring& requested) {
    const bool growth = requested.starts_with(L"growth-");
    const bool installing = requested.starts_with(L"install-");
    const bool lifecycle = installing || requested.starts_with(L"uninstall-");
    const auto scenario = growth ? requested.substr(7) : lifecycle ? requested.substr(installing ? 8 : 10) : requested;
    Mapping map(map_name(), false); owner_process = true;
    auto lease = scenario == L"wrong-capability" ? chast::DisplayChangeLease::mode(L"memory-installer", nullptr)
                                                 : chast::DisplayChangeLease::topology(nullptr);
    require(lease != nullptr, "owner acquires its explicit display capability");
    chast::VirtualDisplayProbe baseline;
    if (growth) {
        require(lease->retain_growth_journal(map.handle.value, nullptr), "retain isolated growth section before launching helper");
        const auto path = topology_store_path();
        Handle topology_store;
        std::string store_error;
        topology_store.value = chast::open_display_topology_store(path, &store_error);
        require(topology_store.value != INVALID_HANDLE_VALUE && topology_store.value != nullptr,
            "open the isolated durable topology journal for growth");
        require(lease->retain_topology_store(topology_store.value, nullptr),
            "retain the durable topology journal capability before launching helper");
        baseline.platform_supported = baseline.adapter_present = baseline.service_registered = true;
        baseline.adapter_instances = {L"root\\usbmmidd\\test"};
    }
    Handle package;
    package.value = CreateFileW(package_name().c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    require(package.value != INVALID_HANDLE_VALUE, "retain only the temporary test package file");
    const auto exe = executable();
    std::vector<uintptr_t> packages = {reinterpret_cast<uintptr_t>(package.value)};
    if (scenario == L"no-package") packages.clear();
    DWORD code = 99; std::string error;
    const auto launch = [&](const std::wstring& step, DWORD* result, std::string* detail) {
        return chast::run_display_installer(scenario == L"missing-installer" ? exe + L".missing" : exe,
            {L"--fake", step, L"spaced argument", L"quoted \"argument\"", L"C:\\trailing path\\"}, L"",
            scenario == L"timeout" ? 100 : 7000, result, detail, *lease, packages,
            scenario == L"missing-helper" ? exe + L".missing" : exe, growth ? &baseline : nullptr);
    };
    const bool ok = lifecycle ? chast::run_usbmmidd_driver_lifecycle(installing,
        [&](const auto& args, uint32_t, uint32_t* result, std::string* detail) {
            const LONG count = InterlockedIncrement(&state->commands);
            require(args[0] == (installing ? L"install" : count == 1 ? L"stop" : L"remove"),
                    "production lifecycle orders supervised commands");
            require(file_locked() && !chast::DisplayChangeLease::topology(nullptr),
                    "caller retains package and topology ownership between commands");
            const bool complete = launch(count == 1 ? scenario : L"success", &code, detail);
            *result = code; return complete;
        }, [&](std::string*) { InterlockedExchange(&state->confirmed, 1); return true; }, &error)
        : launch(scenario, &code, &error);
    const bool expected = scenario == L"success" || (!lifecycle && scenario == L"nonzero") || scenario == L"descendant";
    if (ok != expected) std::printf("detail: %s\n", error.c_str());
    require(ok == expected, "launcher returns only a confirmed complete process tree");
    if (ok) require(code == (scenario == L"nonzero" ? 17u : 0u), "installer exit status is preserved separately from launch success");
    else require(!error.empty(), "failed launch or pending drain reports a reason");
    if (lifecycle) require(state->commands == (ok && !installing ? 2 : 1) && state->confirmed == (ok ? 1 : 0),
        "failed stop never advances to remove or completion, including a supervised timeout");
    state->code = code; InterlockedExchange(&state->result, ok ? 1 : 0);
    return 0;
}
int fake(int argc, wchar_t** argv) {
    Mapping map(map_name(), false);
    require(argc == 6 && std::wstring(argv[3]) == L"spaced argument" && std::wstring(argv[4]) == L"quoted \"argument\"" &&
            std::wstring(argv[5]) == L"C:\\trailing path\\", "installer arguments preserve spaces, quotes and trailing slashes");
    InterlockedExchange(&state->installer, GetCurrentProcessId());
    require(!chast::display_installer_idle() && !chast::DisplayChangeLease::topology(nullptr) &&
            !chast::DisplayChangeLease::mode(L"other-output", nullptr), "installer is assigned to the job before user code runs");
    const std::wstring scenario = argv[2];
    if (scenario == L"descendant" || scenario == L"descendant-orphan") {
        std::wstring command = L"\"" + executable() + L"\" --descendant";
        STARTUPINFOW startup{}; startup.cb = sizeof(startup); PROCESS_INFORMATION child{};
        require(CreateProcessW(executable().c_str(), command.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW,
            nullptr, nullptr, &startup, &child) != FALSE, "fake installer creates an inheriting descendant");
        CloseHandle(child.hThread); CloseHandle(child.hProcess);
        require(until([] { return state->descendant != 0; }), "descendant is running before installer exits");
        return 0;
    }
    InterlockedExchange(&state->ready, 1);
    if (scenario == L"orphan" || scenario == L"timeout" || scenario == L"guardian-crash" ||
        scenario == L"guardian-only" || scenario == L"container-orphan")
        require(until([] { return state->release != 0; }), "supervisor releases the isolated delayed installer");
    InterlockedIncrement(&state->writes);
    return scenario == L"nonzero" ? 17 : 0;
}
void scenario(const std::wstring& requested, unsigned index) {
    const bool growth = requested.starts_with(L"growth-");
    const bool installing = requested.starts_with(L"install-");
    const bool lifecycle = installing || requested.starts_with(L"uninstall-");
    const auto name = growth ? requested.substr(7) : lifecycle ? requested.substr(installing ? 8 : 10) : requested;
    const auto map = L"chast-installer-test-" + std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(index);
    Mapping mapping(map, true);
    wchar_t temp[MAX_PATH]{}; GetTempPathW(MAX_PATH, temp);
    const auto package = (std::filesystem::path(temp) / (map + L".package")).wstring();
    std::wstring topology_root, topology_path;
    if (growth) {
        topology_root = (std::filesystem::path(temp) / (map + L".topology")).wstring();
        require(CreateDirectoryW(topology_root.c_str(), nullptr) != FALSE,
            "create an isolated topology journal directory for growth");
        topology_path = (std::filesystem::path(topology_root) / L"DisplayRecovery" /
                         L"display-topology.pending").wstring();
        std::string store_error;
        Handle topology_store;
        topology_store.value = chast::create_display_topology_store(topology_path, &store_error);
        require(topology_store.value != INVALID_HANDLE_VALUE,
            "create a protected isolated topology journal for growth");
        const uint32_t recovery_marker = 0x43564435;
        require(chast::append_display_topology_record(topology_store.value,
                    chast::DisplayTopologyRecordKind::Recovery, &recovery_marker,
                    sizeof(recovery_marker), &store_error),
            "persist the isolated topology recovery intent before growth");
        CloseHandle(topology_store.value);
        topology_store.value = nullptr;
    }
    {
        Handle file; file.value = CreateFileW(package.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
        require(file.value != INVALID_HANDLE_VALUE, "create a unique disposable test package file");
    }
    SetEnvironmentVariableW(L"CHAST_INSTALLER_TEST_MAP", map.c_str());
    SetEnvironmentVariableW(L"CHAST_INSTALLER_TEST_FILE", package.c_str());
    if (growth) SetEnvironmentVariableW(L"CHAST_INSTALLER_TEST_TOPOLOGY_STORE", topology_path.c_str());
    if (name == L"before-launch") state->checkpoint = 1;
    Handle parent, guardian, container;
    struct Cleanup {
        Handle& parent; std::wstring file, topology_root, topology_path;
        ~Cleanup() {
            InterlockedExchange(&state->release, 1);
            if (parent.value) { DWORD pid = GetProcessId(parent.value); stop(pid); }
            stop(state->installer); stop(state->descendant);
            if (state->guardian) {
                Handle guard; guard.value = OpenProcess(SYNCHRONIZE, FALSE, state->guardian);
                if (guard.value && WaitForSingleObject(guard.value, 3000) == WAIT_TIMEOUT) stop(state->guardian);
            }
            DeleteFileW(file.c_str());
            if (!topology_path.empty()) {
                DeleteFileW(topology_path.c_str());
                DeleteFileW((topology_path + L".last").c_str());
                RemoveDirectoryW((std::filesystem::path(topology_root) / L"DisplayRecovery").c_str());
                RemoveDirectoryW(topology_root.c_str());
            }
            SetEnvironmentVariableW(L"CHAST_INSTALLER_TEST_MAP", nullptr);
            SetEnvironmentVariableW(L"CHAST_INSTALLER_TEST_FILE", nullptr);
            SetEnvironmentVariableW(L"CHAST_INSTALLER_TEST_TOPOLOGY_STORE", nullptr);
        }
    } cleanup{parent, package, topology_root, topology_path};
    std::wstring command = L"\"" + executable() + L"\" --owner " + requested;
    STARTUPINFOW startup{}; startup.cb = sizeof(startup); PROCESS_INFORMATION child{};
    const bool in_container = name == L"container-orphan";
    require(CreateProcessW(executable().c_str(), command.data(), nullptr, nullptr, FALSE,
        CREATE_NO_WINDOW | (in_container ? CREATE_SUSPENDED : 0),
        nullptr, nullptr, &startup, &child) != FALSE, "launch isolated installer owner");
    parent.value = child.hProcess;
    if (in_container) {
        container.value = CreateJobObjectW(nullptr, nullptr);
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
        limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE | JOB_OBJECT_LIMIT_BREAKAWAY_OK;
        const bool assigned = container.value && SetInformationJobObject(container.value, JobObjectExtendedLimitInformation, &limits, sizeof(limits)) &&
            AssignProcessToJobObject(container.value, child.hProcess) && ResumeThread(child.hThread) != DWORD(-1);
        CloseHandle(child.hThread);
        require(assigned, "launch owner inside a disposable kill-on-close container");
    } else CloseHandle(child.hThread);
    const bool delayed = name == L"before-launch" || name == L"orphan" || name == L"timeout" ||
        name == L"descendant" || name == L"descendant-orphan" || name == L"guardian-crash" ||
        name == L"guardian-only" || in_container;
    if (delayed) {
        require(until([&] { return state->ready || WaitForSingleObject(parent.value, 0) == WAIT_OBJECT_0; }) && state->ready,
                "owner reaches the controlled installer boundary");
        guardian.value = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, FALSE, state->guardian);
        require(guardian.value != nullptr, "independent guardian is retained");
        if (name == L"guardian-crash" || name == L"guardian-only") {
            Handle installer; installer.value = OpenProcess(SYNCHRONIZE, FALSE, state->installer);
            require(installer.value != nullptr, "retain the fake installer handle before losing both supervisors");
            stop(state->guardian);
            if (name == L"guardian-crash") stop(child.dwProcessId);
            require(WaitForSingleObject(installer.value, 7000) == WAIT_OBJECT_0 && state->writes == 0,
                    "guardian loss cannot leave further installer work running unsupervised");
        } else if (name == L"timeout") {
            require(WaitForSingleObject(parent.value, 3000) == WAIT_OBJECT_0 && state->result == 0,
                    "timeout returns failure while the installer remains supervised");
        } else if (in_container) { CloseHandle(container.value); container.value = nullptr; }
        else if (name != L"descendant") stop(child.dwProcessId);
        if (name != L"before-launch" && name != L"guardian-crash" && name != L"guardian-only") {
            require(!chast::display_installer_idle() && !chast::DisplayChangeLease::topology(nullptr) && file_locked(),
                    "running installers retain both package protection and topology exclusion");
            require(state->writes == 0, "no simulated driver completion before the chosen boundary");
        }
        InterlockedExchange(&state->release, 1);
        require(until([] { return chast::display_installer_idle(); }), "installer and all descendants drain before recovery can proceed");
        require(WaitForSingleObject(guardian.value, 7000) == WAIT_OBJECT_0, "guardian releases after the complete process tree");
    }
    require(WaitForSingleObject(parent.value, 10000) == WAIT_OBJECT_0, "owner call terminates");
    const bool killed = name == L"orphan" || name == L"before-launch" || name == L"descendant-orphan" || name == L"guardian-crash" || in_container;
    if (!killed) {
        DWORD code = 99;
        require(GetExitCodeProcess(parent.value, &code) && code == 0, "owner validates launcher outcome");
    }
    require(until([] { return chast::DisplayChangeLease::topology(nullptr) != nullptr; }), "drained installer releases topology exclusion");
    require(!file_locked(), "verified package protection releases after the installer is done");
    const bool writes = name == L"success" || name == L"nonzero" || name == L"orphan" || name == L"timeout" ||
        name == L"descendant" || name == L"descendant-orphan" || in_container;
    const bool removed = lifecycle && !installing && (name == L"success" || name == L"descendant");
    require(state->writes == (removed ? 2 : writes ? 1 : 0), "only launched fake installer work changes the shared test state");
    if (lifecycle && !removed && !(installing && name == L"success")) require(state->commands == 1 && state->confirmed == 0,
        "no remove or completion after stop failure, caller exit or pending drain");
    if (growth) require(state->growth.count == 1 && state->growth.steps[0].execution == (name == L"before-launch" ? 1 : 2) &&
        state->growth.steps[0].observed == 0 && state->growth.settled == 0,
        "job evidence distinguishes no launch from drained execution without claiming driver effect completion");
    if (growth && name == L"success") {
        Handle topology_store;
        topology_store.value = chast::open_display_topology_store(topology_path, nullptr);
        std::vector<chast::DisplayTopologyRecord> records;
        bool partial = false;
        require(topology_store.value != INVALID_HANDLE_VALUE &&
                    chast::load_display_topology_records(topology_store.value, records, &partial, nullptr) &&
                    !partial && records.size() >= 3 &&
                    records.back().kind == chast::DisplayTopologyRecordKind::Growth &&
                    records.back().payload.size() == sizeof(chast::DisplayGrowthJournal),
                "installer guardian durably appends its final CDG1 growth evidence");
        if (!records.empty() && records.back().payload.size() == sizeof(chast::DisplayGrowthJournal)) {
            chast::DisplayGrowthJournal saved{};
            std::memcpy(&saved, records.back().payload.data(), sizeof(saved));
            require(chast::valid_display_growth_journal(saved) && saved.count == 1 &&
                        saved.steps[0].execution == 2 && saved.steps[0].observed == 0 &&
                        saved.settled == 0,
                    "durable CDG1 evidence retains drained execution without inventing device confirmation");
        }
    }
}
int effect_owner(const std::wstring& requested) {
    const bool durable = requested.starts_with(L"durable-");
    const auto scenario = durable ? requested.substr(8) : requested;
    Mapping map(map_name(), false); owner_process = true;
    auto lease = chast::DisplayChangeLease::topology(nullptr);
    require(lease != nullptr, "effect owner reserves topology before observing the driver");
    Handle package;
    package.value = CreateFileW(package_name().c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    require(package.value != INVALID_HANDLE_VALUE, "effect owner retains its disposable package file");
    const auto action = scenario.starts_with(L"stop") ? chast::DisplayDriverAction::Stop :
        scenario.starts_with(L"remove") ? chast::DisplayDriverAction::Remove : chast::DisplayDriverAction::Install;
    const bool timeout = scenario.ends_with(L"timeout");
    const bool process_timeout = scenario == L"process-timeout";
    chast::DisplayDriverEffectRequest effect{action, driver_probe(action, false), timeout && !process_timeout ? 100u : 7000u};
    if (durable) {
        effect.durable_path = chast::display_driver_pending_path();
        if (action == chast::DisplayDriverAction::Install) {
            chast::VirtualDisplayInstallRecord previous;
            previous.package_version = "old-version";
            previous.package_sha256 = std::string(64, 'b');
            previous.installed_at = "2024-01-01T00:00:00Z";
            previous.owned = false;
            effect.install_metadata.previous_present = true;
            effect.install_metadata.previous_record_json = chast::virtual_display_install_json(previous);
            chast::VirtualDisplayInstallRecord resulting;
            resulting.package_version = "test-version";
            resulting.package_sha256 = std::string(64, 'a');
            resulting.installed_at = "2026-11-29T00:00:00Z";
            resulting.transaction_id = std::string(32, '1');
            resulting.owned = true;
            effect.install_metadata.transaction_id = resulting.transaction_id;
            effect.install_metadata.package_sha256 = resulting.package_sha256;
            effect.install_metadata.resulting_record_json = chast::virtual_display_install_json(resulting);
        }
    }
    DWORD code = 99; std::string error;
    const auto exe = executable();
    const bool ok = chast::run_display_installer(exe,
        {L"--fake", process_timeout ? L"timeout" : scenario == L"nonzero" ? L"nonzero" : L"success", L"spaced argument", L"quoted \"argument\"", L"C:\\trailing path\\"},
        L"", process_timeout ? 100 : 7000, &code, &error, *lease, {reinterpret_cast<uintptr_t>(package.value)}, exe, nullptr, &effect);
    const bool expected = !timeout && scenario != L"missing-outcome";
    if (ok != expected) std::printf("effect detail: %s\n", error.c_str());
    require(ok == expected, "caller requires both helper exit and its effect completion record");
    if (ok) require(code == (scenario == L"nonzero" ? 17u : 0u), "effect observation never hides a nonzero command exit");
    else require(!error.empty(), "pending or missing effect evidence reports failure");
    if (timeout) require(!lease->share_topology(nullptr) && !chast::display_installer_idle() &&
        chast::DisplayChangeLease::observe().topology,
        "pending effect blocks the old owner's next display command as well as new owners");
    InterlockedExchange(&state->result, ok ? 1 : 0);
    return 0;
}
void effect_scenario(const std::wstring& requested, unsigned index) {
    const bool durable = requested.starts_with(L"durable-");
    const auto name = durable ? requested.substr(8) : requested;
    std::unique_ptr<StoreDirectory> directory;
    if (durable) directory = std::make_unique<StoreDirectory>(index + 100);
    const auto map = L"chast-driver-effect-test-" + std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(index);
    Mapping mapping(map, true);
    wchar_t temp[MAX_PATH]{}; GetTempPathW(MAX_PATH, temp);
    const auto package = (std::filesystem::path(temp) / (map + L".package")).wstring();
    {
        Handle file; file.value = CreateFileW(package.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
        require(file.value != INVALID_HANDLE_VALUE, "create isolated effect package");
    }
    SetEnvironmentVariableW(L"CHAST_INSTALLER_TEST_MAP", map.c_str());
    SetEnvironmentVariableW(L"CHAST_INSTALLER_TEST_FILE", package.c_str());
    Handle parent, guardian;
    struct Cleanup {
        Handle& parent; std::wstring file;
        ~Cleanup() {
            InterlockedExchange(&state->effect_stage, 1);
            InterlockedExchange(&state->release, 1);
            if (parent.value) stop(GetProcessId(parent.value));
            stop(state->installer); stop(state->guardian);
            DeleteFileW(file.c_str());
            SetEnvironmentVariableW(L"CHAST_INSTALLER_TEST_MAP", nullptr);
            SetEnvironmentVariableW(L"CHAST_INSTALLER_TEST_FILE", nullptr);
        }
    } cleanup{parent, package};
    if (name == L"before-launch" || name == L"intent-loss") state->checkpoint = 1;
    if (name == L"missing-outcome") state->checkpoint = 2;
    std::wstring command = L"\"" + executable() + L"\" --effect-owner " + requested;
    STARTUPINFOW startup{}; startup.cb = sizeof(startup); PROCESS_INFORMATION child{};
    require(CreateProcessW(executable().c_str(), command.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW,
        nullptr, nullptr, &startup, &child) != FALSE, "launch isolated driver effect owner");
    parent.value = child.hProcess; CloseHandle(child.hThread);
    const bool killed = name == L"before-launch" || name.ends_with(L"orphan");
    if (name == L"process-timeout") {
        require(until([] { return state->ready != 0; }) && WaitForSingleObject(parent.value, 3000) == WAIT_OBJECT_0 &&
            state->result == 0 && state->effect_checks == 0 && state->writes == 0 && file_locked(),
            "process timeout preserves the effect obligation before any completion scan");
        InterlockedExchange(&state->release, 1);
    }
    if (name == L"before-launch" || name == L"intent-loss") {
        require(until([] { return state->ready != 0; }), "owner reaches published intent before process creation");
    } else if (name == L"process-timeout") {
        require(until([] { return state->effect_checks != 0; }),
            "orphan helper starts effect confirmation after the timed-out process finally drains");
    } else {
        require(until([&] { return state->effect_checks || WaitForSingleObject(parent.value, 0) == WAIT_OBJECT_0; }) &&
                state->effect_checks, "helper begins effect observation after process tree drain");
    }
    guardian.value = OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, state->guardian);
    require(guardian.value != nullptr, "retain effect guardian handle");
    if (durable) {
        std::string error;
        require(!chast::display_driver_disk_idle() && !chast::recover_display_driver_store(chast::display_driver_pending_path(), &error),
            "durable intent is visible but another process cannot take the live helper's file");
    }
    if (name == L"recover" || name == L"intent-loss") {
        stop(state->guardian); stop(child.dwProcessId);
        require(!chast::display_driver_disk_idle() && !chast::display_installer_idle() &&
            !chast::DisplayChangeLease::topology(nullptr) && file_locked() == false,
            "disk pending survives loss of both owners after package locks are released");
        const auto recover_in_new_process = [&](bool expected) {
            std::wstring recovery = L"\"" + executable() + L"\" --effect-recover " + (expected ? L"yes" : L"no");
            PROCESS_INFORMATION worker{};
            require(CreateProcessW(executable().c_str(), recovery.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW,
                nullptr, nullptr, &startup, &worker), "start a new recovery process without original inherited handles");
            Handle process; process.value = worker.hProcess; CloseHandle(worker.hThread);
            DWORD code = 99;
            require(WaitForSingleObject(process.value, 7000) == WAIT_OBJECT_0 && GetExitCodeProcess(process.value, &code) && code == 0,
                "new process verifies durable recovery decision");
        };
        recover_in_new_process(false);
        InterlockedExchange(&state->effect_stage, 1);
        recover_in_new_process(name == L"recover");
        require(chast::display_driver_disk_idle() == (name == L"recover") &&
            state->writes == (name == L"recover" ? 1 : 0),
            "drained effect can reconcile but unknown execution stays blocked without replay");
        require(state->ownership_commits == (name == L"recover" ? 1 : 0),
            "recovery commits ownership only after a durable confirmed install effect");
        return;
    }
    if (killed) stop(child.dwProcessId);
    if (name.ends_with(L"timeout")) require(WaitForSingleObject(parent.value, 3000) == WAIT_OBJECT_0 && state->result == 0,
        "effect timeout returns while helper continues supervising delayed device changes");
    if (name != L"before-launch" && name != L"missing-outcome") {
        require(state->writes == 1 && !chast::display_installer_idle() &&
            !chast::DisplayChangeLease::topology(nullptr) &&
            !chast::DisplayChangeLease::mode(L"effect-test-output", nullptr) && file_locked(),
            "drained process does not release package or recovery exclusion before device effect");
        if (name == L"incomplete" || name == L"external") {
            const auto checks = state->effect_checks;
            InterlockedExchange(&state->effect_stage, name == L"incomplete" ? 2 : 3);
            require(until([&] { return state->effect_checks > checks + 1; }) && !state->effect_observed &&
                WaitForSingleObject(guardian.value, 0) == WAIT_TIMEOUT && file_locked(),
                "incomplete scans and ambiguous external additions preserve pending ownership");
        }
        InterlockedExchange(&state->effect_stage, 1);
    }
    if (name == L"missing-outcome") InterlockedExchange(&state->effect_stage, 1);
    require(WaitForSingleObject(guardian.value, 7000) == WAIT_OBJECT_0, "effect helper exits after independent confirmation or proved no launch");
    require(WaitForSingleObject(parent.value, 10000) == WAIT_OBJECT_0, "effect owner ends");
    if (!killed) { DWORD code = 99; require(GetExitCodeProcess(parent.value, &code) && code == 0, "owner verifies effect result"); }
    require(state->effect_observed == (name == L"missing-outcome" ? 0 : name == L"before-launch" ? 1 : 2),
        "observed effect and proved no-launch have distinct completion records");
    const bool write_count_ok = state->writes == (name == L"before-launch" ? 0 : 1);
    const bool released = until([] { return chast::display_installer_idle() && chast::DisplayChangeLease::topology(nullptr) != nullptr; });
    const bool package_unlocked = !file_locked();
    if (!write_count_ok || !released || !package_unlocked)
        std::printf("completion state: writes=%ld released=%d package_unlocked=%d\n",
            state->writes, released, package_unlocked);
    require(write_count_ok && released && package_unlocked,
        "completion releases all simulated device-effect resources without extra commands");
    if (durable) require(GetFileAttributesW((chast::display_driver_pending_path() + L".last").c_str()) != INVALID_FILE_ATTRIBUTES,
        "independent helper durably retains its terminal result");
    if (durable) {
        const bool is_install = !name.starts_with(L"stop") && !name.starts_with(L"remove");
        const bool expected_commit = is_install &&
            (name == L"success" || name == L"orphan" || name == L"timeout");
        require(state->ownership_commits == (expected_commit ? 1 : 0),
            "helper commits install ownership exactly once after terminal effect confirmation");
    }
}
}
int wmain(int argc, wchar_t** argv) {
    try {
        if (argc >= 2 && (std::wstring(argv[1]) == L"--installer" || std::wstring(argv[1]) == L"--installer-growth" ||
                         std::wstring(argv[1]) == L"--installer-driver" || std::wstring(argv[1]) == L"--installer-driver-file")) {
            Mapping map(map_name(), false); InterlockedExchange(&state->guardian, GetCurrentProcessId());
            return chast::run_display_installer_guard(argc, argv);
        }
        if (argc == 3 && std::wstring(argv[1]) == L"--owner") return owner(argv[2]);
        if (argc == 3 && std::wstring(argv[1]) == L"--effect-owner") return effect_owner(argv[2]);
        if (argc == 3 && std::wstring(argv[1]) == L"--effect-recover") {
            Mapping map(map_name(), false); std::string error;
            const bool done = chast::recover_display_driver_store(chast::display_driver_pending_path(), &error,
                [&] { return driver_probe(chast::DisplayDriverAction::Install, state->effect_stage == 1); });
            require(done == (std::wstring(argv[2]) == L"yes"), "fresh process accepts only proved durable completion");
            return 0;
        }
        if (argc >= 2 && std::wstring(argv[1]) == L"--fake") return fake(argc, argv);
        if (argc == 2 && std::wstring(argv[1]) == L"--descendant") {
            Mapping map(map_name(), false); InterlockedExchange(&state->descendant, GetCurrentProcessId());
            require(!chast::display_installer_idle(), "descendant inherits installer job membership");
            InterlockedExchange(&state->ready, 1);
            require(until([] { return state->release != 0; }), "supervisor releases the fake descendant");
            InterlockedIncrement(&state->writes); return 0;
        }
        store_tests();
        unsigned count = 0;
        for (const auto* name : {L"success", L"nonzero", L"missing-helper", L"missing-installer", L"no-package",
                L"wrong-capability", L"before-launch", L"orphan", L"timeout", L"descendant", L"descendant-orphan", L"guardian-crash",
                L"guardian-only", L"container-orphan", L"growth-success", L"growth-before-launch", L"growth-orphan",
                L"growth-timeout", L"growth-guardian-only", L"uninstall-success", L"uninstall-nonzero",
                L"uninstall-timeout", L"uninstall-descendant", L"uninstall-orphan", L"uninstall-guardian-only",
                L"uninstall-missing-helper", L"install-success", L"install-timeout"}) {
            std::printf("\ninstaller supervision %ls\n", name); scenario(name, ++count);
        }
        std::printf("display installer process scenarios: %u/%u PASS\n", count, count);
        unsigned effects = 0;
        for (const auto* name : {L"success", L"timeout", L"orphan", L"before-launch", L"nonzero", L"stop", L"remove",
                               L"incomplete", L"external", L"missing-outcome", L"stop-orphan", L"remove-orphan",
                               L"stop-timeout", L"remove-timeout", L"process-timeout", L"durable-success", L"durable-orphan",
                               L"durable-before-launch", L"durable-timeout", L"durable-stop", L"durable-remove",
                               L"durable-recover", L"durable-intent-loss"}) {
            std::printf("\ndriver effect %ls\n", name); effect_scenario(name, ++effects);
        }
        std::printf("driver effect process scenarios: %u/%u PASS\n", effects, effects); return 0;
    } catch (const std::exception& error) { std::printf("FAIL %s\n", error.what()); return 1; }
}
