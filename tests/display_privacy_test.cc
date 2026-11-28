#include "chast/display_privacy.h"
#include "win/display_topology.h"
#include "win/display_change_lease.h"
#include "host/display_topology_recovery.h"

#include <barrier>
#include <cstdio>
#include <memory>
#include <string>
#include <thread>
#include <vector>

namespace {
int failures = 0;
void check(bool ok, const char* text) {
    std::printf("%s %s\n", ok ? "ok  " : "FAIL", text);
    if (!ok) ++failures;
}
struct State {
    std::vector<std::string> calls;
    std::string failure;
    bool restore_fails = false;
    chast::DisplayTopologyRestore result = chast::DisplayTopologyRestore::Restored;
    std::function<void()> on_restore;
    bool poll_complete = false;
};
class Backend final : public chast::DisplayPrivacyBackend {
public:
    explicit Backend(std::shared_ptr<State> state) : state_(std::move(state)) {}
    bool step(const char* action, std::string* error) {
        state_->calls.emplace_back(action);
        if (state_->failure == action || (state_->restore_fails && std::string(action) == "restore")) {
            *error = std::string(action) + " failed";
            return false;
        }
        return true;
    }
    bool arm(std::string* error) override { return step("arm", error); }
    bool prepare(std::wstring* device, std::string* error) override {
        *device = L"verified-monitor-interface";
        return step("prepare", error);
    }
    bool isolate(std::string* error) override { return step("isolate", error); }
    bool restore(std::string* error) override {
        if (state_->on_restore) state_->on_restore();
        return step("restore", error);
    }
    chast::DisplayTopologyRestore restore_result() const override {
        return state_->restore_fails ? chast::DisplayTopologyRestore::Failed : state_->result;
    }
    bool poll_restore(std::string*) override { return state_->poll_complete; }
    bool intact(std::string* error) override { return step("intact", error); }
private:
    std::shared_ptr<State> state_;
};
void lifecycle() {
    for (const std::string failed : {"", "arm", "prepare", "probe", "isolate", "commit", "intact"}) {
        auto state = std::make_shared<State>();
        state->failure = failed;
        std::string error;
        {
            chast::VirtualDisplayPrivacy privacy(std::make_unique<Backend>(state));
            auto capture = [&](const std::wstring& device, bool commit, std::string* e) {
                check(device == L"verified-monitor-interface", "capture uses verified monitor identity");
                const std::string action = commit ? "commit" : "probe";
                state->calls.push_back(action);
                if (failed == action) { *e = action + " failed"; return false; }
                return true;
            };
            check(privacy.enable(capture, &error) == failed.empty(), "activation result reflects every failure boundary");
            check(privacy.active() == failed.empty(), "only fully proven privacy is active");
            check(privacy.topology_may_have_changed() == (failed != "arm"),
                  "an arm refusal leaves the existing GPU stream untouched");
            if (failed.empty()) {
                const std::vector<std::string> expected = {"arm", "prepare", "probe", "isolate", "commit", "intact"};
                check(state->calls == expected, "recovery and GPU proof precede physical-display disable");
                check(privacy.enable(capture, &error), "repeated enable checks integrity without changing topology");
            } else {
                check(!privacy.recovery_pending(), "failed activation restores before returning");
                check(!error.empty(), "failure detail survives rollback");
                if (failed == "arm") check(state->calls.size() == 1, "no topology mutation when recovery cannot arm");
                else check(state->calls.back() == "restore", "rollback runs after every post-arm failure");
                if (failed == "probe") check(state->calls == std::vector<std::string>{"arm", "prepare", "probe", "restore"},
                    "unsupported GPU never disables physical displays");
            }
        }
        if (failed.empty()) check(state->calls.back() == "restore", "disconnect/destruction restores displays");
    }
    auto state = std::make_shared<State>();
    state->failure = "commit";
    state->restore_fails = true;
    std::string error;
    chast::VirtualDisplayPrivacy privacy(std::make_unique<Backend>(state));
    auto capture = [&](const std::wstring&, bool commit, std::string* e) {
        if (commit) { *e = "GPU reset"; return false; }
        return true;
    };
    check(!privacy.enable(capture, &error) && privacy.recovery_pending(), "failed rollback retains recovery ownership");
    check(error.find("GPU reset") != std::string::npos && error.find("restore failed") != std::string::npos,
          "reports both the stream failure and outstanding restore");
    const size_t count = state->calls.size();
    check(!privacy.enable(capture, &error) && state->calls.size() == count,
          "cannot overwrite a pending recovery snapshot");
    state->restore_fails = false;
    check(privacy.disable(&error) && !privacy.recovery_pending(), "recovery can be retried after a transient failure");
    const size_t restored = state->calls.size();
    check(privacy.disable(&error) && state->calls.size() == restored, "repeated disable is harmless");
    state = std::make_shared<State>();
    chast::VirtualDisplayPrivacy exceptional(std::make_unique<Backend>(state));
    check(!exceptional.enable([](const std::wstring&, bool, std::string*) -> bool {
        throw 1;
    }, &error) && state->calls.back() == "restore", "an exception in GPU setup also restores displays");
    state = std::make_shared<State>();
    chast::VirtualDisplayPrivacy external(std::make_unique<Backend>(state));
    check(external.enable([](const std::wstring&, bool, std::string*) { return true; }, &error), "arm privacy before an external layout change");
    state->result = chast::DisplayTopologyRestore::Skipped;
    check(external.disable(&error) && !external.active() && !external.recovery_pending() &&
          external.restore_result() == chast::DisplayTopologyRestore::Skipped,
          "privacy releases ownership while retaining the externally skipped result");
}

chast::display_topology::Snapshot topology() {
    chast::display_topology::Snapshot snapshot;
    for (UINT i = 0; i < 2; ++i) {
        DISPLAYCONFIG_MODE_INFO source{}, target{};
        source.infoType = DISPLAYCONFIG_MODE_INFO_TYPE_SOURCE;
        source.id = i + 10;
        source.adapterId = {i + 100, 0};
        source.sourceMode.width = 1920;
        source.sourceMode.height = 1080;
        source.sourceMode.position = {static_cast<LONG>(1920 * i), 0};
        target.infoType = DISPLAYCONFIG_MODE_INFO_TYPE_TARGET;
        target.id = i + 20;
        target.adapterId = source.adapterId;
        snapshot.modes.push_back(source);
        snapshot.modes.push_back(target);
        DISPLAYCONFIG_PATH_INFO path{};
        path.flags = DISPLAYCONFIG_PATH_ACTIVE;
        path.sourceInfo.id = source.id;
        path.sourceInfo.adapterId = source.adapterId;
        path.sourceInfo.modeInfoIdx = 2 * i;
        path.targetInfo.id = target.id;
        path.targetInfo.adapterId = target.adapterId;
        path.targetInfo.modeInfoIdx = 2 * i + 1;
        snapshot.paths.push_back(path);
    }
    return snapshot;
}
void topology_tests() {
    auto saved = topology();
    chast::display_topology::Snapshot only;
    std::string error;
    check(chast::display_topology::valid(saved), "accepts original topology with two adapters");
    check(chast::display_topology::isolate(saved, 1, {2560, 1440, 60}, only, &error), "constructs virtual-only topology");
    check(only.paths.size() == 1 && only.paths[0].targetInfo.id == 21 &&
          only.paths[0].sourceInfo.modeInfoIdx == 0 && only.modes.size() == 1,
          "only selected monitor survives and mode index is remapped");
    check(only.modes[0].sourceMode.width == 2560 && only.modes[0].sourceMode.height == 1440 &&
          only.modes[0].sourceMode.position.x == 0 && only.modes[0].sourceMode.position.y == 0,
          "virtual monitor becomes primary at the selected resolution");
    check(only.paths[0].targetInfo.modeInfoIdx == DISPLAYCONFIG_PATH_MODE_IDX_INVALID,
          "Windows chooses matching target signal timing");
    check(saved.paths.size() == 2 && saved.modes[2].sourceMode.position.x == 1920,
          "original restore snapshot is unchanged");
    check(!chast::display_topology::isolate(saved, 2, {1920, 1080, 60}, only, &error), "rejects missing virtual target");
    check(!chast::display_topology::isolate(saved, 1, {0, 1080, 60}, only, &error), "rejects empty mode");
    saved.paths[0].sourceInfo.modeInfoIdx = 99;
    check(!chast::display_topology::valid(saved), "rejects out-of-bounds restore mode");
    saved = topology(); saved.modes[0].adapterId.LowPart = 999;
    check(!chast::display_topology::valid(saved), "rejects wrong-adapter source modes");
    saved = topology(); saved.modes[3].infoType = DISPLAYCONFIG_MODE_INFO_TYPE_SOURCE;
    check(!chast::display_topology::valid(saved), "rejects invalid target mode type");
    saved = topology(); saved.paths[0].flags = 0;
    check(!chast::display_topology::valid(saved), "rejects inactive restore paths");
    check(!chast::is_usbmmidd_monitor(L"USB Mobile Monitor"), "friendly name alone cannot identify a virtual monitor");
    check(chast::run_display_recovery_guard(0, nullptr) == 2, "helper rejects absent inherited handles without display changes");
    wchar_t exe[] = L"guard", bad[] = L"18446744073709551616";
    wchar_t* args[] = {exe, bad, bad, bad, bad, bad};
    check(chast::run_display_recovery_guard(6, args) == 2, "helper rejects overflowing handle values");
    const HANDLE lease = CreateMutexW(nullptr, FALSE, L"Local\\chast-display-privacy-v1");
    check(lease && chast::virtual_display_privacy_busy(), "recovery lease is visible to other display operations");
    if (lease) CloseHandle(lease);
}

void registry_tests() {
    chast::DisplayTopologyRecovery registry;
    auto state = std::make_shared<State>();
    auto first = registry.track(std::make_unique<Backend>(state));
    auto other_state = std::make_shared<State>();
    auto second = registry.track(std::make_unique<Backend>(other_state));
    std::string error;
    check(first->arm(&error) && registry.status().pending == 0, "active tracked topology is not pending recovery");
    check(!second->arm(&error) && other_state->calls.empty(), "listener rejects a second owner before the backend is called");
    state->restore_fails = true;
    check(!first->restore(&error) && registry.status().pending == 1 && !registry.status().error.empty(), "active failed restore is visible without departure");
    first.reset();
    check(!second->arm(&error), "departed failed restore retains listener ownership");
    registry.retry(true);
    check(registry.status().pending == 1 && registry.status().restored == 0, "retry refusal cannot count as restored");
    state->restore_fails = false;
    state->result = chast::DisplayTopologyRestore::Skipped;
    registry.retry(true);
    check(registry.status().pending == 0 && registry.status().skipped == 1 && registry.status().error.empty(), "departed skip clears failure and counts once");
    registry.retry(true); registry.status();
    check(registry.status().skipped == 1, "repeated status and retry cannot repeat a terminal count");
    check(second->arm(&error), "new topology owner starts only after old recovery releases");
    std::barrier entered(2), release(2);
    other_state->on_restore = [&] { entered.arrive_and_wait(); release.arrive_and_wait(); };
    bool restored = false;
    std::thread worker([&] { std::string detail; restored = second->restore(&detail); });
    entered.arrive_and_wait();
    const auto during = registry.status();
    release.arrive_and_wait(); worker.join();
    check(during.pending == 1 && restored, "status does not wait for a blocked platform restore");
    check(registry.status().restored == 1 && registry.status().skipped == 1, "independent outcomes survive ownership transitions");
    other_state->on_restore = {};
    check(second->restore(&error) && registry.status().restored == 1, "repeated active restore is counted exactly once");
    second.reset();
    auto rejected_state = std::make_shared<State>(); rejected_state->failure = "arm";
    auto rejected = registry.track(std::make_unique<Backend>(rejected_state));
    check(!rejected->arm(&error) && registry.status().pending == 0, "failed arm leaves no recovery obligation");
    auto asynchronous_state = std::make_shared<State>(); asynchronous_state->restore_fails = true;
    auto asynchronous = registry.track(std::make_unique<Backend>(asynchronous_state));
    check(asynchronous->arm(&error) && !asynchronous->restore(&error), "tracked asynchronous backend starts a failed recovery");
    asynchronous.reset();
    asynchronous_state->restore_fails = false; asynchronous_state->poll_complete = true;
    const auto completed = registry.status();
    check(completed.pending == 0 && completed.restored == 2, "read-only status collects confirmed guardian completion after owner destruction");
    check(registry.status().restored == 2, "repeated guardian polls cannot count twice");
}
void coordination_tests() {
    using chast::DisplayChangeLease;
    std::string error;
    const auto device = L"test-coordination-" + std::to_wstring(GetCurrentProcessId());
    auto topology = DisplayChangeLease::topology(&error);
    check(topology != nullptr, "reserve whole topology without touching displays");
    auto observed = DisplayChangeLease::observe();
    check(observed.known && observed.topology && !observed.modes, "read-only observation sees topology occupancy");
    check(!DisplayChangeLease::mode(device, &error), "whole topology excludes temporary modes");
    check(!DisplayChangeLease::topology(&error), "whole topology excludes a second topology owner");
    HANDLE topology_copy = nullptr;
    check(topology && DuplicateHandle(GetCurrentProcess(), topology->handles()[0], GetCurrentProcess(),
          &topology_copy, SYNCHRONIZE, FALSE, 0), "duplicate topology lease for recovery lifetime");
    topology.reset();
    check(!DisplayChangeLease::mode(device, &error), "topology recovery copy survives owner release");
    if (topology_copy) CloseHandle(topology_copy);

    auto first = DisplayChangeLease::mode(device, &error);
    auto second = DisplayChangeLease::mode(device + L"-other", &error);
    check(first && second, "different outputs can hold temporary modes concurrently");
    check(first && !first->share_topology(&error), "an output capability cannot authorize a whole-topology attachment");
    observed = DisplayChangeLease::observe();
    check(observed.known && observed.modes && !observed.topology, "read-only observation sees mode group occupancy");
    check(!DisplayChangeLease::mode(L"TEST-COORDINATION-" + std::to_wstring(GetCurrentProcessId()), &error),
          "the same output remains exclusive across case variants");
    check(!DisplayChangeLease::topology(&error), "temporary modes exclude whole topology");
    first.reset();
    check(!DisplayChangeLease::topology(&error), "remaining output retains group exclusion");
    std::vector<HANDLE> copies;
    if (second) for (HANDLE handle : second->handles()) {
        HANDLE copy = nullptr;
        check(DuplicateHandle(GetCurrentProcess(), handle, GetCurrentProcess(), &copy, SYNCHRONIZE, FALSE, 0),
              "duplicate mode lease for recovery lifetime");
        if (copy) copies.push_back(copy);
    }
    second.reset();
    check(!DisplayChangeLease::topology(&error), "mode recovery copies retain group after owner release");
    check(!DisplayChangeLease::mode(device + L"-other", &error), "mode recovery copy retains output ownership");
    for (HANDLE handle : copies) CloseHandle(handle);
    topology = DisplayChangeLease::topology(&error);
    check(topology != nullptr, "whole topology is available after the last recovery copy closes");
    auto nested = topology ? topology->share_topology(&error) : nullptr;
    check(nested != nullptr, "an explicit topology owner can share its capability with an attachment guardian");
    topology.reset();
    check(!DisplayChangeLease::mode(device, &error), "nested attachment retains exclusion after outer capability release");
    nested.reset();
    check(!DisplayChangeLease::mode(L"", &error), "unnamed output cannot reserve a mode lease");

    // Both contenders keep the acquired lease until both attempts finish.
    // A check-then-create race must not permit both sides to succeed.
    for (unsigned attempt = 0; attempt < 32; ++attempt) {
        std::barrier ready(2), done(2);
        bool mode_won = false, topology_won = false;
        std::thread mode_thread([&] {
            ready.arrive_and_wait();
            auto held = DisplayChangeLease::mode(device, nullptr);
            mode_won = held != nullptr;
            done.arrive_and_wait();
        });
        std::thread topology_thread([&] {
            ready.arrive_and_wait();
            auto held = DisplayChangeLease::topology(nullptr);
            topology_won = held != nullptr;
            done.arrive_and_wait();
        });
        mode_thread.join(); topology_thread.join();
        check(mode_won != topology_won, "simultaneous mode/topology acquisition has exactly one winner");
    }
    HANDLE gate = CreateMutexW(nullptr, FALSE, L"Local\\chast-display-change-gate-v1");
    bool acquired = false;
    if (gate) {
        std::thread abandoned([&] { acquired = WaitForSingleObject(gate, 2000) == WAIT_OBJECT_0; });
        abandoned.join(); // Deliberately exits while holding this kernel-only coordination lock.
    }
    check(gate && acquired, "test thread abandons coordination gate");
    first = DisplayChangeLease::mode(device, &error);
    check(first != nullptr, "abandoned coordination gate does not permanently block recovery");
    first.reset();
    if (gate) CloseHandle(gate);
    observed = DisplayChangeLease::observe();
    check(observed.known && !observed.modes && !observed.topology, "last lease release is available, not a restoration result");
    std::barrier acquired_gate(2), release_gate(2);
    std::thread holder([&] {
        HANDLE held = CreateMutexW(nullptr, FALSE, L"Local\\chast-display-change-gate-v1");
        const auto locked = held ? WaitForSingleObject(held, 2000) : WAIT_FAILED;
        acquired_gate.arrive_and_wait(); release_gate.arrive_and_wait();
        if (locked == WAIT_OBJECT_0 || locked == WAIT_ABANDONED) ReleaseMutex(held);
        if (held) CloseHandle(held);
    });
    acquired_gate.arrive_and_wait();
    observed = DisplayChangeLease::observe();
    release_gate.arrive_and_wait(); holder.join();
    check(!observed.known, "contended observation is unknown instead of falsely available");
}
}  // namespace

int main() {
    lifecycle();
    topology_tests();
    registry_tests();
    coordination_tests();
    return failures ? 1 : 0;
}
