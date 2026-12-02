#include "win/display_recovery_coordinator_execute.h"
#include "win/display_recovery_coordinator_planner.h"
#include "win/display_uninstall_topology.h"
#include "chast/machine_state_security.h"
#include <bcrypt.h>
#include <limits>

namespace {
std::array<uint8_t, 32> recovery_executor_test_digest(const std::vector<uint8_t>& bytes) {
    std::array<uint8_t, 32> digest{};
    BCRYPT_ALG_HANDLE algorithm = nullptr;
    BCRYPT_HASH_HANDLE hash = nullptr;
    DWORD object_bytes = 0, returned = 0;
    std::vector<uint8_t> object;
    if (BCryptOpenAlgorithmProvider(&algorithm, BCRYPT_SHA256_ALGORITHM, nullptr, 0) >= 0 &&
        BCryptGetProperty(algorithm, BCRYPT_OBJECT_LENGTH, reinterpret_cast<PUCHAR>(&object_bytes),
            sizeof(object_bytes), &returned, 0) >= 0 && returned == sizeof(object_bytes) && object_bytes) {
        object.resize(object_bytes);
        if (BCryptCreateHash(algorithm, &hash, object.data(), object_bytes, nullptr, 0, 0) >= 0 &&
            BCryptHashData(hash, const_cast<PUCHAR>(bytes.data()), static_cast<ULONG>(bytes.size()), 0) >= 0)
            BCryptFinishHash(hash, digest.data(), static_cast<ULONG>(digest.size()), 0);
    }
    if (hash) BCryptDestroyHash(hash);
    if (algorithm) BCryptCloseAlgorithmProvider(algorithm, 0);
    return digest;
}
}

void display_recovery_coordinator_execute_tests() {
    using Disposition = chast::DisplayRecoveryCoordinatorDisposition;
    using Kind = chast::DisplayRecoveryCoordinatorActionKind;

    {
        CompensationBindingFixture fixture(4409);
        auto plan = coordinator_fixture_plan(fixture);
        auto& source = fixture.prepared.source;
        std::string error;
        std::vector<uint8_t> plan_bytes;
        require(chast::seal_display_recovery_coordinator_plan(plan, &error) &&
            chast::encode_display_recovery_coordinator_plan(plan, plan_bytes, &error),
            "prepare a valid approved plan containing unsupported mode writes");
        chast::DisplayDriverRecoverySelection selection{
            fixture.topology_reference.identity.transaction_id,
            fixture.mode_reference.identity.transaction_id};
        release_binding_fixture_handles(fixture);
        auto reservation = chast::DisplayDriverRecoveryReservation::prepare(
            source.operation, selection, &source.error);
        require(reservation != nullptr, "reserve every dependency named by the mixed-action plan");
        if (reservation) {
            Handle store;
            store.value = chast::create_display_recovery_coordinator_store(
                *reservation, plan_bytes, &error);
            require(store.value != INVALID_HANDLE_VALUE, "publish the unsupported-action plan in isolation");
            if (store.value != INVALID_HANDLE_VALUE) {
                chast::DisplayRecoveryCoordinatorReview review;
                chast::DisplayRecoveryCoordinatorApproval approval;
                require(chast::review_display_recovery_coordinator_plan(
                        *reservation, store.value, review, &error) &&
                    chast::approve_display_recovery_coordinator_plan(*reservation, store.value,
                        review.canonical_plan_sha256_hex, approval, &error),
                    "approve the exact unsupported-action plan before testing executor preflight");
                unsigned topology_reads = 0;
                chast::DisplayRecoveryCoordinatorExecutionHooks hooks;
                hooks.current_topology = [&](std::vector<uint8_t>&, std::string*) {
                    ++topology_reads;
                    return false;
                };
                chast::DisplayRecoveryCoordinatorExecutionResult result;
                chast::DisplayRecoveryCoordinatorJournal journal;
                require(!chast::execute_display_recovery_coordinator_plan(
                        *reservation, store.value, result, &error, hooks) &&
                    topology_reads == 0 && result.completed_actions == 0 &&
                    chast::load_display_recovery_coordinator_store(
                        *reservation, store.value, journal, &error) && journal.records.empty(),
                    "reject unsupported mode/PnP actions before observation, progress or device access");
                CloseHandle(store.value);
                store.value = INVALID_HANDLE_VALUE;
                require(DeleteFileW(chast::display_driver_recovery_coordinator_pending_path().c_str()) != FALSE &&
                    DeleteFileW(chast::display_driver_recovery_coordinator_approval_path().c_str()) != FALSE,
                    "clean up only the isolated unsupported-action plan");
            }
        }
    }

    const auto run_layout_case = [&](unsigned fixture_id, bool lose_receipt_after_write) {
        CompensationBindingFixture fixture(fixture_id);
        bind_both_recovery_dependencies(fixture);
        auto& source = fixture.prepared.source;
        const auto target = source.baseline.topology;
        release_binding_fixture_handles(fixture);
        require(DeleteFileW(chast::display_persistent_mode_store_path().c_str()) != FALSE &&
            DeleteFileW(fixture.mode_binding_path.c_str()) != FALSE,
            "remove the unselected mode dependency so the topology-only plan has an exact reservation set");
        chast::DisplayDriverRecoverySelection selection;
        selection.topology_transaction_id = fixture.topology_reference.identity.transaction_id;
        auto reservation = chast::DisplayDriverRecoveryReservation::prepare(
            source.operation, selection, &source.error);
        if (!reservation) std::printf("layout executor reservation failed: %s\n", source.error.c_str());
        require(reservation != nullptr,
            "reserve the exact topology transaction for isolated layout-action execution");
        if (!reservation) return;

        chast::DisplayUninstallTopology changed;
        std::string error;
        std::vector<uint8_t> before;
        require(chast::decode_display_uninstall_topology(target, changed, &error) &&
            !changed.layout.paths.empty(), "decode the recorded baseline for the write-action fixture");
        auto& last_path = changed.layout.paths.back();
        require(last_path.sourceInfo.modeInfoIdx < changed.layout.modes.size(),
            "fixture topology has a complete source mode");
        changed.layout.modes[last_path.sourceInfo.modeInfoIdx].sourceMode.position.x += 24;
        require(chast::encode_display_uninstall_topology(changed, before, &error),
            "construct a different but complete current topology without touching the desktop");
        auto current = before;

        chast::DisplayRecoveryCoordinatorPlanRequest request;
        request.target_layout = target;
        request.sources.push_back({chast::DisplayRecoveryKind::Topology,
            fixture.topology_reference.identity.transaction_id,
            Disposition::RestoreToSelectedTarget});
        chast::DisplayRecoveryCoordinatorPlan plan;
        chast::DisplayRecoveryCoordinatorExecutionHooks hooks;
        hooks.current_topology = [&](std::vector<uint8_t>& bytes, std::string*) {
            bytes = current;
            return true;
        };
        hooks.desktop_ready = [](const auto&, std::string*) { return true; };
        require(chast::build_display_recovery_coordinator_plan(*reservation, request,
                plan, &error, {}, [&] {
                    chast::DisplayDriverRecoveryObservationHooks observations;
                    observations.current_topology = hooks.current_topology;
                    observations.desktop_ready = hooks.desktop_ready;
                    return observations;
                }()) &&
            plan.actions.size() == 2 && plan.actions.front().kind == Kind::RestoreLayout &&
            plan.actions.back().kind == Kind::VerifyLayout,
            "build a topology-only plan with one conditional write and a final exact-layout check");

        std::vector<uint8_t> plan_bytes;
        require(chast::encode_display_recovery_coordinator_plan(plan, plan_bytes, &error),
            "encode the exact approved two-action layout plan");
        Handle store;
        store.value = chast::create_display_recovery_coordinator_store(*reservation, plan_bytes, &error);
        require(store.value != INVALID_HANDLE_VALUE, "publish the isolated pending layout plan");
        if (store.value == INVALID_HANDLE_VALUE) return;
        chast::DisplayRecoveryCoordinatorReview review;
        chast::DisplayRecoveryCoordinatorApproval approval;
        require(chast::review_display_recovery_coordinator_plan(*reservation, store.value, review, &error) &&
            chast::approve_display_recovery_coordinator_plan(*reservation, store.value,
                review.canonical_plan_sha256_hex, approval, &error),
            "approve only the exact plan bytes before the executor can append progress");

        unsigned launches = 0;
        hooks.launch_layout_worker = [&](const std::vector<uint8_t>& approved_target,
            const std::array<uint8_t, 32>&, const std::array<uint8_t, 32>&, uint32_t action_id,
            const std::array<uint8_t, 32>&,
            chast::DisplayRecoveryCoordinatorWorkerReceipt& receipt, std::string* detail) {
            ++launches;
            require(action_id == 1 && approved_target == target,
                "worker capability names the exact first action and approved target");
            if (lose_receipt_after_write) {
                current = target;
                if (detail) *detail = "simulated coordinator loss after the device effect";
                return false;
            }
            current = target;
            receipt.process_id = 12345;
            receipt.process_created = {123, 456};
            receipt.exit_code = 0;
            receipt.result = chast::DisplayRecoveryCoordinatorWorkerResult::Submitted;
            receipt.precondition_sha256 = recovery_executor_test_digest(before);
            return true;
        };

        chast::DisplayRecoveryCoordinatorExecutionResult result;
        if (lose_receipt_after_write) {
            require(chast::execute_display_recovery_coordinator_plan(*reservation, store.value,
                    result, &error, hooks) && result.complete && result.completed_actions == 2,
                "adopt an exact target observed after helper exit even when its process receipt was lost");
        } else {
            hooks.launch_layout_worker = [&](const std::vector<uint8_t>&,
                const std::array<uint8_t, 32>&, const std::array<uint8_t, 32>&, uint32_t,
                const std::array<uint8_t, 32>&,
                chast::DisplayRecoveryCoordinatorWorkerReceipt&, std::string* detail) {
                ++launches;
                if (detail) *detail = "simulated helper never started";
                return false;
            };
            require(!chast::execute_display_recovery_coordinator_plan(*reservation, store.value,
                    result, &error, hooks),
                "leave an intent retryable when helper preparation fails without changing the desktop");
            chast::DisplayRecoveryCoordinatorJournal journal;
            require(chast::load_display_recovery_coordinator_store(*reservation, store.value, journal, &error) &&
                journal.records.size() == 1 && journal.records[0].kind ==
                    chast::DisplayRecoveryCoordinatorRecordKind::ActionIntent,
                "persist only the precondition-bound intent when the helper never starts");

            // A third state is ambiguous and must never trigger a blind replay.
            auto external = changed;
            external.layout.modes[external.layout.paths.back().sourceInfo.modeInfoIdx].sourceMode.position.x += 24;
            require(chast::encode_display_uninstall_topology(external, current, &error),
                "create an unrelated intervening layout for the recovery refusal case");
            const unsigned before_refusal = launches;
            require(!chast::execute_display_recovery_coordinator_plan(*reservation, store.value,
                    result, &error, hooks) && launches == before_refusal &&
                chast::load_display_recovery_coordinator_store(*reservation, store.value, journal, &error) &&
                journal.records.size() == 1,
                "refuse to relaunch while the desktop matches neither the durable precondition nor target");

            current = before;
            hooks.launch_layout_worker = [&](const std::vector<uint8_t>& approved_target,
                const std::array<uint8_t, 32>&, const std::array<uint8_t, 32>&, uint32_t action_id,
                const std::array<uint8_t, 32>&,
                chast::DisplayRecoveryCoordinatorWorkerReceipt& receipt, std::string*) {
                ++launches;
                require(action_id == 1 && approved_target == target,
                    "resumed worker remains bound to the original action and target");
                current = target;
                receipt.process_id = 12346;
                receipt.process_created = {124, 456};
                receipt.exit_code = 0;
                receipt.result = chast::DisplayRecoveryCoordinatorWorkerResult::Submitted;
                receipt.precondition_sha256 = recovery_executor_test_digest(before);
                return true;
            };
            require(chast::execute_display_recovery_coordinator_plan(*reservation, store.value,
                    result, &error, hooks) && result.complete && result.completed_actions == 2,
                "resume the same intent and complete only after independent target confirmation");
            require(chast::load_display_recovery_coordinator_store(*reservation, store.value, journal, &error) &&
                journal.records.size() == plan.actions.size() * 3 &&
                journal.records[1].kind == chast::DisplayRecoveryCoordinatorRecordKind::WorkerReceipt &&
                journal.records[2].kind == chast::DisplayRecoveryCoordinatorRecordKind::EffectConfirmed,
                "persist worker process identity before separate effect confirmation");
        }

        if (lose_receipt_after_write) {
            chast::DisplayRecoveryCoordinatorJournal journal;
            require(chast::load_display_recovery_coordinator_store(*reservation, store.value, journal, &error) &&
                journal.records[1].kind == chast::DisplayRecoveryCoordinatorRecordKind::RecoveryReceipt &&
                journal.records[2].kind == chast::DisplayRecoveryCoordinatorRecordKind::EffectConfirmed,
                "record crash adoption separately from a supervised worker receipt");
        }
        require(result.sources_remain_pending,
            "coordinator execution never retires source journals or clears the pending gate");
        CloseHandle(store.value);
        store.value = INVALID_HANDLE_VALUE;
        require(DeleteFileW(chast::display_driver_recovery_coordinator_pending_path().c_str()) != FALSE &&
            DeleteFileW(chast::display_driver_recovery_coordinator_approval_path().c_str()) != FALSE,
            "clean up only the isolated coordinator fixture files");
    };

    run_layout_case(4410, false);
    run_layout_case(4411, true);

    {
        CompensationBindingFixture fixture(4412);
        bind_both_recovery_dependencies(fixture);
        auto& source = fixture.prepared.source;
        const auto target = source.baseline.topology;
        release_binding_fixture_handles(fixture);
        chast::DisplayDriverRecoverySelection selection{
            fixture.topology_reference.identity.transaction_id,
            fixture.mode_reference.identity.transaction_id};
        auto reservation = chast::DisplayDriverRecoveryReservation::prepare(
            source.operation, selection, &source.error);
        require(reservation != nullptr, "reserve topology and mode sources for the mixed read/write plan");
        if (reservation) {
            chast::DisplayUninstallTopology changed;
            std::vector<uint8_t> before;
            std::string error;
            require(chast::decode_display_uninstall_topology(target, changed, &error) &&
                !changed.layout.paths.empty(), "decode the mixed-plan topology fixture");
            const auto mode_index = changed.layout.paths.back().sourceInfo.modeInfoIdx;
            require(mode_index < changed.layout.modes.size(), "mixed-plan fixture retains a source mode");
            changed.layout.modes[mode_index].sourceMode.position.x += 24;
            require(chast::encode_display_uninstall_topology(changed, before, &error),
                "construct the stable mixed-plan pre-action layout");
            auto current = before;

            auto backend_state = std::make_shared<ReservationModeBackendState>();
            backend_state->runtime = reservation_mode_fixture_mode(1920, 1080, 0);
            backend_state->saved = reservation_mode_fixture_mode(1600, 900, -1600);
            auto backend = std::make_shared<ReservationModeBackend>(backend_state);
            chast::DisplayRecoveryCoordinatorPlanRequest request;
            request.target_layout = target;
            request.sources.push_back({chast::DisplayRecoveryKind::Topology,
                fixture.topology_reference.identity.transaction_id,
                Disposition::RestoreToSelectedTarget});
            request.sources.push_back({chast::DisplayRecoveryKind::PersistentMode,
                fixture.mode_reference.identity.transaction_id,
                Disposition::PreserveObservedValue});
            request.mode_targets.push_back({fixture.mode_reference.identity.transaction_id, 0,
                planner_mode_value(1920, 1080, 0)});
            request.mode_targets.push_back({fixture.mode_reference.identity.transaction_id, 1,
                planner_mode_value(1600, 900, -1600)});
            chast::DisplayRecoveryCoordinatorExecutionHooks hooks;
            hooks.current_topology = [&](std::vector<uint8_t>& bytes, std::string*) {
                bytes = current;
                return true;
            };
            hooks.desktop_ready = [](const auto&, std::string*) { return true; };
            hooks.mode_backend = backend;
            chast::DisplayDriverRecoveryObservationHooks observation_hooks;
            observation_hooks.current_topology = hooks.current_topology;
            observation_hooks.desktop_ready = hooks.desktop_ready;
            chast::DisplayRecoveryCoordinatorPlan plan;
            const bool built = chast::build_display_recovery_coordinator_plan(
                *reservation, request, plan, &error, backend, observation_hooks);
            if (!built) std::printf("mixed layout/mode plan failed: %s\n", error.c_str());
            require(built && plan.actions.size() == 4 && plan.actions.front().kind == Kind::RestoreLayout &&
                plan.actions[1].kind == Kind::VerifyRuntimeMode &&
                plan.actions[2].kind == Kind::VerifySavedMode &&
                plan.actions.back().kind == Kind::VerifyLayout,
                "build a layout restore followed by independent runtime/saved mode and layout checks");
            std::vector<uint8_t> plan_bytes;
            require(chast::encode_display_recovery_coordinator_plan(plan, plan_bytes, &error),
                "encode the exact mixed plan before approval");
            Handle store;
            store.value = chast::create_display_recovery_coordinator_store(*reservation, plan_bytes, &error);
            require(store.value != INVALID_HANDLE_VALUE, "publish the isolated mixed plan");
            if (store.value != INVALID_HANDLE_VALUE) {
                chast::DisplayRecoveryCoordinatorReview review;
                chast::DisplayRecoveryCoordinatorApproval approval;
                require(chast::review_display_recovery_coordinator_plan(*reservation, store.value, review, &error) &&
                    chast::approve_display_recovery_coordinator_plan(*reservation, store.value,
                        review.canonical_plan_sha256_hex, approval, &error),
                    "approve the exact mixed plan with preserved mode planes");
                hooks.launch_layout_worker = [&](const std::vector<uint8_t>& approved_target,
                    const std::array<uint8_t, 32>&, const std::array<uint8_t, 32>&, uint32_t action_id,
                    const std::array<uint8_t, 32>& precondition,
                    chast::DisplayRecoveryCoordinatorWorkerReceipt& receipt, std::string*) {
                    require(action_id == 1 && approved_target == target,
                        "mixed-plan worker receives only the approved layout target");
                    current = target;
                    receipt.process_id = 12347;
                    receipt.process_created = {125, 456};
                    receipt.exit_code = 0;
                    receipt.result = chast::DisplayRecoveryCoordinatorWorkerResult::Submitted;
                    receipt.precondition_sha256 = precondition;
                    return true;
                };
                chast::DisplayRecoveryCoordinatorExecutionResult result;
                chast::DisplayRecoveryCoordinatorJournal journal;
                require(chast::execute_display_recovery_coordinator_plan(
                        *reservation, store.value, result, &error, hooks) &&
                    result.complete && result.completed_actions == 4 &&
                    backend_state->changes == 0 &&
                    chast::load_display_recovery_coordinator_store(
                        *reservation, store.value, journal, &error) &&
                    journal.records.size() == plan.actions.size() * 3 &&
                    journal.records[4].kind == chast::DisplayRecoveryCoordinatorRecordKind::ObservationReceipt &&
                    journal.records[7].kind == chast::DisplayRecoveryCoordinatorRecordKind::ObservationReceipt,
                    "restore layout, independently verify both preserved mode planes, and leave mode writes at zero");
                CloseHandle(store.value);
                store.value = INVALID_HANDLE_VALUE;
                require(DeleteFileW(chast::display_driver_recovery_coordinator_pending_path().c_str()) != FALSE &&
                    DeleteFileW(chast::display_driver_recovery_coordinator_approval_path().c_str()) != FALSE,
                    "clean up only the isolated mixed coordinator plan");
            }
        }
    }
    std::printf("approved layout recovery coordinator execution scenarios passed\n");
}

int display_recovery_coordinator_helper_handoff_tests() {
    if (!chast::process_is_elevated_administrator()) {
        std::printf("SKIP: helper handoff test requires an elevated administrator process\n");
        return 77;
    }

    std::string error;
    std::vector<uint8_t> before;
    if (!chast::capture_display_uninstall_topology(before, &error)) {
        std::printf("SKIP: cannot capture the active desktop topology: %s\n", error.c_str());
        return 77;
    }
    chast::DisplayUninstallTopology target_topology;
    if (!chast::decode_display_uninstall_topology(before, target_topology, &error) ||
        target_topology.layout.paths.empty() || target_topology.layout.modes.empty()) {
        std::printf("SKIP: active desktop has no complete CCD path/mode topology\n");
        return 77;
    }
    const auto mode_index = target_topology.layout.paths.front().sourceInfo.modeInfoIdx;
    if (mode_index >= target_topology.layout.modes.size()) {
        std::printf("SKIP: active desktop path has no source mode\n");
        return 77;
    }
    auto& x = target_topology.layout.modes[mode_index].sourceMode.position.x;
    x = x == LONG_MAX ? x - 1 : x + 1;
    std::vector<uint8_t> target;
    if (!chast::encode_display_uninstall_topology(target_topology, target, &error) || target == before) {
        std::printf("SKIP: cannot create a distinct, well-formed no-write helper target: %s\n", error.c_str());
        return 77;
    }
    if (!chast::display_uninstall_desktop_ready(target_topology.desktop, &error)) {
        std::printf("SKIP: the active desktop is not ready for a scoped helper check: %s\n", error.c_str());
        return 77;
    }

    std::array<uint8_t, 32> plan_digest{};
    std::array<uint8_t, 32> action_digest{};
    std::array<uint8_t, 32> deliberately_wrong_precondition{};
    plan_digest.fill(0x31);
    action_digest.fill(0x62);
    deliberately_wrong_precondition.fill(0xa5);
    chast::DisplayRecoveryCoordinatorWorkerReceipt receipt;
    const bool launched = chast::launch_display_recovery_coordinator_layout_worker(
        target, plan_digest, action_digest, 1, deliberately_wrong_precondition, receipt, &error);
    const std::string worker_error = error;

    std::vector<uint8_t> after;
    require(chast::capture_display_uninstall_topology(after, &error),
        "recapture the real topology after the helper's precondition rejection");
    std::printf("helper handoff diagnostic: launched=%d pid=%lu exit=%lu result=%u system=%lu stable=%d error=%s\n",
        launched ? 1 : 0, receipt.process_id, receipt.exit_code, static_cast<unsigned>(receipt.result),
        receipt.system_error, before == after ? 1 : 0, worker_error.c_str());
    require(!launched && receipt.process_id != 0 &&
        (receipt.process_created.dwLowDateTime != 0 || receipt.process_created.dwHighDateTime != 0) &&
        receipt.exit_code == 8 && receipt.result == chast::DisplayRecoveryCoordinatorWorkerResult::Rejected &&
        receipt.system_error == ERROR_REVISION_MISMATCH &&
        receipt.precondition_sha256 == deliberately_wrong_precondition && before == after,
        "launch the real helper in its assigned Job, read its shared-memory rejection receipt, and prove no display change occurred");
    std::printf("real helper handoff rejected stale precondition without changing the desktop\n");
    return 0;
}

int display_recovery_coordinator_job_close_wait_worker(int argc, wchar_t** argv) {
    if (argc != 3 || std::wstring(argv[1]) != L"--recovery-coordinator-job-close-wait-worker") return 2;
    uintptr_t raw = 0;
    for (const wchar_t* digit = argv[2]; *digit; ++digit) {
        if (*digit < L'0' || *digit > L'9' ||
            raw > (std::numeric_limits<uintptr_t>::max() - (*digit - L'0')) / 10) return 2;
        raw = raw * 10 + (*digit - L'0');
    }
    if (!raw || raw == std::numeric_limits<uintptr_t>::max()) return 2;
    HANDLE ready = reinterpret_cast<HANDLE>(raw);
    DWORD flags = 0;
    if (!GetHandleInformation(ready, &flags) || !(flags & HANDLE_FLAG_INHERIT) || !SetEvent(ready)) return 3;
    Sleep(INFINITE);
    return 4;
}

void display_recovery_coordinator_job_close_tests() {
    struct LocalHandle {
        HANDLE value = nullptr;
        explicit LocalHandle(HANDLE handle = nullptr) : value(handle) {}
        LocalHandle(const LocalHandle&) = delete;
        LocalHandle& operator=(const LocalHandle&) = delete;
        ~LocalHandle() { if (value && value != INVALID_HANDLE_VALUE) CloseHandle(value); }
        void close() { if (value && value != INVALID_HANDLE_VALUE) CloseHandle(value); value = nullptr; }
    };

    LocalHandle job(CreateJobObjectW(nullptr, nullptr));
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
    limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    require(job.value && SetInformationJobObject(job.value, JobObjectExtendedLimitInformation,
            &limits, sizeof(limits)) != FALSE,
        "create a kill-on-job-close fixture without touching display state");
    SECURITY_ATTRIBUTES security{sizeof(security), nullptr, TRUE};
    LocalHandle ready(CreateEventW(&security, TRUE, FALSE, nullptr));
    require(ready.value != nullptr, "create the sole inheritable ready event for the child");

    std::array<wchar_t, 32768> module{};
    const DWORD length = GetModuleFileNameW(nullptr, module.data(), static_cast<DWORD>(module.size()));
    require(length != 0 && length < module.size(), "resolve the test executable for the suspended child");
    const std::wstring executable(module.data(), length);
    const std::wstring command = L"\"" + executable + L"\" --recovery-coordinator-job-close-wait-worker " +
        std::to_wstring(reinterpret_cast<uintptr_t>(ready.value));
    PROCESS_INFORMATION child{};
    std::string error;
    require(chast::create_display_recovery_coordinator_supervised_process(
            executable, command, ready.value, job.value, child, &error),
        "create a suspended child with the production handle whitelist and Job assignment");
    LocalHandle process(child.hProcess), thread(child.hThread);
    BOOL assigned = FALSE;
    require(IsProcessInJob(process.value, job.value, &assigned) != FALSE && assigned,
        "verify the suspended test child belongs to the exact kill-on-close Job");
    require(ResumeThread(thread.value) != DWORD(-1), "resume the child to its ready wait");
    thread.close();
    const DWORD ready_wait = WaitForSingleObject(ready.value, 5000);
    job.close();
    const DWORD child_wait = WaitForSingleObject(process.value, 5000);
    require(ready_wait == WAIT_OBJECT_0 && child_wait == WAIT_OBJECT_0,
        "closing the coordinator's final Job handle terminates its waiting child");
    std::printf("kill-on-job-close terminated the waiting child after coordinator handle closure\n");
}

void display_recovery_coordinator_helper_timeout_tests() {
    struct LocalHandle {
        HANDLE value = nullptr;
        explicit LocalHandle(HANDLE handle = nullptr) : value(handle) {}
        LocalHandle(const LocalHandle&) = delete;
        LocalHandle& operator=(const LocalHandle&) = delete;
        ~LocalHandle() { if (value && value != INVALID_HANDLE_VALUE) CloseHandle(value); }
        void close() { if (value && value != INVALID_HANDLE_VALUE) CloseHandle(value); value = nullptr; }
    };

    LocalHandle job(CreateJobObjectW(nullptr, nullptr));
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
    limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    require(job.value && SetInformationJobObject(job.value, JobObjectExtendedLimitInformation,
            &limits, sizeof(limits)) != FALSE,
        "create a kill-on-close Job for the timeout test child");
    SECURITY_ATTRIBUTES security{sizeof(security), nullptr, TRUE};
    LocalHandle ready(CreateEventW(&security, TRUE, FALSE, nullptr));
    require(ready.value != nullptr, "create the timeout child's inheritable ready event");

    std::array<wchar_t, 32768> module{};
    const DWORD length = GetModuleFileNameW(nullptr, module.data(), static_cast<DWORD>(module.size()));
    require(length != 0 && length < module.size(), "resolve the test executable for the timeout child");
    const std::wstring executable(module.data(), length);
    const std::wstring command = L"\"" + executable + L"\" --recovery-coordinator-job-close-wait-worker " +
        std::to_wstring(reinterpret_cast<uintptr_t>(ready.value));
    PROCESS_INFORMATION child{};
    std::string error;
    require(chast::create_display_recovery_coordinator_supervised_process(
            executable, command, ready.value, job.value, child, &error),
        "create the timeout child with the production handle whitelist and Job assignment");
    LocalHandle process(child.hProcess), thread(child.hThread);
    require(ResumeThread(thread.value) != DWORD(-1), "resume the timeout child");
    thread.close();
    require(WaitForSingleObject(ready.value, 5000) == WAIT_OBJECT_0,
        "wait until the child is running before starting the timeout");

    DWORD exit_code = 0;
    const bool completed = chast::wait_display_recovery_coordinator_supervised_process(
        process.value, job.value, 50, 5000, exit_code, &error);
    DWORD observed_exit_code = STILL_ACTIVE;
    require(!completed && error.find("timed out") != std::string::npos &&
            WaitForSingleObject(process.value, 0) == WAIT_OBJECT_0 &&
            GetExitCodeProcess(process.value, &observed_exit_code) != FALSE &&
            observed_exit_code == 92,
        "timeout must terminate and drain the helper Job while preserving a retryable pending action");
    std::printf("supervised helper timeout terminated and drained its child; pending action remains retryable\n");
}
