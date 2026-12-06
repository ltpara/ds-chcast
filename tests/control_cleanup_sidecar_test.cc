#include "control_cleanup_receive_fixture.h"

namespace {
using namespace chast;
using namespace chast_test_receive;
int failures = 0;
void check(bool v, const char* text) { std::printf("%s %s\n", v ? "PASS" : "FAIL", text); if (!v) ++failures; }
bool tag(const std::vector<uint8_t>& b, const char* value) { return b.size() >= 4 && std::equal(b.begin(), b.begin() + 4, value); }
std::shared_ptr<Receive> receive(Fixture& f, FileObjectApiProvider sidecar = {}, const std::function<void(FileReceiveObserver&)>& adjust = {}) {
    return f.receive("original receiver", 61, {}, {}, adjust, true, true, std::move(sidecar));
}
FileReceiveSidecarBinding binding(const std::shared_ptr<Receive>& r) {
    FileReceiveSidecarBinding p; p.receive = r->observer.binding; p.payload_identity = r->backend->status().identity; p.payload_parent = r->preparation.parent;
    std::vector<uint8_t> original; encode_control_cleanup_file_preparation(r->preparation, ControlCleanupResourceKind::ClipboardStaging, original, nullptr);
    SHA256(original.data(), original.size(), p.payload_preparation.data()); return p;
}
std::filesystem::path metadata_path(const std::shared_ptr<Receive>& r) {
    return std::filesystem::u8path(r->options.directory) / (L"chast-file-" + std::wstring(r->metadata_object.begin(), r->metadata_object.end()));
}
bool copy_bytes(const std::filesystem::path& source, const std::filesystem::path& copy, std::vector<uint8_t>& bytes) {
    if (!CopyFileW(source.c_str(), copy.c_str(), TRUE)) return false;
    std::ifstream in(copy, std::ios::binary); bytes.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()); return true;
}
bool write(const std::shared_ptr<Receive>& r) {
    const std::string bytes = "original receiver"; std::string error;
    return r->receiver && r->receiver->write(reinterpret_cast<const uint8_t*>(bytes.data()), bytes.size(), &error);
}
void actual_sidecar() {
    Fixture f; auto r = receive(f); if (!r->receiver) { check(false, "original sidecar receiver creates"); return; }
    std::vector<uint8_t> expected, actual; std::string error;
    const bool encoded = encode_file_receive_sidecar(binding(r), expected, &error);
    check(encoded && r->metadata_opens == 1 && r->metadata_writes == 1 && r->metadata_flushes == 1 && !r->writes && r->journal->write_authorized() &&
        copy_bytes(metadata_path(r), f.base / "metadata-copy.bin", actual) && actual == expected,
        "actual sidecar stores the exact original receiver, generation, payload identity and preparation before any body Write");
    check(metadata_path(r).parent_path() != std::filesystem::path(r->preparation.parent) &&
        !std::filesystem::exists(std::filesystem::path(r->preparation.parent) / metadata_path(r).filename()),
        "actual sidecar stays in the original private staging root and never enters the delivered document directory");
    std::string final;
    check(write(r) && r->receiver->finish(final, &error) && r->writes == 1 && r->publishes == 1 && !r->metadata_publishes,
        "confirmed original metadata permits the actual body/hash/publication without publishing or replacing its sidecar");
    f.life->publication_closed = false; f.stop();
    check(wait_original([&] { return r->journal->verified(); }) && !f.barrier->verified() && !r->metadata_deletes && !r->deletes &&
        std::filesystem::exists(metadata_path(r)) && std::filesystem::exists(final) && !r->cleanup.complete(),
        "CRT2 receiver exit keeps both original native files while the original publication lifetime remains held");
    f.life->publication_closed = true;
    check(f.finish() && r->metadata_deletes == 1 && r->metadata_closes == 1 && r->deletes == 1 && r->closes == 1 && r->cleanup.complete(),
        "the original sidecar and payload independently delete and close exactly once before complete receiver cleanup");
    bool preparation = false, terminal = false, receive_terminal = false;
    for (const auto& session : f.journal->sessions()) for (const auto& resource : session.resources) {
        preparation |= tag(resource.prepared, "CFO5") && std::search(resource.prepared.begin(), resource.prepared.end(), expected.begin(), expected.end()) != resource.prepared.end();
        terminal |= tag(resource.retirement_evidence, "CFE5"); receive_terminal |= tag(resource.prepared, "CRP2") && tag(resource.retirement_evidence, "CRT2");
    }
    check(preparation && terminal && receive_terminal, "CFO5/CFE5 and CRP2/CRT2 preserve the original metadata and separate native retirement proofs");
}
struct RawSidecar {
    std::shared_ptr<ControlCleanupFileJournal> journal;
    std::shared_ptr<IObservedFileObject> backend;
    FileReceiveSidecarBinding binding;
    std::vector<uint8_t> bytes;
    std::shared_ptr<std::atomic<unsigned>> opens = std::make_shared<std::atomic<unsigned>>(0), writes = std::make_shared<std::atomic<unsigned>>(0), flushes = std::make_shared<std::atomic<unsigned>>(0), publishes = std::make_shared<std::atomic<unsigned>>(0);
};
RawSidecar raw(Fixture& f, const std::shared_ptr<Receive>& r, bool alter_preparation = false) {
    RawSidecar value; std::string error; FileObjectObserver observer;
    if (!r->file->sidecar_source(value.binding, &error) || !f.admission->prepare_file_object(ControlCleanupResourceKind::ClipboardStaging, FileObjectMode::Staging,
        observer, value.journal, &error, f.root_record, f.barrier) || !value.journal->attach_sidecar(r->journal, r->file, value.binding, &error)) return value;
    encode_file_receive_sidecar(value.binding, value.bytes, &error); observer.sidecar_binding = value.binding;
    if (alter_preparation) observer.sidecar_binding->payload_identity.file_id[0] ^= 1;
    value.backend = create_observed_child_file_object(FileObjectMode::Staging, L"", std::move(observer), &error,
        [opens = value.opens, writes = value.writes, flushes = value.flushes, publishes = value.publishes](const auto& intent) -> std::optional<FileObjectResult> {
            if (intent.api == FileObjectApi::Open) ++*opens; if (intent.api == FileObjectApi::Write) ++*writes;
            if (intent.api == FileObjectApi::Flush) ++*flushes;
            if (intent.api == FileObjectApi::Publish) ++*publishes; return {};
        });
    f.admission->accept_file_object(value.journal, value.backend, &error); return value;
}
void native_metadata_authority(unsigned mode) {
    Fixture f; auto r = receive(f); if (!r->receiver) { check(false, "native metadata authority receiver creates"); return; }
    auto sidecar = raw(f, r, mode == 3); std::string error; size_t count = 0;
    if (mode == 3) {
        check(sidecar.backend && !sidecar.backend->ready() && !sidecar.opens->load(), "native sidecar preparation rejects a substituted payload identity before Open");
    } else {
        if (!sidecar.backend || !sidecar.backend->ready()) { check(false, "raw original metadata factory creates"); return; }
        if (mode == 0) {
            auto changed = sidecar.bytes; changed.back() ^= 1;
            check(!sidecar.backend->write(changed, count, &error) && !count && !sidecar.writes->load(),
                "native metadata Write rejects bytes that differ from its immutable original manifest without executing WriteFile");
        } else {
            const bool ready = sidecar.backend->write(sidecar.bytes, count, &error) && count == sidecar.bytes.size() && sidecar.backend->flush(&error);
            if (mode == 1) {
                check(ready && !r->journal->confirm_sidecar(sidecar.journal, &error) && r->journal->write_authorized(),
                    "another confirmed native metadata object cannot replace the first original sidecar authority");
                check(!sidecar.backend->publish(L"metadata.chast", false, &error) && !sidecar.publishes->load(),
                    "native sidecar publication is vetoed despite actual immutable Write and Flush success");
            } else if (mode == 4) {
                check(ready && !sidecar.backend->flush(&error) && sidecar.flushes->load() == 1,
                    "the confirmed sidecar cannot issue a second Flush or replace the original flush sequence in its authority");
            } else {
                std::vector<uint8_t> actual(sidecar.bytes.size()); size_t read = 0;
                check(ready && sidecar.backend->seek(0, &error) && sidecar.backend->read(actual, read, &error) && read == actual.size() && actual == sidecar.bytes,
                    "original sidecar Read exposes exact metadata only after its native result and byte digest are durable");
                check(sidecar.backend->seek(0, &error) && !sidecar.backend->write(sidecar.bytes, count, &error) && !count && sidecar.writes->load() == 1,
                    "even the same metadata bytes cannot overwrite the first immutable sidecar after a seek");
            }
        }
    }
    check(f.finish() && sidecar.journal && sidecar.journal->verified() && r->file->verified() && r->cleanup.complete() && !sidecar.publishes->load(),
        "each denied original sidecar attempt retires its precise unused or NotSubmitted state without replay or rename");
}
void binding_rejection() {
    Fixture f; auto r = receive(f); if (!r->receiver) { check(false, "sidecar binding fixture receiver creates"); return; }
    const auto original = binding(r); std::vector<uint8_t> bytes; std::string error;
    auto invalid = original; invalid.payload_identity.links = 2;
    check(encode_file_receive_sidecar(original, bytes, &error) && !encode_file_receive_sidecar(invalid, bytes, &error) && bytes.empty(),
        "sidecar codec rejects a multiply linked payload and leaves no partial encoded output");
    invalid = original; invalid.receive.sidecar_required = false;
    const bool ordinary = !encode_file_receive_sidecar(invalid, bytes, &error);
    invalid = original; invalid.payload_preparation.fill(0);
    check(ordinary && !encode_file_receive_sidecar(invalid, bytes, &error), "sidecar codec requires the original sidecar contract and nonempty payload preparation digest");
    FileObjectObserver observer; std::shared_ptr<ControlCleanupFileJournal> sidecar;
    invalid = original; invalid.receive.offer.generation[0] = invalid.receive.offer.generation[0] == '0' ? '1' : '0';
    check(f.admission->prepare_file_object(ControlCleanupResourceKind::ClipboardStaging, FileObjectMode::Staging, observer, sidecar, &error, f.root_record, f.barrier) &&
        !sidecar->attach_sidecar(r->journal, r->file, invalid, &error) && r->metadata_opens == 1,
        "sidecar attachment refuses another generation before creating any native metadata object");
    check(f.finish() && sidecar->verified() && r->cleanup.complete(), "a rejected metadata binding retires only its original unused plan");
}
void false_factory_confirmation(bool flush) {
    Fixture f; auto r = receive(f, {}, [](auto& observer) { observer.ensure_sidecar = [](const auto&, auto) { return true; }; });
    std::string error; const bool denied = r->receiver && (flush ? !r->backend->flush(&error) : !write(r));
    check(denied && !r->metadata_opens && !r->writes && !r->flushes && !r->journal->write_authorized(),
        flush ? "a callback claiming sidecar success cannot authorize native payload Flush without original durable metadata proof" :
            "a callback claiming sidecar success cannot authorize native body Write without the original durable metadata proof");
    check(f.finish() && r->journal->verified() && r->file->verified() && r->cleanup.complete() && !r->metadata_opens && !r->publishes,
        "a false metadata callback retires the original denied body intent without inventing sidecar creation or replaying Write");
}
enum class Fault { OpenResult, WriteIntent, WriteResult, FlushResult, ConfirmationIntent, ConfirmationResult, Preparation };
void acknowledgement_loss(ControlCleanupWritePoint point, Fault fault) {
    auto enabled = std::make_shared<std::atomic<bool>>(false), reached = std::make_shared<std::atomic<bool>>(false), armed = std::make_shared<std::atomic<bool>>(true);
    auto count = std::make_shared<std::atomic<unsigned>>(0);
    const unsigned fail_at = fault == Fault::WriteIntent || fault == Fault::ConfirmationIntent ? 2 : fault == Fault::ConfirmationResult ? 3 : 1;
    ControlCleanupJournalOptions options; options.write_checkpoint = [enabled, reached, count, point, fail_at](auto at) {
        if (!enabled->load()) return true; if (at == point && count->fetch_add(1) + 1 == fail_at) reached->store(true); return !reached->load();
    };
    const auto api = fault == Fault::OpenResult ? FileObjectApi::Open : fault == Fault::WriteIntent ? FileObjectApi::QueryIdentity :
        fault == Fault::WriteResult ? FileObjectApi::Write : FileObjectApi::Flush;
    Fixture f(options); auto r = receive(f, [enabled, armed, api, fault](const auto& intent) -> std::optional<FileObjectResult> {
        if (fault != Fault::Preparation && intent.api == api && armed->exchange(false)) enabled->store(true); return {};
    }, [enabled, armed, fault](auto& observer) {
        if (fault != Fault::Preparation) return; const auto ensure = observer.ensure_sidecar;
        observer.ensure_sidecar = [enabled, armed, ensure](const auto& payload, auto error) {
            if (armed->exchange(false)) enabled->store(true); return ensure(payload, error);
        };
    });
    check(!r->receiver && reached->load() && r->opens == 1 && !r->writes && !r->flushes && !r->publishes && !r->journal->write_authorized() && !r->cleanup.complete(),
        "lost original sidecar preparation/native/confirmation acknowledgement permits no body Write, Flush or publication");
    const auto opens = r->metadata_opens.load(), writes = r->metadata_writes.load(), flushes = r->metadata_flushes.load();
    const bool unused = fault == Fault::Preparation;
    const unsigned expected_writes = unused || fault == Fault::OpenResult || fault == Fault::WriteIntent ? 0 : 1;
    const unsigned expected_flushes = fault == Fault::FlushResult || fault == Fault::ConfirmationIntent || fault == Fault::ConfirmationResult ? 1 : 0;
    check(opens == unsigned(!unused) && writes == expected_writes && flushes == expected_flushes,
        "sidecar fault boundary preserves exactly which original native operations actually executed");
    enabled->store(false);
    check(f.finish() && r->journal->verified() && r->file->verified() && r->cleanup.complete() && r->metadata_opens == opens &&
        r->metadata_writes == writes && r->metadata_flushes == flushes && r->metadata_deletes == unsigned(!unused) && r->metadata_closes == unsigned(!unused) &&
        r->deletes == 1 && r->closes == 1 && !r->metadata_publishes && !r->publishes,
        "retirement reconciles the same original sidecar observation or unused plan and closes both native obligations without replaying initialization");
}
}
int main() {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    actual_sidecar(); binding_rejection(); false_factory_confirmation(false); false_factory_confirmation(true); for (unsigned mode = 0; mode != 5; ++mode) native_metadata_authority(mode);
    for (const auto point : {ControlCleanupWritePoint::Written, ControlCleanupWritePoint::Published}) {
        for (const auto fault : {Fault::OpenResult, Fault::WriteIntent, Fault::WriteResult, Fault::FlushResult, Fault::ConfirmationIntent, Fault::ConfirmationResult, Fault::Preparation}) acknowledgement_loss(point, fault);
    }
    return failures ? 1 : 0;
}
