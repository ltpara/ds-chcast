// Uses actual isolated producer processes and the existing native file fixture.
static_assert(!std::is_default_constructible_v<ControlCleanupRecoveryLineage>);
static_assert(!std::is_copy_constructible_v<ControlCleanupRecoveryLineage>);
static_assert(!std::is_default_constructible_v<ControlCleanupRecoveryProducerSet>);
static_assert(!std::is_copy_constructible_v<ControlCleanupRecoveryProducerSet>);
bool produce_lineage(const std::filesystem::path& base, unsigned mode) {
    bool armed = false; ControlCleanupJournalOptions options;
    options.write_checkpoint = [&](auto point) { if (armed && point == ControlCleanupWritePoint::Published) { armed = false; return false; } return true; };
    if (mode == 2) {
        RecoveryFixture f(base); if (!f.ready(options)) return false;
        auto grant = f.grant("lineage-unacknowledged-claim"); armed = true;
        if (!grant || f.request.journal->claim_receive_recovery(*f.security, grant, now, &f.error) || !f.request.journal->requires_reopen()) return false;
        ExitProcess(0);
    }
    chast_test_receive::Fixture f(options, base / "producer"); auto receiver = f.receive(payload, 77, {}, {}, {}, true, true);
    if (!receiver->receiver) return false;
    std::string error;
    if (mode == 1) {
        armed = true;
        if (receiver->receiver->write(reinterpret_cast<const uint8_t*>(payload.data()), 6, &error) || !f.journal->requires_reopen()) return false;
    } else if (!receiver->receiver->write(reinterpret_cast<const uint8_t*>(payload.data()), 6, &error)) return false;
    ExitProcess(0);
}
std::shared_ptr<ControlCleanupJournal> open_lineage_source(const std::filesystem::path& base, std::string* error) {
    ControlCleanupContext context; if (!capture_control_cleanup_process(context, error)) return {};
    context.store.host_id = "observed-receiver-fixture"; context.store.host_fingerprint = std::string(64, 'a');
    return ControlCleanupJournal::open((base / "producer" / "journal").wstring(), context.store, error);
}
bool retained_application_intents(const ControlCleanupRecoveryLineage& lineage) {
    for (unsigned n = 2; n <= 13; ++n) {
        if (n == static_cast<unsigned>(ControlCleanupResourceKind::Transport)) continue;
        const auto& resources = lineage.original().resources;
        const auto r = std::find_if(resources.begin(), resources.end(), [n](const auto& value) { return value.id == 16 + n; });
        if (r == resources.end() || !r->effect_pending || r->effect_not_submitted || r->effect_sequence != 1 ||
            r->effect_intent != Bytes({'C','S','I','1',static_cast<uint8_t>(n)}) || !r->effect_result.empty()) return false;
    }
    return true;
}
void lineage_all_resources_and_participants() {
    for (unsigned mode : {0u, 1u, 2u}) {
        ResumeHistoryFixture f;
        if (!f.launch(mode) || !f.read()) { check(false, "actual complete lineage producer exits and reconstructs"); continue; }
        const auto before = f.journal->head(); const auto sequence = f.journal->sequence();
        const auto source = f.journal->store_history(&f.error);
        const auto lineage = source ? ControlCleanupRecoveryLineage::read(source, f.history->original().context().session_id, &f.error) : nullptr;
        if (!lineage) { std::printf("lineage: %s\n", f.error.c_str()); check(false, "complete original and recovery participant scope reconstructs"); continue; }
        size_t resources = 0; for (const auto& s : source->sessions()) resources += s.resources.size();
        bool kinds = true; for (unsigned n = 1; n <= 13; ++n) kinds &= std::any_of(lineage->original().resources.begin(), lineage->original().resources.end(),
            [n](const auto& r) { return static_cast<unsigned>(r.kind) == n; });
        check(lineage->sessions().size() == 3 && lineage->resource_count() == resources && lineage->source_records().size() == source->records().size() &&
            kinds && retained_application_intents(*lineage) && !lineage->all_sessions_verified() && lineage->pending_effects() == 11 + (mode == 2 ? 1 : 0) && lineage->current(*f.journal),
            "complete root, all thirteen kinds, prefix verifier and writable participant remain one immutable recovery source scope");
        const auto exits = ControlCleanupRecoveryProducerSet::observe(lineage, &f.error);
        check(exits && exits->exits().size() == 3 && exits->current(*f.journal) && exits->lineage() == lineage,
            "actual process observations cover each original and participant context, including shared producer processes");
        if (!exits) continue;
        check(!ControlCleanupRecoveryLineage::read(source, f.session, &f.error) && !ControlCleanupRecoveryLineage::read(source, generate_control_cleanup_id(), &f.error) &&
            f.journal->head() == before && f.journal->sequence() == sequence,
            "participant/absent root selection refuses without settling a pending effect or changing the complete source");
        auto unrelated = f.history->context(); capture_control_cleanup_process(unrelated, &f.error);
        unrelated.session_id = generate_control_cleanup_id(); unrelated.runtime_id = generate_control_cleanup_id(); ++unrelated.connection_id;
        const bool appended = f.journal->begin(unrelated, &f.error) && f.journal->prepare(unrelated.session_id, 1, ControlCleanupResourceKind::Media, {7}, &f.error);
        const auto later_source = appended ? f.journal->store_history(&f.error) : nullptr;
        const auto later = later_source ? ControlCleanupRecoveryLineage::read(later_source, lineage->original().context.session_id, &f.error) : nullptr;
        const auto later_exits = later ? ControlCleanupRecoveryProducerSet::observe(later, &f.error) : nullptr;
        check(later && later->sessions().size() == 3 && later->resource_count() == resources && later->source_records().size() == lineage->source_records().size() &&
            later_source->sessions().size() == 4 && later_exits && later_exits->current(*f.journal) && !lineage->current(*f.journal) && !exits->current(*f.journal),
            "unrelated live sessions stay outside this transaction but later appends invalidate the earlier writer-bound source and exit set");
    }
}
void lineage_early_unknown_and_lost_claim() {
    for (unsigned mode = 0; mode != 3; ++mode) {
        Scratch scratch; Process child; std::string error;
        const bool started = child.launch(L"--produce-lineage \"" + scratch.base.wstring() + L"\" " + std::to_wstring(mode));
        DWORD code = 99; const bool exited = started && WaitForSingleObject(child.value.hProcess, 15000) == WAIT_OBJECT_0 && GetExitCodeProcess(child.value.hProcess, &code) && code == 0;
        const auto journal = exited ? open_lineage_source(scratch.base, &error) : nullptr;
        const auto source = journal ? journal->store_history(&error) : nullptr;
        const auto lineage = source ? ControlCleanupRecoveryLineage::read(source, std::string(32, '2'), &error) : nullptr;
        if (!lineage) { std::printf("early lineage %u: %s\n", mode, error.c_str()); check(false, "early/unknown/lost claim complete source reconstructs"); continue; }
        const auto observed = ControlCleanupRecoveryProducerSet::observe(lineage, &error);
        check(observed && observed->current(*journal) && lineage->sessions().size() == (mode == 2 ? 2 : 1) && retained_application_intents(*lineage) && lineage->pending_effects() == 11 + (mode == 1 ? 1 : 0) &&
            !lineage->all_sessions_verified(), "no checkpoint, unknown native intent and lost claim ACK still expose the full actual source and producer exits");
        uint64_t receiver = 0; for (const auto& r : lineage->original().resources) if (r.prepared.size() >= 4 && std::equal(r.prepared.begin(), r.prepared.begin() + 4, "CRP2")) receiver = r.id;
        if (mode != 2) check(!ControlCleanupReceiveHistory::read(journal, lineage->original().context.session_id, receiver, 0, &error),
            "missing prefix confirmation blocks checkpoint recovery without hiding the transaction's independently readable source");
        else {
            const auto* participant = lineage->sessions().back();
            const auto original = std::find_if(lineage->original().resources.begin(), lineage->original().resources.end(), [receiver](const auto& r) { return r.id == receiver; });
            check(participant->resources.size() == 1 && participant->resources[0].id == 64 && !participant->ended &&
                original != lineage->original().resources.end() && original->recovery_session == participant->context.session_id &&
                !ControlCleanupReceiveResumeHistory::read(journal, participant->context.session_id, 0, &error),
                "lost claim acknowledgment preserves its one prepared participant/fence without inventing native owners or resumed history");
        }
        if (mode == 1) check(std::any_of(lineage->original().resources.begin(), lineage->original().resources.end(), [](const auto& r) {
            return r.id >= 64 && r.effect_pending && !r.effect_not_submitted && r.effect_result.empty(); }), "original pending native intent remains unknown despite actual producer exit");
    }
}
void lineage_legacy_binding() {
    ResumeHistoryFixture f; if (!f.launch(0) || !f.read()) { check(false, "legacy source fixture reconstructs"); return; }
    const auto logical = f.journal->resource_history(f.session, 64, &f.error); ResumeHistoryCopy copy(f);
    if (!logical) { check(false, "legacy source claim exists"); return; }
    const auto& preparation = logical->resource().prepared; size_t cursor = 4; bool complete = preparation.size() >= 4;
    for (unsigned n = 0; n != 4; ++n) {
        if (!complete || preparation.size() - cursor < 4) { complete = false; break; }
        size_t length = 0; for (unsigned i = 0; i != 4; ++i) length |= size_t(preparation[cursor + i]) << (8 * i);
        cursor += 4; if (length > preparation.size() - cursor) { complete = false; break; } cursor += length;
    }
    Bytes legacy; if (complete) { legacy.assign(preparation.begin(), preparation.begin() + cursor); legacy[3] = '2'; }
    auto frames = copy.frames; bool replaced = false;
    auto set_u32 = [](Bytes& b, size_t at, size_t value) { for (unsigned n = 0; n != 4; ++n) b[at + n] = static_cast<uint8_t>(value >> (8 * n)); };
    for (auto& [name, raw] : frames) {
        const auto found = std::search(raw.begin() + 48, raw.end() - 32, preparation.begin(), preparation.end()); if (found == raw.end() - 32) continue;
        const size_t at = found - raw.begin(); Bytes changed(raw.begin(), raw.begin() + at);
        changed.insert(changed.end(), legacy.begin(), legacy.end()); changed.insert(changed.end(), raw.begin() + at + preparation.size(), raw.end());
        set_u32(changed, at - 4, legacy.size()); set_u32(changed, 44, changed.size() - 80); raw.swap(changed); replaced = true;
    }
    const bool saved = complete && replaced && copy.write(std::move(frames));
    std::shared_ptr<ControlCleanupJournal> journal = saved ? ControlCleanupJournal::open(copy.root.wstring(), f.history->context().store, &f.error) : nullptr;
    const auto source = journal ? journal->store_history(&f.error) : nullptr;
    const auto lineage = source ? ControlCleanupRecoveryLineage::read(source, f.history->original().context().session_id, &f.error) : nullptr;
    const auto exits = lineage ? ControlCleanupRecoveryProducerSet::observe(lineage, &f.error) : nullptr;
    check(lineage && exits && exits->current(*journal) && lineage->sessions().size() == 3 && !lineage->all_sessions_verified() &&
        !ControlCleanupReceiveResumeHistory::read(journal, f.session, 0, &f.error),
        "canonical old CRQ2 with incomplete renewed binding remains a complete source for independent adjudication and cannot authorize checkpoint resume");
    if (!lineage) std::printf("legacy lineage: %s\n", f.error.c_str());
    if (!lineage) return;
    const auto original_source = f.journal->store_history(&f.error);
    const auto original_lineage = original_source ? ControlCleanupRecoveryLineage::read(original_source, f.history->original().context().session_id, &f.error) : nullptr;
    check(original_lineage && original_lineage->evidence() != lineage->evidence() && !lineage->current(*f.journal),
        "changed historical binding changes complete source evidence and never adopts another writer's private lineage seal");
}
void lineage_live_participant() {
    RecoveryFixture f; if (!f.ready()) { check(false, "live participant source fixture opens"); return; }
    const auto owner = publication_owner(f);
    if (!owner || !finish_resume(owner, &f.error) || !owner->cleanup(&f.error)) { check(false, "current participant finishes its own native cleanup"); return; }
    const auto source = f.request.journal->store_history(&f.error);
    const auto lineage = source ? ControlCleanupRecoveryLineage::read(source, f.request.history->context().session_id, &f.error) : nullptr;
    check(lineage && lineage->sessions().size() == 3 && lineage->current(*f.request.journal) &&
        !ControlCleanupRecoveryProducerSet::observe(lineage, &f.error) && !f.error.empty() && lineage->original().outstanding(),
        "a live participant's independent cleanup/End cannot masquerade as all producer exits or retire the original tree");
}
