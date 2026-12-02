// Included by display_installer_test.cc after its isolated Win32 boundaries.
namespace {
using DesktopPhase = chast::DisplayDriverCompensationPhase;
using DesktopSubmission = chast::DisplayLayoutRestoreSubmission;
std::vector<BYTE> journal_bytes(HANDLE file) {
    LARGE_INTEGER length{}, start{}; DWORD read = 0;
    require(GetFileSizeEx(file, &length) && length.QuadPart > 0 && length.QuadPart < 8 * 1024 * 1024,
        "measure bounded desktop fixture journal");
    std::vector<BYTE> bytes(static_cast<size_t>(length.QuadPart));
    require(SetFilePointerEx(file, start, nullptr, FILE_BEGIN) &&
        ReadFile(file, bytes.data(), static_cast<DWORD>(bytes.size()), &read, nullptr) && read == bytes.size(), "read complete isolated journal bytes");
    return bytes;
}
chast::DisplayDesktopExecutionResult desktop_evidence(const std::string& kind) {
    chast::DisplayDesktopExecutionResult result{true, true, 0, true, {DesktopSubmission::AlreadyRestored, 0}};
    if (kind == "submitted") result.request.submission = DesktopSubmission::Submitted;
    if (kind == "failed") result.request = {DesktopSubmission::SubmissionFailed, ERROR_GEN_FAILURE};
    if (kind == "refused") result.request = {DesktopSubmission::NotSubmitted, ERROR_BAD_CONFIGURATION};
    if (kind == "untrusted" || kind == "crashed" || kind == "unknown-exit") {
        result.receipt_valid = false; result.request = {};
        if (kind == "crashed") result.worker_exit_code = 77;
        if (kind == "unknown-exit") result.worker_exit_known = false;
    }
    return result;
}
void desktop_fixture_intent(CompensationFixture& f, bool layout) {
    f.observed.runtime = f.baseline.adapters; f.observed.inventory = f.inventory;
    require(f.authorize(f.operation) && f.step(DesktopPhase::OutputsIntent), "authorize original devices and output intent");
    if (layout) require(f.step(DesktopPhase::OutputsDrained) && f.step(DesktopPhase::OutputsConfirmed) &&
        f.step(DesktopPhase::LayoutIntent), "layout intent follows independently confirmed original outputs");
}
void convert_fixture_to_cdc2(CompensationFixture& f) {
    using Frame = chast::compensation_detail::CompensationFrame;
    using Old = chast::compensation_detail::CompensationFrameV2;
    const auto bytes = journal_bytes(f.compensation.value);
    require(bytes.size() % sizeof(Frame) == 0, "convert only complete generated CDC3 fixture frames");
    std::vector<Old> old;
    for (size_t offset = 0; offset < bytes.size(); offset += sizeof(Frame)) {
        Frame frame{}; std::memcpy(&frame, bytes.data() + offset, sizeof(frame));
        Old item{}; std::memcpy(&item, &frame, offsetof(Old, checksum));
        item.magic = chast::compensation_detail::kCompensationMagicV2; item.bytes = sizeof(item);
        item.previous_checksum = old.empty() ? 0 : old.back().checksum; item.checksum = chast::checksum(item); old.push_back(item);
    }
    LARGE_INTEGER start{}; DWORD written = 0;
    require(SetFilePointerEx(f.compensation.value, start, nullptr, FILE_BEGIN), "rewind only the generated compatibility fixture");
    for (const auto& item : old) require(WriteFile(f.compensation.value, &item, sizeof(item), &written, nullptr) && written == sizeof(item),
        "write exact historical CDC2 byte layout");
    require(SetEndOfFile(f.compensation.value) && FlushFileBuffers(f.compensation.value), "finish only the isolated compatibility file");
}
void desktop_result_tests() {
    using Frame = chast::compensation_detail::CompensationFrame;
    unsigned count = 0;
    for (bool layout : {false, true}) for (const std::string kind : {"already", "submitted", "failed", "refused", "untrusted", "crashed",
        "unknown-exit", "absent", "enum", "success-error", "failed-zero", "exit-receipt", "untrusted-data", "unknown-code"}) {
        std::printf("\ndesktop durable result %d %s\n", layout, kind.c_str());
        CompensationPreparationFixture f(2100 + ++count, "layout");
        desktop_fixture_intent(f.source, layout);
        auto result = desktop_evidence(kind);
        if (kind == "absent") result = {};
        if (kind == "enum") result.request.submission = static_cast<DesktopSubmission>(999);
        if (kind == "success-error") result.request.system_error = ERROR_GEN_FAILURE;
        if (kind == "failed-zero") result.request.submission = DesktopSubmission::SubmissionFailed;
        if (kind == "exit-receipt") result.worker_exit_code = 3;
        if (kind == "untrusted-data") result.receipt_valid = false;
        if (kind == "unknown-code") { result.worker_exit_known = false; result.worker_exit_code = 8; }
        const bool valid = (kind == "already" || kind == "refused" || kind == "untrusted" || kind == "crashed" || kind == "unknown-exit" ||
            (layout && (kind == "submitted" || kind == "failed")));
        const auto drain = layout ? DesktopPhase::LayoutDrained : DesktopPhase::OutputsDrained;
        const auto bytes = journal_bytes(f.source.compensation.value);
        require(chast::append_display_driver_compensation_store(f.source.compensation.value, f.source.lifecycle.value, drain,
            UINT32_MAX, f.source.observed, &f.source.error, nullptr, &result) == valid,
            "only canonical desktop results belong to their exact drain phase");
        if (!valid) { require(journal_bytes(f.source.compensation.value) == bytes, "invalid desktop evidence leaves the original log unchanged"); continue; }
        CloseHandle(f.source.compensation.value);
        f.source.compensation.value = chast::open_display_driver_compensation_store(f.source.lifecycle.value, f.source.operation, &f.source.error);
        chast::DisplayDriverCompensationState saved;
        require(chast::load_display_driver_compensation_store(f.source.compensation.value, f.source.lifecycle.value, saved, &f.source.error) && saved.journal_version == 3,
            "desktop result survives a fresh disk reader");
        chast::compensation_detail::DesktopExecutionFields actual{}, expected{};
        require(chast::compensation_detail::pack_desktop_execution(result, expected) &&
            chast::compensation_detail::pack_desktop_execution(saved.desktop_execution, actual) && !std::memcmp(&actual, &expected, sizeof(actual)),
            "no-write, attempted write, OS error and worker trust persist without adapter restart fields");
        f.release_source(); session_readers = {}; session_readers.observed = f.source.observed;
        session_readers.observed.topology = f.source.baseline.topology;
        auto session = chast::DisplayDriverCompensationSession::prepare(f.source.operation, &f.source.error);
        const auto launches = custody_launch_attempts;
        const bool confirmable = kind == "already" || (layout && (kind == "submitted" || kind == "failed"));
        require(session && !session->restore_next_desktop(&f.source.error) && session->confirm_drained_desktop(&f.source.error) == confirmable &&
            custody_launch_attempts == launches, "reopened desktop confirmation only observes trustworthy results and never resubmits");
        require(session->load_record(saved, &f.source.error) &&
            chast::compensation_detail::pack_desktop_execution(saved.desktop_execution, actual) && !std::memcmp(&actual, &expected, sizeof(actual)),
            "independent confirmation never rewrites the stored request outcome");
        require(!session->confirm_drained_desktop(&f.source.error), "duplicate confirmation or untrusted results remain rejected");
    }
    {
        CompensationPreparationFixture f(2199, "layout");
        auto& source = f.source;
        source.observed.runtime = source.baseline.adapters;
        source.observed.inventory = source.inventory;
        require(source.authorize(source.operation) && source.step(DesktopPhase::OutputsIntent),
            "start a read-only output-presence probe");
        const chast::DisplayDesktopExecutionResult not_ready{true, true, 0, true,
            {DesktopSubmission::NotSubmitted, ERROR_SUCCESS}};
        require(chast::append_display_driver_compensation_store(source.compensation.value, source.lifecycle.value,
            DesktopPhase::OutputsDrained, UINT32_MAX, source.observed, &source.error, nullptr, &not_ready),
            "persist a clean no-write receipt when outputs have not arrived yet");
        chast::DisplayDriverCompensationState saved;
        auto next = DesktopPhase::Authorized;
        require(chast::load_display_driver_compensation_store(source.compensation.value, source.lifecycle.value, saved, &source.error) &&
            chast::next_display_driver_compensation_desktop(saved, next, &source.error) && next == DesktopPhase::OutputsIntent &&
            source.step(DesktopPhase::OutputsIntent) &&
            chast::load_display_driver_compensation_store(source.compensation.value, source.lifecycle.value, saved, &source.error) &&
            saved.phase == DesktopPhase::OutputsIntent,
            "a proven read-only NotSubmitted result allows a fresh output probe without confirming or replaying a write");
    }
    for (const std::string kind : {"missing", "early", "changed", "bool", "reserved", "phase", "unknown-enum", "changed-confirm", "mixed-version", "short", "flush"}) {
        std::printf("\ndesktop journal integrity %s\n", kind.c_str());
        CompensationFixture f(2100 + ++count, "layout"); desktop_fixture_intent(f, true);
        auto result = desktop_evidence("submitted");
        if (kind == "missing" || kind == "early") {
            require(!chast::append_display_driver_compensation_store(f.compensation.value, f.lifecycle.value,
                kind == "missing" ? DesktopPhase::LayoutDrained : DesktopPhase::LayoutConfirmed, UINT32_MAX, f.observed, &f.error,
                nullptr, kind == "missing" ? nullptr : &result), "missing or premature desktop results cannot advance the journal"); continue;
        }
        short_store_write = kind == "short"; fail_store_flush = kind == "flush";
        const bool written = chast::append_display_driver_compensation_store(f.compensation.value, f.lifecycle.value,
            DesktopPhase::LayoutDrained, UINT32_MAX, f.observed, &f.error, nullptr, &result);
        short_store_write = fail_store_flush = false;
        require(written == (kind != "short" && kind != "flush"), "desktop drain preserves short-write and flush failures");
        if (kind == "changed") {
            require(!chast::append_display_driver_compensation_store(f.compensation.value, f.lifecycle.value, DesktopPhase::LayoutConfirmed,
                UINT32_MAX, f.observed, &f.error, nullptr, &result), "confirmation cannot supply a replacement desktop receipt"); continue;
        }
        if (kind != "short" && kind != "flush") {
            if (kind == "changed-confirm") { f.observed.topology = f.baseline.topology; require(f.step(DesktopPhase::LayoutConfirmed), "prepare confirmed desktop receipt"); }
            const auto bytes = journal_bytes(f.compensation.value); Frame last{};
            std::memcpy(&last, bytes.data() + bytes.size() - sizeof(last), sizeof(last));
            if (kind == "bool") last.desktop_execution.receipt_valid = 2;
            if (kind == "reserved") last.reserved = 1;
            if (kind == "phase") last.phase = DesktopPhase::OutputsDrained;
            if (kind == "unknown-enum") last.desktop_execution.submission = 999;
            if (kind == "changed-confirm") last.desktop_execution.submission = UINT(DesktopSubmission::AlreadyRestored);
            if (kind == "mixed-version") { last.magic = chast::compensation_detail::kCompensationMagicV2; last.bytes = sizeof(chast::compensation_detail::CompensationFrameV2); }
            last.checksum = chast::compensation_detail::frame_checksum(last);
            LARGE_INTEGER offset{}; offset.QuadPart = static_cast<LONGLONG>(bytes.size() - sizeof(last)); DWORD written_bytes = 0;
            require(SetFilePointerEx(f.compensation.value, offset, nullptr, FILE_BEGIN) &&
                WriteFile(f.compensation.value, &last, sizeof(last), &written_bytes, nullptr) && written_bytes == sizeof(last) && FlushFileBuffers(f.compensation.value),
                "persist corruption only in a fixture with a recalculated checksum");
        }
        CloseHandle(f.compensation.value); f.compensation.value = chast::open_display_driver_compensation_store(f.lifecycle.value, f.operation, &f.error);
        require((f.compensation.value != INVALID_HANDLE_VALUE) == (kind == "flush") && !chast::display_driver_compensation_disk_idle(),
            "malformed results remain blocking; an intact flush-failure candidate cannot be replayed");
    }
    for (const std::string kind : {"authorized", "intent", "drained", "confirmed", "outputs", "layout"}) {
        ++count; CompensationFixture f(2100 + count);
        require(f.authorize(f.operation), "authorize historical CDC2 compatibility fixture");
        if (kind != "authorized") require(f.step(DesktopPhase::AdapterIntent, 0), "create legacy adapter intent");
        if (kind != "authorized" && kind != "intent") { f.observed.runtime[0].status = DN_STARTED; require(f.step(DesktopPhase::AdapterDrained, 0), "create legacy adapter result"); }
        if (kind == "confirmed" || kind == "outputs" || kind == "layout") require(f.step(DesktopPhase::AdapterConfirmed, 0), "create legacy adapter confirmation");
        if (kind == "outputs" || kind == "layout") {
            require(f.step(DesktopPhase::AdapterIntent, 2), "begin final legacy adapter"); f.observed.runtime[2].status = DN_STARTED;
            require(f.step(DesktopPhase::AdapterDrained, 2) && f.step(DesktopPhase::AdapterConfirmed, 2) && f.step(DesktopPhase::OutputsIntent) &&
                f.step(DesktopPhase::OutputsDrained), "create legacy output boundary without durable desktop results");
            if (kind == "layout") { f.observed.inventory = f.inventory; require(f.step(DesktopPhase::OutputsConfirmed) &&
                f.step(DesktopPhase::LayoutIntent) && f.step(DesktopPhase::LayoutDrained), "create historical layout boundary"); }
        }
        convert_fixture_to_cdc2(f);
        chast::DisplayDriverCompensationState saved;
        require(chast::load_display_driver_compensation_store(f.compensation.value, f.lifecycle.value, saved, &f.error) &&
            saved.journal_version == 2 && !saved.desktop_execution.recorded, "CDC2 retains historical bytes without inventing desktop results");
        auto next = DesktopPhase::Authorized;
        require(!chast::next_display_driver_compensation_desktop(saved, next, &f.error), "CDC2 never authorizes a new desktop action");
        if (kind == "authorized") require(f.step(DesktopPhase::AdapterIntent, 0), "CDC2 may continue existing adapter-only guarantees");
        if (kind == "intent") { f.observed.runtime[0].status = DN_STARTED; require(f.step(DesktopPhase::AdapterDrained, 0), "CDC2 persists adapter evidence in its original frame format"); }
        if (kind == "drained") require(f.step(DesktopPhase::AdapterConfirmed, 0), "CDC2 can confirm its trustworthy prior adapter");
        if (kind == "confirmed") require(f.step(DesktopPhase::AdapterIntent, 2), "CDC2 can start the next original adapter");
        require(chast::load_display_driver_compensation_store(f.compensation.value, f.lifecycle.value, saved, &f.error) && saved.journal_version == 2,
            "continuation never rewrites CDC2 as CDC3");
    }
    for (const std::string kind : {"no-effect", "physical-change", "owner-change", "runtime-change", "boot-change", "locked",
        "pending", "read-failed", "short-confirm", "flush-confirm", "unknown-intent", "old-desktop"}) {
        ++count; CompensationPreparationFixture f(2100 + count, "layout"); desktop_fixture_intent(f.source, true);
        auto result = desktop_evidence("submitted");
        if (kind != "unknown-intent") require(chast::append_display_driver_compensation_store(f.source.compensation.value, f.source.lifecycle.value,
            DesktopPhase::LayoutDrained, UINT32_MAX, f.source.observed, &f.source.error, nullptr, &result), "persist trusted desktop result for boundary recovery");
        if (kind == "old-desktop") convert_fixture_to_cdc2(f.source);
        f.release_source(); session_readers = {}; session_readers.observed = f.source.observed;
        auto session = chast::DisplayDriverCompensationSession::prepare(f.source.operation, &f.source.error);
        require(session != nullptr, "prepare exact recovery before the independent effect changes");
        if (kind != "no-effect") session_readers.observed.topology = f.source.baseline.topology;
        if (kind == "physical-change") session_readers.failure = "topology-change";
        if (kind == "owner-change") session_readers.failure = "owner-replaced";
        if (kind == "runtime-change") session_readers.observed.runtime[1].status = DN_STARTED;
        if (kind == "boot-change") ++compensation_live_context.boot_id;
        if (kind == "locked") session_readers.failure = "desktop-locked";
        if (kind == "pending") session_readers.failure = "pending-desktop";
        if (kind == "read-failed") session_readers.failure = "topology-failure";
        short_store_write = kind == "short-confirm"; fail_store_flush = kind == "flush-confirm";
        const auto launches = custody_launch_attempts;
        require(!session->confirm_drained_desktop(&f.source.error) && launches == custody_launch_attempts,
            "missing effects, changed contexts, legacy/unknown actions and persistence failures never report completed recovery");
        short_store_write = fail_store_flush = false;
        if (kind == "boot-change") --compensation_live_context.boot_id;
        session.reset(); session_readers = {}; session_readers.observed = f.source.observed;
        session_readers.observed.topology = f.source.baseline.topology;
        auto reopened = chast::DisplayDriverCompensationSession::prepare(f.source.operation, &f.source.error);
        if (kind == "short-confirm") require(!reopened, "torn confirmation remains unreadable and cannot replay");
        else {
            chast::DisplayDriverCompensationState saved;
            require(reopened && reopened->load_record(saved, &f.source.error) &&
                saved.phase == (kind == "flush-confirm" ? DesktopPhase::LayoutConfirmed : kind == "unknown-intent" ?
                    DesktopPhase::LayoutIntent : DesktopPhase::LayoutDrained), "failed recovery retains only the actual persisted stage");
            if (kind == "flush-confirm") require(!reopened->restore_next_desktop(&f.source.error) && !reopened->confirm_drained_desktop(&f.source.error),
                "a complete confirmation after flush failure cannot trigger another request");
        }
    }
    std::printf("desktop result persistence/reopen scenarios: %u/%u PASS\n", count, count);
}
bool desktop_success(LONG scenario) {
    return scenario == 101 || scenario == 102 || scenario == 103 || scenario == 104 || scenario == 105 || scenario == 113 ||
        scenario == 114 || scenario == 115 || scenario == 130 || scenario == 131 || scenario == 132;
}
int desktop_execution_owner() {
    Mapping map(map_name(), false); execution_test_mode = true; custody_load_context();
    Handle source; source.value = CreateFileW(chast::display_driver_lifecycle_pending_path().c_str(), GENERIC_READ | READ_CONTROL,
        FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    chast::DisplayDriverLifecycleState original; std::string error;
    require(chast::load_display_driver_lifecycle_store(source.value, original, &error), "load isolated desktop operation");
    CloseHandle(source.value); source.value = nullptr;
    auto session = chast::DisplayDriverCompensationSession::prepare(original.operation_id, &error);
    require(session != nullptr, "prepare desktop action under package, display and journal locks");
    auto guard = session->restore_next_desktop(&error);
    require(guard && !guard->job(), "desktop action job remains private to its independent coordinator");
    chast::DisplayDriverCompensationState record;
    require(!session->load_record(record, &error) && !session->restore_next_desktop(&error), "desktop handoff freezes parent journal and execution access");
    session.reset(); InterlockedExchange(&state->ready, 1);
    if (state->desktop_case == 102 || state->desktop_case == 107) { require(until([] { return state->ownership_commits != 0; }), "runner controls isolated owner death"); return 0; }
    if (state->desktop_case == 103) {
        require(until([] { return state->effect_observed == LONG(chast::DisplayDriverCompensationPhase::LayoutIntent); }),
            "the original desktop owner exits only after the layout intent is durable");
        guard.reset(); InterlockedExchange(&state->result, 1); return 0;
    }
    if (state->desktop_case == 104) {
        require(guard->release_and_wait(10, &error) == chast::DisplayCompensationGuardWait::Pending, "desktop caller timeout never cancels supervised work");
        InterlockedExchange(&state->result, 2);
    }
    require(guard->release_and_wait(14000, &error) == (desktop_success(state->desktop_case) ?
        chast::DisplayCompensationGuardWait::Released : chast::DisplayCompensationGuardWait::Failed),
        "desktop helper exit is clean only when its exact result and drain evidence are durable");
    InterlockedExchange(&state->result, 1); return 0;
}
void desktop_execution_tests() {
    unsigned count = 0;
    for (const auto& [scenario, name] : std::vector<std::pair<LONG, const char*>>{{101,"success"},{102,"orphan"},{103,"drop-owner"},{104,"timeout"},
        {105,"descendant"},{106,"helper-death"},{107,"both-death"},{108,"worker-create"},{109,"intent-flush"},{110,"drain-flush"},
        {111,"confirm-flush"},{112,"no-effect"},{113,"late-effect"},{114,"failed-with-effect"},{115,"already"},{116,"validate-failed"},
        {117,"worker-crash"},{118,"forged-result"},{119,"wrong-phase"},{120,"bad-enum"},{121,"nonzero-with-receipt"},{122,"external-layout"},
        {126,"intent-short"},{127,"drain-short"},{128,"confirm-short"},{130,"outputs"},{131,"headless"},{132,"missing-output"},
        {133,"adapter-flags-in-desktop-result"},{134,"false-output-write"},{135,"boot-before-apply"},{136,"missing-route"}}) {
        std::printf("\ndesktop execution %s\n", name);
        CompensationPreparationFixture f(2300 + ++count, scenario == 131 ? "layout-headless" : "layout");
        f.source.observed.runtime = f.source.baseline.adapters;
        if (scenario != 132) f.source.observed.inventory = f.source.inventory;
        if (scenario == 115) f.source.observed.topology = f.source.baseline.topology;
        require(f.source.authorize(f.source.operation), "persist desktop administrator decision");
        const bool outputs = scenario == 130 || scenario == 132 || scenario == 134;
        if (!outputs) require(f.source.step(DesktopPhase::OutputsIntent) && f.source.step(DesktopPhase::OutputsDrained) &&
            f.source.step(DesktopPhase::OutputsConfirmed), "confirm exact outputs before a supervised layout request");
        f.release_source();
        const auto mapping_name = L"chast-desktop-execution-" + std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(count);
        SetEnvironmentVariableW(L"CHAST_INSTALLER_TEST_MAP", mapping_name.c_str()); Mapping map(mapping_name, true);
        state->desktop_case = scenario; state->runtime_mask = 5;
        Handle parent, helper;
        struct Cleanup {
            Handle& parent;
            ~Cleanup() {
                InterlockedExchange(&state->release, 1); InterlockedExchange(&state->ownership_commits, 1);
                if (parent.value) stop(GetProcessId(parent.value)); stop(state->installer); stop(state->descendant); stop(state->guardian);
                SetEnvironmentVariableW(L"CHAST_INSTALLER_TEST_MAP", nullptr);
            }
        } cleanup{parent};
        std::wstring command = L"\"" + executable() + L"\" --desktop-execution-owner";
        STARTUPINFOW startup{}; startup.cb = sizeof(startup); PROCESS_INFORMATION child{};
        require(CreateProcessW(executable().c_str(), command.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &startup, &child),
            "launch only the isolated desktop parent"); parent.value = child.hProcess; CloseHandle(child.hThread);
        require(until([&] { return state->ready || WaitForSingleObject(parent.value, 0) == WAIT_OBJECT_0; }, 20000) && state->ready,
            "desktop parent acknowledges handoff within the bounded helper-start interval");
        helper.value = OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, state->guardian);
        const bool apply = scenario != 108 && scenario != 109 && scenario != 115 && scenario != 116 && scenario != 126 && !outputs &&
            scenario != 131 && scenario != 135 && scenario != 136;
        if (apply) {
            require(until([] { return state->checkpoint == 2; }) && state->commands == 1 && !state->writes && session_package_locked() &&
                state->effect_observed == LONG(DesktopPhase::LayoutIntent), "layout intent and retained package precede a single simulated apply");
            if (scenario == 104) require(until([] { return state->result == 2; }), "observe live supervised work after caller timeout");
            if (scenario == 102 || scenario == 107) stop(GetProcessId(parent.value));
            if (scenario == 106 || scenario == 107) stop(state->guardian);
            if (scenario != 106 && scenario != 107) InterlockedExchange(&state->release, 1);
            if (scenario == 113) {
                require(until([] { return state->effect_observed == LONG(DesktopPhase::LayoutDrained); }) && session_package_locked(), "layout effect remains independently pending after drain");
                InterlockedExchange(&state->desktop_effect, 1);
            }
        }
        require(WaitForSingleObject(parent.value, 16000) == WAIT_OBJECT_0, "desktop fixture parent terminates");
        if (scenario != 102 && scenario != 107) {
            DWORD code = 99, helper_code = 99;
            GetExitCodeProcess(parent.value, &code);
            if (helper.value) GetExitCodeProcess(helper.value, &helper_code);
            if (code || state->result != 1) std::printf("desktop case=%ld owner=%lu helper=%lu result=%ld phase=%ld commands=%ld writes=%ld effect=%ld\n",
                scenario, code, helper_code, state->result, state->effect_observed, state->commands, state->writes, state->desktop_effect);
            require(!code && state->result == 1, "desktop owner verifies expected result");
        }
        if (helper.value) require(WaitForSingleObject(helper.value, 14000) == WAIT_OBJECT_0, "desktop helper terminates");
        require(until([] { return !session_package_locked() && installer_tree_drained(); }) && state->commands == (apply ? 1 : 0),
            "all descendants drain before locks release; outputs, already restored and headless cases write nothing");
        f.source.lifecycle.value = chast::open_display_driver_lifecycle_store(chast::display_driver_lifecycle_pending_path(), f.source.operation, &f.source.error);
        f.source.compensation.value = chast::open_display_driver_compensation_store(f.source.lifecycle.value, f.source.operation, &f.source.error);
        if (scenario == 126 || scenario == 127 || scenario == 128) {
            require(f.source.compensation.value == INVALID_HANDLE_VALUE && !chast::display_driver_compensation_disk_idle(), "torn desktop journal blocks continuation"); continue;
        }
        chast::DisplayDriverCompensationState saved;
        require(chast::load_display_driver_compensation_store(f.source.compensation.value, f.source.lifecycle.value, saved, &f.source.error), "fresh reader loads supervised desktop evidence");
        const auto expected = outputs ? (scenario == 130 ? DesktopPhase::OutputsConfirmed : DesktopPhase::OutputsDrained) :
            scenario == 108 ? DesktopPhase::OutputsConfirmed :
            desktop_success(scenario) || scenario == 111 ? DesktopPhase::LayoutConfirmed :
            scenario == 106 || scenario == 107 || scenario == 109 || scenario == 122 ? DesktopPhase::LayoutIntent : DesktopPhase::LayoutDrained;
        require(saved.phase == expected && saved.journal_version == 3 && !chast::display_driver_compensation_disk_idle(), "single desktop action never retires the whole rollback");
        const bool trustworthy = scenario != 117 && scenario != 118 && scenario != 119 && scenario != 120 && scenario != 121 && scenario != 133 && scenario != 134;
        if (saved.desktop_execution.recorded) require(saved.desktop_execution.worker_exit_known && saved.desktop_execution.receipt_valid == trustworthy,
            "desktop receipt trust follows actual exit and full action binding");
        if (scenario == 114) require(saved.desktop_execution.request.submission == DesktopSubmission::SubmissionFailed &&
            saved.desktop_execution.request.system_error == ERROR_GEN_FAILURE, "observed effect does not erase the failed request's error");
        if (scenario == 115 || scenario == 130 || scenario == 131) require(saved.desktop_execution.request.submission == DesktopSubmission::AlreadyRestored,
            "no-op desktop completion remains distinct from a submitted write");
        if (saved.phase == DesktopPhase::LayoutIntent || saved.phase == DesktopPhase::LayoutDrained || saved.phase == DesktopPhase::OutputsDrained) {
            f.release_source(); session_readers = {}; session_readers.observed = saved.observation;
            if (scenario == 112) session_readers.observed.topology = f.source.baseline.topology;
            const auto launches = custody_launch_attempts; const auto commands = state->commands;
            auto retry = chast::DisplayDriverCompensationSession::prepare(f.source.operation, &f.source.error);
            if (scenario == 132 && retry) {
                auto guard = retry->restore_next_desktop(&f.source.error);
                retry.reset();
                const auto waited = guard ? guard->release_and_wait(12000, &f.source.error) : chast::DisplayCompensationGuardWait::Failed;
                require(guard && waited == chast::DisplayCompensationGuardWait::Released &&
                    custody_launch_attempts == launches + 1 && state->commands == commands && !state->writes,
                    "an unavailable output permits one supervised read-only presence probe with no display write");
                guard.reset();
                retry = chast::DisplayDriverCompensationSession::prepare(f.source.operation, &f.source.error);
                chast::DisplayDriverCompensationState pending;
                auto next = DesktopPhase::Authorized;
                require(retry && retry->load_record(pending, &f.source.error) &&
                    chast::next_display_driver_compensation_desktop(pending, next, &f.source.error) &&
                    next == DesktopPhase::OutputsIntent && custody_launch_attempts == launches + 1 &&
                    state->commands == commands && !state->writes,
                    "a fresh session may schedule another bounded read-only probe without replaying a display write");
                continue;
            }
            const bool restored = retry && !retry->restore_next_desktop(&f.source.error);
            const bool confirmed = restored && retry->confirm_drained_desktop(&f.source.error);
            const bool expected_confirmation = scenario == 110 || scenario == 112;
            const auto expected_launches = launches + (scenario == 132 ? 1 : 0);
            if (!retry || !restored || confirmed != expected_confirmation || custody_launch_attempts != expected_launches || state->commands != commands)
                std::printf("desktop resume scenario=%ld retry=%d restore=%d confirm=%d expected=%d launches=%lu/%lu commands=%ld/%ld error=%s\n",
                    scenario, bool(retry), restored, confirmed, expected_confirmation, custody_launch_attempts, launches,
                    state->commands, commands, f.source.error.c_str());
            require(retry && restored && confirmed == expected_confirmation &&
                custody_launch_attempts == expected_launches && state->commands == commands,
                "reopen confirms trusted effects; an absent output can only trigger a read-only retry");
        }
    }
    std::printf("desktop execution process scenarios: %u/%u PASS\n", count, count);
}
void desktop_execution_chain_test() {
    CompensationPreparationFixture f(2400, "layout");
    f.source.observed.runtime = f.source.baseline.adapters; f.source.observed.inventory = f.source.inventory;
    require(f.source.authorize(f.source.operation), "authorize one decision for the complete output/layout chain");
    chast::DisplayDriverCompensationState prior;
    require(chast::load_display_driver_compensation_store(f.source.compensation.value, f.source.lifecycle.value, prior, &f.source.error), "read initial chain decision");
    const auto source_before = journal_bytes(f.source.lifecycle.value);
    f.release_source();
    const auto mapping_name = L"chast-desktop-chain-" + std::to_wstring(GetCurrentProcessId());
    SetEnvironmentVariableW(L"CHAST_INSTALLER_TEST_MAP", mapping_name.c_str()); Mapping map(mapping_name, true);
    state->desktop_case = 101; state->runtime_mask = 5;
    struct Cleanup {
        std::wstring archive_suffix;
        ~Cleanup() {
            InterlockedExchange(&state->release, 1); stop(state->installer); stop(state->descendant); stop(state->guardian);
            execution_test_mode = false; SetEnvironmentVariableW(L"CHAST_INSTALLER_TEST_MAP", nullptr);
            // Only the three exact archives produced inside this unique fixture.
            for (const auto& path : {chast::display_driver_lifecycle_pending_path(), chast::display_driver_compensation_pending_path(),
                chast::display_driver_finalization_pending_path()}) DeleteFileW((path + archive_suffix).c_str());
        }
    } cleanup{L".rollback-" + std::wstring(f.source.operation.begin(), f.source.operation.end())};
    execution_test_mode = true;
    session_readers = {}; session_readers.observed = f.source.observed;
    for (bool layout : {false, true}) {
        auto session = chast::DisplayDriverCompensationSession::prepare(f.source.operation, &f.source.error);
        require(session != nullptr, "prepare the next actual output/layout stage under renewed resources");
        auto guard = session->restore_next_desktop(&f.source.error);
        require(guard != nullptr, "hand off one actual chain stage to its independent coordinator"); session.reset();
        if (layout) {
            require(until([] { return state->checkpoint == 2; }) && state->commands == 1, "only the second stage submits the exact layout");
            InterlockedExchange(&state->release, 1);
        }
        require(guard->release_and_wait(10000, &f.source.error) == chast::DisplayCompensationGuardWait::Released, "chain stage independently drains and confirms");
        guard.reset();
        require(until([] { Handle job; job.value = OpenJobObjectW(JOB_OBJECT_QUERY, FALSE, chast::display_installer_job_name); return !job.value; }),
            "previous action fully releases its named job before the next action");
        auto reader = chast::DisplayDriverCompensationSession::prepare(f.source.operation, &f.source.error);
        chast::DisplayDriverCompensationState saved;
        require(reader && reader->load_record(saved, &f.source.error) && saved.operation_id == prior.operation_id &&
            saved.authorization.decision_id == prior.authorization.decision_id && saved.sequence == (layout ? 7u : 4u) &&
            saved.phase == (layout ? DesktopPhase::LayoutConfirmed : DesktopPhase::OutputsConfirmed),
            "real sequential workers share the original decision and each contribute intent, drain and confirmation");
        if (!layout) require(saved.desktop_execution.request.submission == DesktopSubmission::AlreadyRestored && state->commands == 0,
            "output verification never performs a hidden creation or layout request");
        else require(saved.desktop_execution.request.submission == DesktopSubmission::Submitted && state->commands == 1 &&
            !reader->restore_next_desktop(&f.source.error) && !reader->confirm_drained_desktop(&f.source.error) && !chast::display_driver_compensation_disk_idle(),
            "completed layout is not replayed or mistaken for jointly finalized rollback");
    }
    auto finalizer = chast::DisplayDriverCompensationSession::prepare(f.source.operation, &f.source.error);
    chast::DisplayDriverCompensationFinalization result;
    const auto launches = custody_launch_attempts;
    const auto commands = state->commands, writes = state->writes;
    require(finalizer && finalizer->finalize_rollback(result, &f.source.error) && result.retired &&
        result.operation_id == prior.operation_id && result.authorization.decision_id == prior.authorization.decision_id,
        "the actual supervised output/layout chain can jointly finalize its original decision");
    finalizer.reset();
    require(chast::resume_display_driver_compensation_finalization(f.source.operation, result, &f.source.error) && result.retired &&
        chast::display_driver_disk_idle() && custody_launch_attempts == launches && state->commands == commands && state->writes == writes,
        "repeated historical completion performs no additional device or display request");
    Handle archived;
    archived.value = CreateFileW((chast::display_driver_lifecycle_pending_path() + cleanup.archive_suffix).c_str(), GENERIC_READ,
        FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    require(archived.value != INVALID_HANDLE_VALUE && journal_bytes(archived.value) == source_before,
        "full supervised recovery retains the original lifecycle history byte for byte");
    std::printf("desktop sequential output/layout/finalization chain: 1/1 PASS\n");
}
} // namespace
