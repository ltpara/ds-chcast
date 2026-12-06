// Included in the recovery fixture's anonymous namespace. Two actual producer
// generations exit; no caller constructs process-exit or native-return seals.
static_assert(!std::is_default_constructible_v<ControlCleanupReceiveResumeHistory>);
static_assert(!std::is_copy_constructible_v<ControlCleanupReceiveResumeHistory>);
bool produce_resume_history(const std::filesystem::path& base, unsigned mode) {
    bool armed = false; unsigned calls = 0; ControlCleanupJournalOptions options;
    const unsigned fault = mode == 2 ? 7 : mode == 3 ? 8 : mode == 4 ? 2 : mode == 5 ? 2 : 0;
    options.write_checkpoint = [&](auto point) { if (armed && point == ControlCleanupWritePoint::Published && ++calls == fault) { armed = false; return false; } return true; };
    RecoveryFixture f(base); if (!f.ready(options)) { std::printf("second producer fixture: %s\n", f.error.c_str()); return false; }
    std::shared_ptr<ControlCleanupReceiveResume> owner;
    if (mode == 7) {
        const auto verifier = completed_verifier(f); const auto request = resumed_request(f);
        auto h = hello(request, "resumed-uppercase-fingerprint", permissions, "alice", false, true);
        const auto grant = verifier ? f.security->authorize_receive_resume(verifier, request.owner, h.value, "127.0.0.1:46000", now, &h.ticket, &f.error) : nullptr;
        const auto claim = grant ? f.request.journal->claim_receive_resume(*f.security, grant, now, &f.error) : nullptr;
        owner = claim ? ControlCleanupReceiveResume::allocate(claim, f.security, [] { return now; }, &f.error) : nullptr;
    } else owner = publication_owner(f);
    FileReceiveResumeCheckpoint first;
    if (!owner || !owner->start(&f.error) || !owner->write(13, {reinterpret_cast<const uint8_t*>(payload.data() + 13), 3}, &f.error) || !owner->checkpoint(first, &f.error)) {
        std::printf("second producer start: %s\n", f.error.c_str()); return false;
    }
    { std::ofstream out(base / "resumed-session.txt"); out << owner->context().session_id; }
    if (mode == 0 || mode == 6 || mode == 7) {
        FileReceiveResumeCheckpoint second;
        if (!owner->write(16, {reinterpret_cast<const uint8_t*>(payload.data() + 16), 2}, &f.error) || !owner->checkpoint(second, &f.error) ||
            !owner->write(18, {reinterpret_cast<const uint8_t*>(payload.data() + 18), 2}, &f.error)) return false;
        if (mode == 6) { std::ofstream out(base / "ready.txt"); out << "ready"; out.close(); Sleep(3000); }
    } else if (mode == 1 || mode == 5) {
        if (!owner->write(16, {reinterpret_cast<const uint8_t*>(payload.data() + 16), payload.size() - 16}, &f.error) || !owner->finish(&f.error)) return false;
        std::string path; armed = mode == 5;
        const bool published = owner->publish(path, &f.error);
        if (mode == 1 ? !published : published || calls != fault) return false;
        if (!owner->cleanup(&f.error)) { std::printf("second producer cleanup: %s\n", f.error.c_str()); return false; }
    } else if (mode == 2 || mode == 3) {
        if (!owner->write(16, {reinterpret_cast<const uint8_t*>(payload.data() + 16), 3}, &f.error)) return false;
        FileReceiveResumeCheckpoint next; armed = true;
        if (owner->checkpoint(next, &f.error) || calls != fault || !f.request.journal->reconcile(&f.error)) return false;
    } else if (mode == 4) {
        armed = true;
        if (owner->write(16, {reinterpret_cast<const uint8_t*>(payload.data() + 16), 3}, &f.error) || calls != fault || !f.request.journal->reconcile(&f.error)) return false;
    } else return false;
    ExitProcess(0);
}
struct ResumeHistoryFixture {
    Scratch scratch; Process child;
    std::shared_ptr<ControlCleanupJournal> journal;
    std::shared_ptr<const ControlCleanupReceiveResumeHistory> history;
    std::string session, error;
    explicit ResumeHistoryFixture(std::filesystem::path supplied = {}) : scratch(std::move(supplied)) {}
    bool launch(unsigned mode) { return !scratch.base.empty() && child.launch(L"--produce-resume-history \"" + scratch.base.wstring() + L"\" " + std::to_wstring(mode)); }
    bool read(ControlCleanupJournalOptions options = {}) {
        if (WaitForSingleObject(child.value.hProcess, 20000) != WAIT_OBJECT_0) return false;
        DWORD code = 99; if (!GetExitCodeProcess(child.value.hProcess, &code) || code) return false;
        ControlCleanupContext context; if (!capture_control_cleanup_process(context, &error)) return false;
        context.store.host_id = "observed-receiver-fixture"; context.store.host_fingerprint = std::string(64, 'a');
        journal = ControlCleanupJournal::open((scratch.base / "producer" / "journal").wstring(), context.store, &error, std::move(options)); if (!journal) return false;
        std::ifstream in(scratch.base / "resumed-session.txt"); in >> session;
        history = ControlCleanupReceiveResumeHistory::read(journal, session, 0, &error); return bool(history);
    }
};
void resumed_history_processes() {
    for (unsigned mode = 0; mode != 6; ++mode) {
        ResumeHistoryFixture f;
        if (!f.launch(mode) || !f.read()) { std::printf("resume history mode %u: %s\n", mode, f.error.c_str()); check(false, "departed second producer reconstructs its exact resumed history"); continue; }
        const auto& h = *f.history; const auto head = f.journal->head(); const auto sequence = f.journal->sequence();
        const uint64_t expected = mode == 0 ? 18 : mode == 3 ? 19 : 16;
        check(h.checkpoint().offset == expected && h.checkpoint().ordinal == (mode == 0 || mode == 3 ? 3 : 2) &&
            h.acknowledged_checkpoints() == (mode == 0 || mode == 3 ? 2 : 1) && h.checkpoint().offer == h.offer() && h.original().checkpoint().offset == 13 &&
            h.current(*f.journal) && !h.evidence().empty(), "replayed CRQ3/CFO8/native hash and exact Flush confirmations select only the acknowledged new prefix");
        check(h.suffix_observed() == (mode != 3) && h.unresolved_effects() == (mode == 2) && h.final_digest_observed() == (mode == 1 || mode == 5) &&
            h.publication_attempted() == (mode == 1 || mode == 5) && h.native_publication_observed() == (mode == 1 || mode == 5) &&
            h.publication_confirmed() == (mode == 1) && h.participant_ended() == (mode == 1 || mode == 5),
            "unconfirmed suffix, missing checkpoint return, observed Rename and public publication confirmation remain distinct");
        const auto exit = ControlCleanupProducerExit::observe(h.context(), &f.error);
        check(exit && exit->matches(h.context()) && h.context().process_id == f.child.value.dwProcessId,
            "second-generation exit evidence queries the actual departed producer rather than the first producer or this process");
        const auto first = ControlCleanupReceiveResumeHistory::read(f.journal, f.session, 2, &f.error);
        check(first && first->checkpoint().offset == 16 && !ControlCleanupReceiveResumeHistory::read(f.journal, f.session, 1, &f.error) &&
            !ControlCleanupReceiveResumeHistory::read(f.journal, f.session, 999, &f.error) &&
            !ControlCleanupReceiveResumeHistory::read(f.journal, h.original().context().session_id, 0, &f.error),
            "explicit ordinal and owner selection cannot substitute the original checkpoint or a nonexistent acknowledgment");
        check(f.journal->head() == head && f.journal->sequence() == sequence && h.original().recovery_session() == f.session &&
            !ControlCleanupCoordinator(f.journal).prepare(h.context(), false).error.ok(),
            "history and exit observation never mutate a journal, clear the original tree fence or bypass ordinary admission");
        const auto claim = f.journal->resource_history(f.session, 64, &f.error);
        const auto body = f.journal->resource_history(f.session, 65, &f.error);
        check(claim && body && std::count_if(claim->records().begin(), claim->records().end(), [](const auto& r) { return r.claim.has_value(); }) == 1 &&
            std::none_of(body->records().begin(), body->records().end(), [](const auto& r) { return r.claim.has_value(); }),
            "replay exposes exact claim metadata only on its own logical resource, never on native body histories");
    }
}
void resumed_history_live() {
    ResumeHistoryFixture f; if (!f.launch(6)) { check(false, "live second producer launches"); return; }
    const bool ready = chast_test_receive::wait_original([&] { return std::filesystem::exists(f.scratch.base / "ready.txt"); });
    const auto live = context_for(f.child);
    check(ready && !ControlCleanupProducerExit::observe(live, &f.error), "a live second-generation producer cannot be represented as departed");
    const bool read = f.read(); if (!read) std::printf("live history: %s\n", f.error.c_str());
    check(read && ControlCleanupProducerExit::observe(f.history->context(), &f.error) && f.history->checkpoint().offset == 18 && f.history->suffix_observed(),
        "after actual producer exit a fresh writer reconstructs its new checkpoint and preserves its unknown suffix");
}
struct ResumeHistoryCopy {
    Scratch scratch;
    std::filesystem::path root;
    std::vector<std::pair<std::wstring, Bytes>> frames;
    explicit ResumeHistoryCopy(const ResumeHistoryFixture& f) : root(scratch.base / "journal") {
        std::string error; if (!harden_machine_state_directory(root.wstring(), &error)) return;
        for (const auto& entry : std::filesystem::directory_iterator(f.scratch.base / "producer" / "journal")) {
            if (entry.path().extension() != L".ccj") continue;
            std::ifstream input(entry.path(), std::ios::binary); Bytes bytes{std::istreambuf_iterator<char>(input), {}};
            frames.emplace_back(entry.path().filename().wstring(), std::move(bytes));
        }
        std::sort(frames.begin(), frames.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
    }
    // Only these isolated copied logs are rewritten. Keeping every outer CCJ1
    // hash valid ensures the rejection tests the semantic binding itself.
    bool write(std::vector<std::pair<std::wstring, Bytes>> values) {
        std::array<uint8_t, 32> head{}; std::string error;
        for (auto& [name, b] : values) {
            if (b.size() < 80) return false;
            std::copy(head.begin(), head.end(), b.begin() + 12); SHA256(b.data(), b.size() - 32, head.data()); std::copy(head.begin(), head.end(), b.end() - 32);
            const auto path = root / name;
            { std::ofstream out(path, std::ios::binary | std::ios::trunc); out.write(reinterpret_cast<const char*>(b.data()), b.size()); if (!out) return false; }
            if (!harden_machine_state_file(path.wstring(), &error)) return false;
        }
        return !values.empty();
    }
    bool replace(std::vector<std::pair<std::wstring, Bytes>>& values, const Bytes& original, const Bytes& changed) {
        if (original.empty() || original.size() != changed.size()) return false;
        size_t matches = 0;
        for (auto& [name, b] : values) {
            const auto where = std::search(b.begin() + 48, b.end() - 32, original.begin(), original.end());
            if (where == b.end() - 32) continue;
            std::copy(changed.begin(), changed.end(), where); ++matches;
        }
        return matches == 1;
    }
};
void resumed_history_bindings() {
    ResumeHistoryFixture f; if (!f.launch(7) || !f.read()) { check(false, "resumed semantic-binding fixture reconstructs a signed uppercase ticket fingerprint"); return; }
    ResumeHistoryCopy copy(f); if (!copy.write(copy.frames)) { check(false, "isolated resumed chain copies with protected ACLs"); return; }
    const auto identity = f.history->context().store;
    {
        std::shared_ptr<ControlCleanupJournal> reopened = ControlCleanupJournal::open(copy.root.wstring(), identity, &f.error);
        const auto h = reopened ? ControlCleanupReceiveResumeHistory::read(reopened, f.session, 0, &f.error) : nullptr;
        check(h && h->evidence() == f.history->evidence() && !f.history->current(*reopened),
            "byte-equivalent copied history reconstructs while refusing another writer's in-memory history seal");
    }
    const auto logical = f.journal->resource_history(f.session, 64, &f.error), body = f.journal->resource_history(f.session, 65, &f.error);
    if (!logical || !body) { check(false, "exact resumed mutation histories read"); return; }
    for (unsigned field = 0; field != 8; ++field) {
        auto values = copy.frames; Bytes original, changed; const ControlCleanupRecord* call = nullptr;
        if (field == 0 || field == 1 || field == 2 || field == 7) {
            original = f.history->checkpoint().evidence; changed = original;
            changed[field == 0 ? 44 : field == 1 ? 36 : field == 2 ? 123 : 84] ^= 1;
            for (const auto& r : logical->records()) if (r.kind == ControlCleanupRecordKind::Intent && r.data == original) call = &r;
        } else if (field == 3) {
            for (const auto& r : logical->records()) if (r.data.size() == 93 && std::equal(r.data.begin(), r.data.begin() + 4, "CRH2") && r.data[4] == 2) call = &r;
            if (call) { original = call->data; changed = original; changed[29] ^= 1; }
        } else if (field == 4 || field == 6) {
            original = body->resource().prepared; changed = original; changed[field == 4 ? changed.size() - 2 : changed.size() - 1] ^= 1;
        } else {
            for (const auto& r : body->records()) if (r.kind == ControlCleanupRecordKind::Intent && r.data.size() > 55 && r.data[46] == static_cast<uint8_t>(FileObjectApi::Flush)) call = &r;
            if (call) { original = call->data; changed = original; changed[47] ^= 1; }
        }
        bool replaced = copy.replace(values, original, changed);
        if (call) {
            const auto& records = field == 5 ? body->records() : logical->records();
            for (const auto& r : records) if (r.kind == ControlCleanupRecordKind::Result && r.effect_sequence == call->effect_sequence) {
                auto returned = r.data;
                if (field == 5) returned[14] ^= 1;
                else SHA256(changed.data(), changed.size(), returned.data() + (field == 3 ? 6 : 4));
                replaced = copy.replace(values, r.data, returned) && replaced;
            }
        }
        const bool written = replaced && copy.write(std::move(values));
        std::shared_ptr<ControlCleanupJournal> reopened = written ? ControlCleanupJournal::open(copy.root.wstring(), identity, &f.error) : nullptr;
        const auto before = reopened ? reopened->head() : std::array<uint8_t, 32>{};
        const auto h = reopened ? ControlCleanupReceiveResumeHistory::read(reopened, f.session, 0, &f.error) : nullptr;
        if (!reopened || h) std::printf("semantic field %u: %s\n", field, f.error.c_str());
        check(reopened && !h && !f.error.empty() && reopened->head() == before && !reopened->requires_reopen(),
            "valid outer chain and matching return hashes still reject changed offset/ordinal/prefix/hash data/claim/native handle/sidecar/Flush sequence");
    }
    check(copy.write(copy.frames), "isolated semantic copies restore their original complete bytes");
}
