#define NOMINMAX
#include "win/display_topology_store.h"

#include <cstdio>
#include <string>
#include <vector>
#include "chast/display_privacy.h"
#include "win/persistent_display_mode.h"
#include "display_recovery_identity_fixture.h"

namespace {
int failures = 0;
void check(bool value, const char* message) {
    std::printf("%s %s\n", value ? "ok  " : "FAIL", message);
    if (!value) ++failures;
}
struct File {
    HANDLE value = INVALID_HANDLE_VALUE;
    ~File() { if (value != INVALID_HANDLE_VALUE) CloseHandle(value); }
};
std::wstring temp_directory() {
    wchar_t temp[MAX_PATH]{};
    const DWORD size = GetTempPathW(static_cast<DWORD>(std::size(temp)), temp);
    if (!size || size >= std::size(temp)) return {};
    return std::wstring(temp, size) + L"chast-topology-store-" + std::to_wstring(GetCurrentProcessId());
}
bool make_directory(const std::wstring& path) {
    if (CreateDirectoryW(path.c_str(), nullptr)) return true;
    return GetLastError() == ERROR_ALREADY_EXISTS;
}
void cleanup(const std::wstring& path) {
    DeleteFileW((path + L"\\display-topology.pending").c_str());
    DeleteFileW((path + L"\\display-topology.pending.last").c_str());
    RemoveDirectoryW((path + L"\\display-topology.pending.last").c_str());
    RemoveDirectoryW(path.c_str());
}
}

#include "display_recovery_identity_tests.h"
#include "display_recovery_reference_tests.h"

int wmain() {
    const auto directory = temp_directory();
    if (directory.empty()) return 1;
    cleanup(directory);
    check(make_directory(directory), "create one isolated temporary directory");
    const auto path = directory + L"\\display-topology.pending";
    std::string error;
    File store{chast::create_display_topology_store(path, &error)};
    check(store.value != INVALID_HANDLE_VALUE, "create a current-user-only topology journal");
    if (store.value == INVALID_HANDLE_VALUE) {
        std::printf("creation detail: %s\n", error.c_str());
        cleanup(directory);
        return 1;
    }
    check(GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES &&
        (GetLastError() == ERROR_FILE_NOT_FOUND || GetLastError() == ERROR_PATH_NOT_FOUND),
        "keep an empty staged journal out of the final pending name");

    const uint32_t recovery[] = {0x43564435, 5, 64, 256};
    const wchar_t growth[] = L"CDG1 inventory checkpoint";
    check(chast::append_display_topology_record(store.value, chast::DisplayTopologyRecordKind::Recovery,
        recovery, sizeof(recovery), &error) &&
        GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES &&
        chast::validate_display_topology_store_handle(store.value, path, &error),
        "flush and atomically publish the first complete recovery frame");
    check(chast::append_display_topology_record(store.value, chast::DisplayTopologyRecordKind::Growth,
        growth, sizeof(growth), &error), "flush an independent growth-evidence frame");
    std::vector<chast::DisplayTopologyRecord> records;
    bool partial = false;
    check(chast::load_display_topology_records(store.value, records, &partial, &error) &&
        !partial && records.size() == 2 && records[0].sequence == 1 && records[1].sequence == 2,
        "read ordered, checksummed CVD5 and CDG1 records");
    if (records.size() == 2) {
        check(records[0].kind == chast::DisplayTopologyRecordKind::Recovery &&
            records[0].payload.size() == sizeof(recovery), "retain the complete CVD5 payload");
        check(records[1].kind == chast::DisplayTopologyRecordKind::Growth &&
            records[1].payload.size() == sizeof(growth), "retain the complete CDG1 payload");
    }

    LARGE_INTEGER file_size{};
    LARGE_INTEGER last_byte{};
    if (GetFileSizeEx(store.value, &file_size) && file_size.QuadPart > 0) {
        last_byte.QuadPart = file_size.QuadPart - 1;
        uint8_t original = 0;
        DWORD bytes = 0;
        SetFilePointerEx(store.value, last_byte, nullptr, FILE_BEGIN);
        const bool read = ReadFile(store.value, &original, sizeof(original), &bytes, nullptr) &&
            bytes == sizeof(original);
        const uint8_t damaged = static_cast<uint8_t>(original ^ 0x80);
        SetFilePointerEx(store.value, last_byte, nullptr, FILE_BEGIN);
        const bool wrote = read && WriteFile(store.value, &damaged, sizeof(damaged), &bytes, nullptr) &&
            bytes == sizeof(damaged) && FlushFileBuffers(store.value);
        check(wrote && !chast::load_display_topology_records(store.value, records, &partial, &error),
            "reject a complete frame whose payload no longer matches its checksum");
        SetFilePointerEx(store.value, last_byte, nullptr, FILE_BEGIN);
        const bool restored = WriteFile(store.value, &original, sizeof(original), &bytes, nullptr) &&
            bytes == sizeof(original) && FlushFileBuffers(store.value);
        check(restored && chast::load_display_topology_records(store.value, records, &partial, &error) &&
            !partial && records.size() == 2, "restore the isolated corruption probe before later journal cases");
    } else {
        check(false, "locate the isolated journal tail for corruption verification");
    }

    HANDLE duplicate = nullptr;
    check(DuplicateHandle(GetCurrentProcess(), store.value, GetCurrentProcess(), &duplicate,
        GENERIC_READ | GENERIC_WRITE | DELETE | READ_CONTROL | WRITE_DAC | FILE_READ_ATTRIBUTES,
        FALSE, 0) != FALSE, "duplicate the exclusive journal handle for a helper process");
    if (duplicate) CloseHandle(duplicate);
    File competing{chast::open_display_topology_store(path, &error)};
    check(competing.value == INVALID_HANDLE_VALUE, "reject a second writable opener while the owner retains the journal");

    const uint8_t torn_tail[] = {0x43, 0x54, 0x50};
    LARGE_INTEGER end{};
    SetFilePointerEx(store.value, end, nullptr, FILE_END);
    DWORD written = 0;
    WriteFile(store.value, torn_tail, sizeof(torn_tail), &written, nullptr);
    FlushFileBuffers(store.value);
    check(chast::load_display_topology_records(store.value, records, &partial, &error) &&
        partial && records.size() == 2, "ignore only an incomplete crash tail while preserving prior frames");
    const uint8_t terminal = 1;
    check(chast::append_display_topology_record(store.value, chast::DisplayTopologyRecordKind::Terminal,
        &terminal, sizeof(terminal), &error), "truncate only the incomplete tail before appending recovery result");
    const auto last_path = path + L".last";
    check(CreateDirectoryW(last_path.c_str(), nullptr) != FALSE,
        "block only the isolated terminal-result destination");
    check(!chast::retire_display_topology_store(store.value, &error) &&
        GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES &&
        (GetFileAttributesW(last_path.c_str()) & FILE_ATTRIBUTE_DIRECTORY),
        "failed terminal rename leaves the complete result at the pending path");
    check(RemoveDirectoryW(last_path.c_str()) != FALSE,
        "release the isolated terminal-result rename blocker");
    check(chast::retire_display_topology_store(store.value, &error), "retire only after a flushed terminal result");
    CloseHandle(store.value);
    store.value = INVALID_HANDLE_VALUE;
    check(GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES &&
        GetFileAttributesW((path + L".last").c_str()) != INVALID_FILE_ATTRIBUTES,
        "atomically retain the terminal record outside the pending path");
    recovery_identity_tests(directory);
    recovery_reference_tests(directory);
    cleanup(directory);
    std::printf("topology store checks: %s\n", failures ? "FAIL" : "PASS");
    return failures ? 1 : 0;
}
