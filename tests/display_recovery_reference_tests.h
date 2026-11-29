namespace {
void recovery_reference_tests(const std::wstring& directory) {
    using Kind = chast::DisplayRecoveryKind;
    using Record = chast::DisplayTopologyRecordKind;
    using Reference = chast::DisplayRecoveryReference;
    unsigned count = 0;
    for (const auto kind : {Kind::Topology, Kind::PersistentMode}) {
        for (const std::string scenario : {"exact", "progress", "terminal", "torn", "corrupt", "rewrite", "replacement", "wrong-path",
            "hardlink", "truncated", "legacy", "identity-only", "terminal-capture", "wrong-context", "wrong-kind", "boundary"}) {
            std::printf("recovery reference %s kind=%u\n", scenario.c_str(), unsigned(kind));
            const auto path = directory + L"\\reference-" + std::to_wstring(++count);
            std::string error;
            File file{scenario == "legacy" ? chast::create_display_topology_store(path, &error) :
                chast::create_identified_display_recovery_store(path, kind, &error)};
            check(file.value != INVALID_HANDLE_VALUE, "create only an isolated dependency reference fixture");
            if (file.value == INVALID_HANDLE_VALUE) continue;
            uint32_t value = 42;
            const auto record_kind = kind == Kind::Topology ? Record::Recovery : Record::PersistentMode;
            if (scenario != "identity-only") check(chast::append_display_topology_record(file.value, record_kind, &value, sizeof(value), &error),
                "append a checksummed structural payload; snapshot semantics are validated separately");
            if (scenario == "terminal-capture") {
                const int32_t terminal = 3;
                check(chast::append_display_topology_record(file.value, Record::Terminal, &terminal, sizeof(terminal), &error),
                    "persist a completed fixture before attempting a new dependency");
            }
            const auto before = recovery_file_bytes(file.value);
            Reference reference; reference.identity.transaction_id = "stale";
            if (scenario == "wrong-context") ++recovery_identity_fixture::context.boot_id;
            const bool captured = chast::capture_display_recovery_reference(file.value, path,
                scenario == "wrong-kind" ? (kind == Kind::Topology ? Kind::PersistentMode : Kind::Topology) : kind, reference, &error);
            if (scenario == "wrong-context") --recovery_identity_fixture::context.boot_id;
            const bool refused = scenario == "legacy" || scenario == "identity-only" || scenario == "terminal-capture" ||
                scenario == "wrong-context" || scenario == "wrong-kind";
            check(captured == !refused && recovery_file_bytes(file.value) == before &&
                (captured || reference.identity.transaction_id.empty()),
                "reference capture preserves bytes and only binds a complete original non-terminal identified transaction");
            if (!captured) {
                CloseHandle(file.value); file.value = INVALID_HANDLE_VALUE; DeleteFileW(path.c_str()); continue;
            }
            std::vector<uint8_t> encoded;
            Reference decoded;
            check(chast::encode_display_recovery_reference(reference, encoded, &error) &&
                chast::decode_display_recovery_reference(encoded, decoded, &error) && decoded == reference,
                "canonical CRR1 preserves transaction, file, frame boundary and SHA-256 evidence");
            if (scenario == "progress" || scenario == "terminal") {
                ++value;
                check(chast::append_display_topology_record(file.value, scenario == "terminal" ? Record::Terminal : record_kind,
                    &value, sizeof(value), &error), "append later evidence without modifying the saved dependency prefix");
            }
            if (scenario == "torn") {
                const BYTE tail = 0; DWORD written = 0; LARGE_INTEGER end{};
                check(SetFilePointerEx(file.value, end, nullptr, FILE_END) && WriteFile(file.value, &tail, 1, &written, nullptr) &&
                    written == 1 && FlushFileBuffers(file.value), "create only an incomplete fixture suffix");
            }
            if (scenario == "corrupt") {
                LARGE_INTEGER offset{}; offset.QuadPart = static_cast<LONGLONG>(before.size() - 1); DWORD written = 0;
                const BYTE changed = before.back() ^ 1;
                check(SetFilePointerEx(file.value, offset, nullptr, FILE_BEGIN) && WriteFile(file.value, &changed, 1, &written, nullptr) &&
                    written == 1 && FlushFileBuffers(file.value), "corrupt only a fixture payload checksum");
            }
            if (scenario == "rewrite" || scenario == "truncated") {
                std::vector<chast::DisplayTopologyRecord> records; bool partial = false;
                check(chast::load_display_topology_records(file.value, records, &partial, &error) && records.size() == 2,
                    "locate the first validated frame boundary for an in-place fixture edit");
                LARGE_INTEGER end{}; end.QuadPart = static_cast<LONGLONG>(records.front().end_offset);
                check(SetFilePointerEx(file.value, end, nullptr, FILE_BEGIN) && SetEndOfFile(file.value) && FlushFileBuffers(file.value),
                    "truncate only the isolated dependency fixture");
                if (scenario == "rewrite") {
                    ++value;
                    check(chast::append_display_topology_record(file.value, record_kind, &value, sizeof(value), &error),
                        "rewrite the same-size frame with a valid new checksum to test prefix hashing");
                }
            }
            if (scenario == "replacement") {
                CloseHandle(file.value); file.value = INVALID_HANDLE_VALUE;
                check(MoveFileW(path.c_str(), (path + L".original").c_str()) &&
                    CopyFileW((path + L".original").c_str(), path.c_str(), TRUE),
                    "create a byte-identical replacement while retaining the original file identity");
                file.value = chast::open_display_topology_store(path, &error);
            }
            if (scenario == "hardlink") {
                CloseHandle(file.value); file.value = INVALID_HANDLE_VALUE;
                check(CreateHardLinkW((path + L".alias").c_str(), path.c_str(), nullptr), "add only a fixture-owned hard link");
                file.value = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE | DELETE | READ_CONTROL | WRITE_DAC,
                    FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
            }
            if (scenario == "boundary") --decoded.prefix_bytes;
            const auto after = recovery_file_bytes(file.value);
            recovery_identity_fixture::unavailable = true;
            const auto reads = recovery_identity_fixture::reads;
            const bool exact = chast::validate_display_recovery_reference(file.value, scenario == "wrong-path" ? path + L".other" : path,
                decoded, false, &error);
            const bool progress = chast::validate_display_recovery_reference(file.value, scenario == "wrong-path" ? path + L".other" : path,
                decoded, true, &error);
            recovery_identity_fixture::unavailable = false;
            check(exact == (scenario == "exact") && progress == (scenario == "exact" || scenario == "progress" || scenario == "terminal") &&
                recovery_identity_fixture::reads == reads && recovery_file_bytes(file.value) == after,
                "verification distinguishes original bytes, allowed append, replacement, rewrite and unresolved tails without current-context reads");
            if (file.value != INVALID_HANDLE_VALUE) { CloseHandle(file.value); file.value = INVALID_HANDLE_VALUE; }
            DeleteFileW((path + L".alias").c_str()); DeleteFileW(path.c_str()); DeleteFileW((path + L".original").c_str());
        }
    }
    {
        const auto path = directory + L"\\reference-codec";
        std::string error;
        File file{chast::create_identified_display_recovery_store(path, Kind::Topology, &error)};
        const uint32_t value = 42;
        Reference reference;
        std::vector<uint8_t> encoded;
        check(file.value != INVALID_HANDLE_VALUE && chast::append_display_topology_record(file.value, Record::Recovery, &value, sizeof(value), &error) &&
            chast::capture_display_recovery_reference(file.value, path, Kind::Topology, reference, &error) &&
            chast::encode_display_recovery_reference(reference, encoded, &error), "capture an isolated original reference for canonical decode checks");
        for (const std::string fault : {"size", "magic", "version", "reserved", "file-id", "zero-sequence", "huge-sequence", "zero-size", "huge-size", "digest", "checksum"}) {
            ++count;
            auto broken = encoded;
            chast::recovery_reference_detail::PackedReference packed{};
            std::memcpy(&packed, broken.data(), sizeof(packed));
            if (fault == "magic") ++packed.magic;
            if (fault == "version") ++packed.version;
            if (fault == "reserved") packed.reserved_file = 1;
            if (fault == "file-id") packed.index_low = packed.index_high = 0;
            if (fault == "zero-sequence") packed.sequence = 0;
            if (fault == "huge-sequence") packed.sequence = UINT64_MAX;
            if (fault == "zero-size") packed.prefix_bytes = 0;
            if (fault == "huge-size") packed.prefix_bytes = UINT64_MAX;
            if (fault == "digest") packed.prefix_sha256.fill(0);
            if (fault != "checksum") chast::sha256(reinterpret_cast<const uint8_t*>(&packed),
                offsetof(chast::recovery_reference_detail::PackedReference, checksum), packed.checksum);
            else packed.checksum[0] ^= 1;
            std::memcpy(broken.data(), &packed, sizeof(packed));
            if (fault == "size") broken.pop_back();
            Reference out; out.identity.transaction_id = "stale";
            check(!chast::decode_display_recovery_reference(broken, out, &error) && out.identity.transaction_id.empty(),
                "invalid reference never publishes stale evidence even with a recomputed checksum");
        }
        CloseHandle(file.value); file.value = INVALID_HANDLE_VALUE; DeleteFileW(path.c_str());
    }
    std::printf("recovery reference scenarios: %u/%u %s\n", count, count, failures ? "FAIL" : "PASS");
}
} // namespace
