// Included after the original generic history fixture and gate definitions.
static_assert(!std::is_default_constructible_v<ControlCleanupJournalHistory>);
static_assert(!std::is_copy_constructible_v<ControlCleanupJournalHistory>);
void complete_store_history() {
    Fixture f; auto journal = f.ready ? f.open() : nullptr; std::string error;
    if (!journal) { check(false, "complete store history fixture opens"); return; }
    const auto id = f.original.session_id;
    bool written = journal->begin(f.original, &error);
    for (unsigned n = 1; n <= 13; ++n) written &= journal->prepare_with_cleanup(id, n, static_cast<ControlCleanupResourceKind>(n), {static_cast<uint8_t>(n), 9}, 8, &error);
    written &= journal->effect_intent(id, 1, 1, {1, 7}, &error);
    written &= journal->effect_intent(id, 2, 1, {2, 7}, &error) && journal->effect_result(id, 2, 1, {2, 8}, &error);
    written &= journal->effect_intent(id, 3, 1, {3, 7}, &error) && journal->retire(id, 3, &error) && journal->abandon(id, 3, {3, 9}, &error);
    written &= journal->retire(id, 4, &error) && journal->cleanup_intent(id, 4, 1, {4, 7}, &error) && journal->effect_not_submitted(id, 4, 1, {4, 7}, &error);
    written &= journal->retire(id, 5, &error) && journal->verify(id, 5, {5, 9}, &error);
    auto other = f.original; other.session_id = generate_control_cleanup_id(); other.runtime_id = generate_control_cleanup_id(); ++other.connection_id;
    written &= journal->begin(other, &error) && journal->end(other.session_id, &error) && journal->end(id, &error);
    auto history = written ? journal->store_history(&error) : nullptr;
    if (!history) { std::printf("whole history: %s\n", error.c_str()); check(false, "all resource kinds and independent sessions reconstruct"); return; }
    size_t bytes = 0; bool exact = history->records().size() == journal->sequence();
    for (const auto& entry : history->records()) {
        const auto& record = entry.operation; const auto raw = read(f.file(record.sequence)); bytes += raw.size();
        exact &= entry.frame == raw && record.sequence && entry.session == (record.sequence + 2 >= history->sequence() && record.sequence != history->sequence() ? other.session_id : id) &&
            std::equal(record.previous.begin(), record.previous.end(), raw.begin() + 12) && std::equal(record.digest.begin(), record.digest.end(), raw.end() - 32);
    }
    const auto original = std::find_if(history->sessions().begin(), history->sessions().end(), [&](const auto& s) { return s.context == f.original; });
    check(exact && history->store() == f.original.store && history->sequence() == journal->sequence() && history->head() == journal->head() &&
        history->frame_bytes() == bytes && journal->history_current(*history), "complete read returns every original raw frame/context/link at one acknowledged chain point");
    check(original != history->sessions().end() && original->resources.size() == 13 && original->ended && !original->verified() &&
        original->resources[0].effect_pending && original->resources[2].effect_pending && original->resources[2].disposition == ControlCleanupDisposition::Abandoned &&
        original->resources[3].effect_not_submitted && original->resources[4].disposition == ControlCleanupDisposition::Verified,
        "all thirteen resource kinds preserve outstanding, unknown, abandoned, explicit no-submit and independent terminal outcomes");
    check(!journal->store_history(&error, bytes - 1) && !journal->requires_reopen() && journal->store_history(&error, bytes),
        "complete-frame budget refuses the entire result without poisoning a valid original writer");
    check(!journal->store_history(&error, 0) && !journal->store_history(&error, uint64_t{65536} * 65536 + 1) && journal->history_current(*history),
        "invalid whole-frame budgets fail without altering the original chain");
    auto copied = history->records(); copied.front().frame.back() ^= 1; copied.front().session = other.session_id;
    check(history->records().front().frame == read(f.file(1)) && history->records().front().session == id,
        "public frame/context copies cannot modify the immutable source snapshot or create its writer seal");
    const auto head = history->head(); journal.reset(); journal = f.open(); const auto fresh = journal ? journal->store_history(&error) : nullptr;
    check(fresh && fresh->head() == head && fresh->frame_bytes() == bytes && !journal->history_current(*history) && journal->history_current(*fresh),
        "fresh writer reproduces the complete source bytes while rejecting the earlier writer's private history seal");
    auto next = other; next.session_id = generate_control_cleanup_id(); next.runtime_id = generate_control_cleanup_id();
    check(journal && journal->begin(next, &error) && !journal->history_current(*fresh) && fresh->records().back().operation.kind == Op::End,
        "a later unrelated append makes the full source snapshot stale without modifying its retained original records");
}
void store_history_uncertainty_and_corruption() {
    Fixture f; bool lose = false; ControlCleanupJournalOptions options;
    options.write_checkpoint = [&](auto point) { return !(lose && point == ControlCleanupWritePoint::Published); };
    auto journal = f.ready ? f.open(options) : nullptr; std::string error;
    if (!journal) { check(false, "uncertain whole history opens"); return; }
    const auto id = f.original.session_id;
    check(journal->begin(f.original, &error) && journal->prepare(id, 64, ControlCleanupResourceKind::FileReceive, {7}, &error), "uncertain whole-history source commits");
    lose = true; check(!journal->effect_intent(id, 64, 1, {8}, &error) && !journal->store_history(&error) && journal->requires_reopen(),
        "whole history never silently reconciles a published intent whose caller acknowledgment was lost");
    lose = false; check(journal->reconcile(&error), "same original writer explicitly reconciles its actual disk source");
    const auto history = journal->store_history(&error);
    check(history && history->sessions()[0].resources[0].effect_pending && !history->sessions()[0].resources[0].effect_not_submitted &&
        history->records().back().operation.kind == Op::Intent && history->records().back().frame == read(f.file(3)),
        "complete source preserves the missing original result and exact published intent bytes");
    const auto before = read(f.file(3)); auto changed = before; changed.back() ^= 1; write(f.file(3), changed);
    check(!journal->store_history(&error, 1) && journal->requires_reopen() && read(f.file(3)) == changed && history->records().back().frame == before,
        "budget exhaustion does not skip later chain validation or repair a corrupt final record");
}
void store_history_writer_boundary() {
    Fixture f, sibling; Gate gate; std::atomic<bool> armed{false}, identity{true}, returned{false}; std::atomic<DWORD> writer{0};
    ControlCleanupJournal* original = nullptr; bool reentry = false;
    ControlCleanupJournalOptions options; options.store_observer = [&](auto point) {
        const auto id = GetCurrentThreadId(), previous = writer.exchange(id); if (previous && previous != id) identity = false;
        if (point != ControlCleanupStorePoint::History || !armed) return;
        std::string nested; reentry = !original->store_history(&nested) && !nested.empty(); gate.hold();
    };
    auto journal = f.ready ? f.open(options) : nullptr; std::string error;
    if (!journal) { check(false, "held whole-history fixture opens"); return; }
    original = journal.get(); const auto id = f.original.session_id;
    check(journal->begin(f.original, &error) && journal->prepare(id, 64, ControlCleanupResourceKind::Media, {1}, &error), "held whole source commits");
    const auto head = journal->head(); armed = true; std::shared_ptr<const ControlCleanupJournalHistory> history;
    std::thread reader([&] { std::string local; history = journal->store_history(&local); returned = true; });
    const bool reached = gate.reached(); bool appended = false; std::thread mutation;
    if (reached) {
        const auto start = std::chrono::steady_clock::now();
        check(!returned && journal->sequence() == 2 && journal->sessions().size() == 1 && journal->head() == head &&
            std::chrono::steady_clock::now() - start < 500ms, "acknowledged memory snapshots remain available during the original complete disk read");
        auto independent = sibling.ready ? sibling.open() : nullptr;
        check(independent && independent->begin(sibling.original, &error), "independent trusted source writer progresses while this read is held");
        mutation = std::thread([&] { std::string local; appended = journal->prepare(id, 65, ControlCleanupResourceKind::Media, {2}, &local); });
    } else check(false, "whole history reaches its original writer boundary");
    gate.release(); reader.join(); if (mutation.joinable()) mutation.join(); armed = false;
    check(reached && !gate.timeout && history && history->sequence() == 2 && history->head() == head && history->records().size() == 2 &&
        appended && reentry && identity && writer != GetCurrentThreadId() && !journal->history_current(*history),
        "complete read rejects synchronous reentry and precedes the queued mutation on the same actual writer");
}
