#pragma once

#include "chast/control_cleanup_journal.h"

#include <memory>
#include <string>

namespace chast {

class ControlCleanupCoordinator;

// Opens the already provisioned machine journal and creates its one trusted
// coordinator. This is a producer-side helper: it never creates the root and
// never accepts a viewer or policy-selected path.
std::shared_ptr<ControlCleanupCoordinator> create_machine_cleanup_coordinator(
    const ControlCleanupStoreIdentity& identity, std::string* error);

}  // namespace chast
