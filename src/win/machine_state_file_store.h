#pragma once

#include <windows.h>
#include <string>

namespace chast {

// Shared protected-file primitives for machine-state journals. Files are
// staged in their trusted parent, flushed, then published without replacement.
bool machine_state_store_identity_matches(HANDLE file, const std::wstring& path,
    std::string* error);
HANDLE create_staged_machine_state_file(const std::wstring& destination,
    std::wstring& staged_path, std::string* error);
void discard_staged_machine_state_file(HANDLE file, const std::wstring& staged_path);
bool publish_staged_machine_state_file(HANDLE file, const std::wstring& staged_path,
    const std::wstring& destination, std::string* error);

} // namespace chast
