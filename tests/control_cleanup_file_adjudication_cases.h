static_assert(!std::is_default_constructible_v<ControlCleanupFileHistory>);
static_assert(!std::is_copy_constructible_v<ControlCleanupFileHistory>);
static_assert(!std::is_default_constructible_v<ControlCleanupFileAdjudication>);
bool produce_native_file(const std::filesystem::path& base, unsigned mode) {
    bool armed = false; ControlCleanupJournalOptions options;
    options.write_checkpoint = [&](auto point) { if (armed && point == ControlCleanupWritePoint::Published) { armed = false; return false; } return true; };
    chast_test_receive::Fixture f(options, base / "producer"); if (!f.admission) return false;
    const auto file_mode = mode == 1 || mode == 2 ? FileObjectMode::Source : FileObjectMode::Temporary;
    const auto kind = file_mode == FileObjectMode::Source ? ControlCleanupResourceKind::FileSource : ControlCleanupResourceKind::FileReceive;
    std::string error;
    const auto record = ControlCleanupFileJournal::allocate(f.journal, f.context, 4095, kind, file_mode, &error); if (!record) return false;
    const auto leaf = L"original-source.bin";
    if (file_mode == FileObjectMode::Source) {
        { std::ofstream out(f.resources / leaf, std::ios::binary); out << payload; }
        if (mode == 2 && !CreateHardLinkW((f.resources / L"external-link.bin").c_str(), (f.resources / leaf).c_str(), nullptr)) return false;
    }
    auto observer = record->observer(); std::shared_ptr<IObservedFileObject> retained;
    observer.retain_original = [&](auto owner) { if (!record->bind_original()) return false; retained = owner; return true; };
    const auto complete = observer.complete;
    observer.complete = [&](const auto& result) { if (mode == 3 && result.api == FileObjectApi::Open) armed = true; return complete(result); };
    const auto owner = create_observed_file_object(f.resources, file_mode, file_mode == FileObjectMode::Source ? leaf : L"", std::move(observer), &error);
    if (mode == 3) { if (!owner || owner->ready() || !f.journal->requires_reopen()) return false; }
    else if (!owner || !owner->ready()) return false;
    if (mode == 0) {
        size_t written = 0;
        if (!owner->write({reinterpret_cast<const uint8_t*>(payload.data()), payload.size()}, written, &error) || written != payload.size() ||
            !owner->flush(&error) || !owner->publish(L"published-original.bin", false, &error)) return false;
    }
    ExitProcess(0);
}
enum class NativeSourceCase : unsigned {
    Hashed, UnknownRead, CancelHash, CancelRead, CancelSeek, FailedReadDigest, UnknownReadReleased,
    UnknownSeek, UnknownRelease, MultipleSources, UnknownScopeRestore,
};
bool produce_native_source(const std::filesystem::path& base, unsigned mode) {
    const auto scenario = static_cast<NativeSourceCase>(mode);
    std::atomic<bool> armed{false}; std::atomic<size_t> commits{0}; std::atomic<size_t> fail_commit{SIZE_MAX}; ControlCleanupJournalOptions options;
    options.store_observer = [&](auto point) { if (point == ControlCleanupStorePoint::Commit) ++commits; };
    options.write_checkpoint = [&](auto point) {
        if (point == ControlCleanupWritePoint::Written && (armed.exchange(false) || commits.load() == fail_commit.load())) {
            fail_commit = SIZE_MAX; return false;
        }
        return true;
    };
    chast_test_receive::Fixture f(options, base / "producer"); if (!f.admission) return false;
    const auto path = f.resources / "departed-source.bin"; { std::ofstream out(path, std::ios::binary); out << payload; }
    auto task = std::make_shared<FileSendCleanup>(79, "departed-source.bin"); std::string error;
    bool fault_enabled = false, read_submitted = false; FileSourceCallObservation source;
    const auto scope_api = [&](const FileAccessScopeIntent& i) -> std::optional<FileAccessScopeResult> {
        if (scenario == NativeSourceCase::UnknownScopeRestore && i.api == FileAccessScopeApi::Restore) armed = true;
        return {};
    };
    auto reader = open_durable_file_source(f.admission, task, path, {}, &error, {}, scope_api, [&](const auto& i) -> std::optional<FileObjectResult> {
        if (i.api == FileObjectApi::Read) {
            read_submitted = true;
            if (scenario == NativeSourceCase::UnknownRead || scenario == NativeSourceCase::UnknownReadReleased) armed = true;
            if (scenario == NativeSourceCase::FailedReadDigest) {
                // Real isolated ReadFile, followed by a failed digest step:
                // the native file position changes despite no logical bytes.
                FileObjectResult r; r.sequence = i.sequence; r.api = i.api; r.handle = i.handle; r.executed = 3;
                std::vector<uint8_t> bytes(i.requested); DWORD got = 0;
                r.values[0] = ReadFile(reinterpret_cast<HANDLE>(static_cast<uintptr_t>(i.handle)), bytes.data(), i.requested, &got, nullptr);
                r.transferred = got; r.errors[0] = r.values[0] ? 0 : GetLastError(); r.errors[1] = ERROR_INVALID_DATA;
                return r;
            }
        }
        if (scenario == NativeSourceCase::UnknownRead || scenario == NativeSourceCase::UnknownReadReleased) {
            if (i.api == FileObjectApi::Read) armed = true;
        }
        if (fault_enabled && scenario == NativeSourceCase::CancelSeek && i.api == FileObjectApi::Seek) source.close_admission();
        return {};
    });
    if (!reader && scenario == NativeSourceCase::UnknownScopeRestore) ExitProcess(0);
    if (!reader) return false;
    source = reader->observe_source();
    uint64_t size = 0; std::array<uint8_t, 32> digest{};
    const bool hashed = reader->hash(size, digest, &error, [&] { return scenario == NativeSourceCase::CancelHash && read_submitted; });
    const bool fail_hash = scenario == NativeSourceCase::UnknownRead || scenario == NativeSourceCase::UnknownReadReleased ||
        scenario == NativeSourceCase::CancelHash || scenario == NativeSourceCase::FailedReadDigest;
    if (fail_hash ? hashed || size || digest != std::array<uint8_t, 32>{} : !hashed || size != payload.size()) return false;
    if (scenario == NativeSourceCase::MultipleSources) {
        const auto second_directory = f.resources / L"second-source-parent";
        if (!std::filesystem::create_directory(second_directory)) return false;
        const auto second_path = second_directory / path.filename();
        { std::ofstream out(second_path, std::ios::binary); out << payload; }
        auto second_task = std::make_shared<FileSendCleanup>(80, "departed-source-second.bin");
        auto second = open_durable_file_source(f.admission, second_task, second_path, {}, &error);
        if (!second) { std::printf("second source open: %s\n", error.c_str()); return false; }
        uint64_t second_size = 0; std::array<uint8_t, 32> second_digest{};
        if (!second->hash(second_size, second_digest, &error) || second_size != payload.size() || second_digest != digest) return false;
        // Same leaf in separate pinned parents is a distinct namespace entry;
        // transfer IDs and generated generations remain independently bound.
        ExitProcess(0);
    }
    if (scenario == NativeSourceCase::UnknownSeek) {
        // One logical Seek commits its source intent, native file intent and
        // native file result before the source result. Fail only that final
        // commit so the native seek is known while the CFO6 effect stays pending.
        fail_commit = commits.load() + 4;
        const bool moved = reader->seek(1, &error);
        const auto status = source.status();
        if (moved || status.effects_known || !status.ordinary_closed || status.position != 1) {
            std::printf("unknown Seek setup: moved=%d known=%d closed=%d position=%llu error=%s\n", moved,
                status.effects_known, status.ordinary_closed, static_cast<unsigned long long>(status.position), error.c_str());
            return false;
        }
        ExitProcess(0);
    }
    if (scenario == NativeSourceCase::UnknownRelease) {
        // Release commits its logical intent, drops the local hash/source
        // references, then commits its result. Lose only that result frame.
        // close_source first retires the logical resource, then commits the
        // Release intent before executing the local release action.
        fail_commit = commits.load() + 3;
        const bool closed = reader->close(&error);
        const auto status = source.status();
        if (closed || status.effects_known || !status.ordinary_closed || !status.source_released || !status.hash_released) {
            std::printf("unknown Release setup: closed=%d known=%d ordinary_closed=%d source_released=%d hash_released=%d error=%s\n",
                closed, status.effects_known, status.ordinary_closed, status.source_released, status.hash_released, error.c_str());
            return false;
        }
        ExitProcess(0);
    }
    if (scenario == NativeSourceCase::CancelRead || scenario == NativeSourceCase::CancelSeek) {
        if (!reader->seek(0, &error)) return false;
        fault_enabled = true; read_submitted = false;
        if (scenario == NativeSourceCase::CancelRead) {
            std::array<uint8_t, 8> bytes; bytes.fill(0xaa); size_t received = 99;
            if (reader->read(bytes.data(), bytes.size(), received, &error, [&] { return read_submitted; }) || received ||
                !std::all_of(bytes.begin(), bytes.end(), [](auto b) { return b == 0xaa; })) return false;
        } else if (reader->seek(1, &error)) return false;
    }
    if (scenario >= NativeSourceCase::CancelHash) {
        const auto before = source.status();
        const auto expected_position = scenario == NativeSourceCase::CancelRead ? 8u : scenario == NativeSourceCase::CancelSeek ? 1u : payload.size();
        if (!before.ordinary_closed || !before.effects_known || before.position != expected_position ||
            (fail_hash && (before.hashed || before.hash_finished || before.hash_returned)) || !reader->close(&error)) return false;
        const auto after = source.status();
        if (!after.source_released || !after.hash_released || after.position != before.position || after.hashed != before.hashed || after.digest != before.digest) return false;
    }
    ExitProcess(0);
}
struct NativeAdjudicationFixture : AdjudicationFixture {
    std::shared_ptr<const ControlCleanupFileHistory> history;
    std::shared_ptr<ControlCleanupAdjudicationClaim> claim;
    explicit NativeAdjudicationFixture(std::filesystem::path base = {}) : AdjudicationFixture(std::move(base)) {}
    bool ready_native(unsigned mode = 0, ControlCleanupJournalOptions options = {}, bool resumed = false) {
        if (resumed) {
            DWORD code = 99;
            if (!child.launch(L"--produce-resume-history \"" + scratch.base.wstring() + L"\" " + std::to_wstring(mode)) ||
                WaitForSingleObject(child.value.hProcess, 15000) != WAIT_OBJECT_0 || !GetExitCodeProcess(child.value.hProcess, &code) || code || !source(std::move(options))) return false;
        } else if (!ready(mode, std::move(options))) return false;
        const auto& lineage = request.producers->lineage();
        uint64_t file = 0;
        for (const auto& r : lineage->original().resources) if (r.prepared.size() >= 4 && std::equal(r.prepared.begin(), r.prepared.begin() + 4, "CFO4")) file = r.id;
        history = ControlCleanupFileHistory::read(lineage, lineage->original().context.session_id, file, &error);
        const auto g = grant("native-file-adjudication"); claim = request.journal->claim_adjudication(*security, g, now, &error);
        return history && claim;
    }
    auto owner() { return ControlCleanupFileAdjudication::allocate(claim, security, history, [] { return now; }, &error); }
    bool ready_plain(unsigned mode, ControlCleanupJournalOptions options = {}) {
        DWORD code = 99;
        if (!child.launch(L"--produce-native-file \"" + scratch.base.wstring() + L"\" " + std::to_wstring(mode)) ||
            WaitForSingleObject(child.value.hProcess, 15000) != WAIT_OBJECT_0 || !GetExitCodeProcess(child.value.hProcess, &code) || code || !source(std::move(options))) return false;
        history = ControlCleanupFileHistory::read(request.producers->lineage(), request.producers->lineage()->original().context.session_id, 4095, &error);
        const auto g = grant("native-plain-file"); claim = request.journal->claim_adjudication(*security, g, now, &error); return history && claim;
    }
    bool ready_source(unsigned mode) {
        DWORD code = 99;
        if (!child.launch(L"--produce-native-source \"" + scratch.base.wstring() + L"\" " + std::to_wstring(mode)) ||
            WaitForSingleObject(child.value.hProcess, 15000) != WAIT_OBJECT_0 || !GetExitCodeProcess(child.value.hProcess, &code) || code || !source()) return false;
        const auto lineage = request.producers->lineage();
        uint64_t file = 0;
        for (const auto& r : lineage->original().resources)
            if (r.kind == ControlCleanupResourceKind::FileSource && r.prepared.size() >= 4 &&
                std::equal(r.prepared.begin(), r.prepared.begin() + 4, "CFO6")) file = r.id;
        history = ControlCleanupFileHistory::read(lineage, lineage->original().context.session_id, file, &error);
        const auto g = grant("native-source-adjudication");
        claim = request.journal->claim_adjudication(*security, g, now, &error);
        return history && claim;
    }
    auto file() const { return std::filesystem::path(history->preparation().parent) / history->preparation().leaf; }
    size_t calls(uint8_t api) const {
        const auto source = request.journal->store_history(nullptr); if (!source) return SIZE_MAX;
        size_t n = 0; for (const auto& entry : source->records()) if (entry.session == claim->owner().session_id &&
            entry.operation.data.size() >= 5 && std::equal(entry.operation.data.begin(), entry.operation.data.begin() + 4, "AFI1") && entry.operation.data[4] == api) ++n;
        return n;
    }
    bool original_intact() const {
        const auto current = request.journal->sessions();
        for (const auto* source : history->lineage()->sessions()) {
            const auto found = std::find_if(current.begin(), current.end(), [&](const auto& s) { return s.context.session_id == source->context.session_id; });
            if (found == current.end() || found->context != source->context || found->resources != source->resources || found->ended != source->ended) return false;
        }
        return true;
    }
};
void native_file_disposition() {
    for (unsigned mode : {0u, 1u, 2u}) {
        NativeAdjudicationFixture f; if (!f.ready_native(mode)) { std::printf("native source: %s\n", f.error.c_str()); check(false, "complete actual native source reconstructs without checkpoint/claim availability"); continue; }
        const auto source = f.history->lineage()->source(); const auto derived = source->resource_history(f.history->original().context().session_id, f.history->original().resource_id(), &f.error);
        check(derived && derived->resource() == f.history->original().resource() && derived->sequence() == source->sequence() && derived->head() == source->head(),
            "complete source derives exact sealed resource views without another disk replay or adopting old handles");
        auto owner = f.owner(); if (!owner) { check(false, "actual file adjudicator allocates"); continue; }
        check(!f.owner(), "one retained actual owner excludes another adjudicator for the same source file");
        const bool inspected = owner->inspect(&f.error);
        if (!inspected) std::printf("native inspect: %s\n", f.error.c_str());
        check(inspected && owner->status().state == ControlCleanupFileNamespace::Temporary && owner->status().observed.same_object(f.history->identity()),
            "new relative handle independently matches the original file and complete parent identity chain");
        const bool disposed = owner->dispose(&f.error); if (!disposed) std::printf("native dispose: %s\n", f.error.c_str());
        check(disposed && owner->status().resolved && owner->status().delete_accepted && owner->status().observed.same_object(f.history->identity()) &&
            !std::filesystem::exists(f.file()) && f.original_intact() && f.calls(5) == 1,
            "acknowledged new Delete/Close and actual namespace probes resolve only the original staging file, preserving old unknown effects");
        check(owner->cleanup(&f.error) && owner->status().cleaned && !owner->evidence().empty() && f.original_intact(),
            "new file/parent handles have their own independently verified cleanup and cannot retire original resource outcomes");
        if (mode == 1) check(f.history->unknown_effects() && f.history->original().resource().effect_pending && !f.history->original().resource().effect_not_submitted,
            "unknown original native Write remains unknown after independent actual namespace disposition");
    }
}
void native_file_publication() {
    for (unsigned mode : {1u, 5u}) {
        NativeAdjudicationFixture f; if (!f.ready_native(mode, {}, true)) { std::printf("native publication source: %s\n", f.error.c_str()); check(false, "actual later publication source reconstructs"); continue; }
        check(f.history->publication_attempted() && f.history->names().size() == 2,
            "original file source includes the exact later native publication name, even if its public ACK was lost");
        auto owner = f.owner(); if (!owner) { check(false, "publication adjudicator allocates"); continue; }
        check(owner->inspect(&f.error) && owner->status().state == ControlCleanupFileNamespace::Published,
            "actual published file identity is discovered under its original pinned parent without repeating Rename");
        const auto published = std::filesystem::path(f.history->preparation().parent) / f.history->names().back();
        check(owner->dispose(&f.error) && !std::filesystem::exists(published) && f.calls(5) == 1 && owner->cleanup(&f.error) && f.original_intact(),
            "published staging disposition uses one new Delete and separate owner cleanup; original Rename/ACK history is untouched");
    }
}
void native_file_refusals() {
    for (unsigned mode = 0; mode != 4; ++mode) {
        NativeAdjudicationFixture f; if (!f.ready_native()) { check(false, "actual native refusal source opens"); continue; }
        const auto original = f.file(); const auto other = original.parent_path() / L"externally-retained.bin";
        if (mode == 0) { std::filesystem::rename(original, other); std::ofstream out(original, std::ios::binary); out << "foreign file"; }
        if (mode == 1 && !CreateHardLinkW(other.c_str(), original.c_str(), nullptr)) { check(false, "isolated hard-link guard fixture creates a real same-volume link"); continue; }
        std::filesystem::path moved;
        if (mode == 2) { const auto parent = original.parent_path(); moved = parent.parent_path() / L"retained-parent"; std::filesystem::rename(parent, moved); std::filesystem::create_directory(parent); }
        HANDLE external = INVALID_HANDLE_VALUE;
        if (mode == 3) external = CreateFileW(original.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        auto owner = f.owner(); if (!owner) { check(false, "refusal actual owner allocates"); if (external != INVALID_HANDLE_VALUE) CloseHandle(external); continue; }
        const bool inspected = owner->inspect(&f.error);
        if (mode < 2) check(inspected && !owner->dispose(&f.error) && f.calls(5) == 0 && std::filesystem::exists(original) && std::filesystem::exists(other),
            "replacement or multiple links require independent adjudication; neither the foreign file nor external link is deleted");
        if (mode == 2) check(!inspected && f.calls(5) == 0 && std::filesystem::exists(moved / original.filename()),
            "a replacement parent directory cannot redirect cleanup of the original native file");
        if (mode == 3) {
            check(external != INVALID_HANDLE_VALUE && !inspected && f.calls(5) == 0, "external live file readers prevent exclusive disposition without being treated as closed");
            CloseHandle(external); external = INVALID_HANDLE_VALUE;
            check(owner->inspect(&f.error) && owner->dispose(&f.error), "actual external close permits a new exclusive identity check and disposition");
        }
        check(owner->cleanup(&f.error) && owner->status().cleaned && f.original_intact(), "refused original disposition still closes only the new actual owner's independent handles");
    }
}
void native_file_confirmation_faults() {
    for (unsigned phase : {0u, 1u, 2u, 3u}) {
        bool armed = false; unsigned calls = 0; const unsigned fail_at = phase == 0 ? 1 : phase == 1 || phase == 2 ? 2 : 4;
        ControlCleanupJournalOptions options;
        options.write_checkpoint = [&](auto point) { if (armed && point == ControlCleanupWritePoint::Published && ++calls == fail_at) { armed = false; return false; } return true; };
        NativeAdjudicationFixture f; if (!f.ready_native(0, options)) { check(false, "native confirmation-fault source opens"); continue; }
        auto owner = f.owner(); if (!owner) { check(false, "native confirmation-fault owner allocates"); continue; }
        if (phase >= 2 && !owner->inspect(&f.error)) { check(false, "native disposition fault begins after confirmed independent inspection"); owner->cleanup(&f.error); continue; }
        armed = true;
        check(!(phase < 2 ? owner->inspect(&f.error) : owner->dispose(&f.error)) && owner->status().pending,
            "lost native Intent/Result/Close confirmation exposes no resolved state and retains its exact actual owner");
        if (phase == 0) {
            check(owner->cleanup(&f.error) && owner->status().cleaned && f.calls(5) == 0 && std::filesystem::exists(f.file()),
                "unsubmitted new inspection intent records original-owner NotSubmitted and closes without modifying the old file");
            auto next = f.owner(); check(next && next->dispose(&f.error) && next->cleanup(&f.error), "verified old new-owner cleanup permits an independently allocated actual retry");
        } else {
            check((phase == 1 ? owner->inspect(&f.error) && owner->dispose(&f.error) : owner->dispose(&f.error)) && f.calls(5) == 1 && owner->cleanup(&f.error),
                "same retained actual owner reconciles its returned API and never repeats native Delete or a completed Close");
        }
        check(f.original_intact(), "native fault reconciliation never fabricates an original source result");
    }
}
void native_file_preservation_and_absence() {
    for (unsigned mode = 0; mode != 4; ++mode) {
        NativeAdjudicationFixture f; if (!f.ready_plain(mode)) { std::printf("plain native source: %s\n", f.error.c_str()); check(false, "original native Temporary/Source/linked/unknown file history reconstructs"); continue; }
        auto owner = f.owner(); if (!owner) { check(false, "plain native adjudicator allocates"); continue; }
        const auto original = mode == 0 ? std::filesystem::path(f.history->preparation().parent) / L"published-original.bin" : f.file();
        const bool inspected = owner->inspect(&f.error);
        if (mode < 2) check(inspected && owner->dispose(&f.error) && f.calls(5) == 0 && std::filesystem::exists(original),
            "published Temporary and ordinary Source preserve the original file and create no Delete intent");
        else check(inspected && owner->status().state == ControlCleanupFileNamespace::Ambiguous && !owner->dispose(&f.error) &&
            !owner->status().error.empty() && f.calls(5) == 0 && std::filesystem::exists(original),
            "original multiple-link facts or missing identity remain unresolved instead of granting deletion authority");
        check(owner->cleanup(&f.error) && owner->status().cleaned && f.original_intact(), "preserved/ambiguous original files still independently close all new handles");
    }
    NativeAdjudicationFixture f; if (!f.ready_native()) { check(false, "absent namespace native source opens"); return; }
    std::filesystem::remove(f.file()); auto owner = f.owner();
    check(owner && owner->dispose(&f.error) && owner->status().state == ControlCleanupFileNamespace::Absent && !owner->status().delete_accepted &&
        f.calls(5) == 0 && owner->cleanup(&f.error) && f.original_intact(), "actual absent recorded names resolve only this file obligation, without deleting or changing the original pending transaction");
}
void native_file_cleanup_and_revocation_faults() {
    for (auto point : {ControlCleanupWritePoint::Staged, ControlCleanupWritePoint::Written, ControlCleanupWritePoint::Flushed, ControlCleanupWritePoint::Published}) {
        bool armed = false; ControlCleanupJournalOptions options;
        options.write_checkpoint = [&](auto at) { if (armed && at == point) { armed = false; return false; } return true; };
        NativeAdjudicationFixture f; if (!f.ready_native(0, options)) { check(false, "preparation fault original source opens"); continue; }
        armed = true; auto owner = f.owner();
        check(owner && owner->cleanup(&f.error) && owner->status().cleaned && !owner->status().inspected && f.calls(5) == 0 && f.original_intact(),
            "lost new preparation confirmation retains the actual owner and independently retires without a native call");
    }
    for (unsigned phase : {0u, 1u, 2u}) {
        bool armed = false; unsigned writes = 0, fail_at = 0;
        ControlCleanupJournalOptions options;
        options.write_checkpoint = [&](auto at) {
            if (!armed || at != ControlCleanupWritePoint::Published) return true;
            ++writes;
            if (writes == fail_at) { armed = false; return false; } return true;
        };
        NativeAdjudicationFixture f;
        if (!f.ready_native(0, options)) { check(false, "independent cleanup fault source opens"); continue; }
        auto owner = f.owner(); if (!owner || !owner->dispose(&f.error)) { check(false, "independent cleanup fault follows resolved original namespace"); continue; }
        // Select Verify exactly by the known number of remaining parents,
        // avoiding journal inspection inside the writer callback.
        fail_at = phase == 0 ? 2 : phase == 1 ? 3 : static_cast<unsigned>(2 + 2 * f.history->parent_chain().size());
        armed = true;
        const bool cleaned = owner->cleanup(&f.error);
        if (phase < 2) check(!cleaned && owner->status().pending && owner->cleanup(&f.error) && owner->status().cleaned,
            "lost independent Close Intent/Result confirmation is reconciled by its actual owner without double Close");
        else check(cleaned && owner->status().cleaned && !armed && writes == fail_at, "lost Verify confirmation is reconciled as this same actual owner's matching terminal evidence");
        check(f.calls(5) == 1 && f.original_intact(), "independent cleanup confirmation faults cannot repeat Delete or settle original unknown results");
    }
    for (bool after_intent : {false, true}) {
        bool armed = false; std::shared_ptr<HostSecurity> security; ControlCleanupJournalOptions options;
        options.write_checkpoint = [&](auto point) { if (armed && point == ControlCleanupWritePoint::Published) { armed = false; security->set_default_permissions(kPermissionFileTransfer); } return true; };
        NativeAdjudicationFixture f; if (!f.ready_native(0, options)) { check(false, "revocation original source opens"); continue; }
        security = f.security; auto owner = f.owner(); if (!owner || !owner->inspect(&f.error)) { check(false, "revocation starts after independent inspection"); continue; }
        if (after_intent) armed = true; else security->set_default_permissions(kPermissionFileTransfer);
        check(!owner->dispose(&f.error) && std::filesystem::exists(f.file()) && !owner->status().delete_accepted && !f.error.empty(),
            "current authorization is required both before Delete Intent and again after its durable acknowledgment");
        check(owner->cleanup(&f.error) && owner->status().cleaned && f.original_intact(), "revocation still permits this retained owner's independent Close and exact NotSubmitted evidence");
    }
}

void native_directory_disposition() {
    NativeAdjudicationFixture f;
    if (!f.ready_native()) { check(false, "departed directory tree has a complete actual source"); return; }
    const auto lineage = f.request.producers->lineage(); const auto session = lineage->original().context.session_id;
    std::vector<std::shared_ptr<const ControlCleanupFileHistory>> directories, files;
    for (const auto& resource : lineage->original().resources) {
        const auto& prepared = resource.prepared;
        if (prepared.size() < 4) continue;
        if (std::equal(prepared.begin(), prepared.begin() + 3, "CDA")) {
            const auto history = ControlCleanupFileHistory::read_directory(lineage, session, resource.id, &f.error);
            if (!history) std::printf("directory source: %s\n", f.error.c_str());
            check(history && history->directory() && history->identity_known(), "original directory reconstructs its own parent/child/lifetime identities");
            if (history) directories.push_back(history);
        } else if (std::equal(prepared.begin(), prepared.begin() + 3, "CFO")) {
            const auto history = ControlCleanupFileHistory::read(lineage, session, resource.id, &f.error);
            if (history) files.push_back(history);
        }
    }
    check(directories.size() == 2 && files.size() == 2, "complete directory recovery retains root, child, payload and sidecar");
    if (directories.empty()) return;
    std::sort(directories.begin(), directories.end(), [](const auto& a, const auto& b) { return a->parent_chain().size() > b->parent_chain().size(); });
    const auto root = directories.back();
    auto parent = ControlCleanupFileAdjudication::allocate(f.claim, f.security, root, [] { return now; }, &f.error);
    check(parent && !parent->dispose(&f.error) && !parent->status().delete_accepted && !parent->status().inspected,
        "parent disposition is refused before opening until every original child has independent cleanup");
    if (parent) check(parent->cleanup(&f.error), "unused parent owner independently retires while child recovery remains available");
    for (const auto& history : files) {
        auto file = ControlCleanupFileAdjudication::allocate(f.claim, f.security, history, [] { return now; }, &f.error);
        check(file && file->dispose(&f.error) && file->cleanup(&f.error), "each original payload/sidecar independently resolves and closes before its parent");
    }
    for (const auto& history : directories) {
        const auto path = std::filesystem::path(history->preparation().parent) / history->preparation().leaf;
        auto directory = ControlCleanupFileAdjudication::allocate(f.claim, f.security, history, [] { return now; }, &f.error);
        const bool disposed = directory && directory->dispose(&f.error);
        if (!disposed) std::printf("directory disposition: %s\n", f.error.c_str());
        check(disposed && directory->status().delete_accepted && !std::filesystem::exists(path) && directory->cleanup(&f.error),
            "new directory owner verifies actual identity and empty namespace in child-to-parent order");
    }
    check(f.original_intact(), "directory cleanup preserves every original API result, unknown effect and source transaction");
}

void native_source_reconstruction() {
    for (const auto scenario : {NativeSourceCase::Hashed, NativeSourceCase::UnknownRead, NativeSourceCase::CancelHash,
        NativeSourceCase::CancelRead, NativeSourceCase::CancelSeek, NativeSourceCase::FailedReadDigest,
        NativeSourceCase::UnknownReadReleased, NativeSourceCase::UnknownSeek, NativeSourceCase::UnknownRelease,
        NativeSourceCase::MultipleSources, NativeSourceCase::UnknownScopeRestore}) {
        const auto mode = static_cast<unsigned>(scenario);
        std::printf("     departed source scenario=%u\n", mode);
        NativeAdjudicationFixture f; DWORD code = 99;
        if (!f.child.launch(L"--produce-native-source \"" + f.scratch.base.wstring() + L"\" " + std::to_wstring(mode)) ||
            WaitForSingleObject(f.child.value.hProcess, 15000) != WAIT_OBJECT_0 || !GetExitCodeProcess(f.child.value.hProcess, &code) || code || !f.source()) {
            std::printf("departed source: %s\n", f.error.c_str()); check(false, "actual departed CFO6 producer reconstructs"); continue;
        }
        const auto lineage = f.request.producers->lineage(); uint64_t source_resource = 0;
        for (const auto& r : lineage->original().resources) if (r.prepared.size() >= 4 && std::equal(r.prepared.begin(), r.prepared.begin() + 4, "CFO6")) source_resource = r.id;
        f.history = ControlCleanupFileHistory::read(lineage, lineage->original().context.session_id, source_resource, &f.error);
        if (!f.history) std::printf("CFO6 reconstruction: %s\n", f.error.c_str());
        const bool unknown_native = scenario == NativeSourceCase::UnknownRead || scenario == NativeSourceCase::UnknownReadReleased;
        check(f.history && f.history->source_resources().size() == 5 && f.history->preparation().source_binding &&
            f.history->unknown_effects() == unknown_native,
            "departed source retains exact reader/token/thread/lifetime and unknown native outcomes");
        if (!f.history) continue;
        if (scenario == NativeSourceCase::UnknownScopeRestore) {
            const auto& restore = f.history->source_resources()[3]->resource();
            check(restore.effect_pending && restore.effect_sequence == 1 && restore.effect_result.empty() &&
                restore.effect_intent.size() > 46 && std::equal(restore.effect_intent.begin(), restore.effect_intent.begin() + 4, "CXI1") &&
                restore.effect_intent[46] == static_cast<uint8_t>(FileAccessScopeApi::Restore),
                "lost original-thread Restore result remains the exact pending scope intent without a fabricated outcome");
        }
        if (scenario == NativeSourceCase::MultipleSources) {
            size_t sources = 0; bool all_reconstructed = true;
            std::vector<FileSourceBinding> bindings;
            std::vector<std::wstring> parents;
            for (const auto& resource : lineage->original().resources) {
                if (resource.kind != ControlCleanupResourceKind::FileSource || resource.prepared.size() < 4 ||
                    !std::equal(resource.prepared.begin(), resource.prepared.begin() + 4, "CFO6")) continue;
                ++sources;
                const auto each = ControlCleanupFileHistory::read(lineage, lineage->original().context.session_id, resource.id, &f.error);
                all_reconstructed &= each && each->source_resources().size() == 5 && each->preparation().source_binding &&
                    each->identity_known() && !each->unknown_effects();
                if (each && each->preparation().source_binding) {
                    bindings.push_back(*each->preparation().source_binding); parents.push_back(each->preparation().parent);
                }
            }
            check(sources == 2 && all_reconstructed && bindings.size() == 2 &&
                bindings[0].request.transfer_id != bindings[1].request.transfer_id &&
                bindings[0].request.generation != bindings[1].request.generation &&
                bindings[0].request.final_leaf == bindings[1].request.final_leaf &&
                bindings[0].file_object != bindings[1].file_object && parents.size() == 2 && parents[0] != parents[1],
                "CFO6 history reconstructs every same-leaf source under distinct pinned parents and transfer generations");
        } else if (scenario == NativeSourceCase::UnknownSeek || scenario == NativeSourceCase::UnknownRelease) {
            const auto& logical = f.history->source_resources().front()->resource();
            const auto api = scenario == NativeSourceCase::UnknownSeek ? FileSourceApi::Seek : FileSourceApi::Release;
            check(logical.effect_pending && logical.effect_sequence && logical.effect_result.empty() && logical.effect_intent.size() > 46 &&
                std::equal(logical.effect_intent.begin(), logical.effect_intent.begin() + 4, "CSI2") &&
                logical.effect_intent[46] == static_cast<uint8_t>(api),
                "unknown CFO6 Seek/Release remains the exact pending logical intent with no fabricated result");
        } else if (scenario >= NativeSourceCase::CancelHash && scenario != NativeSourceCase::MultipleSources &&
            scenario != NativeSourceCase::UnknownScopeRestore) {
            const auto& logical = *f.history->source_resources().front();
            const auto failed_api = scenario == NativeSourceCase::CancelRead ? FileSourceApi::Read :
                scenario == NativeSourceCase::CancelSeek ? FileSourceApi::Seek : FileSourceApi::HashChunk;
            const auto has_result = [&](FileSourceApi api, bool success) {
                return std::any_of(logical.records().begin(), logical.records().end(), [&](const auto& r) {
                    return r.kind == ControlCleanupRecordKind::Result && r.data.size() > 14 &&
                        std::equal(r.data.begin(), r.data.begin() + 4, "CSR2") && r.data[12] == static_cast<uint8_t>(api) && r.data[13] == static_cast<uint8_t>(success);
                });
            };
            check(has_result(failed_api, false) && has_result(FileSourceApi::Release, true),
                "reconstruction preserves the failed logical operation and later successful release as separate original results");
        }
        const auto grant = f.grant("departed-source-recovery"); f.claim = f.request.journal->claim_adjudication(*f.security, grant, now, &f.error);
        auto owner = f.owner(); const auto path = std::filesystem::path(f.history->preparation().parent) / f.history->preparation().leaf;
        check(owner && owner->dispose(&f.error) && owner->cleanup(&f.error) && std::filesystem::exists(path) && f.original_intact(),
            "new actual source owner verifies and preserves the file without replaying old reads or adopting old token handles");
    }
}

bool produce_file_source_successor(const std::filesystem::path& base, unsigned mode) {
    NativeAdjudicationFixture f(base);
    if (!f.ready_source(mode)) { std::printf("CFO6 successor setup: %s\n", f.error.c_str()); return false; }
    auto recovery = ControlCleanupFileSourceRecovery::allocate(f.claim, f.security, [] { return now; }, &f.error);
    if (!recovery) { std::printf("CFO6 successor allocate: %s\n", f.error.c_str()); return false; }
    const bool complete = recovery->reconcile(&f.error);
    const auto status = recovery->status();
    const bool unknown_effect = mode == static_cast<unsigned>(NativeSourceCase::UnknownRead) ||
        mode == static_cast<unsigned>(NativeSourceCase::UnknownSeek) ||
        mode == static_cast<unsigned>(NativeSourceCase::UnknownRelease) ||
        mode == static_cast<unsigned>(NativeSourceCase::UnknownScopeRestore);
    if (unknown_effect) {
        if (complete || status.unknown != 1 || status.pending != 1 || status.complete) {
            std::printf("CFO6 unknown successor state: complete=%u unknown=%zu pending=%zu error=%s\n",
                static_cast<unsigned>(complete), status.unknown, status.pending, f.error.c_str());
            return false;
        }
    } else if (!complete || status.sources != (mode == static_cast<unsigned>(NativeSourceCase::MultipleSources) ? 2u : 1u) ||
        status.unknown || status.pending || !status.complete) {
        std::printf("CFO6 confirmed successor state: complete=%u unknown=%zu pending=%zu error=%s\n",
            static_cast<unsigned>(complete), status.unknown, status.pending, f.error.c_str());
        return false;
    }
    ExitProcess(0);
}

void native_source_successor_recovery() {
    for (const auto mode : {static_cast<unsigned>(NativeSourceCase::Hashed),
            static_cast<unsigned>(NativeSourceCase::UnknownRead), static_cast<unsigned>(NativeSourceCase::UnknownSeek),
            static_cast<unsigned>(NativeSourceCase::UnknownRelease), static_cast<unsigned>(NativeSourceCase::MultipleSources),
            static_cast<unsigned>(NativeSourceCase::UnknownScopeRestore)}) {
        NativeAdjudicationFixture f;
        const auto command = L"--produce-file-source-successor \"" + f.scratch.base.wstring() + L"\" " + std::to_wstring(mode);
        DWORD code = 99;
        if (!f.child.launch(command) || WaitForSingleObject(f.child.value.hProcess, 30000) != WAIT_OBJECT_0 ||
            !GetExitCodeProcess(f.child.value.hProcess, &code) || code || !f.source()) {
            std::printf("CFO6 successor worker setup: %s exit=%lu\n", f.error.c_str(), code);
            check(false, "a departed CFO6 recovery worker leaves a durable source participant");
            continue;
        }
        const auto lineage = f.request.producers->lineage();
        uint64_t file = 0;
        for (const auto& resource : lineage->original().resources)
            if (resource.kind == ControlCleanupResourceKind::FileSource && resource.prepared.size() >= 4 &&
                std::equal(resource.prepared.begin(), resource.prepared.begin() + 4, "CFO6")) file = resource.id;
        const auto history = ControlCleanupFileHistory::read(lineage, lineage->original().context.session_id, file, &f.error);
        const auto grant = f.grant("native-source-second-successor");
        const auto claim = grant ? f.request.journal->claim_adjudication(*f.security, grant, now, &f.error) : nullptr;
        auto recovery = history && claim ? ControlCleanupFileSourceRecovery::allocate(claim, f.security, [] { return now; }, &f.error) : nullptr;
        if (!recovery) {
            std::printf("CFO6 second successor allocate: %s\n", f.error.c_str());
            check(false, "a second worker reconstructs source recovery from the exact first-worker proof");
            continue;
        }
        const auto before = f.request.journal->store_history(&f.error);
        const auto native_calls = [&](const std::shared_ptr<const ControlCleanupJournalHistory>& snapshot) {
            if (!snapshot) return SIZE_MAX;
            return static_cast<size_t>(std::count_if(snapshot->records().begin(), snapshot->records().end(), [](const auto& record) {
                return record.operation.data.size() >= 5 && std::equal(record.operation.data.begin(), record.operation.data.begin() + 4, "AFI1");
            }));
        };
        const auto before_calls = native_calls(before);
        const bool complete = recovery->reconcile(&f.error);
        const auto status = recovery->status();
        const auto after = f.request.journal->store_history(&f.error);
        const bool unknown_effect = mode == static_cast<unsigned>(NativeSourceCase::UnknownRead) ||
            mode == static_cast<unsigned>(NativeSourceCase::UnknownSeek) ||
            mode == static_cast<unsigned>(NativeSourceCase::UnknownRelease) ||
            mode == static_cast<unsigned>(NativeSourceCase::UnknownScopeRestore);
        const auto current_sessions = f.request.journal->sessions();
        const auto current = claim ? std::find_if(current_sessions.begin(), current_sessions.end(), [&](const auto& session) {
            return session.context == claim->owner();
        }) : current_sessions.end();
        size_t source_count = 0, terminal_participants = 0;
        for (const auto& source : lineage->original().resources) {
            if (source.kind != ControlCleanupResourceKind::FileSource || source.prepared.size() < 4 ||
                !std::equal(source.prepared.begin(), source.prepared.begin() + 4, "CFO6")) continue;
            ++source_count;
            if (current == current_sessions.end()) continue;
            const auto participant_id = ControlCleanupAdjudicationClaim::participant_resource_id(
                lineage->original().context.session_id, source.id, 12);
            const auto participant = std::find_if(current->resources.begin(), current->resources.end(),
                [&](const auto& resource) { return resource.id == participant_id; });
            if (participant != current->resources.end() && participant->retirement_evidence.size() >= 4 &&
                participant->disposition == (unknown_effect ? ControlCleanupDisposition::Abandoned : ControlCleanupDisposition::Verified))
                ++terminal_participants;
        }
        const size_t expected_sources = mode == static_cast<unsigned>(NativeSourceCase::MultipleSources) ? 2u : 1u;
        const bool disposition_recorded = source_count == expected_sources && terminal_participants == source_count;
        // The normal coordinator settles the ClipboardStaging inventory before
        // it records process-exit-only resources such as the CTS1 transport
        // placeholder. This fixture has no staging entries, but still needs
        // that same coordinator step before whole-lineage finalization.
        std::string tree_error;
        const auto file_tree = ControlCleanupFileTreeRecovery::allocate(claim, f.security, [] { return now; }, &tree_error);
        const bool tree_complete = file_tree && file_tree->reconcile(&tree_error) && file_tree->status().complete;
        bool transport_exit_certified = false;
        const auto after_exit_participants = f.request.journal->sessions();
        const auto claimant_after_exit = std::find_if(after_exit_participants.begin(), after_exit_participants.end(),
            [&](const auto& session) { return session.context == claim->owner(); });
        if (claimant_after_exit != after_exit_participants.end()) for (const auto& source : lineage->original().resources) {
            if (source.kind != ControlCleanupResourceKind::Transport || source.prepared != std::vector<uint8_t>{'C','T','S','1'}) continue;
            const auto participant_id = ControlCleanupAdjudicationClaim::participant_resource_id(
                lineage->original().context.session_id, source.id, 14);
            const auto participant = std::find_if(claimant_after_exit->resources.begin(), claimant_after_exit->resources.end(),
                [&](const auto& resource) { return resource.id == participant_id; });
            transport_exit_certified = participant != claimant_after_exit->resources.end() &&
                participant->prepared.size() >= 4 && std::equal(participant->prepared.begin(), participant->prepared.begin() + 4, "CTP1") &&
                participant->disposition == ControlCleanupDisposition::Verified && participant->retirement_evidence.size() >= 4 &&
                std::equal(participant->retirement_evidence.begin(), participant->retirement_evidence.begin() + 4, "CTE1");
            break;
        }
        bool finalization_state_valid = true;
        if (unknown_effect) {
            const auto before_finalize = f.request.journal->store_history(&f.error);
            std::string finalization_error;
            const bool finalized = claim->finalize(*f.security, now, &finalization_error);
            const auto after_finalize = f.request.journal->store_history(&f.error);
            bool same_sessions = before_finalize && after_finalize &&
                before_finalize->sessions().size() == after_finalize->sessions().size();
            if (same_sessions) for (size_t n = 0; n < before_finalize->sessions().size(); ++n) {
                const auto& before_session = before_finalize->sessions()[n];
                const auto& after_session = after_finalize->sessions()[n];
                same_sessions &= before_session.context == after_session.context && before_session.ended == after_session.ended &&
                    before_session.recovery_root == after_session.recovery_root &&
                    before_session.adjudication_session == after_session.adjudication_session &&
                    before_session.resources == after_session.resources;
            }
            finalization_state_valid = tree_complete && transport_exit_certified && !finalized && !finalization_error.empty() && same_sessions &&
                before_finalize->sequence() == after_finalize->sequence() && before_finalize->head() == after_finalize->head();
        } else {
            const auto before_finalize = f.request.journal->store_history(&f.error);
            const auto sequence_before = f.request.journal->sequence();
            std::string finalization_error;
            const bool finalized = claim->finalize(*f.security, now, &finalization_error);
            const bool replayed = finalized && f.request.journal->reconcile(&finalization_error);
            const auto after_finalize = replayed ? f.request.journal->store_history(&finalization_error) : nullptr;
            std::vector<std::vector<uint8_t>> original_frames_before, original_frames_after;
            const auto original_session = lineage->original().context.session_id;
            if (before_finalize) for (const auto& record : before_finalize->records())
                if (record.session == original_session) original_frames_before.push_back(record.frame);
            if (after_finalize) for (const auto& record : after_finalize->records())
                if (record.session == original_session) original_frames_after.push_back(record.frame);
            const bool all_terminal = after_finalize && !after_finalize->sessions().empty() &&
                std::all_of(after_finalize->sessions().begin(), after_finalize->sessions().end(), [](const auto& session) {
                    return session.ended && session.verified();
                });
            const bool finalize_recorded = after_finalize && std::any_of(after_finalize->records().begin(),
                after_finalize->records().end(), [](const auto& record) {
                    return record.operation.kind == ControlCleanupRecordKind::AdjudicationFinalize;
                });
            finalization_state_valid = tree_complete && transport_exit_certified && finalized && replayed && before_finalize && after_finalize && all_terminal && finalize_recorded &&
                after_finalize->sequence() == sequence_before + 1 && original_frames_before == original_frames_after;
            if (!finalization_state_valid) std::printf("CFO6 finalization detail: tree=%u transport_certificate=%u finalized=%u replayed=%u before=%u after=%u all_terminal=%u record=%u sequence=%llu/%llu frames=%zu/%zu error=%s tree_error=%s\n",
                static_cast<unsigned>(tree_complete), static_cast<unsigned>(transport_exit_certified),
                static_cast<unsigned>(finalized), static_cast<unsigned>(replayed), static_cast<unsigned>(!!before_finalize),
                static_cast<unsigned>(!!after_finalize), static_cast<unsigned>(all_terminal), static_cast<unsigned>(finalize_recorded),
                static_cast<unsigned long long>(sequence_before), static_cast<unsigned long long>(after_finalize ? after_finalize->sequence() : 0),
                original_frames_before.size(), original_frames_after.size(), finalization_error.c_str(), tree_error.c_str());
        }
        const bool passed = (unknown_effect ? !complete && status.unknown == source_count && status.pending == source_count :
                complete && status.complete && status.sources == source_count) && disposition_recorded &&
            before_calls != SIZE_MAX && native_calls(after) == before_calls && finalization_state_valid;
        if (!passed) std::printf("CFO6 successor result: mode=%u complete=%u current=%u sources=%zu inspected=%zu resolved=%zu cleaned=%zu unknown=%zu pending=%zu blocked=%zu calls=%zu/%zu error=%s\n",
            mode, static_cast<unsigned>(complete), static_cast<unsigned>(status.source_current), status.sources, status.inspected,
            status.resolved, status.cleaned, status.unknown, status.pending, status.blocked, before_calls, native_calls(after), status.error.c_str());
        check(passed,
            unknown_effect ? "successor preserves unknown CFO6 effects as Abandoned without replay and finalization leaves the source journal unchanged" :
                "successor reuses confirmed CFO6 proofs and AdjudicationFinalize replays with unchanged original operation frames");
    }
}

void native_file_tree_coordinator() {
    AdjudicationFixture f;
    if (!f.ready()) { check(false, "ClipboardStaging tree source reconstructs for coordinator"); return; }
    std::string error;
    const auto original = f.request.producers->lineage()->original().context.session_id;
    auto claim = f.request.journal->claim_adjudication(*f.security, f.grant("file-tree-coordinator"), now, &error);
    auto tree = claim ? ControlCleanupFileTreeRecovery::allocate(claim, f.security, [] { return now; }, &error) : nullptr;
    if (!tree) { std::printf("tree coordinator allocate: %s\n", error.c_str()); check(false, "ClipboardStaging coordinator allocates all durable participants"); return; }
    const auto initial = tree->status();
    check(initial.participants >= 5 && initial.native_participants >= 4 && initial.logical_participants >= 1 &&
        initial.borrow_participants >= 1 && initial.barrier_participants >= 1 &&
        initial.pending == initial.participants && initial.source_current,
        "ClipboardStaging coordinator discovers payload, sidecar, directories, receiver and barrier from one sealed source point");
    const bool complete = tree->reconcile(&error);
    const auto after = tree->status();
    check(!complete && after.source_current && after.cleaned >= after.native_participants && after.resolved >= after.native_participants &&
        after.pending >= 1 && after.blocked >= 1 && !error.empty(),
        "child-to-parent native participants settle independently while the unproved lifetime barrier remains pending");
    check(claim && claim->lineage().original().context.session_id == original,
        "tree coordinator keeps the original source lineage attached to its durable claim");

    // A second coordinator in the same worker must rebuild terminal native
    // participants from their durable CFX2 preparations instead of allocating
    // another process-local owner or repeating Delete.
    error.clear();
    auto rebuilt = ControlCleanupFileTreeRecovery::allocate(claim, f.security, [] { return now; }, &error);
    const bool rebuilt_complete = rebuilt && rebuilt->reconcile(&error);
    const auto rebuilt_status = rebuilt ? rebuilt->status() : ControlCleanupFileTreeRecoveryStatus{};
    const bool retained = rebuilt && rebuilt_status.cleaned >= after.cleaned && rebuilt_status.pending >= 1;
    if (!retained) std::printf("tree rebuild status: allocated=%u complete=%u cleaned=%zu prior=%zu pending=%zu prior-pending=%zu error=%s\n",
        static_cast<unsigned>(bool(rebuilt)), static_cast<unsigned>(rebuilt_complete),
        rebuilt_status.cleaned, after.cleaned, rebuilt_status.pending, after.pending, error.c_str());
    check(retained,
        "durable participant preparations rebuild terminal native state without duplicate ownership");
}

void adjudication_barrier_member_scoping() {
    AdjudicationFixture f;
    if (!f.ready_scoped_barriers()) {
        std::printf("scoped barriers source: %s\n", f.error.c_str());
        check(false, "two independent ClipboardStaging generations reconstruct from one exited producer");
        return;
    }
    const auto& lineage = *f.request.producers->lineage();
    uint64_t first_barrier = 0, second_barrier = 0;
    for (const auto& resource : lineage.original().resources) {
        if (resource.kind != ControlCleanupResourceKind::ClipboardStaging || resource.prepared.size() < 55 ||
            !std::equal(resource.prepared.begin(), resource.prepared.begin() + 4, "CBP1")) continue;
        uint64_t generation = 0;
        for (unsigned i = 0; i != 8; ++i) generation |= uint64_t(resource.prepared[46 + i]) << (8 * i);
        if (generation == 77) first_barrier = resource.id;
        if (generation == 88) second_barrier = resource.id;
    }
    const auto claim = f.request.journal->claim_adjudication(*f.security,
        f.grant("barrier-member-generation-scope"), now, &f.error);
    std::string error;
    const auto tree = claim ? ControlCleanupFileTreeRecovery::allocate(claim, f.security, [] { return now; }, &error) : nullptr;
    const bool complete = tree && tree->reconcile(&error);
    const auto state = tree ? tree->status() : ControlCleanupFileTreeRecoveryStatus{};
    const auto sessions = f.request.journal->sessions();
    const auto successor = claim ? std::find_if(sessions.begin(), sessions.end(), [&](const auto& session) {
        return session.context == claim->owner();
    }) : sessions.end();
    auto participant = [&](uint64_t source) -> const ControlCleanupResource* {
        if (successor == sessions.end() || !source) return nullptr;
        const auto id = ControlCleanupAdjudicationClaim::participant_resource_id(
            lineage.original().context.session_id, source, 4);
        const auto found = std::find_if(successor->resources.begin(), successor->resources.end(),
            [id](const auto& resource) { return resource.id == id; });
        return found == successor->resources.end() ? nullptr : &*found;
    };
    const auto* first = participant(first_barrier);
    const auto* second = participant(second_barrier);
    check(first_barrier && second_barrier && first_barrier != second_barrier && !complete && state.pending > 0 &&
        second && second->disposition == ControlCleanupDisposition::Verified &&
        second->retirement_evidence.size() >= 4 &&
        std::equal(second->retirement_evidence.begin(), second->retirement_evidence.begin() + 4, "CTE6") &&
        (!first || first->disposition != ControlCleanupDisposition::Verified),
        "an empty second generation terminalizes from its exact barrier members while the first generation's unknown receiver stays pending");
}

void native_file_tree_successor_worker() {
    // The first worker creates the claim, settles native file participants and
    // exits. The parent process then opens the same journal and creates a new
    // claim, which must rebuild the durable participants from the predecessor
    // evidence without adopting the old owner or issuing another Delete.
    AdjudicationFixture f;
    if (!f.ready(2, {}, true)) {
        std::printf("successor file tree: %s\n", f.error.c_str());
        check(false, "a departed worker leaves a recoverable ClipboardStaging tree");
        return;
    }
    auto count_deletes = [&] {
        const auto snapshot = f.request.journal->store_history(&f.error);
        size_t count = 0;
        if (!snapshot) return count;
        for (const auto& entry : snapshot->records())
            if (entry.operation.data.size() >= 5 && std::equal(entry.operation.data.begin(), entry.operation.data.begin() + 4, "AFI1") &&
                entry.operation.data[4] == 5) ++count;
        return count;
    };
    const auto before = count_deletes();
    auto claim = f.request.journal->claim_adjudication(*f.security, f.grant("file-tree-successor-worker"), now, &f.error);
    std::string error;
    auto tree = claim ? ControlCleanupFileTreeRecovery::allocate(claim, f.security, [] { return now; }, &error) : nullptr;
    if (!tree) {
        std::printf("successor file tree allocate: %s\n", error.c_str());
        check(false, "a successor worker rebuilds the durable ClipboardStaging participants");
        return;
    }
    const auto initial = tree->status();
    const auto complete = tree->reconcile(&error);
    const auto after = tree->status();
    check(claim && initial.participants >= 5 && initial.native_participants >= 4 && initial.borrow_participants >= 1 &&
        initial.barrier_participants >= 1 && after.cleaned >= after.native_participants && after.pending >= 1 && !complete,
        "a successor claim reconstructs native, receiver, borrow and barrier participants across worker processes");
    check(count_deletes() == before,
        "successor participant recovery reuses predecessor terminal evidence without repeating native Delete");
}
