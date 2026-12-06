#define NOMINMAX
#include <windows.h>
#include <openssl/sha.h>
#include "chast/control_cleanup_admission.h"
#include "chast/file_transfer.h"
#include "chast/machine_state_security.h"
#include "test_workdir.h"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <fstream>
#include <mutex>
#include <thread>
#include "control_cleanup_receive_fixture.h"

namespace {
using namespace chast;
using Kind = ControlCleanupResourceKind;
int failures = 0;
void check(bool v, const char* text) { std::printf("%s %s\n", v ? "PASS" : "FAIL", text); if (!v) ++failures; }
bool wait(const std::function<bool()>& read) {
    const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(7);
    while (!read() && std::chrono::steady_clock::now() < end) std::this_thread::sleep_for(std::chrono::milliseconds(5)); return read();
}
std::string utf8(const std::filesystem::path& p) { const auto value = p.u8string(); return {value.begin(), value.end()}; }
bool tag(const std::vector<uint8_t>& b, const char* value) { return b.size() >= 4 && std::equal(b.begin(), b.begin() + 4, value); }
using namespace chast_test_receive;
bool write(const std::shared_ptr<Receive>& r, const std::string& payload = "original receiver") { std::string error; return r->receiver && r->receiver->write(reinterpret_cast<const uint8_t*>(payload.data()), payload.size(), &error); }
void actual_receive() {
    Fixture f; auto r = f.receive(); std::string error, final;
    check(r->receiver && r->preparation.receive_binding && r->preparation.receive_binding == r->observer.binding && write(r) && r->receiver->finish(final, &error),
        "actual FileReceiver writes/hash-confirms/flushes/publishes through its original borrowed file and durable offer binding");
    if (final.empty()) return;
    const auto copied = f.base / "copy.bin"; const bool copied_ok = CopyFileW(std::filesystem::path(final).c_str(), copied.c_str(), TRUE) != FALSE;
    std::ifstream in(copied, std::ios::binary); const std::string content{std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()}; in.close();
    const auto calls = r->receiver->observe_receive_calls();
    check(copied_ok && content == "original receiver" && calls.status().complete() && !r->cleanup.complete() && !r->backend->status().file_closed && !r->deletes && !r->closes,
        "real Windows copy works after receiver calls/hash exit while the original staging HANDLE and native cleanup remain held");
    f.life->publication_closed = false; f.stop();
    check(wait([&] { return r->journal->verified(); }) && !f.barrier->verified() && !r->file->verified() && std::filesystem::exists(final) && !r->deletes,
        "receiver CRT1 proves original call exit independently of a held publication lifetime and cannot close its own protected producer");
    f.life->publication_closed = true; check(f.finish() && r->file->verified() && r->cleanup.complete() && r->deletes == 1 && r->closes == 1 && !std::filesystem::exists(final),
        "only receiver/publication drain confirmation permits one original file deletion, lease return and named parent retirement");
    bool receive = false, file = false, scope = false;
    const auto sessions = f.journal->sessions();
    for (const auto& resource : sessions[0].resources) { receive |= tag(resource.prepared, "CRP1") && tag(resource.retirement_evidence, "CRT1");
        file |= tag(resource.prepared, "CFO4") && tag(resource.retirement_evidence, "CFE4"); scope |= tag(resource.retirement_evidence, "CTT3"); }
    check(receive && file && scope, "CRP1/CRT1, CFO4/CFE4 and CTT3 retain the original receiver, file, generation, offered hash and aggregate linkage");
}
void held_write() {
    Fixture f; std::atomic<bool> entered{false}, release{false}, wrote{false}; auto r = f.receive("held bytes", 32, [&](const auto& i) -> std::optional<FileObjectResult> {
        if (i.api == FileObjectApi::Write) { entered = true; while (!release) std::this_thread::sleep_for(std::chrono::milliseconds(1)); } return {};
    });
    if (!r->receiver) { check(false, "held original receiver creates"); return; }
    auto calls = r->receiver->observe_receive_calls(); std::thread worker([&] { wrote = write(r, "held bytes"); });
    const bool started = wait([&] { return entered.load(); }); f.stop();
    check(started && !calls.status().calls_drained && !r->journal->verified() && !f.barrier->verified() && !r->backend->cleanup().complete() && !r->deletes,
        "retirement keeps the original receiver/hash/file while its actually submitted Write call is held");
    release = true; worker.join(); r->receiver.reset();
    check(f.finish() && r->journal->verified() && r->file->verified() && r->writes == 1 && r->deletes == 1 && r->closes == 1,
        "original Write return and retained receiver cleanup reconcile after endpoint destruction without replaying IO");
}
void digest_mismatch() {
    Fixture f; auto r = f.receive("expected", 33); std::string error, path;
    check(write(r, "different") == false && r->writes == 0, "receiver rejects an oversized body before any original native Write");
    check(write(r, "badbytes") && !r->receiver->finish(path, &error) && path.empty() && error.find("digest") != std::string::npos && !r->flushes && !r->publishes,
        "actual received digest mismatch is durably recorded and authorizes no flush or publication");
    check(f.finish() && r->journal->verified() && r->file->verified() && r->deletes == 1, "a failed offer still retires its actual receiver and original temporary artifact");
}
void original_binding() {
    Fixture f; auto r = f.receive("original receiver", 34, {}, [](auto& o) { o.receive_binding->offer.generation = std::string(32, 'a'); });
    check(!r->receiver && r->factories == 1 && r->opens == 0 && r->backend && !r->backend->ready(),
        "native typed preparation independently refuses another generation before file creation");
    check(f.finish() && r->journal->verified() && r->file->verified() && r->opens == 0 && r->deletes == 0,
        "a rejected generation settles its original unused file plan and receiver without adopting another original");
}
void duplicate_receiver() {
    Fixture f; auto r = f.receive("original receiver", 35); unsigned calls = 0; std::string error;
    auto duplicate = FileReceiver::create_observed(r->options, r->observer, [&](auto) { ++calls; return r->backend; }, &error);
    check(r->receiver && !duplicate && !calls && r->backend->ready(), "another wrapper cannot claim the retained original receiver or execute its factory");
    auto second = f.receive("original receiver", 35);
    check(!second->receiver && !second->journal && second->opens == 0, "one transfer/generation cannot allocate a second durable receiver/file association");
    check(f.finish() && r->journal->verified() && r->file->verified(), "duplicate rejection preserves the original association and retires only unused duplicate plans");
}
void lost_factory_return() {
    Fixture f; auto r = f.receive("original receiver", 38, {}, {}, {}, false);
    check(!r->receiver && r->backend && r->backend->status().opened && r->opens == 1 && !r->cleanup.complete(),
        "a missing factory return retains its actually created original file rather than claiming NoFiles");
    check(f.finish() && r->file->verified() && r->journal->verified() && r->deletes == 1 && r->closes == 1 &&
        r->cleanup.complete() && r->cleanup.status().disposition == FileCleanupDisposition::Removed,
        "typed original creation evidence distinguishes removed artifacts from unused plans even without a returned backend");
}
void publication_authority(bool confirm) {
    Fixture f; auto r = f.receive("original receiver", confirm ? 40 : 39); if (!r->receiver) { check(false, "original publish authority receiver creates"); return; }
    const std::string payload = "original receiver"; size_t count = 0; std::string error;
    const bool written = r->backend->write({reinterpret_cast<const uint8_t*>(payload.data()), payload.size()}, count, &error) && r->backend->flush(&error);
    bool digest = true; if (confirm) digest = r->observer.confirm_digest(payload.size(), r->options.sha256, &error);
    const auto name = confirm ? L"another-name.bin" : std::filesystem::path(r->options.name).wstring();
    check(written && digest && !r->backend->publish(name, false, &error) && !r->publishes,
        confirm ? "native publication independently refuses a different final name despite a matching durable digest" :
            "native publication independently refuses an unconfirmed receiver digest despite actual write and flush success");
    check(f.finish() && r->file->verified() && r->journal->verified() && r->writes == 1 && r->deletes == 1 && !r->publishes,
        "a rejected original publication intent retires without performing the unauthorized rename");
}
void write_authority(bool at_end) {
    Fixture f; auto r = f.receive("original receiver", at_end ? 44 : 43); if (!r->receiver) { check(false, "original write authority receiver creates"); return; }
    const std::string payload = "original receiver"; size_t count = 0; std::string error;
    const bool initial = !at_end || r->backend->write({reinterpret_cast<const uint8_t*>(payload.data()), payload.size()}, count, &error);
    const std::string excess = at_end ? "x" : payload + "x";
    check(initial && !r->backend->write({reinterpret_cast<const uint8_t*>(excess.data()), excess.size()}, count, &error) && !count && r->writes == unsigned(at_end),
        at_end ? "native receive Write refuses bytes past its exact offered end without executing the API" :
            "native receive Write independently refuses an oversized first chunk without executing the API");
    check(f.finish() && r->file->verified() && r->journal->verified() && r->writes == unsigned(at_end) && r->deletes == 1 && !r->publishes,
        "a rejected original receive Write retires its exact NotSubmitted intent without replaying the body");
}
void receive_binding_rejection() {
    Fixture f; auto r = f.receive("original receiver", 41, {}, {}, [](auto& o) { o.binding.offer.digest[0] ^= 1; });
    check(!r->receiver && !r->factories && !r->opens, "a receiver cannot substitute a different offer digest before retention or native factory");
    check(f.finish() && r->file->verified() && r->journal->verified() && !r->opens && !r->deletes,
        "digest substitution rejection settles only original unused plans and preserves the original offer association");
}
void native_write_ack_loss(ControlCleanupWritePoint point) {
    auto enabled = std::make_shared<std::atomic<bool>>(false), reached = std::make_shared<std::atomic<bool>>(false), armed = std::make_shared<std::atomic<bool>>(true);
    ControlCleanupJournalOptions options; options.write_checkpoint = [enabled, reached, point](auto at) {
        if (enabled->load() && at == point) { reached->store(true); return false; } return true;
    };
    Fixture f(options); auto r = f.receive("original receiver", 42, {}, [enabled, armed](auto& o) {
        const auto complete = o.complete; o.complete = [enabled, armed, complete](const auto& result) {
            if (result.api == FileObjectApi::Write && armed->exchange(false)) enabled->store(true); return complete(result);
        };
    });
    check(!write(r) && reached->load() && r->writes == 1 && !r->backend->status().effects_known && !r->flushes && !r->publishes,
        "actual receiver Write acknowledgement loss exposes no successful body count, hash confirmation or publication");
    const auto copied = f.base / "ack-loss-copy.bin"; const bool copied_ok = CopyFileW(r->backend->path().c_str(), copied.c_str(), TRUE) != FALSE;
    std::ifstream in(copied, std::ios::binary); const std::string content{std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()}; in.close();
    check(copied_ok && content == "original receiver", "independent Windows copy sees actual written bytes without substituting for the missing durable native result");
    enabled->store(false); r->receiver.reset();
    check(f.finish() && r->journal->verified() && r->file->verified() && r->writes == 1 && r->deletes == 1 && r->closes == 1 && !r->publishes,
        "retained original Write result reconciles after receiver destruction without rehashing or replaying the body");
}
void digest_fault(ControlCleanupWritePoint point, unsigned fail_at) {
    auto enabled = std::make_shared<std::atomic<bool>>(false), reached = std::make_shared<std::atomic<bool>>(false);
    auto count = std::make_shared<std::atomic<unsigned>>(0);
    ControlCleanupJournalOptions options; options.write_checkpoint = [enabled, reached, count, point, fail_at](auto at) {
        if (!enabled->load()) return true; if (at == point && count->fetch_add(1) + 1 == fail_at) reached->store(true);
        return !reached->load();
    };
    Fixture f(options); auto r = f.receive("original receiver", 36, {}, {}, [enabled](auto& o) {
        const auto confirm = o.confirm_digest; o.confirm_digest = [enabled, confirm](auto size, const auto& digest, auto error) { enabled->store(true); return confirm(size, digest, error); };
    });
    std::string error, path;
    check(write(r) && !r->receiver->finish(path, &error) && reached->load() && !r->flushes && !r->publishes && !r->journal->publish_authorized(),
        "lost digest intent/result acknowledgement authorizes no native flush or publication");
    enabled->store(false); check(f.finish() && r->journal->verified() && r->file->verified() && r->writes == 1 && !r->publishes && r->deletes == 1,
        "retirement saves the same original digest observation without repeating hashing, writing or failed publication");
}
void terminal_fault(ControlCleanupWritePoint point, unsigned fail_at) {
    auto enabled = std::make_shared<std::atomic<bool>>(false), reached = std::make_shared<std::atomic<bool>>(false); auto count = std::make_shared<std::atomic<unsigned>>(0);
    ControlCleanupJournalOptions options; options.write_checkpoint = [enabled, reached, count, point, fail_at](auto at) {
        if (!enabled->load()) return true; if (at == point && count->fetch_add(1) + 1 == fail_at) reached->store(true); return !reached->load();
    };
    Fixture f(options); auto r = f.receive("original receiver", 37); std::string error, path;
    if (!write(r) || !r->receiver->finish(path, &error)) { check(false, "original receiver finishes before terminal fault"); return; }
    f.life->retired = true; r->journal->close_admission(); enabled->store(true);
    check(!r->journal->poll(&error) && reached->load() && !r->journal->verified() && !r->backend->cleanup().complete() && !r->deletes && std::filesystem::exists(path),
        "lost receiver Retire/Verify acknowledgement keeps the original staged file despite actual receiver exit");
    enabled->store(false); check(f.finish() && r->journal->verified() && r->file->verified() && r->publishes == 1 && r->deletes == 1 && r->closes == 1,
        "the exact receiver terminal proof reconciles before native deletion, without repeating publication or Retire");
}
}
int main() {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    actual_receive(); held_write(); digest_mismatch(); original_binding(); duplicate_receiver(); lost_factory_return(); publication_authority(false); publication_authority(true); write_authority(false); write_authority(true); receive_binding_rejection();
    for (const auto point : {ControlCleanupWritePoint::Written, ControlCleanupWritePoint::Published}) native_write_ack_loss(point);
    for (const auto point : {ControlCleanupWritePoint::Written, ControlCleanupWritePoint::Published}) for (unsigned phase = 1; phase <= 2; ++phase) {
        digest_fault(point, phase); terminal_fault(point, phase);
    }
    return failures ? 1 : 0;
}
