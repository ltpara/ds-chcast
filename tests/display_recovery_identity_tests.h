namespace {
std::vector<uint8_t> recovery_file_bytes(HANDLE file) {
    LARGE_INTEGER size{}, start{};
    if (!GetFileSizeEx(file, &size) || size.QuadPart < 0 || size.QuadPart > 1024 * 1024 ||
        !SetFilePointerEx(file, start, nullptr, FILE_BEGIN)) return {};
    std::vector<uint8_t> bytes(static_cast<size_t>(size.QuadPart));
    DWORD read = 0;
    if (!ReadFile(file, bytes.data(), static_cast<DWORD>(bytes.size()), &read, nullptr) || read != bytes.size()) return {};
    return bytes;
}
void recovery_identity_tests(const std::wstring& directory) {
    using Kind = chast::DisplayRecoveryKind;
    using Record = chast::DisplayTopologyRecordKind;
    using namespace recovery_identity_fixture;
    const auto original_context = context;
    std::string first_id;
    unsigned cases = 0;
    for (const auto kind : {Kind::Topology, Kind::PersistentMode}) {
        const auto path = directory + L"\\identity-" + std::to_wstring(++cases);
        std::string error;
        File file{chast::create_identified_display_recovery_store(path, kind, &error)};
        check(file.value != INVALID_HANDLE_VALUE, "publish immutable identity before a display recovery snapshot");
        if (file.value == INVALID_HANDLE_VALUE) continue;
        std::vector<chast::DisplayTopologyRecord> records;
        bool partial = false, present = false;
        chast::DisplayRecoveryIdentity identity;
        check(chast::load_display_topology_records(file.value, records, &partial, &error) && !partial && records.size() == 1 &&
            chast::read_display_recovery_identity(records, kind, identity, present, &error) && present &&
            identity.context == original_context && identity.transaction_id.size() == 32 && identity.transaction_id != first_id,
            "new journals preserve distinct transaction IDs and the exact synthetic boot/login");
        if (records.empty()) continue;
        first_id = identity.transaction_id;
        const auto bytes = recovery_file_bytes(file.value);
        check(!chast::append_display_topology_record(file.value, Record::Identity, records[0].payload.data(),
            records[0].payload.size(), &error) && recovery_file_bytes(file.value) == bytes,
            "a second identity cannot replace or extend the original ownership evidence");
        File competing{chast::create_identified_display_recovery_store(path, kind, &error)};
        check(competing.value == INVALID_HANDLE_VALUE && recovery_file_bytes(file.value) == bytes,
            "creation cannot overwrite an existing identified transaction");
        check(chast::validate_display_recovery_context(records, kind, &error), "the original context admits its own active recovery");
        check(!chast::read_display_recovery_identity(records, kind == Kind::Topology ? Kind::PersistentMode : Kind::Topology,
            identity, present, &error) && !present && identity.transaction_id.empty(),
            "a mode identity cannot be used as a topology identity or vice versa");
        for (const std::string mismatch : {"boot", "login", "session", "user", "unavailable"}) {
            ++cases;
            if (mismatch == "boot") ++context.boot_id;
            if (mismatch == "login") ++context.authentication_id;
            if (mismatch == "session") ++context.session_id;
            if (mismatch == "user") context.owner_sid = "S-1-5-21-1-2-3-1002";
            unavailable = mismatch == "unavailable";
            check(!chast::validate_display_recovery_context(records, kind, &error) && recovery_file_bytes(file.value) == bytes,
                "wrong or unreadable context refuses recovery without rewriting the original evidence");
            context = original_context; unavailable = false;
        }
        const int32_t terminal = 4;
        check(chast::append_display_topology_record(file.value, Record::Terminal, &terminal, sizeof(terminal), &error),
            "persist an existing retained decision for metadata-only archival");
        const auto completed_bytes = recovery_file_bytes(file.value);
        CloseHandle(file.value); file.value = INVALID_HANDLE_VALUE;
        unavailable = true; const auto before_reads = reads;
        const bool archived = kind == Kind::Topology ? chast::recover_display_topology_state_at(path, &error, true) != chast::DisplayTopologyRestore::Failed
            : chast::recover_persistent_display_mode_state_at(path, &error, {}, true) != chast::PersistentModeRecoveryResult::Failed;
        check(archived && reads == before_reads, "terminal metadata archival never requires or fabricates the current boot/login");
        unavailable = false;
        File retained{chast::open_display_topology_store(path + L".last", &error)};
        check(retained.value != INVALID_HANDLE_VALUE && recovery_file_bytes(retained.value) == completed_bytes,
            "terminal archival preserves the original context and complete journal bytes");
        if (retained.value != INVALID_HANDLE_VALUE) { CloseHandle(retained.value); retained.value = INVALID_HANDLE_VALUE; }
        DeleteFileW((path + L".last").c_str()); DeleteFileW(path.c_str());
    }
    for (const std::string fault : {"size", "magic", "version", "kind", "id", "sid", "auth", "reserved", "padding", "id-tail", "sid-tail",
        "misplaced", "duplicate", "sequence", "mixed-kind"}) {
        const auto path = directory + L"\\identity-" + std::to_wstring(++cases);
        std::string error;
        File file{chast::create_identified_display_recovery_store(path, Kind::Topology, &error)};
        std::vector<chast::DisplayTopologyRecord> records;
        bool partial = false, present = true;
        chast::DisplayRecoveryIdentity decoded;
        check(file.value != INVALID_HANDLE_VALUE && chast::load_display_topology_records(file.value, records, &partial, &error),
            "load an isolated valid identity before corruption checks");
        if (records.empty()) continue;
        auto& payload = records[0].payload;
        chast::recovery_identity_detail::Packed damaged{};
        std::memcpy(&damaged, payload.data(), sizeof(damaged));
        if (fault == "magic") ++damaged.magic;
        if (fault == "version") ++damaged.version;
        if (fault == "kind") damaged.kind = 99;
        if (fault == "id") damaged.transaction_id[0] = 'X';
        if (fault == "sid") damaged.owner_sid[0] = 'x';
        if (fault == "auth") damaged.authentication_id = 0;
        if (fault == "reserved") damaged.reserved = 1;
        if (fault == "padding") damaged.padding[0] = 1;
        if (fault == "id-tail") damaged.transaction_id[32] = 'f';
        if (fault == "sid-tail") damaged.owner_sid[255] = 'x';
        std::memcpy(payload.data(), &damaged, sizeof(damaged));
        if (fault == "size") payload.pop_back();
        if (fault == "misplaced") records.insert(records.begin(), {Record::Recovery, 1, {1}});
        if (fault == "duplicate") { auto copy = records[0]; copy.sequence = 2; records.push_back(copy); }
        if (fault == "sequence") records[0].sequence = 2;
        if (fault == "mixed-kind") records.push_back({Record::PersistentMode, 2, {1}});
        decoded.transaction_id = "stale";
        check(!chast::read_display_recovery_identity(records, Kind::Topology, decoded, present, &error) &&
            !present && decoded.transaction_id.empty(), "malformed or conflicting ownership never publishes a partial/stale identity");
        CloseHandle(file.value); file.value = INVALID_HANDLE_VALUE; DeleteFileW(path.c_str());
    }
    for (const std::string fault : {"legacy", "torn-first", "context-missing", "context-change", "invalid-context", "invalid-kind"}) {
        const auto path = directory + L"\\identity-" + std::to_wstring(++cases);
        std::string error;
        File file;
        if (fault == "legacy" || fault == "torn-first") {
            file.value = chast::create_display_topology_store(path, &error);
            const int32_t terminal = 3;
            if (fault == "legacy") check(chast::append_display_topology_record(file.value, Record::Terminal, &terminal,
                sizeof(terminal), &error), "create an isolated pre-identity terminal record");
            else {
                const uint8_t tail = 0; DWORD written = 0;
                check(WriteFile(file.value, &tail, 1, &written, nullptr) && written == 1 && FlushFileBuffers(file.value),
                    "write only an isolated incomplete first frame");
            }
            const auto before = recovery_file_bytes(file.value);
            check(!chast::append_display_topology_record(file.value, Record::Identity, &terminal, sizeof(terminal), &error) &&
                recovery_file_bytes(file.value) == before, "legacy or torn evidence cannot acquire newly invented ownership");
            if (fault == "legacy") {
                std::vector<chast::DisplayTopologyRecord> records; bool partial = false, present = true;
                chast::DisplayRecoveryIdentity identity;
                const auto before_reads = reads;
                check(chast::load_display_topology_records(file.value, records, &partial, &error) &&
                    chast::read_display_recovery_identity(records, Kind::Topology, identity, present, &error) && !present &&
                    identity.transaction_id.empty() && chast::validate_display_recovery_context(records, Kind::Topology, &error) &&
                    reads == before_reads, "legacy single-transaction compatibility never fabricates current ownership");
            }
        } else {
            reads = 0; unavailable = fault == "context-missing"; change_after_first_read = fault == "context-change";
            if (fault == "invalid-context") context.has_boot_id = false;
            file.value = chast::create_identified_display_recovery_store(path,
                fault == "invalid-kind" ? static_cast<Kind>(99) : Kind::Topology, &error);
            check(file.value == INVALID_HANDLE_VALUE, "invalid or changing ownership cannot return a writable recovery capability");
            unavailable = change_after_first_read = false; context = original_context;
            if (fault == "context-change") {
                file.value = chast::open_display_topology_store(path, &error);
                std::vector<chast::DisplayTopologyRecord> records; bool partial = false, present = false;
                chast::DisplayRecoveryIdentity identity;
                check(file.value != INVALID_HANDLE_VALUE && chast::load_display_topology_records(file.value, records, &partial, &error) &&
                    records.size() == 1 && chast::read_display_recovery_identity(records, Kind::Topology, identity, present, &error) &&
                    present && identity.context == original_context, "a publication-time context change retains the first durable identity without a device snapshot");
            } else check(GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES,
                "invalid initial context fails before creating any pending journal");
        }
        if (file.value != INVALID_HANDLE_VALUE) { CloseHandle(file.value); file.value = INVALID_HANDLE_VALUE; }
        DeleteFileW(path.c_str());
    }
    for (const auto kind : {Kind::Topology, Kind::PersistentMode}) {
        const auto path = directory + L"\\identity-" + std::to_wstring(++cases);
        std::string error;
        File file{chast::create_identified_display_recovery_store(path, kind, &error)};
        check(file.value != INVALID_HANDLE_VALUE, "create isolated identified evidence for interrupted-prefix verification");
        if (file.value == INVALID_HANDLE_VALUE) continue;
        const auto bytes = recovery_file_bytes(file.value);
        CloseHandle(file.value); file.value = INVALID_HANDLE_VALUE;
        const bool rejected = kind == Kind::Topology ? chast::recover_display_topology_state_at(path, &error) == chast::DisplayTopologyRestore::Failed
            : chast::recover_persistent_display_mode_state_at(path, &error) == chast::PersistentModeRecoveryResult::Failed;
        file.value = chast::open_display_topology_store(path, &error);
        check(rejected && file.value != INVALID_HANDLE_VALUE && recovery_file_bytes(file.value) == bytes,
            "identity-only interruption cannot authorize display recovery or invent a terminal result");
        if (file.value != INVALID_HANDLE_VALUE) { CloseHandle(file.value); file.value = INVALID_HANDLE_VALUE; }
        DeleteFileW(path.c_str());
    }
    for (const auto kind : {Kind::Topology, Kind::PersistentMode}) {
        for (const bool wrong_kind : {false, true}) {
            const auto path = directory + L"\\identity-" + std::to_wstring(++cases);
            std::string error;
            chast::DisplayRecoveryIdentity identity{std::string(32, 'a'), kind, original_context};
            chast::recovery_identity_detail::Packed packed{};
            check(chast::recovery_identity_detail::pack(identity, packed), "encode original identity for a disk corruption scenario");
            if (wrong_kind) packed.kind = static_cast<uint32_t>(kind == Kind::Topology ? Kind::PersistentMode : Kind::Topology);
            else ++packed.version;
            File file{chast::create_display_topology_store(path, &error)};
            const int32_t terminal = 4;
            check(file.value != INVALID_HANDLE_VALUE && chast::append_display_topology_record(file.value, Record::Identity,
                &packed, sizeof(packed), &error) && chast::append_display_topology_record(file.value, Record::Terminal,
                &terminal, sizeof(terminal), &error), "persist checksummed but semantically invalid ownership in an isolated journal");
            if (file.value == INVALID_HANDLE_VALUE) continue;
            const auto bytes = recovery_file_bytes(file.value);
            CloseHandle(file.value); file.value = INVALID_HANDLE_VALUE;
            const bool rejected = kind == Kind::Topology ? chast::recover_display_topology_state_at(path, &error, true) == chast::DisplayTopologyRestore::Failed
                : chast::recover_persistent_display_mode_state_at(path, &error, {}, true) == chast::PersistentModeRecoveryResult::Failed;
            file.value = chast::open_display_topology_store(path, &error);
            check(rejected && file.value != INVALID_HANDLE_VALUE && recovery_file_bytes(file.value) == bytes &&
                GetFileAttributesW((path + L".last").c_str()) == INVALID_FILE_ATTRIBUTES,
                "even metadata-only production recovery rejects corrupted or cross-kind identity without retiring evidence");
            if (file.value != INVALID_HANDLE_VALUE) { CloseHandle(file.value); file.value = INVALID_HANDLE_VALUE; }
            DeleteFileW(path.c_str());
        }
    }
    {
        const auto path = directory + L"\\identity-" + std::to_wstring(++cases);
        std::string error;
        context.boot_id = 0;
        File file{chast::create_identified_display_recovery_store(path, Kind::Topology, &error)};
        std::vector<chast::DisplayTopologyRecord> records; bool partial = false, present = false;
        chast::DisplayRecoveryIdentity identity;
        check(file.value != INVALID_HANDLE_VALUE && chast::load_display_topology_records(file.value, records, &partial, &error) &&
            chast::read_display_recovery_identity(records, Kind::Topology, identity, present, &error) && present &&
            identity.context.has_boot_id && identity.context.boot_id == 0 &&
            chast::validate_display_recovery_context(records, Kind::Topology, &error),
            "a known zero boot counter remains valid and distinct from missing ownership evidence");
        context = original_context;
        if (file.value != INVALID_HANDLE_VALUE) { CloseHandle(file.value); file.value = INVALID_HANDLE_VALUE; }
        DeleteFileW(path.c_str());
    }
    std::printf("recovery identity scenarios: %u/%u %s\n", cases, cases, failures ? "FAIL" : "PASS");
}
} // namespace
