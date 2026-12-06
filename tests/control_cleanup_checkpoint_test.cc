#include "control_cleanup_receive_fixture.h"

namespace {
using namespace chast_test_receive;
using Bytes = std::vector<uint8_t>;
int failures = 0;
void check(bool v, const char* text) { std::printf("%s %s\n", v ? "PASS" : "FAIL", text); if (!v) ++failures; }
bool tag(const Bytes& b, const char* value) { return b.size() >= 4 && std::equal(b.begin(), b.begin() + 4, value); }
std::array<uint8_t, 32> digest(const std::string& bytes) {
    std::array<uint8_t, 32> out{}; SHA256(reinterpret_cast<const uint8_t*>(bytes.data()), bytes.size(), out.data()); return out;
}
bool write(const std::shared_ptr<Receive>& r, const std::string& bytes) {
    std::string error; return r->receiver && r->receiver->write(reinterpret_cast<const uint8_t*>(bytes.data()), bytes.size(), &error);
}
std::shared_ptr<Receive> receive(Fixture& f, const std::string& payload = "original checkpoint payload", FileObjectApiProvider api = {},
    const std::function<void(FileReceiveObserver&)>& adjust = {}, uint32_t transfer = 71) {
    return f.receive(payload, transfer, std::move(api), {}, adjust, true, true);
}
void actual_checkpoints() {
    Fixture f; const std::string payload = "original checkpoint payload"; auto r = receive(f, payload);
    if (!r->receiver) { check(false, "original checkpoint receiver creates"); return; }
    FileReceiveCheckpoint empty, first, second, duplicate; std::string error, final; Bytes receipt, native;
    check(r->receiver->checkpoint(empty, &error) && empty.ordinal == 1 && empty.offset == 0 && empty.prefix_digest == digest("") && r->flushes == 1,
        "empty original prefix is hash-cloned and confirmed only after its original native Flush");
    check(write(r, payload.substr(0, 7)) && r->receiver->checkpoint(first, &error) && first.ordinal == 2 && first.offset == 7 &&
        first.prefix_digest == digest(payload.substr(0, 7)) && first.flush_sequence > empty.flush_sequence && r->flushes == 2 &&
        r->file->checkpoint_evidence(first, native) && tag(native, "CPF1") && r->journal->checkpoint_evidence(first, receipt) && tag(receipt, "CCP1"),
        "checkpoint binds the actual original file identity, preparation, native Flush sequence, offset and cloned prefix digest");
    const auto sequence = f.journal->sequence(); const auto original_receipt = receipt;
    check(r->receiver->checkpoint(duplicate, &error) && duplicate == first && f.journal->sequence() == sequence && r->flushes == 2 &&
        r->journal->checkpoint_evidence(first, receipt) && receipt == original_receipt,
        "repeating the same confirmed offset returns its immutable original observation without another Flush or journal record");
    check(write(r, payload.substr(7, 8)) && r->receiver->checkpoint(second, &error) && second.ordinal == 3 && second.offset == 15 &&
        second.prefix_digest == digest(payload.substr(0, 15)) && second.flush_sequence > first.flush_sequence,
        "later checkpoints extend the original hash state and preserve a strictly increasing prefix and native sequence");
    const auto sessions = f.journal->sessions(); bool logical = false;
    for (const auto& resource : sessions[0].resources) if (resource.id == r->observer.binding.resource)
        logical = resource.effect_sequence == 4 && tag(resource.effect_intent, "CCI1") && tag(resource.effect_result, "CCR1");
    check(logical && write(r, payload.substr(15)) && r->receiver->finish(final, &error) && r->flushes == 4 && r->publishes == 1,
        "sidecar plus multiple checkpoint confirmations leave the live hash intact and place the final digest at the next original sequence");
    if (final.empty()) return;
    const auto copied = f.base / "checkpoint-copy.bin"; const bool copied_ok = CopyFileW(std::filesystem::path(final).c_str(), copied.c_str(), TRUE) != FALSE;
    std::ifstream input(copied, std::ios::binary); const std::string actual{std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()}; input.close();
    f.life->publication_closed = false; f.stop();
    check(copied_ok && actual == payload && wait_original([&] { return r->journal->verified(); }) && !r->file->verified() && !r->deletes &&
        r->journal->checkpoint_evidence(first, receipt) && receipt == original_receipt,
        "checkpoint receipt is evidence only and original receiver exit cannot delete either native resource while publication is held");
    f.life->publication_closed = true;
    check(f.finish() && r->cleanup.complete() && r->deletes == 1 && r->closes == 1 && r->metadata_deletes == 1 && r->metadata_closes == 1,
        "all original checkpoint observations retire with separate body/sidecar cleanup and no replay of Flush or writing");
    bool terminal = false;
    const auto completed_sessions = f.journal->sessions();
    for (const auto& resource : completed_sessions[0].resources) if (resource.id == r->observer.binding.resource)
        terminal = resource.effect_sequence == 5 && tag(resource.retirement_evidence, "CRT3");
    check(terminal, "CRT3 retains the checkpoint chain and original logical exit independently of native closure");
}
void false_confirmation() {
    Fixture f; auto r = receive(f, "original checkpoint payload", {}, [](auto& o) { o.confirm_checkpoint = [](const auto&, auto) { return true; }; });
    FileReceiveCheckpoint out; std::string error; Bytes proof;
    const bool rejected = write(r, "original") && !r->receiver->checkpoint(out, &error);
    const auto observed = r->receiver ? r->receiver->observe_receive_calls().status() : FileReceiveCallStatus{};
    check(rejected && !out.ordinal && observed.checkpoint && observed.checkpoint->flush_sequence && r->flushes == 1 &&
        !r->journal->checkpoint_evidence(*observed.checkpoint, proof) && !r->journal->write_authorized() && !write(r, "x") && !r->publishes,
        "a callback claiming checkpoint success cannot publish a receipt or keep native body admission open without the original durable confirmation");
    check(f.finish() && r->cleanup.complete() && r->writes == 1 && r->flushes == 1 && r->metadata_flushes == 1,
        "false checkpoint confirmation preserves the original unconfirmed observation and retires without repeating native Flush");
}
void substituted_observation(unsigned field) {
    Fixture f; auto r = receive(f, "original checkpoint payload", {}, [field](auto& o) {
        const auto confirm = o.confirm_checkpoint; o.confirm_checkpoint = [field, confirm](const auto& original, auto error) {
            auto changed = original;
            if (field == 0) changed.prefix_digest[0] ^= 1;
            if (field == 1) ++changed.offset;
            if (field == 2) ++changed.flush_sequence;
            if (field == 3) ++changed.ordinal;
            if (field == 4) ++changed.binding.offer.transfer_id;
            return confirm(changed, error);
        };
    });
    FileReceiveCheckpoint out; std::string error;
    check(write(r, "original") && !r->receiver->checkpoint(out, &error) && !out.ordinal && r->flushes == 1 && !r->journal->write_authorized(),
        "checkpoint confirmation rejects changed digest, offset, native sequence, ordinal or original transfer binding");
    check(f.finish() && r->cleanup.complete() && r->writes == 1 && r->flushes == 1 && !r->publishes,
        "a substituted checkpoint cannot replace the original observation and its failed call has a finite original cleanup path");
}
void native_cursor_rejection(bool reading) {
    Fixture f; auto calls = std::make_shared<std::atomic<unsigned>>(0);
    auto r = receive(f, "original checkpoint payload", [calls](const auto& i) -> std::optional<FileObjectResult> {
        if (i.api == FileObjectApi::Read || i.api == FileObjectApi::Seek) ++*calls; return {};
    });
    FileReceiveCheckpoint checkpoint; std::string error; uint8_t byte = 0; size_t count = 0;
    const bool prepared = write(r, "original") && r->receiver->checkpoint(checkpoint, &error);
    const bool rejected = r->backend && (reading ? !r->backend->read({&byte, 1}, count, &error) : !r->backend->seek(0, &error));
    check(prepared && rejected && !calls->load() && !count,
        "native observed payload forbids Read/Seek before the API so a checkpoint cannot pair the live hash with a rewritten cursor");
    check(f.finish() && r->cleanup.complete() && r->writes == 1 && r->flushes == 1,
        "the denied cursor operation retains its original NotSubmitted sequence and retires without replay");
}
void unobserved_write() {
    Fixture f; auto r = receive(f); std::string error; size_t count = 0; const std::string extra = "unobserved";
    FileReceiveCheckpoint out;
    check(r->backend && r->backend->write({reinterpret_cast<const uint8_t*>(extra.data()), extra.size()}, count, &error) &&
        !r->receiver->checkpoint(out, &error) && !out.ordinal && r->flushes == 1 && r->receiver->received() == 0,
        "an independently advanced native file position cannot be confirmed as the receiver's empty original prefix");
    check(f.finish() && r->cleanup.complete() && !r->publishes && r->writes == 1 && r->flushes == 1,
        "native/receiver offset disagreement closes admission and leaves only the original cleanup obligations");
}
void codec_and_original_binding() {
    Fixture f; auto r = receive(f), other = receive(f, "original checkpoint payload", {}, {}, 72);
    FileReceiveCheckpoint checkpoint; std::string error; Bytes proof, encoded;
    check(write(r, "original") && r->receiver->checkpoint(checkpoint, &error) && encode_file_receive_checkpoint(checkpoint, encoded, &error) && tag(encoded, "CRK1"),
        "checkpoint codec contains the complete original offer/receiver/barrier and exact prefix observation");
    auto invalid = checkpoint; invalid.ordinal = kMaxReceiveCheckpoints + 1;
    const bool ordinal = !encode_file_receive_checkpoint(invalid, encoded, &error) && encoded.empty();
    invalid = checkpoint; invalid.offset = invalid.binding.offer.size + 1;
    const bool offset = !encode_file_receive_checkpoint(invalid, encoded, &error) && encoded.empty();
    invalid = checkpoint; invalid.flush_sequence = 0;
    check(ordinal && offset && !encode_file_receive_checkpoint(invalid, encoded, &error) && encoded.empty(),
        "checkpoint codec refuses over-capacity ordinals, out-of-offer offsets and unconfirmed native Flush without partial output");
    check(other->receiver && !other->journal->confirm_checkpoint(checkpoint, r->file, &error) &&
        !other->journal->checkpoint_evidence(checkpoint, proof) && proof.empty() && other->journal->write_authorized(),
        "a receipt from another original receiver cannot transfer checkpoint authority or close the unrelated receiver's admission");
    check(f.finish() && r->cleanup.complete() && other->cleanup.complete(), "unrelated original receivers retain independent cleanup and checkpoint chains");
}
void acknowledgement_loss(ControlCleanupWritePoint point, unsigned fail_at) {
    auto enabled = std::make_shared<std::atomic<bool>>(false), reached = std::make_shared<std::atomic<bool>>(false);
    auto count = std::make_shared<std::atomic<unsigned>>(0);
    ControlCleanupJournalOptions options; options.write_checkpoint = [enabled, reached, count, point, fail_at](auto at) {
        if (!enabled->load()) return true; if (at == point && count->fetch_add(1) + 1 == fail_at) reached->store(true); return !reached->load();
    };
    Fixture f(options); auto r = receive(f); FileReceiveCheckpoint out; std::string error;
    const bool wrote = write(r, "original"); enabled->store(true);
    check(wrote && !r->receiver->checkpoint(out, &error) && !out.ordinal && reached->load() &&
        r->flushes == unsigned(fail_at != 1) && !r->journal->write_authorized() && !r->publishes && !write(r, "x"),
        "lost Flush intent/result or checkpoint intent/result acknowledgement returns no receipt and closes further receive admission");
    const auto observed = r->receiver->observe_receive_calls().status(); const auto flushes = r->flushes.load(); enabled->store(false);
    const bool completed = f.finish(); Bytes proof;
    const bool receipt = observed.checkpoint && r->journal->checkpoint_evidence(*observed.checkpoint, proof);
    check(completed && r->cleanup.complete() && r->flushes == flushes && r->writes == 1 && r->metadata_flushes == 1 &&
        receipt == (fail_at >= 3) && r->deletes == 1 && r->closes == 1 && !r->publishes,
        "cleanup reconciles only cached original logical/native observations and does not replay Flush or synthesize a prefix whose confirmation never ran");
}
void held_flush() {
    Fixture f; auto entered = std::make_shared<std::atomic<bool>>(false), release = std::make_shared<std::atomic<bool>>(false);
    auto r = receive(f, "original checkpoint payload", [entered, release](const auto& i) -> std::optional<FileObjectResult> {
        if (i.api == FileObjectApi::Flush) { entered->store(true); while (!release->load()) std::this_thread::sleep_for(std::chrono::milliseconds(1)); } return {};
    });
    if (!write(r, "original")) { check(false, "held checkpoint receiver writes"); return; }
    FileReceiveCheckpoint out; std::atomic<bool> success{false};
    std::thread worker([&] { std::string error; success = r->receiver->checkpoint(out, &error); });
    const bool started = wait_original([&] { return entered->load(); }); f.stop();
    check(started && !r->receiver->observe_receive_calls().status().calls_drained && !r->journal->verified() && !r->file->verified() && !r->deletes,
        "retirement stays nonblocking while an original checkpoint Flush is in flight and cannot invent original call exit");
    release->store(true); worker.join();
    check(!success && !out.ordinal && f.finish() && r->cleanup.complete() && r->flushes == 1 && r->writes == 1 && !r->publishes,
        "a late original Flush return after retirement closes the call without issuing a checkpoint receipt or replaying the operation");
}
void final_digest_loss(ControlCleanupWritePoint point) {
    auto enabled = std::make_shared<std::atomic<bool>>(false), reached = std::make_shared<std::atomic<bool>>(false);
    ControlCleanupJournalOptions options; options.write_checkpoint = [enabled, reached, point](auto at) {
        if (enabled->load() && at == point) reached->store(true); return !reached->load();
    };
    Fixture f(options); auto r = receive(f, "original checkpoint payload", {}, [enabled](auto& o) {
        const auto confirm = o.confirm_digest; o.confirm_digest = [enabled, confirm](auto size, const auto& digest, auto error) {
            enabled->store(true); return confirm(size, digest, error);
        };
    });
    FileReceiveCheckpoint first, second; std::string error, final;
    check(write(r, "original") && r->receiver->checkpoint(first, &error) && write(r, " checkpoint payload") &&
        r->receiver->checkpoint(second, &error) && !r->receiver->finish(final, &error) && reached->load() && r->flushes == 2 && !r->publishes,
        "final digest acknowledgement loss after multiple checkpoints cannot authorize the final Flush or publication");
    enabled->store(false); reached->store(false);
    check(f.finish() && r->cleanup.complete() && r->flushes == 2 && r->writes == 2 && !r->publishes,
        "original final digest uses the next dynamic receiver sequence and reconciles without changing prior checkpoint evidence");
}
void native_flush_failure() {
    Fixture f; auto r = receive(f, "original checkpoint payload", [](const auto& i) -> std::optional<FileObjectResult> {
        if (i.api != FileObjectApi::Flush) return {};
        FileObjectResult result; result.sequence = i.sequence; result.api = i.api; result.handle = i.handle;
        result.executed = 1; result.errors[0] = ERROR_GEN_FAILURE; return result;
    });
    FileReceiveCheckpoint out; std::string error; Bytes evidence;
    const bool refused = write(r, "original") && !r->receiver->checkpoint(out, &error);
    const auto status = r->receiver ? r->receiver->observe_receive_calls().status() : FileReceiveCallStatus{};
    check(refused && !out.ordinal && !error.empty() && status.checkpoint && !status.checkpoint->flush_sequence && r->flushes == 1 &&
        !r->journal->checkpoint_evidence(*status.checkpoint, evidence),
        "an actually observed failed native Flush preserves its error and never becomes a confirmed prefix checkpoint");
    check(f.finish() && r->cleanup.complete() && r->flushes == 1 && r->writes == 1 && !r->publishes,
        "known failed Flush retires the original resources without retrying Flush or losing the failed-call observation");
}
void terminal_loss(ControlCleanupWritePoint point, unsigned fail_at) {
    auto enabled = std::make_shared<std::atomic<bool>>(false), reached = std::make_shared<std::atomic<bool>>(false);
    auto count = std::make_shared<std::atomic<unsigned>>(0);
    ControlCleanupJournalOptions options; options.write_checkpoint = [enabled, reached, count, point, fail_at](auto at) {
        if (!enabled->load()) return true; if (at == point && count->fetch_add(1) + 1 == fail_at) reached->store(true); return !reached->load();
    };
    Fixture f(options); auto r = receive(f); FileReceiveCheckpoint checkpoint; std::string error, path; Bytes receipt;
    if (!write(r, "original checkpoint payload") || !r->receiver->checkpoint(checkpoint, &error) || !r->receiver->finish(path, &error)) {
        check(false, "checkpoint terminal fault fixture finishes"); return;
    }
    const bool confirmed = r->journal->checkpoint_evidence(checkpoint, receipt); const auto original = receipt;
    f.life->retired = true; r->journal->close_admission(); enabled->store(true);
    check(confirmed && !r->journal->poll(&error) && reached->load() && !r->journal->verified() &&
        !r->backend->cleanup().complete() && !r->deletes && std::filesystem::exists(path),
        "lost CRT3 Retire/Verify acknowledgement cannot substitute for original logical exit or authorize native deletion");
    enabled->store(false);
    check(f.finish() && r->journal->verified() && r->cleanup.complete() && r->journal->checkpoint_evidence(checkpoint, receipt) && receipt == original &&
        r->flushes == 2 && r->writes == 1 && r->publishes == 1 && r->deletes == 1 && r->metadata_deletes == 1,
        "CRT3 reconciliation preserves the exact original checkpoint receipt and never repeats Flush, publication or native retirement");
}
}
int main() {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    actual_checkpoints(); false_confirmation(); codec_and_original_binding(); unobserved_write(); held_flush(); native_flush_failure();
    native_cursor_rejection(false); native_cursor_rejection(true);
    for (unsigned field = 0; field != 5; ++field) substituted_observation(field);
    for (const auto point : {ControlCleanupWritePoint::Written, ControlCleanupWritePoint::Published}) {
        for (unsigned fail_at = 1; fail_at != 5; ++fail_at) acknowledgement_loss(point, fail_at);
        final_digest_loss(point);
        for (unsigned fail_at = 1; fail_at != 3; ++fail_at) terminal_loss(point, fail_at);
    }
    return failures ? 1 : 0;
}
