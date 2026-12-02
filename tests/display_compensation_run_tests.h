// Uses the production dispatcher, runner, durable stores and supervised workers
// with the existing isolated file, administrator, device and display boundaries.
namespace {
struct CompensationRunFixture {
    CompensationPreparationFixture prepared;
    std::wstring suffix;
    std::vector<std::string> messages;
    explicit CompensationRunFixture(unsigned index) : prepared(index, "layout"),
        suffix(L".rollback-" + std::wstring(prepared.source.operation.begin(), prepared.source.operation.end())) {}
    ~CompensationRunFixture() {
        deny_compensation_administrator = false; finalization_fault = {}; custody_failure.clear();
        compensation_context_reader = {}; execution_test_mode = false;
        for (const auto& path : {chast::display_driver_lifecycle_pending_path(), chast::display_driver_compensation_pending_path(),
            chast::display_driver_finalization_pending_path()}) DeleteFileW((path + suffix).c_str());
        DeleteFileW(chast::display_driver_finalization_pending_path().c_str());
        for (const auto& path : {chast::display_persistent_mode_store_path(), chast::display_topology_store_path()}) {
            DeleteFileW(path.c_str()); DeleteFileW((path + L".last").c_str()); RemoveDirectoryW((path + L".last").c_str());
        }
    }
    void ready(bool adapters = false) {
        prepared.source.observed.inventory = prepared.source.inventory;
        if (!adapters) prepared.source.observed.runtime = prepared.source.baseline.adapters;
        session_readers = {}; session_readers.observed = prepared.source.observed;
        prepared.release_source();
    }
    int command(bool metadata = false, const std::string& id = {}) {
        const auto operation = id.empty() ? prepared.source.operation : id;
        std::vector<std::wstring> args{metadata ? L"finalize-compensation" : L"compensate", L"--operation",
            std::wstring(operation.begin(), operation.end())};
        if (!metadata) args.push_back(L"--approve-rollback");
        const auto parsed = chast::parse_vdisplay_command(args);
        require(parsed.error.empty(), "parse the exact public compensation invocation");
        return chast::execute_display_driver_compensation_command(parsed, [&](const auto& text) { messages.push_back(text); });
    }
};
void compensation_run_tests() {
    unsigned count = 0;
    for (const std::string kind : {"unapproved", "invalid-id", "zero-timeout", "infinite-timeout", "not-admin", "wrong-operation",
        "partial-adapters", "missing-package", "other-recovery", "changed-owner", "locked", "legacy", "adapter-intent", "outputs-intent",
        "layout-intent", "unknown-drain", "refused-drain", "layout-confirmed", "layout-drained", "metadata-missing"}) {
        std::printf("\nexplicit rollback admission %s\n", kind.c_str());
        CompensationRunFixture f(2800 + ++count); auto& original = f.prepared.source;
        const bool intent = kind == "legacy" || kind == "adapter-intent" || kind == "outputs-intent" || kind == "layout-intent" ||
            kind == "unknown-drain" || kind == "refused-drain" || kind == "layout-confirmed" || kind == "layout-drained";
        if (intent) {
            if (kind == "adapter-intent") require(original.authorize(original.operation) && original.step(DesktopPhase::AdapterIntent, 0), "prepare unknown adapter action");
            else {
                desktop_fixture_intent(original, kind != "outputs-intent");
                if (kind == "unknown-drain" || kind == "refused-drain" || kind == "layout-confirmed" || kind == "layout-drained") {
                    original.observed.topology = original.baseline.topology;
                    const auto evidence = desktop_evidence(kind == "unknown-drain" ? "untrusted" : kind == "refused-drain" ? "refused" : "submitted");
                    require(chast::append_display_driver_compensation_store(original.compensation.value, original.lifecycle.value,
                        DesktopPhase::LayoutDrained, UINT32_MAX, original.observed, &original.error, nullptr, &evidence), "persist the exact prior layout result");
                    if (kind == "layout-confirmed") require(original.step(DesktopPhase::LayoutConfirmed), "prepare confirmed original layout");
                }
                if (kind == "legacy") convert_fixture_to_cdc2(original);
            }
            session_readers = {}; session_readers.observed = original.observed;
            f.prepared.release_source();
        } else f.ready();
        if (kind == "partial-adapters") {
            session_readers.observed.inventory.adapter_instances.pop_back(); session_readers.observed.runtime.pop_back();
        }
        if (kind == "missing-package") session_readers.failure = "package-failure";
        if (kind == "other-recovery") session_readers.failure = "pending-desktop";
        if (kind == "changed-owner") session_readers.failure = "owner-replaced";
        if (kind == "locked") session_readers.failure = "desktop-locked";
        deny_compensation_administrator = kind == "not-admin";
        const auto launches = custody_launch_attempts;
        bool success = false;
        if (kind == "unapproved" || kind == "invalid-id" || kind == "zero-timeout" || kind == "infinite-timeout") {
            chast::DisplayDriverCompensationRunResult result;
            success = chast::run_display_driver_compensation_rollback(kind == "invalid-id" ? "invalid" : original.operation,
                kind != "unapproved", kind == "zero-timeout" ? 0 : kind == "infinite-timeout" ? INFINITE : 10000, result, &original.error);
        } else success = f.command(kind == "metadata-missing", kind == "wrong-operation" ? std::string(32, 'f') : "") == chast::kVdisplayExitOk;
        require(success == (kind == "layout-confirmed" || kind == "layout-drained") && launches == custody_launch_attempts,
            "admission never starts workers for unknown, legacy, conflicting, unapproved or already executed requests");
        require(chast::display_driver_disk_idle() == success, "only jointly archived original recovery clears the pending obligations");
        if (success) require(!f.messages.empty() && f.messages.back().find("historical_result=true") != std::string::npos,
            "public success reports the archived historical decision and verification time");
    }
    for (const std::string kind : {"authorize", "existing-decision", "adapters", "outputs-drained", "already-restored", "timeout", "worker-failure", "archive-failure", "resume-once"}) {
        std::printf("\nexplicit rollback supervised sequence %s\n", kind.c_str());
        CompensationRunFixture f(2800 + ++count); auto& original = f.prepared.source;
        const auto source_before = journal_bytes(original.lifecycle.value);
        original.observed.inventory = original.inventory;
        if (kind != "adapters" && kind != "resume-once") original.observed.runtime = original.baseline.adapters;
        std::string decision;
        if (kind == "existing-decision") {
            require(original.authorize(original.operation), "keep a previously approved compensation decision");
            chast::DisplayDriverCompensationState record;
            require(chast::load_display_driver_compensation_store(original.compensation.value, original.lifecycle.value, record, &original.error), "read preexisting authorization");
            decision = record.authorization.decision_id;
        }
        if (kind == "outputs-drained") {
            desktop_fixture_intent(original, false);
            require(original.step(DesktopPhase::OutputsDrained), "prepare a trusted drained output request for effect-only continuation");
        }
        if (kind == "already-restored") original.observed.topology = original.baseline.topology;
        f.ready(kind == "adapters" || kind == "resume-once");
        const auto name = L"chast-rollback-run-" + std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(count);
        SetEnvironmentVariableW(L"CHAST_INSTALLER_TEST_MAP", name.c_str()); Mapping map(name, true);
        struct Cleanup {
            ~Cleanup() {
                InterlockedExchange(&state->release, 1); stop(state->installer); stop(state->descendant); stop(state->guardian);
                execution_test_mode = false; SetEnvironmentVariableW(L"CHAST_INSTALLER_TEST_MAP", nullptr);
            }
        } cleanup;
        execution_test_mode = true; state->desktop_case = kind == "worker-failure" ? 108 : 101;
        state->compensation_case = kind == "adapters" ? 1 : kind == "resume-once" ? 38 : 0;
        state->runtime_mask = kind == "adapters" || kind == "resume-once" ? 0 : 5;
        state->release = kind == "timeout" ? 0 : 1;
        if (kind == "archive-failure") finalization_fault.fail_rename = 2;
        const auto launches = custody_launch_attempts;
        chast::DisplayDriverCompensationRunResult result;
        const bool success = kind == "timeout" ? chast::run_display_driver_compensation_rollback(original.operation, true, 500, result, &original.error)
            : f.command() == chast::kVdisplayExitOk;
        if (kind == "timeout") {
            require(!success && result.pending && !chast::display_driver_disk_idle(), "bounded command timeout leaves independent recovery responsibility intact");
            InterlockedExchange(&state->release, 1);
            require(until([] { Handle job; job.value = OpenJobObjectW(JOB_OBJECT_QUERY, FALSE, chast::display_installer_job_name); return !job.value; }),
                "timed-out coordinator independently drains and releases its exact resources");
            require(f.command() == chast::kVdisplayExitOk, "same explicit command continues only durable progress after a caller timeout");
        } else if (kind == "worker-failure") {
            require(!success && !chast::display_driver_disk_idle() &&
                state->effect_observed != static_cast<LONG>(DesktopPhase::AdapterIntent) &&
                state->effect_observed != static_cast<LONG>(DesktopPhase::OutputsIntent) &&
                state->effect_observed != static_cast<LONG>(DesktopPhase::LayoutIntent),
                "worker creation failure leaves no durable action intent");
            const auto after = custody_launch_attempts;
            state->desktop_case = 101;
            require(f.command() == chast::kVdisplayExitOk && chast::display_driver_disk_idle() &&
                custody_launch_attempts == after + 2,
                "the same authorization can safely retry after worker creation fails before the intent");
            continue;
        } else if (kind == "archive-failure") {
            require(!success && !chast::display_driver_disk_idle(), "partial archive failure is never reported as rollback success");
            const auto after = custody_launch_attempts;
            finalization_fault = {};
            require(f.command() == chast::kVdisplayExitInstall && custody_launch_attempts == after,
                "ordinary compensation cannot bypass a published finalization decision");
            compensation_context_reader = [](auto&, std::string*) -> bool { throw std::runtime_error("metadata CLI cannot inspect current desktop"); };
            require(f.command(true) == chast::kVdisplayExitOk && custody_launch_attempts == after, "separate metadata CLI completes only the original archival");
            compensation_context_reader = {};
        } else require(success, "one explicit approval completes all planned supervised stages and joint archival");
        require(chast::display_driver_disk_idle() && state->commands ==
            (kind == "adapters" || kind == "resume-once" ? 3 : kind == "already-restored" ? 0 : 1) &&
            state->runtime_mask == 5 && custody_launch_attempts == launches +
                (kind == "adapters" ? 4 : kind == "resume-once" ? 5 : kind == "outputs-drained" ? 1 : 2),
            "each required action runs exactly once; the originally stopped adapter stays stopped");
        chast::DisplayDriverCompensationFinalization receipt;
        require(chast::resume_display_driver_compensation_finalization(original.operation, receipt, &original.error) && receipt.retired &&
            (decision.empty() || receipt.authorization.decision_id == decision), "continuation retains the original durable administrator decision");
        require(finalization_file_bytes(Finalization::archive_path(chast::display_driver_lifecycle_pending_path(), original.operation)) == source_before,
            "public rollback preserves the original lifecycle evidence unchanged");
        const auto after = custody_launch_attempts;
        require(f.command(true) == chast::kVdisplayExitOk && custody_launch_attempts == after, "completed metadata CLI is idempotent and starts no worker");
    }
    {
        CompensationRunFixture f(2800 + ++count); f.ready(); auto& original = f.prepared.source;
        chast::DisplayDriverCompensationAssessment assessment; std::string identified;
        require(chast::diagnose_display_driver_lifecycle_store(chast::display_driver_lifecycle_pending_path(), assessment, &original.error,
            [&] { return original.observed.inventory; },
            [&](const auto&, auto& runtime, std::string*) { runtime = original.observed.runtime; return true; },
            [&](auto* owner) { *owner = original.observed.ownership; return true; },
            [&](auto* digest, std::string*) { *digest = original.observed.verified_package_sha256; return true; },
            [&](auto& topology, std::string*) { topology = original.observed.topology; return true; },
            [](std::string*) { return true; }, &identified) && identified == original.operation,
            "read-only diagnostics publish the trusted original ID needed by explicit CLI selection");
        require(!chast::diagnose_display_driver_lifecycle_store(L"unrelated", assessment, &original.error, {}, {}, {}, {}, {}, {}, &identified) && identified.empty(),
            "diagnostic rejection cannot leak a stale operation selection");
    }
    for (const std::string kind : {"missing-approval", "wrong-action", "mixed-audit", "metadata-approval", "metadata-not-admin"}) {
        CompensationRunFixture f(2800 + ++count); f.ready();
        chast::VdisplayCommand command;
        command.operation_id = f.prepared.source.operation; command.action = chast::VdisplayAction::Compensate; command.approve_rollback = true;
        if (kind == "missing-approval") command.approve_rollback = false;
        if (kind == "wrong-action") command.action = chast::VdisplayAction::Recover;
        if (kind == "mixed-audit") command.acknowledge_abandoned_uninstall = true;
        if (kind.starts_with("metadata-")) command.action = chast::VdisplayAction::FinalizeCompensation;
        if (kind == "metadata-not-admin") { command.approve_rollback = false; deny_compensation_administrator = true; }
        const auto launches = custody_launch_attempts;
        require(chast::execute_display_driver_compensation_command(command, [&](const auto& text) { f.messages.push_back(text); }) == chast::kVdisplayExitUsage &&
            Finalization::absent(chast::display_driver_compensation_pending_path()) && launches == custody_launch_attempts,
            "dispatcher independently enforces explicit approval and elevation before creating a decision");
    }
    std::printf("explicit rollback command/session scenarios: %u/%u PASS\n", count, count);
}
void compensation_desktop_coordination_tests() {
    unsigned count = 0;
    for (const std::string kind : {"both-terminal", "topology-terminal", "mode-terminal", "topology-pending", "mode-pending",
        "topology-torn", "mode-torn", "topology-value", "mode-value", "topology-size", "mode-size", "topology-checksum", "mode-checksum",
        "topology-busy", "mode-busy", "topology-archive", "mode-archive", "wrong-operation", "context-change", "unapproved", "ccf1",
        "partial-coordination", "not-admin", "default-prepare", "partial-archive-retry"}) {
        std::printf("\ncompleted desktop coordination %s\n", kind.c_str());
        CompensationRunFixture f(3000 + ++count); auto& original = f.prepared.source;
        desktop_fixture_intent(original, true); original.observed.topology = original.baseline.topology;
        require(original.step(DesktopPhase::LayoutDrained) && original.step(DesktopPhase::LayoutConfirmed), "prepare verified layout before metadata-only coordination");
        session_readers = {}; session_readers.observed = original.observed; f.prepared.release_source();
        const bool both = kind == "both-terminal" || kind == "wrong-operation" || kind == "context-change" || kind == "unapproved" ||
            kind == "ccf1" || kind == "partial-coordination" || kind == "not-admin" || kind == "default-prepare" || kind == "partial-archive-retry";
        std::vector<std::pair<std::wstring, std::vector<BYTE>>> evidence;
        for (bool mode : {true, false}) {
            if (!both && mode != kind.starts_with("mode-")) continue;
            const auto path = mode ? chast::display_persistent_mode_store_path() : chast::display_topology_store_path();
            Handle file; file.value = chast::create_display_topology_store(path, &original.error);
            int32_t outcome = kind.ends_with("value") ? 99 : mode ? 4 : 2;
            const bool pending = kind.ends_with("pending") || (kind == "partial-coordination" && !mode);
            const auto record_kind = pending ? mode ? chast::DisplayTopologyRecordKind::PersistentMode : chast::DisplayTopologyRecordKind::Recovery
                : chast::DisplayTopologyRecordKind::Terminal;
            require(file.value != INVALID_HANDLE_VALUE && chast::append_display_topology_record(file.value, record_kind, &outcome,
                kind.ends_with("size") ? sizeof(outcome) - 1 : sizeof(outcome), &original.error), "create only fixture-owned completed or unresolved desktop evidence");
            if (kind.ends_with("torn")) {
                DWORD written = 0; const BYTE partial = 0;
                require(WriteFile(file.value, &partial, 1, &written, nullptr) && written == 1 && FlushFileBuffers(file.value), "append a fixture-only incomplete tail");
            }
            auto bytes = journal_bytes(file.value);
            CloseHandle(file.value); file.value = nullptr;
            if (kind.ends_with("checksum")) { bytes.back() ^= 1; finalization_write_bytes(path, bytes); }
            evidence.emplace_back(path, bytes);
            if (kind.ends_with("archive") || (kind == "partial-archive-retry" && !mode))
                require(CreateDirectoryW((path + L".last").c_str(), nullptr), "reserve only a fixture archive name to force retirement failure");
        }
        Handle busy;
        if (kind.ends_with("busy")) busy.value = chast::open_display_topology_store(evidence[0].first, &original.error);
        if (kind == "ccf1") {
            Handle marker; marker.value = CreateFileW(chast::display_driver_finalization_pending_path().c_str(), GENERIC_WRITE, 0, nullptr,
                CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
            require(marker.value != INVALID_HANDLE_VALUE, "create only a blocking finalization fixture");
        }
        if (kind == "context-change") ++compensation_live_context.boot_id;
        deny_compensation_administrator = kind == "not-admin";
        chast::DisplayDriverCompensationRunResult result;
        const auto launches = custody_launch_attempts;
        const bool ok = kind == "default-prepare" ? bool(chast::DisplayDriverCompensationSession::prepare(original.operation, &original.error))
            : chast::run_display_driver_compensation_rollback(kind == "wrong-operation" ? std::string(32, 'f') : original.operation,
            kind != "unapproved", 10000, result, &original.error);
        deny_compensation_administrator = false;
        if (kind == "context-change") --compensation_live_context.boot_id;
        if (busy.value && busy.value != INVALID_HANDLE_VALUE) { CloseHandle(busy.value); busy.value = nullptr; }
        const bool success = kind.ends_with("terminal");
        if (ok != success) std::printf("coordination detail: %s mode=%d topology=%d\n", original.error.c_str(),
            result.persistent_mode_archived, result.topology_archived);
        require(ok == success && launches == custody_launch_attempts, "coordination only archives completed metadata and never starts a device worker");
        for (const auto& [path, bytes] : evidence) {
            const bool retired = success || ((kind == "partial-coordination" || kind == "partial-archive-retry") &&
                path == chast::display_persistent_mode_store_path());
            require(finalization_file_bytes(retired ? path + L".last" : path) == bytes &&
                Finalization::absent(path) == retired, "metadata coordination preserves exact bytes and never truncates unresolved or corrupt evidence");
        }
        require(result.persistent_mode_archived == (kind == "both-terminal" || kind == "mode-terminal" ||
            kind == "partial-coordination" || kind == "partial-archive-retry") &&
            result.topology_archived == (kind == "both-terminal" || kind == "topology-terminal"), "partial progress reports only the independently archived original decisions");
        require(chast::display_driver_disk_idle() == success, "unresolved dependencies never clear the parent rollback obligation");
        if (kind == "partial-archive-retry") {
            require(RemoveDirectoryW((chast::display_topology_store_path() + L".last").c_str()),
                "release only the empty archive-conflict directory created by this fixture");
            require(chast::run_display_driver_compensation_rollback(original.operation, true, 10000, result, &original.error) &&
                !result.persistent_mode_archived && result.topology_archived && result.finalization.retired &&
                custody_launch_attempts == launches && chast::display_driver_disk_idle(),
                "retry archives only the remaining completed dependency and jointly finalizes without replay");
            for (const auto& [path, bytes] : evidence)
                require(finalization_file_bytes(path + L".last") == bytes && Finalization::absent(path),
                    "partial archival retry preserves both original terminal records byte for byte");
        }
    }
    std::printf("completed desktop coordination scenarios: %u/%u PASS\n", count, count);
}
} // namespace
