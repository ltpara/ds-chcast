// Included inside the recovery fixture's anonymous namespace. Every native
// mutation here is confined to that fixture's isolated directory and child.
std::shared_ptr<ControlCleanupReceiveResume> publication_owner(RecoveryFixture& f, std::function<int64_t()> clock = [] { return now; }) {
    const auto verifier = completed_verifier(f);
    const auto grant = verifier ? resume_grant(f, verifier, resumed_request(f), "publication-owner") : nullptr;
    const auto claim = grant ? f.request.journal->claim_receive_resume(*f.security, grant, now, &f.error) : nullptr;
    return claim ? ControlCleanupReceiveResume::allocate(claim, f.security, std::move(clock), &f.error) : nullptr;
}
std::filesystem::path original_body(const RecoveryFixture& f) {
    return std::filesystem::path(f.request.history->payload_parent()) / f.request.history->payload_leaf();
}
std::filesystem::path final_body(const RecoveryFixture& f) {
    return std::filesystem::path(f.request.history->payload_parent()) / f.request.offer.final_leaf;
}
FileReceiveOptions resumed_options(const RecoveryFixture& f) {
    FileReceiveOptions options;
    const auto parent = std::filesystem::path(f.request.history->payload_parent()).u8string(); options.directory.assign(parent.begin(), parent.end());
    const auto name = std::filesystem::path(f.request.offer.final_leaf).u8string(); options.name.assign(name.begin(), name.end());
    options.transfer_id = f.request.offer.transfer_id; options.size = f.request.offer.size; options.sha256 = f.request.offer.digest; options.allow_resume = true;
    return options;
}
bool finish_resume(const std::shared_ptr<ControlCleanupReceiveResume>& owner, std::string* error) {
    return owner && owner->start(error) && owner->write(13, {reinterpret_cast<const uint8_t*>(payload.data() + 13), payload.size() - 13}, error) && owner->finish(error);
}
void resumed_receiver_publication() {
    RecoveryFixture f; if (!f.ready()) { check(false, "publication adapter fixture reconstructs"); return; }
    { std::ofstream out(original_body(f), std::ios::binary | std::ios::app); out << "tail"; }
    auto owner = publication_owner(f); if (!owner) { check(false, "publication adapter actual sealed owner allocates"); return; }
    auto options = resumed_options(f); uint64_t offset = UINT64_MAX; FileCleanupObservation cleanup;
    for (unsigned mismatch = 0; mismatch != 5; ++mismatch) {
        auto wrong = options;
        if (!mismatch) ++wrong.transfer_id;
        if (mismatch == 1) wrong.name += ".different";
        if (mismatch == 2) wrong.directory += "-different";
        if (mismatch == 3) wrong.allow_resume = false;
        if (mismatch == 4) wrong.overwrite = true;
        check(!FileReceiver::create_resumed(wrong, owner, &offset, &f.error) && !f.error.empty() && offset == 0 && std::filesystem::file_size(original_body(f)) == 17,
            "adapter rejects changed offer/parent/resume/replacement before binding or native mutation");
    }
    auto receiver = FileReceiver::create_resumed(options, owner, &offset, &f.error, &cleanup);
    if (!receiver) { std::printf("adapter: %s\n", f.error.c_str()); check(false, "actual resumed adapter starts"); owner->cleanup(&f.error); return; }
    check(receiver->resumed() && offset == 13 && receiver->received() == 13 && std::filesystem::file_size(original_body(f)) == 13,
        "adapter exposes only the actual rehashed/truncated/flushed offset without a second hash owner");
    check(!FileReceiver::create_resumed(options, owner, &offset, &f.error), "the same actual resume owner cannot bind a second transport receiver");
    check(receiver->write(reinterpret_cast<const uint8_t*>(payload.data() + 13), 3, &f.error), "adapter delegates its exact contiguous native suffix");
    FileReceiveResumeCheckpoint checkpoint; FileReceiveCheckpoint legacy;
    check(receiver->checkpoint(checkpoint, &f.error) && checkpoint.offset == 16 && checkpoint.offer == owner->offer() && !checkpoint.evidence.empty() &&
        !receiver->checkpoint(legacy, &f.error), "adapter uses the new durable checkpoint and refuses to impersonate the original barrier checkpoint");
    std::string path;
    const bool finished = receiver->write(reinterpret_cast<const uint8_t*>(payload.data() + 16), payload.size() - 16, &f.error) && receiver->finish(path, &f.error);
    if (!finished) std::printf("adapter finish: %s\n", f.error.c_str());
    check(finished && owner->published() && !owner->publication_evidence().empty() && std::filesystem::path(path) == final_body(f) &&
        std::filesystem::exists(final_body(f)) && !std::filesystem::exists(original_body(f)), "actual full digest and no-replacement Rename plus CRF3 confirmation precede successful transport publication");
    receiver.reset(); owner.reset();
    const auto status = cleanup.status();
    check(status.complete() && status.disposition == FileCleanupDisposition::Published && status.calls_drained && cleanup.retry(),
        "caller release preserves the separately confirmed native/hash cleanup observation");
    std::ifstream input(final_body(f), std::ios::binary); const std::string actual{std::istreambuf_iterator<char>(input), {}};
    check(actual == payload && std::filesystem::exists(std::filesystem::path(f.request.history->sidecar_parent()) / f.request.history->sidecar_leaf()),
        "publication preserves exact bytes and original CRM1 for later original-tree adjudication");
    const auto sessions = f.request.journal->sessions();
    const auto old = std::find_if(sessions.begin(), sessions.end(), [&](const auto& s) { return s.context == f.request.history->context(); });
    check(old != sessions.end() && old->outstanding() && !old->ended, "resumed transport cleanup cannot settle the original producer tree");
}
void resumed_publication_faults() {
    for (unsigned fault : {1u, 2u, 3u, 4u}) {
        bool armed = false; unsigned calls = 0; ControlCleanupJournalOptions options;
        options.write_checkpoint = [&](auto point) { if (armed && point == ControlCleanupWritePoint::Published && ++calls == fault) { armed = false; return false; } return true; };
        RecoveryFixture f; if (!f.ready(options)) { check(false, "publication lost-ACK fixture reconstructs"); continue; }
        DWORD before = 0, after = 0; GetProcessHandleCount(GetCurrentProcess(), &before);
        auto owner = publication_owner(f);
        if (!finish_resume(owner, &f.error)) { check(false, "publication lost-ACK full native digest completes"); if (owner) owner->cleanup(&f.error); continue; }
        std::string path = "must-clear"; armed = true;
        check(!owner->publish(path, &f.error) && calls == fault && path.empty() && !owner->published() && owner->publication_evidence().empty(),
            "lost Rename intent/result or CRF3 intent/result confirmation exposes no successful publication path");
        const bool renamed = fault > 1;
        check(std::filesystem::exists(final_body(f)) == renamed && std::filesystem::exists(original_body(f)) != renamed,
            "actual disk name distinguishes an unsubmitted Rename from an already executed unconfirmed Rename");
        const auto count = calls;
        check(!owner->publish(path, &f.error) && path.empty() && count == calls, "uncertain publication refuses another native Rename");
        const bool cleaned = owner->cleanup(&f.error); if (!cleaned) std::printf("publish cleanup %u: %s\n", fault, f.error.c_str());
        GetProcessHandleCount(GetCurrentProcess(), &after);
        check(cleaned && before == after && owner->cleanup_status().complete() &&
            owner->cleanup_status().disposition == (renamed ? FileCleanupDisposition::Published : FileCleanupDisposition::ResumePreserved),
            "the same owner reconciles its original return, closes all native resources and reports actual disposition independently of the lost success ACK");
    }
}
void resumed_publication_refusals() {
    for (unsigned refusal = 0; refusal != 4; ++refusal) {
        RecoveryFixture f; if (!f.ready()) { check(false, "publication refusal fixture reconstructs"); continue; }
        int64_t clock = now; bool cancelled = false; auto owner = publication_owner(f, [&] { return clock; });
        if (!owner || !owner->bind_receiver(owner->offer(), original_body(f).parent_path(), [&] { return cancelled; }, &f.error) || !owner->start(&f.error)) {
            check(false, "publication refusal native owner starts"); if (owner) owner->cleanup(&f.error); continue;
        }
        if (refusal && (!owner->write(13, {reinterpret_cast<const uint8_t*>(payload.data() + 13), payload.size() - 13}, &f.error) || !owner->finish(&f.error))) {
            check(false, "publication refusal exact full digest confirms"); owner->cleanup(&f.error); continue;
        }
        if (refusal == 1) clock += 60;
        if (refusal == 2) cancelled = true;
        if (refusal == 3) { std::ofstream out(final_body(f), std::ios::binary); out << "keep-existing"; }
        std::string path;
        check(!owner->publish(path, &f.error) && path.empty() && !f.error.empty() && !owner->published() && std::filesystem::exists(original_body(f)),
            "missing full digest, expiry, cancellation or occupied final name cannot publish or overwrite");
        check(owner->cleanup(&f.error), "refused publication still independently closes its actual native/hash owners");
        if (refusal == 3) { std::ifstream in(final_body(f)); std::string actual; in >> actual; check(actual == "keep-existing", "no-replacement publication leaves an existing final file untouched"); }
    }
}
void retirement_confirmation_retries() {
    for (bool resumed : {false, true}) for (const auto point : {ControlCleanupWritePoint::Staged, ControlCleanupWritePoint::Written, ControlCleanupWritePoint::Flushed, ControlCleanupWritePoint::Published}) {
        bool armed = false; ControlCleanupJournalOptions options;
        options.write_checkpoint = [&](auto actual) { if (armed && actual == point) { armed = false; return false; } return true; };
        RecoveryFixture f; if (!f.ready(options)) { check(false, "retirement ACK fixture reconstructs"); continue; }
        auto verifier = resumed ? completed_verifier(f) : ControlCleanupReceiveVerification::allocate(f.claim("retire-first-ack"), f.security, [] { return now; }, &f.error);
        std::shared_ptr<ControlCleanupReceiveResume> owner;
        if (resumed) {
            const auto grant = verifier ? resume_grant(f, verifier, resumed_request(f), "retire-resume-ack") : nullptr;
            const auto claim = grant ? f.request.journal->claim_receive_resume(*f.security, grant, now, &f.error) : nullptr;
            owner = claim ? ControlCleanupReceiveResume::allocate(claim, f.security, [] { return now; }, &f.error) : nullptr;
        }
        if (resumed ? !owner || !owner->start(&f.error) : !verifier || !verifier->run(&f.error)) {
            check(false, "retirement ACK native owner runs"); if (owner) owner->cleanup(&f.error); if (verifier) verifier->cleanup(&f.error); continue;
        }
        armed = true;
        check(resumed ? !owner->cleanup(&f.error) && !owner->cleaned() : !verifier->cleanup(&f.error) && !verifier->cleaned(),
            "the first Retire write failure cannot claim completed cleanup");
        const bool cleaned = resumed ? owner->cleanup(&f.error) : verifier->cleanup(&f.error);
        if (!cleaned) std::printf("Retire retry: %s\n", f.error.c_str());
        check(cleaned && (resumed ? owner->cleaned() : verifier->cleaned()), "retry reconciles exact Open/Retiring state and never duplicates an already durable Retire");
    }
}
void resumed_intent_cancellation() {
    for (unsigned phase = 0; phase != 3; ++phase) {
        bool armed = false, cancelled = false; unsigned calls = 0; ControlCleanupJournalOptions options;
        const unsigned target = phase ? 1 : 23;
        options.write_checkpoint = [&](auto point) { if (armed && point == ControlCleanupWritePoint::Published && ++calls == target) { cancelled = true; armed = false; } return true; };
        RecoveryFixture f; if (!f.ready(options)) { check(false, "intent cancellation fixture reconstructs"); continue; }
        { std::ofstream out(original_body(f), std::ios::binary | std::ios::app); out << "tail"; }
        auto owner = publication_owner(f);
        if (!owner || !owner->bind_receiver(owner->offer(), original_body(f).parent_path(), [&] { return cancelled; }, &f.error)) { check(false, "intent cancellation owner binds"); continue; }
        if (phase && !owner->start(&f.error)) { check(false, "intent cancellation owner starts"); owner->cleanup(&f.error); continue; }
        if (phase == 2 && (!owner->write(13, {reinterpret_cast<const uint8_t*>(payload.data() + 13), payload.size() - 13}, &f.error) || !owner->finish(&f.error))) {
            check(false, "intent cancellation digest confirms"); owner->cleanup(&f.error); continue;
        }
        armed = true; std::string path;
        const bool result = !phase ? owner->start(&f.error) : phase == 1 ? owner->write(13, {reinterpret_cast<const uint8_t*>(payload.data() + 13), payload.size() - 13}, &f.error) : owner->publish(path, &f.error);
        check(!result && cancelled && calls == target && path.empty() && !std::filesystem::exists(final_body(f)) &&
            std::filesystem::file_size(original_body(f)) == (!phase ? 17 : phase == 1 ? 13 : payload.size()),
            "cancellation during durable Truncate/Write/Rename Intent is rechecked before submitting the native mutation");
        check(owner->cleanup(&f.error), "cancelled post-Intent operation reconciles NotSubmitted and cleans the original owner without needing ordinary permission");
    }
}
