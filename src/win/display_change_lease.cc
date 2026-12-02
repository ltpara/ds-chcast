#define NOMINMAX
#include "win/display_change_lease.h"
#include "win/display_driver_pending.h"
#include "win/display_topology_store.h"
#include <cstdint>
#include <cwctype>

namespace chast {
namespace {
constexpr wchar_t topology_name[] = L"Local\\chast-display-privacy-v1";
constexpr wchar_t mode_group_name[] = L"Local\\chast-display-modes-v1";
bool fail(std::string* error, const std::string& message) {
    if (error) *error = message;
    return false;
}
class Gate {
public:
    ~Gate() { if (locked_) ReleaseMutex(handle_); if (handle_) CloseHandle(handle_); }
    bool lock(std::string* error) {
        handle_ = CreateMutexW(nullptr, FALSE, L"Local\\chast-display-change-gate-v1");
        if (!handle_) return fail(error, "cannot open display change coordination");
        const auto result = WaitForSingleObject(handle_, 2000);
        locked_ = result == WAIT_OBJECT_0 || result == WAIT_ABANDONED;
        return locked_ || fail(error, "display change coordination is busy");
    }
private:
    HANDLE handle_ = nullptr;
    bool locked_ = false;
};
bool absent(const wchar_t* name, const char* conflict, std::string* error) {
    const HANDLE handle = OpenMutexW(SYNCHRONIZE, FALSE, name);
    if (handle) { CloseHandle(handle); return fail(error, conflict); }
    if (GetLastError() == ERROR_FILE_NOT_FOUND) return true;
    return fail(error, "cannot verify display change ownership");
}
enum class InstallerState { Idle, Busy, Unknown };
InstallerState installer_state(bool lifecycle_owner = false, bool compensation_owner = false, bool coordinator_owner = false) {
    if (!(coordinator_owner ? display_driver_command_disk_idle() && display_driver_finalization_record_disk_idle() :
        compensation_owner ? display_driver_command_disk_idle() && display_driver_finalization_disk_idle() : lifecycle_owner ?
        display_driver_command_disk_idle() && display_driver_compensation_disk_idle() : display_driver_disk_idle()))
        return InstallerState::Busy;
    HANDLE pending = OpenEventW(SYNCHRONIZE, FALSE, display_driver_pending_name);
    if (pending) { CloseHandle(pending); return InstallerState::Busy; }
    if (GetLastError() != ERROR_FILE_NOT_FOUND) return InstallerState::Unknown;
    HANDLE job = OpenJobObjectW(JOB_OBJECT_QUERY, FALSE, display_installer_job_name);
    if (!job) return GetLastError() == ERROR_FILE_NOT_FOUND ? InstallerState::Idle : InstallerState::Unknown;
    JOBOBJECT_BASIC_ACCOUNTING_INFORMATION info{};
    const bool known = QueryInformationJobObject(job, JobObjectBasicAccountingInformation, &info, sizeof(info), nullptr) != FALSE;
    CloseHandle(job);
    return !known ? InstallerState::Unknown : info.ActiveProcesses ? InstallerState::Busy : InstallerState::Idle;
}
} // namespace

bool display_installer_idle(std::string* error) {
    const auto state = installer_state();
    if (state == InstallerState::Unknown) return fail(error, "cannot inspect display installer descendants");
    return state == InstallerState::Idle || fail(error, "display installer processes or driver effects are still pending; recovery must wait");
}

DisplayChangeLease::~DisplayChangeLease() {
    if (growth_journal_) CloseHandle(growth_journal_);
    if (topology_store_) CloseHandle(topology_store_);
    for (HANDLE handle : handles_) CloseHandle(handle);
}
DisplayChangeOccupancy DisplayChangeLease::observe() {
    DisplayChangeOccupancy state;
    // Never wait on the UI/video polling path. A concurrent acquisition is unknown.
    HANDLE gate = CreateMutexW(nullptr, FALSE, L"Local\\chast-display-change-gate-v1");
    if (!gate) return state;
    const auto result = WaitForSingleObject(gate, 0);
    if (result == WAIT_OBJECT_0 || result == WAIT_ABANDONED) {
        state.known = true;
        const auto read = [&](const wchar_t* name, bool& busy) {
            HANDLE handle = OpenMutexW(SYNCHRONIZE, FALSE, name);
            if (handle) { busy = true; CloseHandle(handle); }
            else if (GetLastError() != ERROR_FILE_NOT_FOUND) state.known = false;
        };
        read(mode_group_name, state.modes); read(topology_name, state.topology);
        std::string pending_error;
        if (display_recovery_store_pending(&pending_error)) state.topology = true;
        else if (!pending_error.empty()) state.known = false;
        const auto installer = installer_state();
        if (installer == InstallerState::Unknown) state.known = false;
        if (installer == InstallerState::Busy) state.topology = true;
        ReleaseMutex(gate);
    }
    CloseHandle(gate);
    return state;
}
std::unique_ptr<DisplayChangeLease> DisplayChangeLease::mode(const std::wstring& device, std::string* error) {
    if (device.empty()) { fail(error, "cannot reserve an unnamed display"); return {}; }
    Gate gate;
    std::string pending_error;
    if (display_recovery_store_pending(&pending_error)) { if (error) *error = pending_error; return {}; }
    if (!pending_error.empty()) { if (error) *error = pending_error; return {}; }
    if (!gate.lock(error) || !display_installer_idle(error) || !absent(topology_name, "display topology is active or recovering", error)) return {};
    auto lease = std::unique_ptr<DisplayChangeLease>(new DisplayChangeLease);
    const HANDLE group = CreateMutexW(nullptr, FALSE, mode_group_name);
    if (!group) { fail(error, "cannot reserve the display mode group"); return {}; }
    lease->handles_.push_back(group);
    uint64_t hash = 14695981039346656037ull;
    for (wchar_t c : device) { hash ^= static_cast<uint16_t>(towupper(c)); hash *= 1099511628211ull; }
    const HANDLE output = CreateMutexW(nullptr, FALSE, (L"Local\\chast-mode-output-v1-" + std::to_wstring(hash)).c_str());
    const auto last_error = GetLastError();
    if (output) lease->handles_.push_back(output);
    if (!output || last_error == ERROR_ALREADY_EXISTS) {
        fail(error, "another host owns this output's mode or recovery is pending"); return {};
    }
    return lease;
}
std::unique_ptr<DisplayChangeLease> DisplayChangeLease::topology(std::string* error) {
    Gate gate;
    std::string pending_error;
    if (display_recovery_store_pending(&pending_error)) { if (error) *error = pending_error; return {}; }
    if (!pending_error.empty()) { if (error) *error = pending_error; return {}; }
    if (!gate.lock(error) || !display_installer_idle(error) || !absent(mode_group_name, "temporary display modes are active or recovering", error)) return {};
    auto lease = std::unique_ptr<DisplayChangeLease>(new DisplayChangeLease);
    const HANDLE topology = CreateMutexW(nullptr, FALSE, topology_name);
    const auto last_error = GetLastError();
    if (topology) lease->handles_.push_back(topology);
    if (!topology || last_error == ERROR_ALREADY_EXISTS) {
        fail(error, "another virtual display privacy operation is active or recovering"); return {};
    }
    lease->topology_ = true;
    return lease;
}
std::unique_ptr<DisplayChangeLease> DisplayChangeLease::topology_for_recovery(std::string* error) {
    Gate gate;
    if (!gate.lock(error) || !display_installer_idle(error) ||
        !absent(mode_group_name, "temporary display modes are active or recovering", error)) return {};
    auto lease = std::unique_ptr<DisplayChangeLease>(new DisplayChangeLease);
    const HANDLE topology = CreateMutexW(nullptr, FALSE, topology_name);
    const auto last_error = GetLastError();
    if (topology) lease->handles_.push_back(topology);
    if (!topology || last_error == ERROR_ALREADY_EXISTS) {
        fail(error, "another virtual display privacy operation is active or recovering"); return {};
    }
    lease->topology_ = true;
    return lease;
}
std::unique_ptr<DisplayChangeLease> DisplayChangeLease::topology_for_driver_compensation(std::string* error) {
    Gate gate;
    if (!gate.lock(error)) return {};
    std::string pending_error;
    if (display_recovery_store_pending(&pending_error) || !pending_error.empty()) {
        fail(error, "another topology or persistent-mode recovery prevents compensation"); return {};
    }
    const auto installer = installer_state(false, true);
    if (installer != InstallerState::Idle) {
        fail(error, "installer descendants or driver effects prevent compensation ownership"); return {};
    }
    if (!absent(mode_group_name, "temporary display modes are active or recovering", error)) return {};
    auto lease = std::unique_ptr<DisplayChangeLease>(new DisplayChangeLease);
    const HANDLE topology = CreateMutexW(nullptr, FALSE, topology_name);
    const auto last_error = GetLastError();
    if (topology) lease->handles_.push_back(topology);
    if (!topology || last_error == ERROR_ALREADY_EXISTS) {
        fail(error, "another display topology owner prevents compensation"); return {};
    }
    lease->topology_ = true;
    return lease;
}
std::unique_ptr<DisplayChangeLease> DisplayChangeLease::topology_for_driver_recovery_coordination(std::string* error) {
    Gate gate;
    if (!gate.lock(error)) return {};
    // The reservation caller owns the exact durable source and desktop
    // journals. Recheck all unrelated machine work while serialized with new
    // display owners; never treat a command/finalization marker as one of the
    // selected dependencies.
    const auto installer = installer_state(false, false, true);
    if (installer != InstallerState::Idle) {
        fail(error, "installer descendants, driver commands or finalization prevent recovery coordination");
        return {};
    }
    if (!absent(mode_group_name, "temporary display modes are active or recovering", error)) return {};
    auto lease = std::unique_ptr<DisplayChangeLease>(new DisplayChangeLease);
    const HANDLE topology = CreateMutexW(nullptr, FALSE, topology_name);
    const auto last_error = GetLastError();
    if (topology) lease->handles_.push_back(topology);
    if (!topology || last_error == ERROR_ALREADY_EXISTS) {
        fail(error, "another display topology owner prevents recovery coordination"); return {};
    }
    lease->topology_ = true;
    return lease;
}
std::unique_ptr<DisplayChangeLease> DisplayChangeLease::share_topology(std::string* error) const {
    if (!topology_ || handles_.size() != 1) {
        fail(error, "a display mode lease cannot authorize a topology transaction"); return {};
    }
    if (!display_installer_idle(error)) return {};
    HANDLE copy = nullptr;
    if (!DuplicateHandle(GetCurrentProcess(), handles_[0], GetCurrentProcess(), &copy, SYNCHRONIZE, FALSE, 0)) {
        fail(error, "cannot retain the display topology capability"); return {};
    }
    auto lease = std::unique_ptr<DisplayChangeLease>(new DisplayChangeLease);
    lease->topology_ = true; lease->handles_.push_back(copy);
    if (growth_journal_ && !lease->retain_growth_journal(growth_journal_, error)) return {};
    if (topology_store_ && !lease->retain_topology_store(topology_store_, error)) return {};
    return lease;
}
std::unique_ptr<DisplayChangeLease> DisplayChangeLease::share_topology_for_driver_lifecycle(
    std::string* error) const {
    if (!topology_ || handles_.size() != 1) {
        if (error) *error = "an explicit topology capability is required to share the uninstall reservation";
        return {};
    }
    const auto installer = installer_state(true);
    if (installer == InstallerState::Unknown) { fail(error, "cannot inspect display installer descendants"); return {}; }
    if (installer == InstallerState::Busy) { fail(error, "display installer processes or driver effects are still pending"); return {}; }
    HANDLE copy = nullptr;
    if (!DuplicateHandle(GetCurrentProcess(), handles_[0], GetCurrentProcess(), &copy, SYNCHRONIZE, FALSE, 0)) {
        fail(error, "cannot retain the display topology capability"); return {};
    }
    auto lease = std::unique_ptr<DisplayChangeLease>(new DisplayChangeLease);
    lease->topology_ = true; lease->handles_.push_back(copy);
    if (growth_journal_ && !lease->retain_growth_journal(growth_journal_, error)) return {};
    if (topology_store_ && !lease->retain_topology_store(topology_store_, error)) return {};
    return lease;
}
bool DisplayChangeLease::retain_growth_journal(HANDLE section, std::string* error) {
    if (!topology_ || growth_journal_ || !section)
        return fail(error, "invalid display growth capability");
    return DuplicateHandle(GetCurrentProcess(), section, GetCurrentProcess(), &growth_journal_,
        FILE_MAP_READ | FILE_MAP_WRITE, FALSE, 0) != FALSE || fail(error, "cannot retain the display growth journal");
}
bool DisplayChangeLease::retain_topology_store(HANDLE file, std::string* error) {
    if (!topology_ || topology_store_ || !file || GetFileType(file) != FILE_TYPE_DISK)
        return fail(error, "invalid topology recovery store capability");
    return DuplicateHandle(GetCurrentProcess(), file, GetCurrentProcess(), &topology_store_,
        GENERIC_READ | GENERIC_WRITE | DELETE | READ_CONTROL | WRITE_DAC | FILE_READ_ATTRIBUTES,
        FALSE, 0) != FALSE || fail(error, "cannot retain the topology recovery store");
}
} // namespace chast
