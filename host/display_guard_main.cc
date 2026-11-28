#include "chast/display_privacy.h"
#include "chast/display_mode_guard.h"
#include "win/persistent_display_mode.h"
#include "win/display_installer.h"

int wmain(int argc, wchar_t** argv) {
    if (argc > 1 && (std::wstring(argv[1]) == L"--installer" || std::wstring(argv[1]) == L"--installer-growth" ||
                     std::wstring(argv[1]) == L"--installer-driver" || std::wstring(argv[1]) == L"--installer-driver-file"))
        return chast::run_display_installer_guard(argc, argv);
    if (argc > 1 && std::wstring(argv[1]) == L"--persistent-mode")
        return chast::run_persistent_display_mode_guard(argc, argv);
    if (argc > 1 && std::wstring(argv[1]) == L"--mode")
        return chast::run_display_mode_guard(argc, argv);
    return chast::run_display_recovery_guard(argc, argv);
}
