#include "chast/control_cleanup_production.h"

#include <windows.h>
#include <shlobj.h>

#include <filesystem>

#include "chast/control_cleanup_admission.h"
#include "chast/machine_state_security.h"

namespace chast {
namespace {

bool fail(std::string* error, const char* message) {
    if (error != nullptr) *error = message;
    return false;
}

}  // namespace

std::wstring machine_control_cleanup_directory() {
    PWSTR raw = nullptr;
    if (FAILED(SHGetKnownFolderPath(FOLDERID_ProgramData, KF_FLAG_DEFAULT, nullptr, &raw)) ||
        raw == nullptr) {
        if (raw != nullptr) CoTaskMemFree(raw);
        return {};
    }
    std::filesystem::path result(raw);
    CoTaskMemFree(raw);
    result /= L"chast";
    result /= L"control-cleanup";
    return result.lexically_normal().wstring();
}

bool provision_machine_control_cleanup_directory(std::string* error) {
    if (error != nullptr) error->clear();
    const std::wstring root = machine_control_cleanup_directory();
    if (root.empty()) return fail(error, "cannot determine the machine cleanup store root");
    const std::filesystem::path path(root);
    const std::filesystem::path parent = path.parent_path();
    if (parent.empty() || !machine_state_directory_trusted(parent.wstring(), error)) {
        return false;
    }
    return harden_machine_state_directory(root, error);
}

bool machine_control_cleanup_directory_trusted(std::string* error) {
    if (error != nullptr) error->clear();
    const std::wstring root = machine_control_cleanup_directory();
    if (root.empty()) return fail(error, "cannot determine the machine cleanup store root");
    const std::filesystem::path path(root);
    const std::filesystem::path parent = path.parent_path();
    if (parent.empty() || !machine_state_directory_trusted(parent.wstring(), error)) {
        return false;
    }
    return machine_state_directory_trusted(root, error);
}

std::shared_ptr<ControlCleanupCoordinator> create_machine_cleanup_coordinator(
    const ControlCleanupStoreIdentity& identity, std::string* error) {
    if (error != nullptr) error->clear();
    const std::wstring root = machine_control_cleanup_directory();
    if (root.empty() || !machine_control_cleanup_directory_trusted(error)) return {};
    std::string journal_error;
    auto journal = ControlCleanupJournal::open(root, identity, &journal_error);
    if (!journal) {
        if (error != nullptr) *error = journal_error.empty()
            ? "cannot open the provisioned machine cleanup journal" : journal_error;
        return {};
    }
    try {
        return std::make_shared<ControlCleanupCoordinator>(
            std::shared_ptr<ControlCleanupJournal>(std::move(journal)));
    } catch (...) {
        if (error != nullptr) *error = "cannot create the machine cleanup coordinator";
        return {};
    }
}

}  // namespace chast
