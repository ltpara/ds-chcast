// Synthetic process identity for isolated store/guardian tests. Disk ACLs
// still use the real test user, solely inside each test-owned directory.
#pragma once
#include "win/display_recovery_identity.h"
namespace recovery_identity_fixture {
chast::DisplayUninstallDesktopContext context{"S-1-5-21-1-2-3-1001", 1, 42, 7, true};
unsigned reads = 0;
bool unavailable = false, change_after_first_read = false;
bool read(chast::DisplayUninstallDesktopContext& out, std::string* error) {
    ++reads;
    if (unavailable) { if (error) *error = "synthetic recovery context unavailable"; return false; }
    out = context;
    if (change_after_first_read && reads > 1) ++out.boot_id;
    return true;
}
} // namespace recovery_identity_fixture
#define read_display_uninstall_context ::recovery_identity_fixture::read
#include "../src/win/display_recovery_identity.cc"
#undef read_display_uninstall_context
