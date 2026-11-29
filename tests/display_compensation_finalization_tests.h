// Uses only the isolated directory, OS boundaries and journal fixtures above.
namespace {
namespace Finalization = chast::compensation_finalization_detail;
std::vector<BYTE> finalization_file_bytes(const std::wstring& path) {
    Handle file;
    file.value = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    require(file.value != INVALID_HANDLE_VALUE, "open only a fixture evidence file for exact comparison");
    return journal_bytes(file.value);
}
void finalization_write_bytes(const std::wstring& path, const std::vector<BYTE>& bytes) {
    Handle file;
    file.value = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    DWORD written = 0;
    require(file.value != INVALID_HANDLE_VALUE && WriteFile(file.value, bytes.data(), static_cast<DWORD>(bytes.size()), &written, nullptr) &&
        written == bytes.size() && SetEndOfFile(file.value) && FlushFileBuffers(file.value), "modify only an existing corruption fixture");
}
struct FinalizationFixture {
    CompensationPreparationFixture prepared;
    std::wstring lifecycle, compensation, marker, source_archive, comp_archive, receipt_archive;
    std::vector<BYTE> source_before;
    std::string decision;
    explicit FinalizationFixture(unsigned index) : prepared(index, "layout") {
        auto& f = prepared.source;
        desktop_fixture_intent(f, true);
        f.observed.topology = f.baseline.topology;
        require(f.step(DesktopPhase::LayoutDrained) && f.step(DesktopPhase::LayoutConfirmed), "prepare complete original layout before final verification");
        chast::DisplayDriverCompensationState record;
        require(chast::load_display_driver_compensation_store(f.compensation.value, f.lifecycle.value, record, &f.error), "read original decision before finalization");
        decision = record.authorization.decision_id;
        lifecycle = chast::display_driver_lifecycle_pending_path(); compensation = chast::display_driver_compensation_pending_path();
        marker = chast::display_driver_finalization_pending_path();
        source_archive = Finalization::archive_path(lifecycle, f.operation);
        comp_archive = Finalization::archive_path(compensation, f.operation);
        receipt_archive = Finalization::archive_path(marker, f.operation);
        source_before = journal_bytes(f.lifecycle.value);
        prepared.release_source(); session_readers = {}; session_readers.observed = f.observed; finalization_fault = {};
    }
    ~FinalizationFixture() {
        finalization_fault = {}; deny_store_hardening = deny_store_file = deny_store_directory = deny_compensation_administrator = false;
        fail_store_flush = short_store_write = false; compensation_context_reader = {};
        // Exact fixture-owned paths only; no recursive deletion or path discovery.
        for (const auto& path : {marker, source_archive, comp_archive, receipt_archive, marker + L".alias", compensation + L".saved", lifecycle + L".saved"})
            DeleteFileW(path.c_str());
    }
    std::unique_ptr<chast::DisplayDriverCompensationSession> prepare() {
        return chast::DisplayDriverCompensationSession::prepare(prepared.source.operation, &prepared.source.error);
    }
    bool resume(chast::DisplayDriverCompensationFinalization& result) {
        return chast::resume_display_driver_compensation_finalization(prepared.source.operation, result, &prepared.source.error);
    }
};
void finalization_tests() {
    unsigned count = 0;
    for (const std::string kind : {"success", "receipt-short", "receipt-flush", "receipt-hardening", "before-source", "before-compensation",
        "before-receipt", "after-source", "after-compensation", "after-receipt", "rollback-short", "rollback-flush"}) {
        std::printf("\njoint finalization boundary %s\n", kind.c_str());
        FinalizationFixture f(2500 + ++count); auto session = f.prepare();
        require(session != nullptr, "finalization prepares all original capabilities");
        if (kind.starts_with("receipt-")) finalization_fault.kind = kind;
        if (kind == "before-source") finalization_fault.fail_rename = 1;
        if (kind == "before-compensation") finalization_fault.fail_rename = 2;
        if (kind == "before-receipt") finalization_fault.fail_rename = 3;
        if (kind == "after-source") finalization_fault.after_rename = 1;
        if (kind == "after-compensation") finalization_fault.after_rename = 2;
        if (kind == "after-receipt") finalization_fault.after_rename = 3;
        deny_store_hardening = kind == "receipt-hardening";
        short_store_write = kind == "rollback-short"; fail_store_flush = kind == "rollback-flush";
        const auto launches = custody_launch_attempts;
        chast::DisplayDriverCompensationFinalization result;
        require(session->finalize_rollback(result, &f.prepared.source.error) == (kind == "success") && launches == custody_launch_attempts,
            "joint close succeeds only after verified state and all three durable archives; it launches no device work");
        finalization_fault = {}; deny_store_hardening = false; short_store_write = fail_store_flush = false;
        if (kind != "rollback-short" && kind != "rollback-flush") {
            chast::DisplayDriverCompensationState saved;
            require(!session->load_record(saved, &f.prepared.source.error), "a finalization attempt freezes the old session before handles can change names");
        }
        session.reset();
        const bool malformed = kind == "receipt-short" || kind == "receipt-hardening" || kind == "rollback-short";
        if (kind == "rollback-flush") {
            auto retry = f.prepare();
            chast::DisplayDriverCompensationState saved;
            require(retry && retry->load_record(saved, &f.prepared.source.error) && saved.phase == DesktopPhase::RollbackVerified &&
                retry->finalize_rollback(result, &f.prepared.source.error), "full verified frame after a reported flush failure rechecks effects without appending or replaying actions");
            retry.reset();
        }
        if (kind != "success" && kind != "after-receipt" && kind != "rollback-flush")
            require(!chast::display_driver_disk_idle() && !chast::display_driver_compensation_disk_idle(), "partial metadata keeps every ordinary driver operation blocked");
        unsigned context_reads = 0;
        compensation_context_reader = [&](auto&, std::string*) { ++context_reads; return false; };
        if (!malformed && !Finalization::absent(f.marker)) {
            require(!f.prepare() && !chast::DisplayChangeLease::topology(&f.prepared.source.error) &&
                !chast::recover_display_driver_lifecycle_store(f.lifecycle, &f.prepared.source.error, true),
                "a finalization marker blocks new compensation custody and ordinary lifecycle abandonment");
        }
        const bool resumed = f.resume(result);
        compensation_context_reader = {};
        require(resumed == !malformed && !context_reads && launches == custody_launch_attempts,
            "metadata recovery requires an existing complete decision and never reads current boot/desktop or launches work");
        if (malformed) { require(!chast::display_driver_disk_idle(), "torn evidence remains blocked without truncation"); continue; }
        require(result.retired && result.operation_id == f.prepared.source.operation && result.authorization.decision_id == f.decision &&
            !result.verified_at.empty() && chast::display_driver_disk_idle(), "joint result names the original decision and permits new operations only after complete archival");
        require(finalization_file_bytes(f.source_archive) == f.source_before, "joint rollback archives original lifecycle history without rewriting its checksum binding");
        const auto receipt = finalization_file_bytes(f.receipt_archive), compensation = finalization_file_bytes(f.comp_archive);
        require(f.resume(result) && result.retired && receipt == finalization_file_bytes(f.receipt_archive) && compensation == finalization_file_bytes(f.comp_archive),
            "repeated finalization leaves both original archives and the historical result byte-identical");
    }
    for (const std::string kind : {"layout-change", "runtime-change", "owner-change", "boot-change", "locked", "other-recovery", "incomplete-scan",
        "not-admin", "source-archive-exists", "comp-archive-exists", "receipt-archive-exists"}) {
        std::printf("\njoint finalization rejection %s\n", kind.c_str());
        FinalizationFixture f(2500 + ++count); auto session = f.prepare(); require(session != nullptr, "prepare before final effect changes");
        if (kind == "layout-change") session_readers.failure = "topology-change";
        if (kind == "runtime-change") session_readers.observed.runtime[1].status = DN_STARTED;
        if (kind == "owner-change") session_readers.failure = "owner-replaced";
        if (kind == "boot-change") ++compensation_live_context.boot_id;
        if (kind == "locked") session_readers.failure = "desktop-locked";
        if (kind == "other-recovery") session_readers.failure = "pending-desktop";
        if (kind == "incomplete-scan") session_readers.failure = "scan-failure";
        deny_compensation_administrator = kind == "not-admin";
        if (kind.ends_with("archive-exists")) {
            const auto& path = kind == "source-archive-exists" ? f.source_archive : kind == "comp-archive-exists" ? f.comp_archive : f.receipt_archive;
            Handle occupied; occupied.value = CreateFileW(path.c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr); require(occupied.value != INVALID_HANDLE_VALUE, "create only an unrelated archive-name fixture");
        }
        chast::DisplayDriverCompensationFinalization result;
        require(!session->finalize_rollback(result, &f.prepared.source.error) && Finalization::absent(f.marker) &&
            !Finalization::absent(f.lifecycle) && !Finalization::absent(f.compensation), "changed evidence or occupied archives cannot publish a final decision or remove pending logs");
        deny_compensation_administrator = false;
        if (kind == "boot-change") --compensation_live_context.boot_id;
    }
    for (const std::string kind : {"bad-checksum", "bad-outcome", "reserved", "wrong-decision", "wrong-actor", "wrong-size", "wrong-file-id",
        "missing-compensation", "replaced-compensation", "hardlink", "ambiguous-source", "command-pending", "other-operation", "untrusted",
        "concurrent-marker", "concurrent-source", "concurrent-gate", "late-boot", "new-operation"}) {
        std::printf("\njoint finalization retry %s\n", kind.c_str());
        FinalizationFixture f(2500 + ++count); auto session = f.prepare(); require(session != nullptr, "prepare receipt corruption fixture");
        finalization_fault.fail_rename = 1; chast::DisplayDriverCompensationFinalization result;
        require(!session->finalize_rollback(result, &f.prepared.source.error), "persist a verified decision before stopping at the first archive");
        session.reset(); finalization_fault = {};
        auto bytes = finalization_file_bytes(f.marker);
        if (kind == "bad-checksum" || kind == "bad-outcome" || kind == "reserved" || kind == "wrong-decision" || kind == "wrong-actor" ||
            kind == "wrong-size" || kind == "wrong-file-id") {
            Finalization::Receipt receipt{}; require(bytes.size() == sizeof(receipt), "receipt fixture has exact size");
            std::memcpy(&receipt, bytes.data(), sizeof(receipt));
            if (kind == "bad-checksum") receipt.checksum ^= 1;
            if (kind == "bad-outcome") receipt.outcome = 2;
            if (kind == "reserved") receipt.reserved_tail[0] = 1;
            if (kind == "wrong-decision") receipt.decision[0] = receipt.decision[0] == 'a' ? 'b' : 'a';
            if (kind == "wrong-actor") { std::fill(std::begin(receipt.actor), std::end(receipt.actor), '\0'); std::memcpy(receipt.actor, "S-1-5-18", 9); }
            if (kind == "wrong-size") ++receipt.compensation.bytes;
            if (kind == "wrong-file-id") ++receipt.lifecycle.index_low;
            if (kind != "bad-checksum") receipt.checksum = chast::checksum(receipt);
            std::memcpy(bytes.data(), &receipt, sizeof(receipt)); finalization_write_bytes(f.marker, bytes);
        }
        if (kind == "missing-compensation" || kind == "replaced-compensation") {
            require(MoveFileW(f.compensation.c_str(), (f.compensation + L".saved").c_str()), "retain original fixture elsewhere to simulate a missing journal");
            if (kind == "replaced-compensation") require(CopyFileW((f.compensation + L".saved").c_str(), f.compensation.c_str(), TRUE), "replace fixture bytes with a different file identity");
        }
        if (kind == "hardlink") require(CreateHardLinkW((f.marker + L".alias").c_str(), f.marker.c_str(), nullptr), "add only a fixture receipt alias");
        if (kind == "ambiguous-source") require(CopyFileW(f.lifecycle.c_str(), f.source_archive.c_str(), TRUE), "create conflicting fixture journal locations");
        Handle conflict;
        if (kind == "command-pending" || kind == "new-operation") {
            if (kind == "new-operation") require(f.resume(result), "complete historical operation before opening a newer transaction");
            conflict.value = CreateFileW(chast::display_driver_pending_path().c_str(), GENERIC_READ | GENERIC_WRITE,
                FILE_SHARE_READ, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
            require(conflict.value != INVALID_HANDLE_VALUE, "create an unrelated command pending fixture");
        }
        if (kind == "concurrent-marker" || kind == "concurrent-source" || kind == "concurrent-gate") {
            const auto path = kind == "concurrent-marker" ? f.marker : kind == "concurrent-source" ? f.lifecycle :
                f.prepared.source.directory.root + L"\\chast\\display-driver.transaction-gate";
            conflict.value = CreateFileW(path.c_str(), GENERIC_READ, 0, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
            require(conflict.value != INVALID_HANDLE_VALUE, "retain an independent fixture holder");
        }
        if (kind == "late-boot") ++compensation_live_context.boot_id;
        deny_store_file = kind == "untrusted";
        const bool ok = kind == "other-operation" ? chast::resume_display_driver_compensation_finalization(std::string(32, 'f'), result, &f.prepared.source.error) : f.resume(result);
        deny_store_file = false;
        if (kind == "late-boot") --compensation_live_context.boot_id;
        if (conflict.value != nullptr && conflict.value != INVALID_HANDLE_VALUE) { CloseHandle(conflict.value); conflict.value = nullptr; }
        require(ok == (kind == "late-boot" || kind == "new-operation"), "only exact trusted original evidence can resume; new boot permits metadata-only completion");
        if (!ok) require(!chast::display_driver_disk_idle() && finalization_file_bytes(f.marker) == bytes,
            "failed metadata recovery preserves the decision and blocks ordinary operations");
        if (kind == "new-operation") require(GetFileAttributesW(chast::display_driver_pending_path().c_str()) != INVALID_FILE_ATTRIBUTES && !chast::display_driver_disk_idle(),
            "historical completion never clears or changes a newer command pending");
    }
    for (const std::string kind : {"missing-receipt", "orphan-marker", "cdc2", "cdc1", "intent", "drained", "stale-observation"}) {
        std::printf("\njoint finalization prerequisite %s\n", kind.c_str());
        ++count;
        if (kind == "orphan-marker") {
            StoreDirectory directory(2500 + count);
            const auto marker = chast::display_driver_finalization_pending_path();
            { Handle file; file.value = CreateFileW(marker.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
              require(file.value != INVALID_HANDLE_VALUE, "create only an orphan finalization marker fixture"); }
            chast::DisplayDriverCompensationFinalization result; std::string error;
            require(!chast::display_driver_disk_idle() && !chast::display_driver_compensation_disk_idle() &&
                !chast::DisplayChangeLease::topology(&error) &&
                !chast::DisplayDriverCompensationSession::prepare(std::string(32, 'e'), &error) &&
                !chast::resume_display_driver_compensation_finalization(std::string(32, 'e'), result, &error),
                "orphan or unreadable finalization alone blocks ordinary and compensation operations");
            DeleteFileW(marker.c_str()); continue;
        }
        CompensationPreparationFixture f(2500 + count, "layout"); desktop_fixture_intent(f.source, true);
        if (kind != "intent") {
            f.source.observed.topology = f.source.baseline.topology;
            require(f.source.step(DesktopPhase::LayoutDrained), "prepare known layout result before finalization prerequisite checks");
            if (kind != "drained") require(f.source.step(DesktopPhase::LayoutConfirmed), "prepare exact confirmed layout");
        }
        if (kind == "cdc2") convert_fixture_to_cdc2(f.source);
        if (kind == "cdc1") convert_fixture_to_cdc1(f.source);
        f.release_source(); session_readers = {}; session_readers.observed = f.source.observed;
        auto session = chast::DisplayDriverCompensationSession::prepare(f.source.operation, &f.source.error);
        require(session != nullptr, "prepare prerequisite fixture without upgrading its historical evidence");
        chast::DisplayDriverCompensationFinalization result;
        if (kind == "missing-receipt") {
            session.reset();
            require(!chast::resume_display_driver_compensation_finalization(f.source.operation, result, &f.source.error),
                "metadata-only resume cannot invent a final decision from a confirmed layout");
        } else {
            if (kind == "stale-observation") session_readers.failure = "scan-failure";
            require(!session->finalize_rollback(result, &f.source.error), "legacy, unresolved or stale effect evidence cannot finalize rollback");
        }
        require(Finalization::absent(chast::display_driver_finalization_pending_path()) && !chast::display_driver_disk_idle(),
            "rejected finalization creates no receipt and leaves both recovery obligations pending");
    }
    std::printf("joint finalization filesystem/session scenarios: %u/%u PASS\n", count, count);
}
int finalization_owner(unsigned checkpoint) {
    Mapping map(map_name(), false); custody_load_context();
    Handle source; source.value = CreateFileW(chast::display_driver_lifecycle_pending_path().c_str(), GENERIC_READ | READ_CONTROL,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    chast::DisplayDriverLifecycleState original; std::string error;
    require(chast::load_display_driver_lifecycle_store(source.value, original, &error), "read exact isolated operation before finalization");
    CloseHandle(source.value); source.value = nullptr;
    auto session = chast::DisplayDriverCompensationSession::prepare(original.operation_id, &error);
    require(session != nullptr, "prepare original finalization in independent fixture owner");
    finalization_fault.crash_receipt = checkpoint == 10;
    finalization_fault.crash_rename = checkpoint == 10 ? 0 : checkpoint;
    chast::DisplayDriverCompensationFinalization result;
    require(session->finalize_rollback(result, &error), "checkpoint owner completes only if the runner did not interrupt it");
    return 0;
}
void finalization_process_tests() {
    unsigned count = 0;
    for (unsigned checkpoint : {10u, 1u, 2u, 3u}) {
        FinalizationFixture f(2700 + ++count);
        const auto name = L"chast-finalization-process-" + std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(count);
        SetEnvironmentVariableW(L"CHAST_INSTALLER_TEST_MAP", name.c_str()); Mapping map(name, true);
        Handle owner;
        struct Cleanup {
            Handle& owner;
            ~Cleanup() { if (owner.value) stop(GetProcessId(owner.value)); SetEnvironmentVariableW(L"CHAST_INSTALLER_TEST_MAP", nullptr); }
        } cleanup{owner};
        auto command = L"\"" + executable() + L"\" --finalization-owner " + std::to_wstring(checkpoint);
        STARTUPINFOW startup{}; startup.cb = sizeof(startup); PROCESS_INFORMATION child{};
        require(CreateProcessW(executable().c_str(), command.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &startup, &child),
            "launch only a fixture owner for interrupted joint finalization");
        owner.value = child.hProcess; CloseHandle(child.hThread);
        require(until([&] { return state->checkpoint == LONG(checkpoint) || WaitForSingleObject(owner.value, 0) == WAIT_OBJECT_0; }) &&
            state->checkpoint == LONG(checkpoint) && WaitForSingleObject(owner.value, 0) == WAIT_TIMEOUT,
            "owner is live at the selected durable decision or archive boundary");
        chast::DisplayDriverCompensationFinalization result;
        require(!f.resume(result), "a live metadata owner retains the gate and cannot be overtaken");
        stop(GetProcessId(owner.value)); require(WaitForSingleObject(owner.value, 5000) == WAIT_OBJECT_0, "terminate only the fixture owner at its acknowledged boundary");
        if (checkpoint != 3) require(!chast::display_driver_disk_idle(), "pending receipt preserves exclusion after owner loss even when both logs have moved");
        command = L"\"" + executable() + L"\" --finalization-resume " + std::wstring(f.prepared.source.operation.begin(), f.prepared.source.operation.end());
        PROCESS_INFORMATION recovery{};
        require(CreateProcessW(executable().c_str(), command.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &startup, &recovery),
            "launch a fresh metadata-only recovery process");
        Handle resumed; resumed.value = recovery.hProcess; CloseHandle(recovery.hThread); DWORD code = 99;
        require(WaitForSingleObject(resumed.value, 10000) == WAIT_OBJECT_0 && GetExitCodeProcess(resumed.value, &code) && !code,
            "a fresh process completes only the exact persisted decision after owner death");
        require(f.resume(result) && result.retired && result.authorization.decision_id == f.decision && chast::display_driver_disk_idle() &&
            finalization_file_bytes(f.source_archive) == f.source_before && !state->commands && !state->writes,
            "all crash boundaries preserve original history and finish without a device or display write");
    }
    std::printf("joint finalization crash/reopen process scenarios: %u/%u PASS\n", count, count);
}
} // namespace
