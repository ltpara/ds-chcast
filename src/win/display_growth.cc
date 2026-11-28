#include "win/display_growth.h"
#include "win/display_topology_store.h"
#include <algorithm>
#include <iterator>

namespace chast {
namespace growth_detail {
bool fail(std::string* error, const char* message) {
    if (error) *error = message;
    return false;
}
bool pack(const VirtualDisplayProbe& probe, PackedDisplayInventory& packed) {
    if (!same_virtual_display_inventory(probe, probe) || probe.adapter_instances.size() > 16) return false;
    packed = {};
    const auto copy = [](const auto& from, auto& to) {
        for (size_t i = 0; i < from.size(); ++i) {
            if (from[i].size() >= std::size(to[i])) return false;
            std::copy(from[i].begin(), from[i].end(), to[i]);
        }
        return true;
    };
    packed.adapters = static_cast<UINT>(probe.adapter_instances.size());
    packed.monitors = probe.active_monitors; packed.registered = probe.service_registered;
    return copy(probe.adapter_instances, packed.adapter) && copy(probe.monitor_instances, packed.monitor);
}
bool unpack(const PackedDisplayInventory& packed, VirtualDisplayProbe& probe) {
    if (packed.adapters > 16 || packed.monitors > kMaxVirtualDisplayMonitors || packed.registered > 1) return false;
    probe = {}; probe.platform_supported = true; probe.service_registered = packed.registered != 0;
    probe.adapter_present = packed.adapters != 0; probe.active_monitors = packed.monitors;
    const auto copy = [](const auto& from, UINT count, auto& to) {
        for (UINT i = 0; i < count; ++i) {
            const auto end = std::find(std::begin(from[i]), std::end(from[i]), L'\0');
            if (end == std::begin(from[i]) || end == std::end(from[i])) return false;
            to.emplace_back(from[i], end);
        }
        return true;
    };
    return copy(packed.adapter, packed.adapters, probe.adapter_instances) &&
        copy(packed.monitor, packed.monitors, probe.monitor_instances) && same_virtual_display_inventory(probe, probe);
}
LONG value(volatile LONG& field) { return InterlockedCompareExchange(&field, 0, 0); }
} // namespace growth_detail

bool pack_display_inventory(const VirtualDisplayProbe& probe, PackedDisplayInventory& packed) {
    return growth_detail::pack(probe, packed);
}
bool unpack_display_inventory(const PackedDisplayInventory& packed, VirtualDisplayProbe& probe) {
    return growth_detail::unpack(packed, probe);
}

bool valid_display_growth_journal(DisplayGrowthJournal& journal) {
    const auto count = growth_detail::value(journal.count);
    const auto settled = growth_detail::value(journal.settled);
    return (journal.magic == kDisplayGrowthJournalMagic || journal.magic == kDisplayRemovalJournalMagic) &&
        count >= 0 && count <= LONG(kMaxVirtualDisplayMonitors) &&
        (settled == 0 || settled == 1);
}
bool prepare_display_growth_step(DisplayGrowthJournal& journal, const VirtualDisplayProbe& before,
                                 LONG& index, std::string* error, bool adding) {
    using namespace growth_detail;
    if (!valid_display_growth_journal(journal) || value(journal.settled)) return fail(error, "invalid display growth journal");
    const UINT direction = adding ? kDisplayGrowthJournalMagic : kDisplayRemovalJournalMagic;
    if (value(journal.count) && journal.magic != direction)
        return fail(error, "display change direction cannot change within a journal");
    index = value(journal.count);
    if (index) {
        VirtualDisplayProbe previous;
        auto& step = journal.steps[index - 1];
        if (value(step.execution) != 2 || value(step.observed) != 1 || !unpack(step.after, previous) ||
            !same_virtual_display_inventory(previous, before))
            return fail(error, "previous display growth effect is not confirmed");
    }
    if (index >= LONG(kMaxVirtualDisplayMonitors)) return fail(error, "display growth journal is full");
    journal.steps[index] = {};
    if (!pack(before, journal.steps[index].before) || !before.adapter_present ||
        before.active_monitors > kMaxVirtualDisplayMonitors ||
        (adding && before.active_monitors >= kMaxVirtualDisplayMonitors))
        return fail(error, "cannot journal the complete virtual display baseline");
    if (!adding && before.active_monitors == 0)
        return fail(error, "cannot journal removal without an existing virtual display");
    journal.magic = direction;
    // count remains unchanged until the installer guardian acknowledges this slot.
    return true;
}
bool confirm_display_growth_step(const DisplayChangeLease& owner, const VirtualDisplayProbe& after,
    std::string* error, const std::function<bool(const std::vector<std::wstring>&, std::string*)>& active,
    const std::function<bool(const std::vector<std::wstring>&, std::string*)>& inactive) {
    using namespace growth_detail;
    auto* journal = static_cast<DisplayGrowthJournal*>(MapViewOfFile(owner.growth_journal(), FILE_MAP_READ | FILE_MAP_WRITE,
                                                                    0, 0, sizeof(DisplayGrowthJournal)));
    if (!journal) return fail(error, "cannot map display growth evidence");
    struct Unmap { void* p; ~Unmap() { UnmapViewOfFile(p); } } unmap{journal};
    const LONG count = value(journal->count);
    if (!valid_display_growth_journal(*journal) || !count) return fail(error, "invalid display growth evidence");
    auto& step = journal->steps[count - 1];
    VirtualDisplayProbe before;
    const bool adding = journal->magic == kDisplayGrowthJournalMagic;
    if (value(step.execution) != 2 || value(step.observed) || !unpack(step.before, before) ||
        !verify_virtual_display_step(before, after, adding, error))
        return fail(error, "display growth evidence does not match the submitted command");
    std::vector<std::wstring> changed;
    const auto& removed_from = adding ? after.monitor_instances : before.monitor_instances;
    const auto& retained = adding ? before.monitor_instances : after.monitor_instances;
    std::set_difference(removed_from.begin(), removed_from.end(), retained.begin(), retained.end(),
                        std::back_inserter(changed));
    const bool targets_confirmed = adding
        ? (active ? active(changed, error) : virtual_display_instances_active(changed, error))
        : (inactive ? inactive(changed, error) : virtual_display_instances_inactive(changed, error));
    if (!targets_confirmed || !pack(after, step.after)) return false;
    InterlockedExchange(&step.observed, 1);
    return append_display_topology_record(owner.topology_store(), DisplayTopologyRecordKind::Growth,
        journal, sizeof(*journal), error);
}
bool display_growth_ready(DisplayGrowthJournal& journal, std::string* error,
    const std::function<VirtualDisplayProbe()>& read,
    const std::function<bool(const std::vector<std::wstring>&, std::string*)>& active,
    const std::function<bool(const std::vector<std::wstring>&, std::string*)>& inactive) {
    using namespace growth_detail;
    if (!valid_display_growth_journal(journal)) return fail(error, "invalid display growth journal");
    if (value(journal.settled)) {
        VirtualDisplayProbe completed, initial;
        const auto current = read ? read() : probe_virtual_display();
        if (!unpack(journal.completed, completed) || !same_virtual_display_inventory(completed, current))
            return fail(error, "confirmed display change inventory changed; recovery remains pending");
        if (journal.magic == kDisplayRemovalJournalMagic && value(journal.count)) {
            if (!unpack(journal.steps[0].before, initial))
                return fail(error, "confirmed display removal baseline is invalid");
            std::vector<std::wstring> removed;
            std::set_difference(initial.monitor_instances.begin(), initial.monitor_instances.end(),
                completed.monitor_instances.begin(), completed.monitor_instances.end(), std::back_inserter(removed));
            if (!(inactive ? inactive(removed, error) : virtual_display_instances_inactive(removed, error))) return false;
            if (!same_virtual_display_inventory(completed, read ? read() : probe_virtual_display()))
                return fail(error, "display removal inventory changed while confirming inactive targets");
        }
        return true;
    }
    const LONG count = value(journal.count);
    if (!count) return true;
    const bool adding = journal.magic == kDisplayGrowthJournalMagic;
    VirtualDisplayProbe initial, expected;
    if (!unpack(journal.steps[0].before, initial)) return fail(error, "invalid display growth baseline");
    expected = initial;
    bool launched = false;
    for (LONG i = 0; i < count; ++i) {
        auto& step = journal.steps[i];
        VirtualDisplayProbe before, after;
        if (!unpack(step.before, before) || !same_virtual_display_inventory(expected, before))
            return fail(error, "display growth command history is inconsistent");
        const auto execution = value(step.execution);
        if (execution == 1 && i == count - 1 && value(step.observed) == 0) break;
        if (execution != 2) return fail(error, "display growth command completion remains unknown");
        launched = true;
        const auto observed = value(step.observed);
        if (observed == 1) {
            if (!unpack(step.after, after)) return fail(error, "invalid display growth observation");
        } else if (observed == 0 && i == count - 1) after = read ? read() : probe_virtual_display();
        else return fail(error, "display growth observation remains unknown");
        if (!verify_virtual_display_step(before, after, adding, error)) return false;
        expected = std::move(after);
    }
    if (!launched) return true; // Job accounting proved no command ever ran.
    const auto current = read ? read() : probe_virtual_display();
    if (!same_virtual_display_inventory(expected, current))
        return fail(error, "display growth inventory is incomplete or changed; recovery remains pending");
    std::vector<std::wstring> changed;
    const auto& changed_from = adding ? expected.monitor_instances : initial.monitor_instances;
    const auto& retained = adding ? initial.monitor_instances : expected.monitor_instances;
    std::set_difference(changed_from.begin(), changed_from.end(), retained.begin(), retained.end(),
                        std::back_inserter(changed));
    const bool targets_confirmed = adding
        ? (active ? active(changed, error) : virtual_display_instances_active(changed, error))
        : (inactive ? inactive(changed, error) : virtual_display_instances_inactive(changed, error));
    if (!targets_confirmed) return false;
    // Reading CCD is not atomic with PnP. Refuse a change during that read.
    if (!same_virtual_display_inventory(expected, read ? read() : probe_virtual_display()))
        return fail(error, "display growth inventory changed while confirming its active targets");
    // Recovery itself can detach the created outputs. Do not demand they
    // become active again on a later restoration retry.
    if (!pack(expected, journal.completed)) return fail(error, "cannot retain confirmed display growth identities");
    InterlockedExchange(&journal.settled, 1);
    return true;
}
} // namespace chast
