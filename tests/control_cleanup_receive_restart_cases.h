// Included in the existing actual two-generation fixture's anonymous namespace.
struct RestartFixture {
    ResumeHistoryFixture source;
    ControlCleanupReceiveRecoveryRequest request;
    std::shared_ptr<HostSecurity> security;
    std::unique_ptr<Policy> policy;
    std::string error;
    explicit RestartFixture(std::filesystem::path supplied = {}) : source(std::move(supplied)) {}
    bool ready(unsigned mode = 0, ControlCleanupJournalOptions options = {}) {
        if (!source.launch(mode) || !source.read(std::move(options))) { error = source.error; return false; }
        return configure();
    }
    bool configure() {
        request.journal = source.journal; request.resumed = source.history; request.history = source.history->original_history();
        request.exited = ControlCleanupProducerExit::observe(source.history->context(), &error);
        request.original_exited = ControlCleanupProducerExit::observe(request.history->context(), &error);
        if (!request.exited || !request.original_exited || !capture_control_cleanup_process(request.owner, &error)) return false;
        request.owner.store = source.history->context().store; request.owner.runtime_id = generate_control_cleanup_id(); request.owner.session_id = generate_control_cleanup_id();
        request.owner.connection_id = 109; request.owner.subject = "alice"; request.owner.revision.fill(9); request.owner.policy_serial = 17;
        request.offer = source.history->offer(); request.offer.generation = generate_control_cleanup_id(); request.offer.transfer_id += 100;
        policy = std::make_unique<Policy>(source.scratch.base / "restart-policy.json", request.owner); policy->write();
        HostSecurity::Config cfg; cfg.mode = HostAuthMode::Password; cfg.password_hash = hash_password("recovery-password"); cfg.default_permissions = permissions;
        cfg.device_id = request.owner.store.host_id; cfg.host_fingerprint = request.owner.store.host_fingerprint; cfg.policy_state = policy->path.string();
        cfg.access_issuer = policy->value.issuer; cfg.access_kid = policy->value.key_id; Bytes key; ticket_test::ed25519_public_key(ticket_test::sequential_seed(0), &key);
        cfg.access_public_key = encode_ticket_base64url(key); security = std::make_shared<HostSecurity>(cfg); return true;
    }
    std::shared_ptr<const ControlCleanupReceiveRecoveryGrant> grant(const std::string& id, const ControlCleanupReceiveRecoveryRequest* changed = nullptr) {
        const auto& r = changed ? *changed : request; auto h = hello(r, id);
        return security->authorize_receive_recovery(r, h.value, "127.0.0.1:47000", now, &h.ticket, &error);
    }
    std::shared_ptr<ControlCleanupReceiveRecoveryClaim> claim(const std::string& id) {
        return request.journal->claim_receive_recovery(*security, grant(id), now, &error);
    }
    std::filesystem::path body() const { return std::filesystem::path(request.history->payload_parent()) / request.history->payload_leaf(); }
    std::filesystem::path metadata() const { return std::filesystem::path(request.history->sidecar_parent()) / request.history->sidecar_leaf(); }
    std::shared_ptr<ControlCleanupReceiveVerification> verify(const std::shared_ptr<ControlCleanupReceiveRecoveryClaim>& claim) {
        return claim ? ControlCleanupReceiveVerification::allocate(claim, security, [] { return now; }, &error) : nullptr;
    }
    std::shared_ptr<ControlCleanupReceiveResume> resume(const std::shared_ptr<ControlCleanupReceiveVerification>& verifier) {
        auto r = request; r.owner.runtime_id = generate_control_cleanup_id(); r.owner.session_id = generate_control_cleanup_id(); ++r.owner.connection_id;
        auto h = hello(r, "restart-independent-writer");
        const auto grant = security->authorize_receive_resume(verifier, r.owner, h.value, "127.0.0.1:47001", now, &h.ticket, &error);
        const auto claim = grant ? request.journal->claim_receive_resume(*security, grant, now, &error) : nullptr;
        return claim ? ControlCleanupReceiveResume::allocate(claim, security, [] { return now; }, &error) : nullptr;
    }
};
bool produce_restarted_checkpoint(const std::filesystem::path& base) {
    RestartFixture f(base); if (!f.ready()) return false;
    auto claim = f.claim("departing-restarted-verifier"); auto verifier = f.verify(claim);
    if (!verifier || !verifier->run(&f.error) || !verifier->cleanup(&f.error)) return false;
    auto owner = f.resume(verifier); FileReceiveResumeCheckpoint checkpoint;
    if (!owner || !owner->start(&f.error) || owner->offset() != 18 ||
        !owner->write(18, {reinterpret_cast<const uint8_t*>(payload.data() + 18), 2}, &f.error) || !owner->checkpoint(checkpoint, &f.error) || checkpoint.ordinal != 4 ||
        !owner->write(20, {reinterpret_cast<const uint8_t*>(payload.data() + 20), 2}, &f.error)) return false;
    { std::ofstream out(base / "resumed-session.txt"); out << owner->context().session_id; }
    ExitProcess(0);
}
void repeated_restart_lineage() {
    RestartFixture f;
    if (!f.source.child.launch(L"--produce-restarted-checkpoint \"" + f.source.scratch.base.wstring() + L"\"") || !f.source.read() || !f.configure()) {
        std::printf("repeated source: %s / %s\n", f.source.error.c_str(), f.error.c_str()); check(false, "actual restarted producer exits after another durable checkpoint"); return;
    }
    check(f.request.resumed->checkpoint().ordinal == 4 && f.request.resumed->checkpoint().offset == 20 && f.request.resumed->latest_checkpoint() &&
        f.request.resumed->available_for_restart() && f.request.resumed->suffix_observed() && std::filesystem::file_size(f.body()) == 22,
        "iterative CRQ3/CRQ4/CRQ5 lineage reconstructs a later exited producer's exact checkpoint and unknown suffix");
    auto claim = f.claim("repeated-current-verifier"); auto verifier = f.verify(claim);
    if (!claim || !verifier) { std::printf("repeated claim: %s\n", f.error.c_str()); check(false, "next independent claim mints"); return; }
    check(!f.request.journal->end(f.request.resumed->context().session_id, &f.error) && claim->current(*f.security, now, &f.error),
        "ordinary End cannot mutate a fenced departed session or invalidate its recovery participant evidence");
    const bool verified = verifier->run(&f.error); if (!verified) std::printf("repeated verify: %s\n", f.error.c_str());
    check(verified && verifier->observed_length() == 22 && verifier->cleanup(&f.error), "another fresh verifier checks the later 20-byte prefix and closes only its own actual owners");
    if (!verified) { verifier->cleanup(&f.error); return; }
    auto owner = f.resume(verifier); FileReceiveResumeCheckpoint checkpoint;
    const bool continued = owner && owner->start(&f.error) && owner->offset() == 20 &&
        owner->write(20, {reinterpret_cast<const uint8_t*>(payload.data() + 20), 2}, &f.error) && owner->checkpoint(checkpoint, &f.error) && owner->cleanup(&f.error);
    if (!continued) std::printf("repeated continue: %s\n", f.error.c_str());
    check(continued && checkpoint.offset == 22 && checkpoint.ordinal == 5,
        "further independent current writer uses preserved ancestor fences and advances the actual checkpoint ordinal");
    if (!continued) { if (owner) owner->cleanup(&f.error); return; }
    const auto next = ControlCleanupReceiveResumeHistory::read(f.request.journal, owner->context().session_id, 0, &f.error);
    if (!next) std::printf("repeated history: %s\n", f.error.c_str());
    check(next && next->checkpoint().offset == 22 && next->checkpoint().ordinal == 5 && next->participant_ended() && !next->suffix_observed() && next->current(*f.request.journal),
        "completed new participant's next checkpoint and complete multi-generation lineage remain durably reconstructible");
    check(!ControlCleanupProducerExit::observe(owner->context(), &f.error), "cleanup End alone cannot represent the current live producer as exited for another recovery");
    const auto logical = f.request.journal->resource_history(owner->context().session_id, 64, &f.error);
    ResumeHistoryCopy copy(f.source);
    auto frames = copy.frames; auto changed = logical ? logical->resource().prepared : Bytes{};
    if (!changed.empty()) changed.back() ^= 1;
    const bool written = logical && copy.replace(frames, logical->resource().prepared, changed) && copy.write(std::move(frames));
    std::shared_ptr<ControlCleanupJournal> reopened = written ? ControlCleanupJournal::open(copy.root.wstring(), owner->context().store, &f.error) : nullptr;
    const auto altered = reopened ? ControlCleanupReceiveResumeHistory::read(reopened, owner->context().session_id, 0, &f.error) : nullptr;
    check(reopened && !altered && !f.error.empty() && !reopened->requires_reopen(),
        "valid outer claim and frame chain still reject an altered historical source proof in a later-generation claim");
    reopened.reset();
    for (const auto& exit : {f.request.exited, f.request.original_exited}) {
        frames = copy.frames; changed = logical ? logical->resource().prepared : Bytes{};
        std::array<std::pair<size_t, size_t>, 7> fields{}; size_t cursor = 4;
        bool complete = changed.size() >= cursor;
        for (auto& field : fields) {
            if (!complete || changed.size() - cursor < 4) { complete = false; break; }
            size_t length = 0; for (unsigned n = 0; n != 4; ++n) length |= size_t(changed[cursor + n]) << (8 * n);
            cursor += 4; if (length > changed.size() - cursor) { complete = false; break; }
            field = {cursor, length}; cursor += length;
        }
        complete = complete && cursor == changed.size() && fields[0].second >= 36;
        if (complete) {
            std::array<uint8_t, 32> exit_hash{}; SHA256(exit->evidence().data(), exit->evidence().size(), exit_hash.data());
            const auto begin = changed.begin() + fields[4].first, end = begin + fields[4].second;
            const auto found = std::search(begin, end, exit_hash.begin(), exit_hash.end());
            complete = found != end;
            if (complete) {
                *found ^= 1;
                SHA256(changed.data() + fields[4].first, fields[4].second, changed.data() + fields[0].first + 4);
            }
        }
        const bool saved = complete && copy.replace(frames, logical->resource().prepared, changed) && copy.write(std::move(frames));
        reopened = saved ? ControlCleanupJournal::open(copy.root.wstring(), owner->context().store, &f.error) : nullptr;
        const auto h = reopened ? ControlCleanupReceiveResumeHistory::read(reopened, owner->context().session_id, 0, &f.error) : nullptr;
        check(reopened && !h && f.error == "resumed claim lacks its exact independently ended prefix verifier" && !reopened->requires_reopen(),
            "repaired grant digest and outer chain still reject a renewed authority whose latest/original producer exit differs from its exact predecessor");
        reopened.reset();
    }
}
void restart_native_flow() {
    for (unsigned mode : {0u, 2u, 3u, 4u}) {
        RestartFixture f; if (!f.ready(mode)) { std::printf("restart fixture %u: %s\n", mode, f.error.c_str()); check(false, "actual restart source reconstructs"); continue; }
        const auto previous = f.request.resumed->checkpoint(); const auto before = std::filesystem::file_size(f.body());
        auto grant = f.grant("restart-current-" + std::to_string(mode));
        check(grant && grant->restarted() && grant->checkpoint_offset() == previous.offset && grant->checkpoint_ordinal() == previous.ordinal &&
            grant->checkpoint_digest() == previous.prefix_digest && f.security->receive_recovery_current(*grant, now, &f.error),
            "fresh current signed ticket/PoP/local role mints a verification-only grant for the actual latest resumed prefix");
        auto claim = f.request.journal->claim_receive_recovery(*f.security, grant, now, &f.error);
        if (!claim) { std::printf("restart claim: %s\n", f.error.c_str()); check(false, "exact restart claim commits"); continue; }
        check(claim->current(*f.security, now, &f.error) && !f.security->receive_recovery_current(*grant, now, &f.error),
            "atomic restart claim fences the original transaction and departed participant, invalidating the pre-claim grant");
        const auto original = ControlCleanupReceiveHistory::read(f.request.journal, f.request.history->context().session_id, f.request.history->checkpoint().binding.resource, 0, &f.error);
        const auto departed = f.request.journal->resource_history(f.source.session, 64, &f.error);
        check(original && original->recovery_session() == claim->owner().session_id && departed && departed->resource().recovery_session == claim->owner().session_id &&
            departed->resource().effect_pending == (mode == 2), "claim preserves pending old effects and transfers both fences without inventing their original results");
        const auto reread = ControlCleanupReceiveResumeHistory::read(f.request.journal, f.source.session, 0, &f.error);
        check(reread && reread->checkpoint().offset == previous.offset && !reread->available_for_restart() &&
            !f.request.journal->retire(f.source.session, 64, &f.error), "previous participant remains readable evidence but cannot be claimed or ordinarily mutated again");
        auto verifier = f.verify(claim);
        const bool verified = verifier && verifier->run(&f.error);
        if (!verified) std::printf("restart verify: %s\n", f.error.c_str());
        check(verified && verifier->observed_length() == before && std::filesystem::file_size(f.body()) == before && verifier->evidence().size() >= 4 && verifier->evidence()[3] == '4',
            "new read-only handles verify actual parent/body/CRM1 and the later prefix, preserving every unconfirmed suffix");
        if (!verifier) continue;
        check(verifier->cleanup(&f.error) && verifier->cleaned(), "restart verifier independently confirms hash/file/anchor cleanup and ends only its own session");
        if (!verified) continue;
        auto owner = f.resume(verifier);
        if (!owner) { std::printf("restart writer: %s\n", f.error.c_str()); check(false, "independent restarted writer allocates"); continue; }
        FileReceiveOptions options; const auto parent = std::filesystem::path(f.request.history->payload_parent()).u8string(), leaf = std::filesystem::path(f.request.offer.final_leaf).u8string();
        options.directory.assign(parent.begin(), parent.end()); options.name.assign(leaf.begin(), leaf.end()); options.transfer_id = f.request.offer.transfer_id;
        options.size = f.request.offer.size; options.sha256 = f.request.offer.digest; options.allow_resume = true;
        uint64_t offset = 0; FileCleanupObservation cleanup;
        auto receiver = FileReceiver::create_resumed(options, owner, &offset, &f.error, &cleanup);
        if (!receiver) { std::printf("restart adapter: %s\n", f.error.c_str()); check(false, "restarted actual adapter starts"); owner->cleanup(&f.error); continue; }
        check(offset == previous.offset && std::filesystem::file_size(f.body()) == previous.offset,
            "independent fresh writer rechecks the later prefix on its own writable handle before truncating and exposing its exact offset");
        FileReceiveResumeCheckpoint checkpoint; std::string path;
        const bool finished = receiver->write(reinterpret_cast<const uint8_t*>(payload.data() + offset), 2, &f.error) && receiver->checkpoint(checkpoint, &f.error) &&
            receiver->write(reinterpret_cast<const uint8_t*>(payload.data() + offset + 2), payload.size() - offset - 2, &f.error) && receiver->finish(path, &f.error);
        if (!finished) std::printf("restart finish: %s\n", f.error.c_str());
        check(finished && checkpoint.ordinal == previous.ordinal + 1 && checkpoint.offset == previous.offset + 2 && owner->published(),
            "later ordinal, native Write/hash/Flush, full digest and CRF3 publish use the new owner without adopting old handles or hash state");
        receiver.reset(); check(cleanup.retry() && cleanup.status().complete(), "later resumed receiver's native/hash cleanup remains independently retryable");
        std::ifstream input(std::filesystem::path(path), std::ios::binary); const std::string bytes{std::istreambuf_iterator<char>(input), {}};
        check(bytes == payload && std::filesystem::exists(f.metadata()) && !ControlCleanupCoordinator(f.request.journal).prepare(owner->context(), false).error.ok(),
            "actual second recovery publishes exact bytes while preserving old sidecar/tree obligations and ordinary admission blocking");
    }
}
void restart_authority_refusals() {
    RestartFixture f; if (!f.ready()) { check(false, "restart refusal fixture reconstructs"); return; }
    const auto head = f.request.journal->head();
    for (unsigned field = 0; field != 11; ++field) {
        auto r = f.request;
        if (field == 0) r.exited.reset();
        if (field == 1) r.original_exited.reset();
        if (field == 2) r.history = ControlCleanupReceiveHistory::read(r.journal, r.history->context().session_id, r.history->checkpoint().binding.resource, 0, &f.error);
        if (field == 3) { r.resumed = ControlCleanupReceiveResumeHistory::read(r.journal, f.source.session, 2, &f.error); if (r.resumed) r.history = r.resumed->original_history(); }
        if (field == 4) r.offer.generation = f.request.resumed->offer().generation;
        if (field == 5) r.offer.digest[0] ^= 1;
        if (field == 6) r.owner.runtime_id = f.request.resumed->context().runtime_id;
        if (field == 7) ++r.owner.process_created;
        if (field == 8) r.owner.subject = "bob";
        if (field == 9) r.exited = r.original_exited;
        if (field == 10) r.offer.generation = r.history->checkpoint().binding.offer.generation;
        check(!f.grant("invalid-restart-" + std::to_string(field), &r) && !f.error.empty() && f.request.journal->head() == head,
            "missing/foreign exits, substituted history, earlier prefix, reused generation/runtime, changed digest/process/account refuse before claim");
    }
    auto legacy = hello(f.request, "restart-legacy", permissions, "alice", true), no_file = hello(f.request, "restart-no-file", kPermissionClipboard),
        no_clipboard = hello(f.request, "restart-no-clipboard", kPermissionFileTransfer), bad_pop = hello(f.request, "restart-bad-pop"); bad_pop.ticket.proof[0] ^= 1;
    for (const auto* h : {&legacy, &no_file, &no_clipboard, &bad_pop}) check(!f.security->authorize_receive_recovery(f.request, h->value, "127.0.0.1:47003", now, &h->ticket, &f.error),
        "legacy/partial permissions or broken possession proof cannot grant later recovery authority");
    auto grant = f.grant("restart-revocable"); if (!grant) { check(false, "restart revocable grant mints"); return; }
    f.security->set_default_permissions(kPermissionFileTransfer);
    check(grant && !f.security->receive_recovery_current(*grant, now, &f.error) && !f.request.journal->claim_receive_recovery(*f.security, grant, now, &f.error),
        "current local capability narrowing invalidates the sealed later-generation grant before any claim or file open");
    f.security->set_default_permissions(permissions); ++f.policy->value.serial; f.policy->value.scopes[0].revision.fill(10); f.policy->write();
    check(!f.security->receive_recovery_current(*grant, now, &f.error) && f.request.journal->head() == head,
        "actual signed role revision advance invalidates the later grant without modifying either old transaction");
    for (unsigned mode : {1u, 5u}) {
        RestartFixture published; const bool ready = published.ready(mode);
        check(ready && !published.grant("restart-published-" + std::to_string(mode)) && !published.error.empty(),
            "published or publication-attempted predecessor requires separate namespace adjudication and cannot enter truncation recovery");
    }
}
void restart_claim_faults() {
    for (auto point : {ControlCleanupWritePoint::Staged, ControlCleanupWritePoint::Written, ControlCleanupWritePoint::Flushed, ControlCleanupWritePoint::Published}) {
        bool armed = false; ControlCleanupJournalOptions options; options.write_checkpoint = [&](auto actual) { if (armed && actual == point) { armed = false; return false; } return true; };
        RestartFixture f; if (!f.ready(0, options)) { check(false, "restart claim-fault fixture reconstructs"); continue; }
        auto grant = f.grant("restart-claim-fault"); const auto before = f.request.journal->sequence(); armed = true;
        check(!f.request.journal->claim_receive_recovery(*f.security, grant, now, &f.error) && f.request.journal->sequence() == before,
            "failed restart claim confirmation returns no read/write/native authority");
        if (point != ControlCleanupWritePoint::Published) check(bool(f.request.journal->claim_receive_recovery(*f.security, grant, now, &f.error)),
            "unpublished restart claim retries the identical sealed grant at the unchanged original chain point");
        else {
            check(f.request.journal->reconcile(&f.error) && !f.request.journal->claim_receive_recovery(*f.security, grant, now, &f.error),
                "published unacknowledged restart claim replays both fences and cannot be issued again");
            const auto old = ControlCleanupReceiveResumeHistory::read(f.request.journal, f.source.session, 0, &f.error);
            check(old && !old->available_for_restart() && std::filesystem::file_size(f.body()) == 20,
                "lost claim acknowledgment preserves readable old evidence and every original byte without a replacement owner seal");
        }
    }
    RestartFixture f; if (!f.ready()) { check(false, "restart claim race fixture reconstructs"); return; }
    auto other = f.request; other.owner.session_id = generate_control_cleanup_id(); other.owner.runtime_id = generate_control_cleanup_id(); ++other.owner.connection_id; other.offer.generation = generate_control_cleanup_id();
    const auto first = f.grant("restart-race-first"), second = f.grant("restart-race-second", &other); const auto before = f.request.journal->sequence();
    std::shared_ptr<ControlCleanupReceiveRecoveryClaim> a, b; std::string ea, eb;
    std::thread ta([&] { a = f.request.journal->claim_receive_recovery(*f.security, first, now, &ea); }), tb([&] { b = f.request.journal->claim_receive_recovery(*f.security, second, now, &eb); }); ta.join(); tb.join();
    check(bool(a) != bool(b) && f.request.journal->sequence() == before + 1 && (a ? a : b)->current(*f.security, now, &f.error),
        "two fresh later-generation grants race on the original writer and exactly one atomic claimant receives authority");
}
void restart_actual_revalidation() {
    for (unsigned change = 0; change != 5; ++change) {
        RestartFixture f; if (!f.ready()) { check(false, "restart changed-file fixture reconstructs"); continue; }
        const auto claim = f.claim("restart-change-" + std::to_string(change)); auto verifier = f.verify(claim);
        if (!verifier) { std::printf("restart changed allocate: %s\n", f.error.c_str()); check(false, "restart changed-file verifier allocates"); continue; }
        if (change == 4 && (!verifier->run(&f.error) || !verifier->cleanup(&f.error))) { check(false, "restart pre-change verifier completes"); continue; }
        if (change == 0 || change == 4) { std::fstream out(f.body(), std::ios::in | std::ios::out | std::ios::binary); out.seekp(16); out.put('X'); }
        if (change == 1) std::filesystem::resize_file(f.body(), 17);
        if (change == 2) { std::fstream out(f.metadata(), std::ios::in | std::ios::out | std::ios::binary); out.put('X'); }
        if (change == 3 && !CreateHardLinkW((f.body().wstring() + L".other").c_str(), f.body().c_str(), nullptr)) { check(false, "restart own linked-file fixture creates"); continue; }
        const auto length = std::filesystem::file_size(f.body());
        if (change != 4) {
            check(!verifier->run(&f.error) && !verifier->verified() && verifier->evidence().empty(),
                "actual later-prefix bytes beyond the original checkpoint, short file, changed CRM1 or hardlink refuse read-only verification");
            check(verifier->cleanup(&f.error) && std::filesystem::file_size(f.body()) == length,
                "failed later verifier closes its own handles/hash without truncating the old data or clearing its obligations");
        } else {
            auto owner = f.resume(verifier);
            check(owner && !owner->start(&f.error) && owner->offset() == 0 && std::filesystem::file_size(f.body()) == length,
                "stale completed verifier proof cannot authorize truncation after actual later-prefix bytes change");
            check(owner && owner->cleanup(&f.error), "rejected restarted writer independently closes all of its new native/hash owners");
        }
    }
    for (unsigned fault : {2u, 13u, 21u}) {
        bool armed = false; unsigned calls = 0; RestartFixture f; ControlCleanupJournalOptions options;
        options.write_checkpoint = [&](auto point) { if (armed && point == ControlCleanupWritePoint::Published && ++calls == fault) { armed = false; f.security->set_default_permissions(kPermissionFileTransfer); } return true; };
        if (!f.ready(0, options)) { check(false, "restart post-intent authority fixture reconstructs"); continue; }
        auto claim = f.claim("restart-post-intent"); auto verifier = f.verify(claim); armed = true;
        check(verifier && !verifier->run(&f.error) && calls == fault && !verifier->verified(),
            "authority narrowing during native Open/hash/prefix-confirmation Intent persistence refuses actual ordinary submission");
        check(verifier && verifier->cleanup(&f.error) && std::filesystem::file_size(f.body()) == 20,
            "same verifier reconciles NotSubmitted and closes actual cleanup owners after ordinary authority is revoked");
    }
}
