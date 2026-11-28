#include "win/display_driver_effect.h"

namespace chast {
namespace driver_effect_detail {
LONG value(volatile LONG& field) { return InterlockedCompareExchange(&field, 0, 0); }
bool fail(std::string* error, const char* text) { if (error) *error = text; return false; }
}
bool valid_display_driver_effect(DisplayDriverEffectJournal& journal) {
    using namespace driver_effect_detail;
    VirtualDisplayProbe before;
    return journal.magic == 0x43444531 &&
        journal.action >= DisplayDriverAction::Install && journal.action <= DisplayDriverAction::Remove &&
        value(journal.execution) >= 0 && value(journal.execution) <= 3 &&
        value(journal.outcome) >= 0 && value(journal.outcome) <= 2 &&
        unpack_display_inventory(journal.before, before);
}
bool prepare_display_driver_effect(DisplayDriverEffectJournal& journal,
    const DisplayDriverEffectRequest& request, std::string* error) {
    using namespace driver_effect_detail;
    journal = {}; journal.action = request.action;
    if (!request.timeout_ms || !pack_display_inventory(request.before, journal.before) ||
        !valid_display_driver_effect(journal)) return fail(error, "cannot journal a complete driver baseline");
    const bool present = request.before.adapter_present || request.before.service_registered;
    if ((request.action == DisplayDriverAction::Install && present) ||
        (request.action != DisplayDriverAction::Install && !present))
        return fail(error, "driver command does not match its baseline");
    return true;
}
bool display_driver_effect_ready(DisplayDriverEffectJournal& journal, std::string* error,
    const std::function<VirtualDisplayProbe()>& read,
    const std::function<bool(const std::vector<std::wstring>&, std::string*)>& stopped) {
    using namespace driver_effect_detail;
    if (!valid_display_driver_effect(journal)) return fail(error, "invalid driver effect journal");
    const auto execution = value(journal.execution);
    if (execution == 0 || execution == 2) {
        InterlockedExchange(&journal.outcome, 1); return true;
    }
    if (execution != 3) return fail(error, "driver process execution remains unknown");
    VirtualDisplayProbe before;
    if (!unpack_display_inventory(journal.before, before)) return fail(error, "invalid driver baseline");
    const auto observe = [&] { return read ? read() : probe_virtual_display(); };
    const auto current = observe();
    if (!same_virtual_display_inventory(current, current))
        return fail(error, "driver effect observation is incomplete or conflicting");
    if (journal.action == DisplayDriverAction::Install) {
        if (before.adapter_present || before.service_registered || !current.service_registered ||
            current.adapter_instances.size() != 1 || current.active_monitors != 0)
            return fail(error, "installed driver identity has not been confirmed");
    } else if (journal.action == DisplayDriverAction::Stop) {
        if (current.adapter_instances != before.adapter_instances ||
            current.service_registered != before.service_registered || current.active_monitors != 0)
            return fail(error, "stopped driver inventory has not been confirmed");
        if (!(stopped ? stopped(current.adapter_instances, error) :
              virtual_display_adapters_stopped(current.adapter_instances, error))) return false;
    } else if (current.adapter_present || current.service_registered || current.active_monitors) {
        return fail(error, "driver removal has not been confirmed");
    }
    // PnP enumeration and devnode state reads are separate; reject a change
    // during confirmation instead of publishing a mixed observation.
    if (!same_virtual_display_inventory(current, observe()) || !pack_display_inventory(current, journal.after))
        return fail(error, "driver inventory changed during effect confirmation");
    InterlockedExchange(&journal.outcome, 2);
    if (error) error->clear();
    return true;
}
} // namespace chast
