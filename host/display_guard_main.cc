#include "chast/display_privacy.h"
#include "chast/display_mode_guard.h"
#include "win/persistent_display_mode.h"
#include "win/display_installer.h"
#include "win/display_driver_compensation_guard.h"
#include "win/display_driver_compensation_execute.h"
#include "win/display_recovery_coordinator_execute.h"

int wmain(int argc, wchar_t** argv) {
    if (argc > 1 && (std::wstring(argv[1]) == L"--compensation-adapter-worker" || std::wstring(argv[1]) == L"--compensation-desktop-worker"))
        return chast::run_display_driver_compensation_worker(argc, argv);
    if (argc > 1 && std::wstring(argv[1]) == L"--compensation-custody")
        return chast::run_display_driver_compensation_guard(argc, argv);
    if (argc > 1 && std::wstring(argv[1]) == L"--recovery-layout-worker")
        return chast::run_display_recovery_coordinator_layout_worker(argc, argv);
    if (argc > 1 && std::wstring(argv[1]) == L"--recovery-mode-worker")
        return chast::run_display_recovery_coordinator_mode_worker(argc, argv);
    if (argc > 1 && (std::wstring(argv[1]) == L"--installer" || std::wstring(argv[1]) == L"--installer-growth" ||
                     std::wstring(argv[1]) == L"--installer-driver" || std::wstring(argv[1]) == L"--installer-driver-file"))
        return chast::run_display_installer_guard(argc, argv);
    if (argc > 1 && std::wstring(argv[1]) == L"--persistent-mode")
        return chast::run_persistent_display_mode_guard(argc, argv);
    if (argc > 1 && std::wstring(argv[1]) == L"--mode")
        return chast::run_display_mode_guard(argc, argv);
    return chast::run_display_recovery_guard(argc, argv);
}
